// process_runner.cpp - reproc-backed async subprocess execution
// (see process_runner.h).
//
// Windows stream strategy: reproc implements pipes as loopback TCP sockets
// (pipe.windows.c socketpair), and MSYS2/Git Bash cannot use socket-backed fds
// at all - dup2() fails for any `>&2` redirection ("cannot duplicate fd: Bad
// file descriptor") and even a plain read fails (`cat` on piped input answers
// "cat: -: Invalid argument"). To stay compatible with Git Bash (the reference
// shell of the kimi-agent bash tool):
// * stdout AND stderr are redirected to temp FILES (REPROC_REDIRECT_PATH) and
//   tailed back into the merged capture buffer by the poll loop;
// * a foreground run redirects stdin from a temp FILE that holds the whole
//   `stdin_input` payload (an empty file gives immediate EOF), which is exactly
//   the write-once-then-close semantics of run_process();
// * an interactive task needs a live input channel, so start_task() creates a
//   real Win32 anonymous pipe and hands the inheritable read end to the child.
// On POSIX, reproc pipes are real OS pipes and MSYS does not exist, so plain
// nonblocking pipe polling is used there (and stdin is fed incrementally with
// reproc_write, retrying REPROC_EWOULDBLOCK).
//
// Handle ownership: one reproc_t is never driven from two threads at the same
// time (reproc README, Multithreading). A task's drain fiber owns its handle
// for the whole lifetime of the task - including the terminate on a stop
// request - and the caller that asks for a stop waits for the owner first and
// only then calls reproc_stop()/reproc_destroy().
//
// The foreground loop mirrors background/utils.py wait_for_output ordering:
// drain -> wait-pattern check -> total-timeout kill -> inactivity stop, with
// the pure capture_machine owning the bounded-append and pattern policy.

#include "builtin_tools/process_runner.h"

#include <reproc/reproc.h>

#include <atomic>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

// Poll/backoff waits in this file go through the fiber-aware sleep: on a thread
// with a scheduler bound they yield the fiber instead of parking the OS worker,
// and unbound they behave exactly like std::this_thread::sleep_for. It has to be
// included before <windows.h> (it pulls <winsock2.h> first, the project's
// include-order rule).
#include <core/fiber.h>

#ifdef KIMIX_PLATFORM_WINDOWS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <signal.h>
#include <sys/resource.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#include <unistd.h> // ::getpid for the temp-file name below
#endif

#include <core/clock.h>
#include <core/spin_mutex.h>

#include "builtin_tools/bash_tool.h"

namespace kimix::builtin_tools::proc {

namespace src_builtin_tools_process_runner {

using bash::capture_config;
using bash::capture_event;
using bash::capture_machine;

constexpr size_t k_read_buf_size = 65536;
// Upper bound for feeding a child's stdin (see pr_write_stdin_all): past this
// the write is reported as failed instead of blocking the caller.
constexpr int64_t k_stdin_write_bound_ms = 5000;

int64_t pr_now_ms() { return static_cast<int64_t>(kimix::Clock::now_ms()); }

struct argv_holder {
  kimix::vector<const char *> ptrs;
  const char *const *data() const { return ptrs.data(); }
};

argv_holder pr_make_argv(const kimix::vector<kimix::string> &argv) {
  argv_holder h;
  h.ptrs.reserve(argv.size() + 1);
  for (const kimix::string &a : argv) {
    h.ptrs.push_back(a.c_str());
  }
  h.ptrs.push_back(nullptr);
  return h;
}

argv_holder pr_make_env(const kimix::vector<kimix::string> &env) {
  argv_holder h;
  h.ptrs.reserve(env.size() + 1);
  for (const kimix::string &e : env) {
    h.ptrs.push_back(e.c_str());
  }
  h.ptrs.push_back(nullptr);
  return h;
}

// A unique temp file path for stream redirection.
kimix::string pr_temp_path(kimix::string_view prefix) {
  static std::atomic<uint64_t> seq{0};
  const uint64_t n = seq.fetch_add(1);
  std::error_code ec;
  kimix::filesystem::path tmp = kimix::filesystem::temp_directory_path(ec);
  kimix::string name(prefix);
#ifdef KIMIX_PLATFORM_WINDOWS
  name += kimix::format("_{}_{}.tmp",
                        static_cast<uint64_t>(::GetCurrentProcessId()), n);
#else
  name += kimix::format("_{}_{}.tmp", static_cast<uint64_t>(::getpid()), n);
#endif
  return kimix::to_string(tmp / name);
}

// Tail one redirect file: read everything appended since the last tail and
// return it (advancing the internal offset).
class file_tail {
public:
  explicit file_tail(kimix::string path, size_t offset = 0)
      : _path(std::move(path)), _offset(offset) {}
  ~file_tail() {
    close();
    if (!_path.empty()) {
      std::remove(_path.c_str());
    }
  }
  file_tail(const file_tail &) = delete;
  file_tail &operator=(const file_tail &) = delete;

  const kimix::string &path() const { return _path; }
  // Bytes already consumed (the resume point when a tail is handed over to a/n  // task's drain fiber).
  size_t offset() const { return _offset; }
  // Stop removing the file in the destructor and hand the path over (the
  // foreground loop adopts a live child into the task registry this way).
  kimix::string disown() {
    kimix::string out = std::move(_path);
    _path.clear();
    return out;
  }

  // Read newly appended bytes. Returns false when the file cannot be
  // opened (yet) - callers treat that as "no data".
  bool read_new(kimix::string &out) {
    out.clear();
    if (_path.empty()) {
      return false;
    }
    std::FILE *f = std::fopen(_path.c_str(), "rb");
    if (f == nullptr) {
      return false;
    }
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f);
    if (size > static_cast<long>(_offset)) {
      std::fseek(f, static_cast<long>(_offset), SEEK_SET);
      char buf[k_read_buf_size];
      size_t n = 0;
      while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) {
        out.append(buf, n);
      }
      _offset = static_cast<size_t>(size);
    }
    std::fclose(f);
    return true;
  }

  void close() {
    // Nothing persistent is held between read_new calls.
  }

private:
  kimix::string _path;
  size_t _offset = 0;
};

// A temp file owned for the duration of one run (removed on scope exit). Used
// for the Windows stdin redirect, see run_process.
class temp_file {
public:
  explicit temp_file(kimix::string path) : _path(std::move(path)) {}
  ~temp_file() {
    if (!_path.empty()) {
      std::remove(_path.c_str());
    }
  }
  temp_file(const temp_file &) = delete;
  temp_file &operator=(const temp_file &) = delete;
  const kimix::string &path() const { return _path; }
  // Write the whole content; false when the file could not be created or the
  // payload did not fit (the caller then falls back to a piped stdin). The
  // path stays owned either way so the stray file is still removed.
  bool write(kimix::string_view content) {
    std::FILE *f = std::fopen(_path.c_str(), "wb");
    if (f == nullptr) {
      return false;
    }
    bool ok = true;
    if (!content.empty()) {
      const size_t n = std::fwrite(content.data(), 1, content.size(), f);
      ok = (n == content.size());
    }
    if (std::fclose(f) != 0) {
      ok = false;
    }
    return ok;
  }

private:
  kimix::string _path;
};

reproc_options pr_base_options(const run_options &opts, const argv_holder &env,
                               const kimix::string &out_path,
                               const kimix::string &err_path) {
  reproc_options o{};
  o.working_directory =
      opts.working_directory.empty() ? nullptr : opts.working_directory.c_str();
  o.env.behavior = REPROC_ENV_EXTEND;
  o.env.extra = env.ptrs.size() > 1 ? env.data() : nullptr;
  o.redirect.in.type = REPROC_REDIRECT_PIPE;
#ifdef KIMIX_PLATFORM_WINDOWS
  // MSYS-safe file redirection (see file header).
  o.redirect.out.type =
      out_path.empty() ? REPROC_REDIRECT_PIPE : REPROC_REDIRECT_PATH;
  if (!out_path.empty()) {
    o.redirect.out.path = out_path.c_str();
  }
  // Merge stderr into the stdout FILE (dup2 between two real file handles
  // works in MSYS; dup2 onto a socket-backed pipe does not).
  o.redirect.err.type =
      out_path.empty() ? REPROC_REDIRECT_PATH : REPROC_REDIRECT_STDOUT;
  if (out_path.empty() && !err_path.empty()) {
    o.redirect.err.path = err_path.c_str();
  }
#else
  (void)out_path;
  (void)err_path;
  o.redirect.out.type = REPROC_REDIRECT_PIPE;
  o.redirect.err.type = REPROC_REDIRECT_PIPE;
#endif
  // Nonblocking streams on both platforms. On Windows only stdin stays a
  // socket pipe (stdout/stderr are file redirects), and the foreground loop
  // feeds stdin incrementally: a blocking pipe would stall the whole run
  // until the child reads, and REPROC_EWOULDBLOCK is what tells the loop to
  // drain output and retry instead.
  o.nonblocking = true;
  o.stop.first.action = REPROC_STOP_TERMINATE;
  o.stop.first.timeout = 2000;
  o.stop.second.action = REPROC_STOP_KILL;
  o.stop.second.timeout = 0;
  o.stop.third.action = REPROC_STOP_NOOP;
  o.stop.third.timeout = 0;
  return o;
}

