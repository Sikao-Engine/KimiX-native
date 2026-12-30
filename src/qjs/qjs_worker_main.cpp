/*
 * qjs_worker_main.cpp -- entry point of the standalone PTC worker executable
 * `kimix_qjs_worker` (P4).
 *
 * LIFECYCLE (one process = AT MOST one run)
 * -----------------------------------------
 *   1. switch stdin/stdout to binary mode on Windows (the framed protocol is
 *      raw bytes: text-mode CRLF translation would corrupt frame headers);
 *   2. send the `ready { protocol: 1, pid }` frame to stdout and flush;
 *   3. read exactly ONE request frame from stdin:
 *        - `shutdown` or EOF  -> exit 0 cleanly;
 *        - `run`              -> execute exactly one JavaScript run;
 *        - anything else      -> protocol error, exit non-zero;
 *   4. `run`: build a fresh Sandbox with the message limits, bind every tool
 *      (metadata only -- the worker holds no tool implementations), start a
 *      small stdin-reader thread that turns `tool_result` / `cancel` /
 *      `shutdown` frames into HostReply entries / sandbox cancellation while
 *      the sandbox pump drives the QuickJS thread, run the JavaScript (always
 *      Language::javascript -- the protocol has no TypeScript path and the
 *      worker contains neither a checker nor the TypeScript stripper);
 *   5. destroy the Sandbox (QuickJS context + runtime + every allocation),
 *      write the single `result` frame, flush stdout and `_exit()` right away
 *      (the stdin-reader thread may still be parked in a blocking read; the
 *      process is throw-away and never serves a second run).
 *
 * IO RULES
 * --------
 * stdout carries ONLY binary protocol frames -- never debug output.  stderr is
 * drained by the parent into a bounded diagnostic buffer and is never exposed
 * to the script or the caller; this executable writes nothing to stderr on the
 * normal path (no host paths anywhere).
 */
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <process.h>
#else
#include <unistd.h>
#endif

#include <core/clock.h>
#include <core/stl/memory.h>
#include <core/stl/string.h>
#include <core/stl/vector.h>

#include <qjs/qjs_protocol.h>
#include <qjs/qjs_sandbox.h>
#include <qjs/qjs_status.h>

namespace src_qjs_qjs_worker_main {

using namespace kimix::qjs;

/* ---- process / stdio helpers -------------------------------------------- */

uint64_t worker_current_pid() noexcept {
#ifdef _WIN32
    return static_cast<uint64_t>(::_getpid());
#else
    return static_cast<uint64_t>(::getpid());
#endif
}

[[noreturn]] void worker_exit_now(int code) noexcept { ::_exit(code); }

bool write_stdout_all(const void *data, size_t len) {
    const auto *bytes = static_cast<const unsigned char *>(data);
    size_t total = 0;
    while (total < len) {
        const size_t n = std::fwrite(bytes + total, 1, len - total, stdout);
        if (n == 0) {
            return false;
        }
        total += n;
    }
    return std::fflush(stdout) == 0;
}

bool send_message(const ProtocolMessage &msg) {
    kimix::string json;
    kimix::vector<std::byte> frame;
    if (!encode_message(msg, json)) {
        return false;
    }
    if (!encode_frame(json, kHardMaxFrameBytes, frame)) {
        return false;
    }
    return write_stdout_all(frame.data(), frame.size());
}

bool read_stdin_exact(void *buf, size_t len, size_t &out_got) {
    auto *dst = static_cast<unsigned char *>(buf);
    size_t total = 0;
    while (total < len) {
        const size_t n = std::fread(dst + total, 1, len - total, stdin);
        if (n == 0) {
            out_got = total;
            return false;
        }
        total += n;
    }
    out_got = total;
    return true;
}

/* 1 = one complete frame in `out_json`, 0 = clean EOF at a frame boundary,
 * -1 = truncated header/body, invalid frame length or I/O error. */
int read_frame_blocking(kimix::string &out_json, size_t max_frame_bytes) {
    out_json.clear();
    std::byte header[4];
    size_t got = 0;
    if (!read_stdin_exact(header, sizeof(header), got)) {
        return (got == 0) ? 0 : -1;
    }
    size_t len = 0;
    if (!decode_frame_length(header, max_frame_bytes, len)) {
        return -1;
    }
    kimix::string body;
    body.resize(len);
    if (!read_stdin_exact(body.data(), len, got)) {
        return -1;
    }
    out_json = static_cast<kimix::string &&>(body);
    return 1;
}

/* ---- shared state between the sandbox thread and the stdin reader -------- */

struct worker_shared : kimix::IOperatorNewBase {
    std::mutex mutex;
    std::condition_variable cv;
    kimix::vector<HostReply> replies;
    Sandbox *sandbox = nullptr;
    bool cancel_requested = false;
    bool fatal = false;
    bool eof = false;
    bool run_done = false;
    kimix::string fatal_detail;
};

/* Cancel the sandbox and keep re-asserting the cancellation until the run
 * finishes.  The loop closes the small race in which a cancel arrives right
 * around the reset of the sandbox's internal CancelToken at run start. */
void worker_cancel_until_done(worker_shared *shared) {
    std::unique_lock<std::mutex> lock(shared->mutex);
    shared->cancel_requested = true;
    shared->cv.notify_all();
    while (!shared->run_done && shared->sandbox != nullptr) {
        shared->sandbox->cancel();
        lock.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        lock.lock();
    }
}

void worker_mark_fatal(worker_shared *shared, const char *prefix, kimix::string_view extra) {
    {
        std::lock_guard<std::mutex> lock(shared->mutex);
        if (!shared->fatal) {
            shared->fatal = true;
            shared->fatal_detail.assign(prefix);
            const size_t cap = (extra.size() > 128) ? 128 : extra.size();
            shared->fatal_detail.append(extra.data(), cap);
        }
        shared->cv.notify_all();
    }
    worker_cancel_until_done(shared);
}

void worker_mark_eof(worker_shared *shared) {
    {
        std::lock_guard<std::mutex> lock(shared->mutex);
        shared->eof = true;
        shared->cv.notify_all();
    }
    worker_cancel_until_done(shared);
}

/* ---- HostDispatcher over stdout/stdin frames ----------------------------- */

class stdio_dispatcher final : public HostDispatcher {
public:
    stdio_dispatcher(Sandbox &sandbox, uint64_t run_id, worker_shared &shared)
        : _sandbox(sandbox), _run_id(run_id), _shared(shared) {}