capture_config pr_capture_config(const run_options &opts) {
  capture_config c;
  c.timeout_ms = opts.timeout_ms;
  c.inactivity_timeout_ms = opts.inactivity_timeout_ms;
  c.output_cap_chars = opts.output_cap_chars;
  c.wait_pattern = opts.wait_pattern;
  return c;
}

// The stop actions a task owner applies when it is asked to stop a child that
// has not exited: terminate (Ctrl-break / SIGTERM), wait 1 s, then kill.
inline reproc_stop_actions pr_stop_actions() {
  reproc_stop_actions stop{};
  stop.first.action = REPROC_STOP_TERMINATE;
  stop.first.timeout = 1000;
  stop.second.action = REPROC_STOP_KILL;
  stop.second.timeout = 500;
  stop.third.action = REPROC_STOP_NOOP;
  stop.third.timeout = 0;
  return stop;
}

} // namespace src_builtin_tools_process_runner
using namespace src_builtin_tools_process_runner;
kimix::string sanitize_utf8(kimix::string_view bytes) {
  // Fast path: pure ASCII needs no copying decision - reuse the bytes as-is.
  bool ascii = true;
  for (size_t i = 0; i < bytes.size(); ++i) {
    if (static_cast<unsigned char>(bytes[i]) >= 0x80) {
      ascii = false;
      break;
    }
  }
  if (ascii) {
    return kimix::string(bytes);
  }
  static const char kRepl[] = "\xEF\xBF\xBD"; // U+FFFD
  kimix::string out;
  out.reserve(bytes.size());
  const auto at = [&bytes](size_t p) {
    return static_cast<unsigned char>(bytes[p]);
  };
  size_t i = 0;
  while (i < bytes.size()) {
    const unsigned char c = at(i);
    if (c < 0x80) {
      out.push_back(bytes[i]);
      ++i;
      continue;
    }
    // Expected continuation-byte count + accepted second-byte range
    // (the range excludes overlongs, surrogates and > U+10FFFF).
    size_t need = 0;
    unsigned char lo = 0x80, hi = 0xBF;
    if (c >= 0xC2 && c <= 0xDF) {
      need = 1;
    } else if (c >= 0xE0 && c <= 0xEF) {
      need = 2;
      if (c == 0xE0) {
        lo = 0xA0;
      }
      if (c == 0xED) {
        hi = 0x9F; // UTF-16 surrogates are not scalar values
      }
    } else if (c >= 0xF0 && c <= 0xF4) {
      need = 3;
      if (c == 0xF0) {
        lo = 0x90;
      }
      if (c == 0xF4) {
        hi = 0x8F;
      }
    } else {
      out.append(kRepl, 3); // stray continuation or invalid lead
      ++i;
      continue;
    }
    // Truncated sequence at the end of the input: CPython's "unexpected
    // end of data" replaces the whole tail with ONE U+FFFD.
    if (i + 1 + need > bytes.size()) {
      out.append(kRepl, 3);
      break;
    }
    const unsigned char c2 = at(i + 1);
    if (c2 < lo || c2 > hi) {
      out.append(kRepl, 3); // invalid second byte: rescan from it
      ++i;
      continue;
    }
    bool ok = true;
    for (size_t k = 2; k <= need; ++k) {
      const unsigned char ck = at(i + k);
      if (ck < 0x80 || ck > 0xBF) {
        ok = false;
        break;
      }
    }
    if (!ok) {
      out.append(kRepl, 3); // invalid later continuation: rescan there
      ++i;
      continue;
    }
    out.append(bytes.data() + i, 1 + need);
    i += 1 + need;
  }
  return out;
}

namespace src_builtin_tools_process_runner {

// Feed one chunk into the capture machine (skips empty chunks). Raw child
// bytes are sanitized to valid UTF-8 first - see sanitize_utf8 above.
void pr_feed(capture_machine &m, kimix::string_view chunk, int64_t elapsed_ms) {
  if (chunk.empty()) {
    return;
  }
  capture_event ev;
  ev.type = capture_event::kind::chunk;
  ev.text = sanitize_utf8(chunk);
  ev.elapsed_ms = elapsed_ms;
  m.on_event(ev);
}

} // namespace src_builtin_tools_process_runner
using namespace src_builtin_tools_process_runner;

namespace src_builtin_tools_process_runner {

// Defined with the task registry below: adopt a live foreground child into the
  // The task's drain fiber becomes the sole owner of the
  // `proc`, so the foreground loop must not touch the handle afterwards.
kimix::string pr_adopt_live(reproc_t *proc, file_tail &out_tail,
                            const run_options &opts,
                            const kimix::string &captured);

} // namespace src_builtin_tools_process_runner
using namespace src_builtin_tools_process_runner;

run_result run_process(const run_options &opts) {
  run_result res;
  // True when stdin was handed to the child as a file instead of a pipe
  // (Windows, see below): the incremental feeder is then not needed.
  bool stdin_via_file = false;
  if (opts.argv.empty()) {
    res.status = tool_status::invalid_input;
    res.spawn_error = "empty argv";
    return res;
  }
  const argv_holder argv = pr_make_argv(opts.argv);
  const argv_holder env = pr_make_env(opts.extra_env);

#ifdef KIMIX_PLATFORM_WINDOWS
  // stdout goes to a temp file; stderr is merged into it (see
  // pr_base_options). opts.stderr_path overrides the stdout file location.
  const kimix::string out_path =
      opts.stderr_path.empty() ? pr_temp_path("reproc_out") : opts.stderr_path;
  file_tail out_tail(out_path);
  reproc_options o = pr_base_options(opts, env, out_path, kimix::string());
  // Windows stdin cannot be reproc's socket pipe: MSYS binaries (Git Bash and
  // its coreutils) refuse to read a socket-backed fd - `cat` on a 200 KiB
  // payload answers "cat: -: Invalid argument" - which is the same limitation
  // that makes start_task use a real pipe. A foreground run writes its input
  // once and then closes it, so a FILE is exactly equivalent and readable by
  // both MSYS and native children (an empty file gives immediate EOF).
  const kimix::string in_path = pr_temp_path("reproc_in");
  temp_file in_file(in_path);
  stdin_via_file = in_file.write(opts.stdin_input);
  if (stdin_via_file) {
    o.redirect.in.type = REPROC_REDIRECT_PATH;
    o.redirect.in.path = in_path.c_str();
  }
#else
  // Brace-init: the paren form `file_tail out_tail(kimix::string());` is the
  // most vexing parse - GCC declares a function, MSVC value-initializes.
  file_tail out_tail(kimix::string{});
  reproc_options o = pr_base_options(opts, env, {}, {});
#endif

  reproc_t *p = reproc_new();
  if (p == nullptr) {
    res.status = tool_status::external_library;
    res.spawn_error = "reproc_new failed";
    return res;
  }
  const int sr = reproc_start(p, argv.data(), o);
  if (sr < 0) {
    res.status = tool_status::invalid_input;
    res.spawn_error = kimix::string("spawn failed: ") + reproc_strerror(sr);
    p = reproc_destroy(p);
    return res;
  }

  const int64_t start_ms = pr_now_ms();
  capture_machine machine(pr_capture_config(opts));
  kimix::optional<int64_t> exit_code;
  bool finished = false;
  uint8_t buf[k_read_buf_size];

  // stdin is fed from inside the poll loop: reproc_write delivers "up to
  // size" bytes and answers REPROC_EWOULDBLOCK when the child is not reading
  // yet, so one call can neither be trusted to be complete nor be blocking.
  // Writing here (rather than before the loop) also avoids the classic
  // deadlock where a chatty child fills its stdout pipe while the parent
  // waits on stdin.
  size_t stdin_written = 0;
  bool stdin_open = !opts.stdin_input.empty() && !stdin_via_file;

  // One drain pass over every live stream source.
  auto drain_all = [&]() {
    const int64_t elapsed = pr_now_ms() - start_ms;
#ifdef KIMIX_PLATFORM_WINDOWS
    kimix::string chunk;
    if (out_tail.read_new(chunk)) {
      pr_feed(machine, chunk, elapsed);
    }
#else
    for (REPROC_STREAM stream : {REPROC_STREAM_OUT, REPROC_STREAM_ERR}) {
      while (true) {
        const int r = reproc_read(p, stream, buf, sizeof(buf));
        if (r <= 0) {
          break; // EWOULDBLOCK / EPIPE / error
        }
        pr_feed(machine,
                kimix::string_view(reinterpret_cast<const char *>(buf),
                                   static_cast<size_t>(r)),
                elapsed);
        if (static_cast<size_t>(r) < sizeof(buf)) {
          break;
        }
      }
    }
#endif
  };

  // Push as much stdin as the child will take right now; the rest is retried
  // on the next tick. Returns true once the stream is finished with (fully
  // written and closed, or the child closed its end).
  auto feed_stdin = [&]() {
    if (!stdin_open) {
      return true;
    }
    const uint8_t *data =
        reinterpret_cast<const uint8_t *>(opts.stdin_input.data());
    const size_t total = opts.stdin_input.size();
    while (stdin_written < total) {
      const int w =
          reproc_write(p, data + stdin_written, total - stdin_written);
      if (w > 0) {
        stdin_written += static_cast<size_t>(w);
        continue;
      }
      if (w == REPROC_EWOULDBLOCK) {
        return false; // child is not reading yet: retry next tick
      }
      break; // closed stdin (EPIPE / connection reset) or an error
    }
    reproc_close(p, REPROC_STREAM_IN);
    stdin_open = false;
    return true;
  };

  while (!finished) {
    // Wait up to 100ms for the exit event (Windows: no pollable pipes,
    // so reproc_wait doubles as the poll tick; POSIX: reproc_poll).
    int wr = -1;
#ifdef KIMIX_PLATFORM_WINDOWS
    wr = reproc_wait(p, 100);
#else
    reproc_event_source source{};
    source.process = p;
    source.interests = REPROC_EVENT_OUT | REPROC_EVENT_ERR | REPROC_EVENT_EXIT;
    const int pr = reproc_poll(&source, 1, 100);
    if (pr >= 0) {
      if ((source.events & REPROC_EVENT_EXIT) != 0) {
        wr = reproc_wait(p, 0);
      }
    }
#endif
    drain_all();
    feed_stdin();
    if (wr >= 0) {
      // Final drain after the exit.
      drain_all();
      capture_event ex;
      ex.type = capture_event::kind::process_exited;
      ex.exit_code = wr;
      ex.elapsed_ms = pr_now_ms() - start_ms;
      machine.on_event(ex);
      exit_code = machine.exit_code();
      finished = true;
      break;
    }
    // Early-stop policy (background/utils.py wait_for_output ordering):
    // wait pattern -> total timeout (kill) -> inactivity (detach).
    if (machine.matched()) {
      // Stopped because the wait pattern matched: this is a successful
      // early return, not a timeout, so `killed` stays false (the tools
      // report "completed" plus wait_matched for this case).
      res.matched = true;
      finished = true;
      break;
    }
    const int64_t elapsed = pr_now_ms() - start_ms;
    if (opts.timeout_ms > 0 && elapsed >= opts.timeout_ms) {
      res.killed = true;
      finished = true;
      break;
    }
    if (opts.inactivity_timeout_ms > 0 &&
        machine.last_output_elapsed_ms() > 0 &&
        elapsed - machine.last_output_elapsed_ms() >=
            opts.inactivity_timeout_ms) {
      res.still_running = true;
      finished = true;
      break;
    }
  }

  res.output = machine.output();
  res.matched = res.matched || machine.matched();
  res.truncated = machine.truncated();
  res.elapsed_ms = pr_now_ms() - start_ms;

  if (res.still_running) {
    // The inactivity bound fired while the child was still alive: hand it
    // to the interactive task registry instead of killing it, so the
    // "running in background" the tools report is true and job_output can
    // Ownership of the handle
    // moves to the task's drain fiber.
    res.exit_code = kimix::nullopt;
    res.task_id = pr_adopt_live(p, out_tail, opts, res.output);
    return res;
  }

  reproc_stop_actions stop = pr_stop_actions();
  stop.first.action = REPROC_STOP_WAIT;
  stop.first.timeout = res.killed ? 0 : 100;
  stop.second.action = REPROC_STOP_TERMINATE;
  stop.second.timeout = 2000;
  stop.third.action = REPROC_STOP_KILL;
  stop.third.timeout = 0;
  const int swr = reproc_stop(p, stop);
  // A run that we stopped ourselves - on the total timeout or because the
  // wait pattern matched - has no exit status the child chose: report none,
  // so callers say "timeout" / "completed + wait_matched" instead of
  // inventing a failure code (background/utils.py stops the same way).
  if (!res.killed && !res.matched && swr >= 0 && !exit_code.has_value()) {
    exit_code = swr;
  }
  // The process is gone: one last drain so late output is not lost.
  drain_all();
  res.output = machine.output();
  res.exit_code = exit_code;
  p = reproc_destroy(p);
  return res;
}

// ---------------------------------------------------------------------------
// Interactive task registry
// ---------------------------------------------------------------------------