    void submit(const HostCall &call) override {
        /* Called on the QuickJS thread; stdout frames are written only from
         * this thread (there is no other writer). */
        ProtocolMessage msg;
        msg.kind = MessageKind::tool_call;
        msg.protocol = kProtocolVersion;
        msg.run_id = _run_id;
        msg.call_id = call.id;
        msg.ordinal = call.ordinal;
        msg.name.assign(call.name.data(), call.name.size());
        msg.args.assign(call.args_json.data(), call.args_json.size());
        if (!send_message(msg)) {
            {
                std::lock_guard<std::mutex> lock(_shared.mutex);
                if (!_shared.fatal) {
                    _shared.fatal = true;
                    _shared.fatal_detail.assign("failed to write a tool_call frame to the host");
                }
                _shared.cv.notify_all();
            }
            _sandbox.cancel();
        }
    }

    bool wait(HostReply &out, double deadline_ms, const CancelToken &cancel) override {
        std::unique_lock<std::mutex> lock(_shared.mutex);
        for (;;) {
            if (!_shared.replies.empty()) {
                out = static_cast<HostReply &&>(_shared.replies.front());
                _shared.replies.erase(_shared.replies.begin());
                return true;
            }
            if (_shared.cancel_requested || _shared.fatal || _shared.eof) {
                _sandbox.cancel();
                return false;
            }
            if (cancel.cancelled()) {
                return false;
            }
            const double now = kimix::Clock::now_ms();
            if (now >= deadline_ms) {
                return false;
            }
            double wait_ms = deadline_ms - now;
            if (wait_ms > 25.0) {
                wait_ms = 25.0;
            }
            if (wait_ms < 1.0) {
                wait_ms = 1.0;
            }
            _shared.cv.wait_for(
                lock, std::chrono::microseconds(static_cast<int64_t>(wait_ms * 1000.0)));
        }
    }