namespace src_builtin_tools_process_runner {

struct task_entry {
  kimix::string id;
  reproc_t *proc = nullptr;
  int64_t pid = 0;
  int64_t start_ms = 0; // pr_now_ms() at registration (job_output "elapsed")
  // The drain loop is a background fiber (schedule_background): it owns the
  // reproc_t for the whole life of the child (minutes to hours) and waits in
  // reproc_wait/reproc_poll with a 100 ms tick, so each poll parks its marl
  // worker for at most one tick - the same up-to-100 ms blocking a dedicated
  // drain thread would be doing, minus the extra OS thread. `drain_done` is
  // its join point: signalled once, as the fiber's very last action (after
  // `exited`), and waited on in place of a thread join.
  kimix::fiber::event drain_done;
  std::atomic<bool> stop_requested{false};
  std::atomic<bool> exited{false};
  std::atomic<int64_t> exit_code{-1};
  kimix::spin_mutex buf_mutex;
  kimix::string pending; // output not yet consumed by read_task
  kimix::string full;    // bounded full transcript (for peek/pattern)
  int64_t last_output_ms = 0;
  // Windows file-redirect tails (empty path == pipe mode). The offsets are
  // where the tail resumes, so an adopted child does not re-report the
  // output the foreground loop already captured.
  kimix::string out_path;
  kimix::string err_path;
  size_t out_offset = 0;
  size_t err_offset = 0;
#ifdef KIMIX_PLATFORM_WINDOWS
  void *stdin_write = nullptr; // parent side of the real Win32 stdin pipe
#endif
};

kimix::spin_mutex &pr_registry_mutex() {
  static kimix::spin_mutex m;
  return m;
}

kimix::vector<task_entry *> &pr_registry() {
  static kimix::vector<task_entry *> reg;
  return reg;
}

std::atomic<int64_t> &pr_next_task_id() {
  static std::atomic<int64_t> next{1};
  return next;
}

task_entry *pr_find_locked(kimix::string_view id) {
  for (task_entry *e : pr_registry()) {
    if (e->id == id) {
      return e;
    }
  }
  return nullptr;
}

// Per-base-id collision counters for requested task ids. Mirrors
// background/utils.py generate_task_id: the first task of a base id keeps the
// bare id, later ones get "_<n>" appended (n starting at 1).
kimix::unordered_map<kimix::string, int64_t, kimix::string_hash> &
pr_task_names() {
  static kimix::unordered_map<kimix::string, int64_t, kimix::string_hash> m;
  return m;
}

// Allocate the effective task id. Called with pr_registry_mutex() held.
kimix::string pr_alloc_task_id(kimix::string_view requested) {
  if (requested.empty()) {
    const int64_t n = pr_next_task_id().fetch_add(1);
    return kimix::format("task_{}", n);
  }
  const kimix::string base(requested);
  auto &names = pr_task_names();
  auto it = names.find(base);
  if (it == names.end()) {
    names.emplace(base, 0);
    return base;
  }
  it->second += 1;
  kimix::string candidate = kimix::format("{}_{}", base, it->second);
  // Extremely unlikely, but never hand out an id that is already live.
  while (pr_find_locked(candidate) != nullptr) {
    it->second += 1;
    candidate = kimix::format("{}_{}", base, it->second);
  }
  return candidate;
}

void pr_bounded_append(kimix::string &content, kimix::string_view text,
                       int64_t cap) {
  content.append(text.data(), text.size());
  if (cap > 0 && static_cast<int64_t>(content.size()) > cap) {
    const size_t head = static_cast<size_t>(cap * 4 / 10);
    const size_t tail = static_cast<size_t>(cap) - head;
    kimix::string kept;
    kept.reserve(head + tail + 64);
    kept.append(content.data(), head);
    kept += "\n[... output truncated ...]\n";
    kept.append(content.data() + content.size() - tail, tail);
    content = std::move(kept);
  }
}

void pr_drain_fiber_main(task_entry *e, int64_t cap) {
  const bool file_mode = !e->out_path.empty() || !e->err_path.empty();
  file_tail out_tail(e->out_path, e->out_offset);
  file_tail err_tail(e->err_path, e->err_offset);
  uint8_t buf[k_read_buf_size];

  auto append_locked = [&](kimix::string_view chunk) {
    if (chunk.empty()) {
      return;
    }
    std::lock_guard<kimix::spin_mutex> g(e->buf_mutex);
    const kimix::string clean = sanitize_utf8(chunk);
    pr_bounded_append(e->pending, clean, cap);
    pr_bounded_append(e->full, clean, cap);
    e->last_output_ms = pr_now_ms();
  };

  auto drain_pass = [&]() {
    if (file_mode) {
      kimix::string chunk;
      if (out_tail.read_new(chunk)) {
        append_locked(chunk);
      }
      if (err_tail.read_new(chunk)) {
        append_locked(chunk);
      }
      return;
    }
    for (REPROC_STREAM stream : {REPROC_STREAM_OUT, REPROC_STREAM_ERR}) {
      while (true) {
        const int r = reproc_read(e->proc, stream, buf, sizeof(buf));
        if (r <= 0) {
          break;
        }
        append_locked(kimix::string_view(reinterpret_cast<const char *>(buf),
                                         static_cast<size_t>(r)));
        if (static_cast<size_t>(r) < sizeof(buf)) {
          break;
        }
      }
    }
  };

  bool saw_exit = false;
  while (!e->stop_requested.load()) {
    int wr = -1;
    if (file_mode) {
      // No pipe to poll (streams are files): the wait doubles as the
      // 100 ms tick.
      wr = reproc_wait(e->proc, 100);
    } else {
      reproc_event_source source{};
      source.process = e->proc;
      source.interests =
          REPROC_EVENT_OUT | REPROC_EVENT_ERR | REPROC_EVENT_EXIT;
      const int pr = reproc_poll(&source, 1, 100);
      if (pr >= 0 && (source.events & REPROC_EVENT_EXIT) != 0) {
        wr = reproc_wait(e->proc, 0);
      }
    }
    drain_pass();
    if (wr >= 0) {
      drain_pass(); // final tail
      e->exit_code.store(wr);
      saw_exit = true;
      break;
    }
  }
  if (!saw_exit && e->proc != nullptr) {
    // Stopped on request. This fiber owns the reproc_t, so the terminate,
    // the final wait and the last drain all happen here - never
    // concurrently with the caller that asked for the stop.
    const int sr = reproc_stop(e->proc, pr_stop_actions());
    if (sr >= 0) {
      e->exit_code.store(sr);
    }
    drain_pass();
  }
  e->exited.store(true);
  // The join point: signalled once, as the very last action, so a waiter that
  // observed drain_done sees the exit code and the final drain and never
  // touches the entry again.
  e->drain_done.signal();
}

// Tear a task down. The drain fiber owns the handle while it runs, so the
// order is fixed: ask for the stop (the owner terminates the child itself),
// wait for the owner, then stop+destroy here. One reproc_t is never driven
// from two threads at the same time (reproc README, Multithreading).
void pr_destroy_entry(task_entry *e) {
  e->stop_requested.store(true);
  e->drain_done.wait();
  if (e->proc != nullptr) {
    reproc_stop(e->proc, pr_stop_actions()); // normally already reaped
    e->proc = reproc_destroy(e->proc);       // safe: may be called twice
  }
#ifdef KIMIX_PLATFORM_WINDOWS
  if (e->stdin_write != nullptr) {
    CloseHandle(static_cast<HANDLE>(e->stdin_write));
    e->stdin_write = nullptr;
  }
#endif
  delete e;
}

// Adopt a live foreground child into the interactive task registry (declared
// above run_process). The task's drain fiber becomes the sole owner of the
// handle; the redirect file moves with it, and the tail resumes at the offset
// the foreground loop stopped at so nothing is reported twice.
kimix::string pr_adopt_live(reproc_t *proc, file_tail &out_tail,
                            const run_options &opts,
                            const kimix::string &captured) {
  auto *e = new task_entry();
  {
    std::lock_guard<kimix::spin_mutex> g(pr_registry_mutex());
    e->id = pr_alloc_task_id(opts.requested_task_id.empty()
                                 ? kimix::string_view("run_foreground")
                                 : kimix::string_view(opts.requested_task_id));
  }
  e->start_ms = pr_now_ms();
  e->proc = proc;
  e->pid = reproc_pid(proc);
  e->out_offset = out_tail.offset();
  e->out_path = out_tail.disown();
  {
    std::lock_guard<kimix::spin_mutex> g(e->buf_mutex);
    e->full = captured; // peek/pattern see the whole transcript
  }
  const int64_t cap =
      opts.output_cap_chars > 0 ? opts.output_cap_chars : 200000;
  kimix::fiber::schedule_background([e, cap] { pr_drain_fiber_main(e, cap); });
  {
    std::lock_guard<kimix::spin_mutex> g(pr_registry_mutex());
    pr_registry().push_back(e);
  }
  return e->id;
}

// Feed `data` to a live task's stdin. Windows writes to the real pipe handle
// (blocking, chunked so a full pipe can be reported); POSIX retries the
// nonblocking reproc pipe until the payload fits, the child closes its stdin,
// or the bound expires. Never blocks past the bound.
bool pr_write_stdin_all(task_entry *e, kimix::string_view data,
                        int64_t bound_ms) {
  if (data.empty()) {
    return true;
  }
#ifdef KIMIX_PLATFORM_WINDOWS
  if (e->stdin_write == nullptr) {
    return false;
  }
  size_t written = 0;
  while (written < data.size()) {
    DWORD chunk = 0;
    const size_t want = data.size() - written < k_read_buf_size
                            ? data.size() - written
                            : k_read_buf_size;
    if (!WriteFile(static_cast<HANDLE>(e->stdin_write), data.data() + written,
                   static_cast<DWORD>(want), &chunk, nullptr) ||
        chunk == 0) {
      return false;
    }
    written += static_cast<size_t>(chunk);
  }
  return true;
#else
  const uint8_t *bytes = reinterpret_cast<const uint8_t *>(data.data());
  size_t written = 0;
  const int64_t start = pr_now_ms();
  while (written < data.size()) {
    const int w = reproc_write(e->proc, bytes + written, data.size() - written);
    if (w > 0) {
      written += static_cast<size_t>(w);
      continue;
    }
    if (w != REPROC_EWOULDBLOCK) {
      return false; // closed stdin or an error
    }
    if (bound_ms > 0 && pr_now_ms() - start >= bound_ms) {
      return false;
    }
                kimix::fiber::sleep_for(std::chrono::milliseconds(5));
  }
  return true;
#endif
}

} // namespace src_builtin_tools_process_runner
using namespace src_builtin_tools_process_runner;

tool_error start_task(const run_options &opts, task_handle &out) {
  if (opts.argv.empty()) {
    return {tool_status::invalid_input, "empty argv"};
  }
  const argv_holder argv = pr_make_argv(opts.argv);
  const argv_holder env = pr_make_env(opts.extra_env);

  auto *e = new task_entry();
  {
    std::lock_guard<kimix::spin_mutex> g(pr_registry_mutex());
    e->id = pr_alloc_task_id(opts.requested_task_id);
  }
  e->start_ms = pr_now_ms();
#ifdef KIMIX_PLATFORM_WINDOWS
  e->out_path = opts.stderr_path.empty() ? pr_temp_path("reproc_task_out")
                                         : opts.stderr_path;
  reproc_options o = pr_base_options(opts, env, e->out_path, kimix::string());
#else
  reproc_options o = pr_base_options(opts, env, {}, {});
#endif

#ifdef KIMIX_PLATFORM_WINDOWS
  // Real Win32 anonymous pipe for stdin: MSYS2/Git Bash cannot read from
  // reproc's socket-based pipes (it sees EOF immediately and interactive
  // shells exit). The read end is inheritable and handed to the child.
  HANDLE rd = INVALID_HANDLE_VALUE;
  HANDLE wr = INVALID_HANDLE_VALUE;
  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  if (!CreatePipe(&rd, &wr, &sa, 0)) {
    delete e;
    return {tool_status::external_library, "CreatePipe failed"};
  }
  // The write end must NOT be inherited by the child.
  SetHandleInformation(wr, HANDLE_FLAG_INHERIT, 0);
  o.redirect.in.type = REPROC_REDIRECT_HANDLE;
  o.redirect.in.handle = rd;
  e->stdin_write = wr;
#endif

  e->proc = reproc_new();
  if (e->proc == nullptr) {
#ifdef KIMIX_PLATFORM_WINDOWS
    CloseHandle(rd);
    CloseHandle(wr);
#endif
    delete e;
    return {tool_status::external_library, "reproc_new failed"};
  }
  const int r = reproc_start(e->proc, argv.data(), o);
  if (r < 0) {
    kimix::string msg = kimix::string("spawn failed: ") + reproc_strerror(r);
    e->proc = reproc_destroy(e->proc);
#ifdef KIMIX_PLATFORM_WINDOWS
    CloseHandle(rd);
    CloseHandle(wr);
#endif
    delete e;
    return {tool_status::invalid_input, msg};
  }
#ifdef KIMIX_PLATFORM_WINDOWS
  CloseHandle(rd); // the child owns the only remaining read end now
#endif
  e->pid = reproc_pid(e->proc);
  const int64_t cap =
      opts.output_cap_chars > 0 ? opts.output_cap_chars : 200000;
  // Register and start the owner fiber BEFORE feeding stdin: the child's
  // output is then drained while its input is written, so neither pipe can
  // fill up and wedge the other (and a child that never reads stdin cannot
  // block this call forever).
  kimix::fiber::schedule_background([e, cap] { pr_drain_fiber_main(e, cap); });
  {
    std::lock_guard<kimix::spin_mutex> g(pr_registry_mutex());
    pr_registry().push_back(e);
  }
  if (!opts.stdin_input.empty()) {
    pr_write_stdin_all(e, opts.stdin_input, k_stdin_write_bound_ms);
  }
  out.task_id = e->id;
  out.pid = e->pid;
  return {tool_status::ok, {}};
}

tool_error send_task(kimix::string_view task_id, kimix::string_view text,
                     bool add_newline) {
  std::lock_guard<kimix::spin_mutex> g(pr_registry_mutex());
  task_entry *e = pr_find_locked(task_id);
  if (e == nullptr) {
    kimix::string msg = "no such task: ";
    msg.append(task_id.data(), task_id.size());
    return {tool_status::not_found, msg};
  }
  if (e->exited.load()) {
    return {tool_status::invalid_input, "task already exited"};
  }
  kimix::string payload(text);
  if (add_newline && (payload.empty() || payload.back() != '\n')) {
    payload += '\n';
  }
#ifdef KIMIX_PLATFORM_WINDOWS
  if (e->stdin_write == nullptr) {
    return {tool_status::invalid_input, "task stdin pipe is closed"};
  }
  if (!pr_write_stdin_all(e, payload, k_stdin_write_bound_ms)) {
    return {tool_status::invalid_input, "WriteFile on task stdin failed"};
  }
  return {tool_status::ok, {}};
#else
  if (!pr_write_stdin_all(e, payload, k_stdin_write_bound_ms)) {
    return {tool_status::invalid_input,
            "write failed: child stdin is closed or the write timed out"};
  }
  return {tool_status::ok, {}};
#endif
}

task_wait_result wait_task(kimix::string_view task_id,
                           kimix::string_view pattern, int64_t timeout_ms) {
  task_wait_result wr;
  const int64_t start = pr_now_ms();
  const kimix::string needle(pattern);
  while (true) {
    bool found = false;
    bool exited_now = false;
    kimix::string snapshot;
    {
      // The entry is only dereferenced while the registry lock is held:
      // stop_task()/remove_task() erase the entry and delete it, so a
      // pointer kept across the sleep below would be a use-after-free.
      std::lock_guard<kimix::spin_mutex> g(pr_registry_mutex());
      task_entry *e = pr_find_locked(task_id);
      if (e != nullptr) {
        found = true;
        exited_now = e->exited.load();
        if (!needle.empty()) {
          std::lock_guard<kimix::spin_mutex> bg(e->buf_mutex);
          // Pattern waits match only output not yet consumed (read_task
          // drains `pending`): the reference stream buffer is truncated on
          // every consume (background/utils.py wait_for_output), so a
          // pattern that appeared in an earlier turn must NOT match again.
          snapshot = e->pending;
        }
      }
    }
    if (!found) {
      wr.elapsed_ms = pr_now_ms() - start;
      return wr; // the task is gone (stopped by another thread)
    }
    if (!needle.empty() && snapshot.find(needle) != kimix::string::npos) {
      wr.matched = true;
    }
    if (exited_now) {
      wr.exited = true;
    }
    if (wr.matched || wr.exited) {
      wr.elapsed_ms = pr_now_ms() - start;
      return wr;
    }
    if (timeout_ms > 0 && pr_now_ms() - start >= timeout_ms) {
      wr.elapsed_ms = pr_now_ms() - start;
      return wr;
    }
    kimix::fiber::sleep_for(std::chrono::milliseconds(50));
  }
}
task_wait_result wait_task_quiet(kimix::string_view task_id,
                                 kimix::string_view pattern,
                                 int64_t timeout_ms, int64_t quiet_ms) {
  task_wait_result wr;
  const int64_t start = pr_now_ms();
  const kimix::string needle(pattern);
  // Baseline of the child's last-output clock at entry: quiet detection only
  // arms after output NEWER than this arrives, so a command that stays silent
  // for a while is never mistaken for a finished one (and a shell banner
  // printed long ago cannot end the wait immediately).
  int64_t baseline_output_ms = 0;
  {
    std::lock_guard<kimix::spin_mutex> g(pr_registry_mutex());
    task_entry *e = pr_find_locked(task_id);
    if (e != nullptr) {
      std::lock_guard<kimix::spin_mutex> bg(e->buf_mutex);
      baseline_output_ms = e->last_output_ms;
    }
  }
  while (true) {
    bool found = false;
    bool exited_now = false;
    bool quiet_now = false;
    kimix::string snapshot;
    {
      std::lock_guard<kimix::spin_mutex> g(pr_registry_mutex());
      task_entry *e = pr_find_locked(task_id);
      if (e != nullptr) {
        found = true;
        exited_now = e->exited.load();
        // last_output_ms is maintained by the drain fiber under buf_mutex,
        // so read it under the same lock.
        int64_t last = 0;
        {
          std::lock_guard<kimix::spin_mutex> bg(e->buf_mutex);
          last = e->last_output_ms;
          if (!needle.empty()) {
            // Same unconsumed-output rule as wait_task: match pending only.
            snapshot = e->pending;
          }
        }
        quiet_now = quiet_ms > 0 && last > baseline_output_ms &&
                    pr_now_ms() - last >= quiet_ms;
      }
    }
    if (!found) {
      wr.elapsed_ms = pr_now_ms() - start;
      return wr; // the task is gone (stopped by another thread)
    }
    if (!needle.empty() && snapshot.find(needle) != kimix::string::npos) {
      wr.matched = true;
    }
    if (exited_now) {
      wr.exited = true;
    }
    if (wr.matched || wr.exited || quiet_now) {
      wr.elapsed_ms = pr_now_ms() - start;
      return wr;
    }
    if (timeout_ms > 0 && pr_now_ms() - start >= timeout_ms) {
      wr.elapsed_ms = pr_now_ms() - start;
      return wr;
    }
    kimix::fiber::sleep_for(std::chrono::milliseconds(50));
  }
}

tool_error read_task(kimix::string_view task_id, kimix::string &out) {
  std::lock_guard<kimix::spin_mutex> g(pr_registry_mutex());
  task_entry *e = pr_find_locked(task_id);
  if (e == nullptr) {
    kimix::string msg = "no such task: ";
    msg.append(task_id.data(), task_id.size());
    return {tool_status::not_found, msg};
  }
  std::lock_guard<kimix::spin_mutex> bg(e->buf_mutex);
  out = std::move(e->pending);
  e->pending.clear();
  return {tool_status::ok, {}};
}