    void cancel_in_flight() override {
        /* The worker keeps no host-side call state; late frames after run_done
         * are ignored by the reader (its cancel/result loop stops at run_done). */
    }

private:
    Sandbox &_sandbox;
    uint64_t _run_id = 0;
    worker_shared &_shared;
};

/* ---- stdin reader thread ------------------------------------------------- */

void worker_reader_main(worker_shared *shared, uint64_t run_id) {
    for (;;) {
        kimix::string json;
        const int rr = read_frame_blocking(json, kHardMaxFrameBytes);
        if (rr == 0) {
            worker_mark_eof(shared);
            return;
        }
        if (rr < 0) {
            worker_mark_fatal(shared, "invalid frame from host", kimix::string_view{});
            return;
        }
        ProtocolMessage msg;
        kimix::string detail;
        if (!decode_message(kimix::string_view(json.data(), json.size()), msg, &detail)) {
            worker_mark_fatal(shared, "invalid message from host: ", detail);
            return;
        }
        switch (msg.kind) {
        case MessageKind::tool_result: {
            if (msg.run_id != run_id) {
                worker_mark_fatal(shared, "tool_result for a different run", kimix::string_view{});
                return;
            }
            HostReply reply;
            reply.id = msg.call_id;
            reply.ok = msg.ok;
            if (msg.ok) {
                reply.json = static_cast<kimix::string &&>(msg.result);
            } else {
                reply.error_code = static_cast<kimix::string &&>(msg.error_code);
                reply.error_message = static_cast<kimix::string &&>(msg.error_message);
            }
            {
                std::lock_guard<std::mutex> lock(shared->mutex);
                shared->replies.push_back(static_cast<HostReply &&>(reply));
                shared->cv.notify_all();
            }
            break;
        }
        case MessageKind::cancel: {
            if (msg.run_id != run_id) {
                worker_mark_fatal(shared, "cancel for a different run", kimix::string_view{});
                return;
            }
            worker_cancel_until_done(shared);
            return;
        }
        case MessageKind::shutdown: {
            worker_mark_eof(shared);
            return;
        }
        default:
            worker_mark_fatal(shared, "unexpected message type from host", kimix::string_view{});
            return;
        }
    }
}

/* ---- main flow ----------------------------------------------------------- */

int worker_main_impl() {
#ifdef _WIN32
    (void)::_setmode(::_fileno(stdin), _O_BINARY);
    (void)::_setmode(::_fileno(stdout), _O_BINARY);
#endif
    {
        ProtocolMessage ready;
        ready.kind = MessageKind::ready;
        ready.protocol = kProtocolVersion;
        ready.pid = worker_current_pid();
        if (ready.pid == 0 || !send_message(ready)) {
            return 1;
        }
    }

    kimix::string json;
    const int rr = read_frame_blocking(json, kHardMaxFrameBytes);
    if (rr == 0) {
        return 0; /* EOF before any request: clean handshake shutdown */
    }
    if (rr < 0) {
        return 2;
    }
    ProtocolMessage first;
    {
        kimix::string detail;
        if (!decode_message(kimix::string_view(json.data(), json.size()), first, &detail)) {
            return 2;
        }
    }
    if (first.kind == MessageKind::shutdown) {
        return 0;
    }
    if (first.kind != MessageKind::run) {
        return 2;
    }

    const uint64_t run_id = first.run_id;
    const RunMode mode = first.mode;
    const Limits limits = first.limits;

    worker_shared shared;
    Result result;
    {
        Sandbox sandbox(limits);
        bool bind_ok = true;
        for (const ToolSpec &tool : first.tools) {
            if (!sandbox.bind_tool(tool)) {
                bind_ok = false;
                break;
            }
        }
        {
            std::lock_guard<std::mutex> lock(shared.mutex);
            shared.sandbox = &sandbox;
        }
        if (!bind_ok) {
            result.status = Status::internal;
            result.message.assign("INTERNAL: the worker could not bind the declared tools");
        } else {
            std::thread reader(worker_reader_main, &shared, run_id);
            stdio_dispatcher dispatcher(sandbox, run_id, shared);
            RunSpec spec;
            spec.language = Language::javascript; /* the protocol has no TS path */
            spec.mode = mode;
            spec.source = kimix::string_view(first.source.data(), first.source.size());
            spec.chunk_name = kimix::string_view(first.chunk_name.data(), first.chunk_name.size());
            bool pre_cancelled = false;
            {
                std::lock_guard<std::mutex> lock(shared.mutex);
                pre_cancelled = shared.cancel_requested || shared.fatal || shared.eof;
            }
            if (pre_cancelled) {
                result.status = Status::cancelled;
                result.message.assign(first.chunk_name);
                result.message.append(":1: CANCELLED: the host cancelled this run");
            } else {
                result = sandbox.run(spec, dispatcher);
            }
            bool fatal = false;
            kimix::string fatal_detail;
            {
                std::lock_guard<std::mutex> lock(shared.mutex);
                shared.run_done = true;
                shared.sandbox = nullptr;
                fatal = shared.fatal;
                fatal_detail = shared.fatal_detail;
                shared.cv.notify_all();
            }
            /* The reader thread may still be parked in fread(); the process
             * exits right after the result frame, so it is detached here and
             * never touches the sandbox again (the pointer is cleared above). */
            reader.detach();
            if (fatal) {
                result.status = Status::worker;
                result.value.clear();
                result.message.assign("WORKER: protocol error from host: ");
                result.message.append(fatal_detail);
            }
        }
        {
            std::lock_guard<std::mutex> lock(shared.mutex);
            shared.run_done = true;
            shared.sandbox = nullptr;
            shared.cv.notify_all();
        }
    } /* Sandbox destroyed here: JS runtime/context freed before the result. */

    ProtocolMessage out;
    out.kind = MessageKind::result;
    out.protocol = kProtocolVersion;
    out.run_id = run_id;
    out.status = result.status;
    out.message = static_cast<kimix::string &&>(result.message);
    out.value = static_cast<Value &&>(result.value);
    out.output = static_cast<kimix::string &&>(result.output);
    out.stats = result.stats;
    const bool sent = send_message(out);
    std::fflush(stdout);
    std::fflush(stderr);
    worker_exit_now(sent ? 0 : 1);
}

} // namespace src_qjs_qjs_worker_main
using namespace src_qjs_qjs_worker_main;

int main() { return worker_main_impl(); }