tool_error peek_task(kimix::string_view task_id, kimix::string &out) {
  std::lock_guard<kimix::spin_mutex> g(pr_registry_mutex());
  task_entry *e = pr_find_locked(task_id);
  if (e == nullptr) {
    kimix::string msg = "no such task: ";
    msg.append(task_id.data(), task_id.size());
    return {tool_status::not_found, msg};
  }
  std::lock_guard<kimix::spin_mutex> bg(e->buf_mutex);
  out = e->full;
  return {tool_status::ok, {}};
}

task_status_info query_task(kimix::string_view task_id) {
  task_status_info info;
  std::lock_guard<kimix::spin_mutex> g(pr_registry_mutex());
  task_entry *e = pr_find_locked(task_id);
  if (e == nullptr) {
    return info;
  }
  info.exists = true;
  info.exited = e->exited.load();
  info.pid = e->pid;
  info.elapsed_ms = (e->start_ms > 0) ? (pr_now_ms() - e->start_ms) : 0;
  if (info.exited) {
    const int64_t code = e->exit_code.load();
    info.exit_code =
        (code >= 0) ? kimix::optional<int64_t>(code) : kimix::nullopt;
  }
  return info;
}

tool_error stop_task(kimix::string_view task_id) {
  task_entry *e = nullptr;
  {
    std::lock_guard<kimix::spin_mutex> g(pr_registry_mutex());
    auto &reg = pr_registry();
    for (size_t i = 0; i < reg.size(); ++i) {
      if (reg[i]->id == task_id) {
        e = reg[i];
        reg.erase(reg.begin() + static_cast<ptrdiff_t>(i));
        break;
      }
    }
  }
  if (e == nullptr) {
    kimix::string msg = "no such task: ";
    msg.append(task_id.data(), task_id.size());
    return {tool_status::not_found, msg};
  }
  pr_destroy_entry(e);
  return {tool_status::ok, {}};
}

tool_error stop_task(kimix::string_view task_id, kimix::string &final_output) {
  kimix::optional<int64_t> unused_code;
  return stop_task(task_id, final_output, unused_code);
}

tool_error stop_task(kimix::string_view task_id, kimix::string &final_output,
                     kimix::optional<int64_t> &stop_exit_code) {
  task_entry *e = nullptr;
  {
    std::lock_guard<kimix::spin_mutex> g(pr_registry_mutex());
    auto &reg = pr_registry();
    for (size_t i = 0; i < reg.size(); ++i) {
      if (reg[i]->id == task_id) {
        e = reg[i];
        reg.erase(reg.begin() + static_cast<ptrdiff_t>(i));
        break;
      }
    }
  }
  if (e == nullptr) {
    kimix::string msg = "no such task: ";
    msg.append(task_id.data(), task_id.size());
    return {tool_status::not_found, msg};
  }
  // Ask the owner fiber to stop the child, then wait for it: after the wait
  // the buffered output is complete and this caller holds the handle
  // exclusively (pr_destroy_entry does the stop + destroy).
  e->stop_requested.store(true);
  e->drain_done.wait();
  {
    std::lock_guard<kimix::spin_mutex> bg(e->buf_mutex);
    final_output = std::move(e->pending);
    e->pending.clear();
  }
  // The drain fiber stored the termination code of the child it stopped
  // (or the exit code it observed right at the stop request): hand it out
  // so callers can classify the kill (bug_tool.md item 2).
  const int64_t raw_code = e->exit_code.load();
  if (e->exited.load() && raw_code >= 0) {
    stop_exit_code = raw_code;
  }
  pr_destroy_entry(e); // teardown only: the drain fiber already exited
  return {tool_status::ok, {}};
}

void stop_all_tasks() {
  kimix::vector<task_entry *> entries;
  {
    std::lock_guard<kimix::spin_mutex> g(pr_registry_mutex());
    entries = pr_registry();
    pr_registry().clear();
  }
  for (task_entry *e : entries) {
    pr_destroy_entry(e);
  }
}

kimix::vector<task_summary> list_tasks() {
  kimix::vector<task_summary> out;
  const int64_t now = pr_now_ms();
  std::lock_guard<kimix::spin_mutex> g(pr_registry_mutex());
  out.reserve(pr_registry().size());
  for (const task_entry *e : pr_registry()) {
    task_summary s;
    s.task_id = e->id;
    s.pid = e->pid;
    s.exited = e->exited.load();
    if (s.exited) {
      const int64_t code = e->exit_code.load();
      s.exit_code = (code >= 0) ? kimix::optional<int64_t>(code) : kimix::nullopt;
    }
    s.elapsed_ms = (e->start_ms > 0) ? (now - e->start_ms) : 0;
    out.push_back(std::move(s));
  }
  return out;
}

  tool_error remove_task(kimix::string_view task_id) {
      // Same semantics as stop_task: the entry leaves the registry, its process
      // tree is terminated and the drain fiber settled. Kept as a separate entry
    // point because the Python tools distinguish "kill" (stop_task) from
    // "the foreground run finished, forget the id" (remove_task_id).
    return stop_task(task_id);
  }

  // -------------------------------------------------------------------------
  // Controlled framed child process (P4)
  // -------------------------------------------------------------------------

  namespace src_builtin_tools_process_runner_framed {

  int64_t pr_fc_now_ms() {
    return static_cast<int64_t>(kimix::Clock::now_ms());
  }

  bool pr_fc_starts_with_ci(kimix::string_view text, kimix::string_view prefix) {
    if (text.size() < prefix.size()) {
      return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
      char a = text[i];
      char b = prefix[i];
      if (a >= 'A' && a <= 'Z') {
        a = static_cast<char>(a - 'A' + 'a');
      }
      if (b >= 'A' && b <= 'Z') {
        b = static_cast<char>(b - 'A' + 'a');
      }
      if (a != b) {
        return false;
      }
    }
    return true;
  }

  kimix::string pr_fc_default_workdir() {
    std::error_code ec;
    const kimix::filesystem::path tmp =
        kimix::filesystem::temp_directory_path(ec);
    if (!ec) {
      kimix::string text = kimix::to_string(tmp);
      if (!text.empty()) {
        return text;
      }
    }
#ifdef KIMIX_PLATFORM_WINDOWS
    return kimix::string("C:/Windows/Temp");
#else
    return kimix::string("/tmp");
#endif
  }

  kimix::vector<kimix::string>
  pr_fc_effective_env(const framed_child_options &opts) {
    kimix::vector<kimix::string> env = opts.extra_env;
    if (opts.clean_env) {
#ifdef KIMIX_PLATFORM_WINDOWS
      bool has_system_root = false;
      for (const kimix::string &entry : env) {
        if (pr_fc_starts_with_ci(
                kimix::string_view(entry.data(), entry.size()),
                kimix::string_view("SystemRoot="))) {
          has_system_root = true;
          break;
        }
      }
      if (!has_system_root) {
        const char *system_root = std::getenv("SystemRoot");
        if (system_root != nullptr && system_root[0] != '\0') {
          kimix::string entry("SystemRoot=");
          entry.append(system_root);
          env.push_back(static_cast<kimix::string &&>(entry));
        }
      }
#endif
    }
    return env;
  }

  // Drain whatever the child wrote to stderr into the bounded diagnostic buffer.
  void pr_fc_drain_stderr(reproc_t *proc, std::mutex &mutex,
                          kimix::string &buf, size_t cap, bool &eof) {
    if (proc == nullptr || eof) {
      return;
    }
    uint8_t chunk[4096];
    for (;;) {
      const int r = reproc_read(proc, REPROC_STREAM_ERR, chunk, sizeof(chunk));
      if (r > 0) {
        std::lock_guard<std::mutex> lock(mutex);
        if (buf.size() < cap) {
          const size_t room = cap - buf.size();
          const size_t take =
              (static_cast<size_t>(r) < room) ? static_cast<size_t>(r) : room;
          buf.append(reinterpret_cast<const char *>(chunk), take);
        }
        continue;
      }
      if (r == REPROC_EPIPE) {
        eof = true;
      }
      break; // EWOULDBLOCK / EPIPE / error
    }
  }

#ifdef KIMIX_PLATFORM_WINDOWS
  bool pr_fc_apply_windows_limits(int64_t pid, size_t memory_limit_bytes,
                                  void *&out_job, void *&out_process,
                                  kimix::string &err) {
    HANDLE proc = ::OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE |
                                    PROCESS_QUERY_LIMITED_INFORMATION |
                                    SYNCHRONIZE,
                                FALSE, static_cast<DWORD>(pid));
    if (proc == nullptr) {
      err.assign("failed to open the child process handle");
      return false;
    }
    HANDLE job = ::CreateJobObjectW(nullptr, nullptr);
    if (job == nullptr) {
      ::CloseHandle(proc);
      err.assign("failed to create the child job object");
      return false;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
    info.BasicLimitInformation.ActiveProcessLimit = 1;
    if (memory_limit_bytes > 0) {
      info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_MEMORY;
      info.ProcessMemoryLimit = static_cast<SIZE_T>(memory_limit_bytes);
    }
    if (!::SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                                   &info, sizeof(info))) {
      ::CloseHandle(job);
      ::CloseHandle(proc);
      err.assign("failed to configure the child job object");
      return false;
    }
    if (!::AssignProcessToJobObject(job, proc)) {
      ::CloseHandle(job);
      ::CloseHandle(proc);
      err.assign("failed to assign the child to its job object");
      return false;
    }
    out_job = job;
    out_process = proc;
    return true;
  }
#else
  void pr_fc_apply_posix_limits(int64_t pid, int64_t &out_pgid,
                                size_t memory_limit_bytes) {
    // Best effort: the child may already have exec'd, in which case setpgid
    // fails with EACCES and kill_tree falls back to the direct pid.
    if (::setpgid(static_cast<pid_t>(pid), static_cast<pid_t>(pid)) == 0) {
      out_pgid = pid;
    }
#if defined(__linux__)
    if (memory_limit_bytes > 0) {
      struct rlimit cur {};
      if (::getrlimit(RLIMIT_AS, &cur) == 0) {
        struct rlimit lim {};
        const rlim_t want = static_cast<rlim_t>(memory_limit_bytes);
        lim.rlim_cur = (cur.rlim_cur == RLIM_INFINITY)
                           ? want
                           : (cur.rlim_cur < want ? cur.rlim_cur : want);
        lim.rlim_max = cur.rlim_max;
#if defined(SYS_prlimit64)
        // syscall() avoids depending on _GNU_SOURCE for prlimit(3).
        (void)::syscall(SYS_prlimit64, static_cast<pid_t>(pid),
                        static_cast<int>(RLIMIT_AS), &lim, nullptr);
#else
        (void)::prlimit(static_cast<pid_t>(pid), RLIMIT_AS, &lim, nullptr);
#endif
      }
    }
#else
    (void)memory_limit_bytes;
#endif
  }
#endif

  } // namespace src_builtin_tools_process_runner_framed
  using namespace src_builtin_tools_process_runner_framed;

  struct framed_child::Impl : kimix::IOperatorNewBase {
    reproc_t *proc = nullptr;
    int64_t pid_value = 0;
    std::thread::id owner_thread{};
    std::atomic<bool> exited{false};
    std::atomic<int> exit_code{0};
    size_t stderr_cap = 16u * 1024u;
    mutable std::mutex stderr_mutex;
    kimix::string stderr_buf;
    std::mutex kill_mutex;
#ifdef KIMIX_PLATFORM_WINDOWS
    void *job = nullptr;            // Job Object HANDLE
    void *process_handle = nullptr; // OpenProcess HANDLE
#else
    int64_t pgid = 0;
#endif
    bool stdin_closed = false;
    bool stdout_eof = false;
    bool stderr_eof = false;

    ~Impl() {
      if (proc != nullptr) {
        // Fallback path (framed_child's destructor normally reaps first).
        (void)reproc_kill(proc);
        int code = 0;
        (void)reproc_wait_status(proc, 1000, &code);
        proc = reproc_destroy(proc);
      }
#ifdef KIMIX_PLATFORM_WINDOWS
      if (process_handle != nullptr) {
        ::CloseHandle(static_cast<HANDLE>(process_handle));
        process_handle = nullptr;
      }
      if (job != nullptr) {
        // KILL_ON_JOB_CLOSE: no child or descendant can outlive this handle.
        ::CloseHandle(static_cast<HANDLE>(job));
        job = nullptr;
      }
#endif
    }
  };

  framed_child::framed_child() = default;

  framed_child::~framed_child() {
    if (_impl != nullptr && _impl->proc != nullptr) {
      if (!_impl->exited.load(std::memory_order_acquire)) {
        kill_tree();
        int code = 0;
        (void)wait_exit(2000, code);
      }
      _impl->proc = reproc_destroy(_impl->proc);
    }
    // _impl (Impl destructor below) closes the OS handles; closing the Job
    // Object with KILL_ON_JOB_CLOSE is the last-resort orphan guarantee.
  }

  framed_child::framed_child(framed_child &&other) noexcept
      : _impl(static_cast<kimix::unique_ptr<Impl> &&>(other._impl)) {}

  framed_child &framed_child::operator=(framed_child &&other) noexcept {
    if (this == &other) {
      return *this;
    }
    _impl = static_cast<kimix::unique_ptr<Impl> &&>(other._impl);
    return *this;
  }

  bool framed_child::spawn(const framed_child_options &opts,
                           kimix::unique_ptr<framed_child> &out,
                           kimix::string &err) {
    out.reset();
    err.clear();
    if (opts.argv.empty() || opts.argv[0].empty()) {
      err.assign("empty argv");
      return false;
    }
    const kimix::vector<kimix::string> env_entries =
        pr_fc_effective_env(opts);
    argv_holder argv = pr_make_argv(opts.argv);
    argv_holder env = pr_make_env(env_entries);
    const kimix::string workdir = opts.working_directory.empty()
                                      ? pr_fc_default_workdir()
                                      : opts.working_directory;

    reproc_options o{};
    o.working_directory = workdir.empty() ? nullptr : workdir.c_str();
    o.env.behavior = opts.clean_env ? REPROC_ENV_EMPTY : REPROC_ENV_EXTEND;
    o.env.extra = env.ptrs.size() > 1 ? env.data() : nullptr;
    o.redirect.in.type = REPROC_REDIRECT_PIPE;
    o.redirect.out.type = REPROC_REDIRECT_PIPE;
    o.redirect.err.type = REPROC_REDIRECT_PIPE;
    o.nonblocking = true;
    // reproc_destroy() runs reproc_stop() with these actions if the child is
    // somehow still alive; never wait forever on a wedged child.
    o.stop.first.action = REPROC_STOP_KILL;
    o.stop.first.timeout = 1000;
    o.stop.second.action = REPROC_STOP_NOOP;
    o.stop.second.timeout = 0;
    o.stop.third.action = REPROC_STOP_NOOP;
    o.stop.third.timeout = 0;

    reproc_t *p = reproc_new();
    if (p == nullptr) {
      err.assign("failed to allocate a process handle");
      return false;
    }
    const int sr = reproc_start(p, argv.data(), o);
    if (sr < 0) {
      err.assign("failed to start the child process: ");
      err.append(reproc_strerror(sr));
      p = reproc_destroy(p);
      return false;
    }
    const int raw_pid = reproc_pid(p);
    if (raw_pid <= 0) {
      err.assign("failed to read the child process id");
      (void)reproc_kill(p);
      (void)reproc_wait(p, 1000);
      p = reproc_destroy(p);
      return false;
    }

    kimix::unique_ptr<framed_child> child(new framed_child());
    child->_impl.reset(new Impl());
    Impl &im = *child->_impl;
    im.proc = p;
    im.pid_value = raw_pid;
    im.owner_thread = std::this_thread::get_id();
    im.stderr_cap = opts.stderr_cap_bytes;

#ifdef KIMIX_PLATFORM_WINDOWS
    if (!pr_fc_apply_windows_limits(im.pid_value, opts.memory_limit_bytes,
                                    im.job, im.process_handle, err)) {
      (void)reproc_kill(p);
      (void)reproc_wait(p, 1000);
      im.proc = reproc_destroy(p);
      return false;
    }
#else
    pr_fc_apply_posix_limits(im.pid_value, im.pgid, opts.memory_limit_bytes);
#endif
    out = static_cast<kimix::unique_ptr<framed_child> &&>(child);
    return true;
  }

  bool framed_child::write_all(const void *data, size_t len,
                               int64_t timeout_ms) {
    if (_impl == nullptr || _impl->proc == nullptr) {
      return false;
    }
    if (len == 0) {
      return true;
    }
    if (data == nullptr) {
      return false;
    }
    Impl &im = *_impl;
    const auto *src = static_cast<const uint8_t *>(data);
    size_t total = 0;
    const int64_t start = pr_fc_now_ms();
    for (;;) {
      const int w = reproc_write(im.proc, src + total, len - total);
      if (w > 0) {
        total += static_cast<size_t>(w);
        if (total >= len) {
          return true;
        }
        continue;
      }
      if (w == REPROC_EPIPE) {
        return false;
      }
      if (w != REPROC_EWOULDBLOCK) {
        return false;
      }
      int64_t remaining = 5;
      if (timeout_ms >= 0) {
        remaining = timeout_ms - (pr_fc_now_ms() - start);
        if (remaining <= 0) {
          return false;
        }
      }
      int slice = (remaining > 5) ? 5 : static_cast<int>(remaining);
      if (slice < 1) {
        slice = 1;
      }
      reproc_event_source source{};
      source.process = im.proc;
      source.interests = REPROC_EVENT_IN | REPROC_EVENT_ERR;
      source.events = 0;
      const int pr = reproc_poll(&source, 1, slice);
      pr_fc_drain_stderr(im.proc, im.stderr_mutex, im.stderr_buf,
                         im.stderr_cap, im.stderr_eof);
      if (pr < 0) {
        return false;
      }
      if (pr > 0 && (source.events & REPROC_EVENT_EXIT) != 0) {
        int st = 0;
        if (reproc_wait_status(im.proc, 0, &st) == 0) {
          im.exited.store(true, std::memory_order_release);
          im.exit_code.store(st, std::memory_order_release);
        }
        return false;
      }
    }
  }

  bool framed_child::read_available(void *buf, size_t max_len,
                                    int64_t timeout_ms, size_t &out_read,
                                    bool &out_eof, bool &out_error) {
    out_read = 0;
    out_eof = false;
    out_error = false;
    if (_impl == nullptr || _impl->proc == nullptr || buf == nullptr) {
      out_error = true;
      return false;
    }
    if (max_len == 0) {
      return true;
    }
    Impl &im = *_impl;
    if (im.stdout_eof) {
      out_eof = true;
      return true;
    }
    pr_fc_drain_stderr(im.proc, im.stderr_mutex, im.stderr_buf, im.stderr_cap,
                       im.stderr_eof);
    auto *dst = static_cast<uint8_t *>(buf);
    const int64_t start = pr_fc_now_ms();
    for (;;) {
      const int r = reproc_read(im.proc, REPROC_STREAM_OUT, dst, max_len);
      if (r > 0) {
        out_read = static_cast<size_t>(r);
        return true;
      }
      if (r == REPROC_EPIPE) {
        im.stdout_eof = true;
        out_eof = true;
        return true;
      }
      if (r != REPROC_EWOULDBLOCK) {
        out_error = true;
        return false;
      }
      int64_t remaining = 5;
      if (timeout_ms > 0) {
        remaining = timeout_ms - (pr_fc_now_ms() - start);
        if (remaining <= 0) {
          return true;
        }
      } else if (timeout_ms == 0) {
        return true;
      }
      int slice = (remaining > 5) ? 5 : static_cast<int>(remaining);
      if (slice < 1) {
        slice = 1;
      }
      reproc_event_source source{};
      source.process = im.proc;
      source.interests = REPROC_EVENT_OUT | REPROC_EVENT_ERR | REPROC_EVENT_EXIT;
      source.events = 0;
      const int pr = reproc_poll(&source, 1, slice);
      pr_fc_drain_stderr(im.proc, im.stderr_mutex, im.stderr_buf,
                         im.stderr_cap, im.stderr_eof);
      if (pr < 0) {
        if (pr == REPROC_EPIPE) {
          // No pollable pipes remain: collect whatever is still buffered, then
          // report EOF.
          const int rr = reproc_read(im.proc, REPROC_STREAM_OUT, dst, max_len);
          if (rr > 0) {
            out_read = static_cast<size_t>(rr);
            return true;
          }
          im.stdout_eof = true;
          out_eof = true;
          return true;
        }
        out_error = true;
        return false;
      }
      if (pr > 0 && (source.events & REPROC_EVENT_EXIT) != 0) {
        int st = 0;
        if (reproc_wait_status(im.proc, 0, &st) == 0) {
          im.exited.store(true, std::memory_order_release);
          im.exit_code.store(st, std::memory_order_release);
        }
      }
      // Loop: retry the read (data may have arrived or the child exited).
    }
  }

  bool framed_child::read_exact(void *buf, size_t len, int64_t deadline_ms,
                                const std::atomic<bool> *cancel, bool &out_eof,
                                bool &out_cancelled, bool &out_timeout) {
    out_eof = false;
    out_cancelled = false;
    out_timeout = false;
    if (_impl == nullptr || _impl->proc == nullptr) {
      out_eof = true;
      return false;
    }
    if (len == 0) {
      return true;
    }
    if (buf == nullptr) {
      out_eof = true;
      return false;
    }
    auto *dst = static_cast<uint8_t *>(buf);
    size_t total = 0;
    while (total < len) {
      if (cancel != nullptr && cancel->load(std::memory_order_acquire)) {
        out_cancelled = true;
        return false;
      }
      int64_t slice = 10;
      if (deadline_ms >= 0) {
        const int64_t now = pr_fc_now_ms();
        if (now >= deadline_ms) {
          out_timeout = true;
          return false;
        }
        const int64_t rem = deadline_ms - now;
        if (rem < slice) {
          slice = rem;
        }
      }
      if (slice < 1) {
        slice = 1;
      }
      size_t got = 0;
      bool eof = false;
      bool ioerr = false;
      if (!read_available(dst + total, len - total, slice, got, eof, ioerr)) {
        out_eof = true;
        return false;
      }
      if (got > 0) {
        total += got;
        continue;
      }
      if (eof) {
        out_eof = true;
        return false;
      }
    }
    return true;
  }

  void framed_child::close_stdin() {
    if (_impl == nullptr || _impl->proc == nullptr || _impl->stdin_closed) {
      return;
    }
    (void)reproc_close(_impl->proc, REPROC_STREAM_IN);
    _impl->stdin_closed = true;
  }

  void framed_child::kill_tree() {
    if (_impl == nullptr) {
      return;
    }
    Impl &im = *_impl;
    std::lock_guard<std::mutex> lock(im.kill_mutex);
#ifdef KIMIX_PLATFORM_WINDOWS
    if (im.job != nullptr) {
      (void)::TerminateJobObject(static_cast<HANDLE>(im.job), 1u);
    }
    if (im.process_handle != nullptr) {
      (void)::TerminateProcess(static_cast<HANDLE>(im.process_handle), 1u);
    }
#else
    if (im.pgid > 0) {
      (void)::kill(-static_cast<pid_t>(im.pgid), SIGKILL);
    }
    if (im.pid_value > 0) {
      (void)::kill(static_cast<pid_t>(im.pid_value), SIGKILL);
    }
#endif
    if (im.proc != nullptr && std::this_thread::get_id() == im.owner_thread) {
      (void)reproc_kill(im.proc);
    }
  }

  bool framed_child::wait_exit(int64_t timeout_ms, int &out_exit_code) {
    if (_impl == nullptr || _impl->proc == nullptr) {
      return false;
    }
    Impl &im = *_impl;
    if (im.exited.load(std::memory_order_acquire)) {
      out_exit_code = im.exit_code.load(std::memory_order_acquire);
      return true;
    }
    int timeout = 0;
    if (timeout_ms < 0) {
      timeout = REPROC_INFINITE;
    } else if (timeout_ms > INT_MAX) {
      timeout = INT_MAX;
    } else {
      timeout = static_cast<int>(timeout_ms);
    }
    int status = 0;
    const int r = reproc_wait_status(im.proc, timeout, &status);
    if (r == 0) {
      im.exited.store(true, std::memory_order_release);
      im.exit_code.store(status, std::memory_order_release);
      out_exit_code = status;
      return true;
    }
    return false;
  }

  bool framed_child::is_alive() const {
    return _impl != nullptr && _impl->proc != nullptr &&
           !_impl->exited.load(std::memory_order_acquire);
  }

  int64_t framed_child::pid() const {
    return _impl != nullptr ? _impl->pid_value : 0;
  }

  kimix::string framed_child::stderr_snapshot() const {
    if (_impl == nullptr) {
      return {};
    }
    std::lock_guard<std::mutex> lock(_impl->stderr_mutex);
    return _impl->stderr_buf;
  }

  } // namespace kimix::builtin_tools::proc
