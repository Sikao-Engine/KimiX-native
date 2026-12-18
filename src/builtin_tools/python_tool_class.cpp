// python_tool_class.cpp - Python Tool subclass implementation (real
// subprocess execution through the reproc process runner).
//
// Split out from python_tool.cpp so the pure kernels stay untouched. The
// class mirrors the *shape* of kimi-agent's `python` tool
// (src/kimix/tools/py/__init__.py):
//   * `code`   -> file mode when it names an existing ".py" file
//                 (_resolve_script_source priority 1), otherwise inline code
//                 written to the shared temp folder
//                 (<work_dir>/.kimix_cache/tmp_<pid>/<index>.py, the
//                 ScriptFileWriter naming scheme)
//   * `mode`   -> "execute" (bounded foreground run), "send" (background task)
//                 or "interactive" (`python -i`, persistent task); the
//                 deprecated `run`/`background` values and the hidden
//                 `interactive` bool are normalized like
//                 prompt_common.normalize_mode_validator
//   * `task_id`-> continue an existing task: the `code` is written to its
//                 stdin, then output is collected (mirrors _continue_session)
//   * `output_path` -> tee the captured output to a file
//   * interpreter resolution follows _resolve_python_uncached through the
//     ported resolve_python_exe kernel (see detect_python_exe)
//   * failure messages append the ported module_not_found_hint
//
// What stays in Python (see reports/python.md): the fail-fast `compile()`
// pre-check (_syntax_check_error, needs CPython), long-output summarization
// (LLM call), the rtk/dedup/truncate token-filter pipeline, the
// `_append_elapsed` suffix, and the temp-folder lifecycle.
//
// Unity-build rules: TU-local helpers carry the `pyc_` prefix.

#include "builtin_tools/python_tool.h"
#include <runtime/fs/atomic_file.h>
#include <runtime/fs/fs_types.h>
#include <runtime/fs/keyed_lock.h>
#include <runtime/fs/path_key.h>

#include "builtin_tools/bash_tool.h" // bash::truncate_lines (max_lines fold)

#include <atomic>
#include <cstdio>
#include <cstdio>
#include <cstdlib>
#include <core/clock.h>

#include "builtin_tools/process_runner.h"
#include "builtin_tools/tool_registry.h"

#ifdef KIMIX_PLATFORM_WINDOWS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <process.h>
#else
#include <unistd.h>
#endif

namespace kimix::builtin_tools::python {

namespace src_builtin_tools_python_tool_class {

// Process-wide monotonic script index: hands out a distinct start index per
// inline-code execute call so concurrent tool calls never share <n>.py.
// (ScriptFileWriter itself starts at 0 unless seeded; see operator().)
uint64_t pyc_next_script_index() noexcept {
    static std::atomic<uint64_t> counter{0};
    return counter.fetch_add(1, std::memory_order_relaxed);
}

const char *pyc_status_string(tool_status s) noexcept {
    switch (s) {
    case tool_status::ok:
        return "ok";
    case tool_status::invalid_input:
        return "invalid_input";
    case tool_status::not_found:
        return "not_found";
    case tool_status::no_change:
        return "no_change";
    case tool_status::ambiguous:
        return "ambiguous";
    case tool_status::blocked:
        return "blocked";
    case tool_status::too_large:
        return "too_large";
    case tool_status::unsupported:
        return "unsupported";
    case tool_status::external_library:
        return "external_library";
    }
    return "unknown";
}

long pyc_process_id() {
#ifdef KIMIX_PLATFORM_WINDOWS
    return static_cast<long>(::GetCurrentProcessId());
#else
    return static_cast<long>(::getpid());
#endif
}

bool pyc_is_regular_file(kimix::string_view path) {
    // No narrow path constructor: it converts through the ANSI code page and
    // THROWS std::system_error on bytes it cannot represent (fatal with C++
    // exceptions disabled). Caller paths are UTF-8 tool arguments or
    // kimix::to_string() output; an unrepresentable name just is not a file.
    kimix::filesystem::path p;
    if (!kimix::path_from_utf8(path, p)) {
        if (!kimix::path_from_narrow(path, p)) {
            return false;
        }
    }
    std::error_code ec;
    return kimix::filesystem::is_regular_file(p, ec);
}

// Working directory the native session anchors relative paths at.
kimix::string pyc_base_dir(kimix::string_view work_dir) {
    if (!work_dir.empty()) {
        return kimix::string(work_dir);
    }
    std::error_code ec;
    return kimix::to_string(kimix::filesystem::current_path(ec));
}

// common.py _temp_folder: <base>/.kimix_cache/tmp_<pid>.  The reference builds
// the relative Path('.kimix_cache') / f'tmp_{os.getpid()}' against the process
// cwd; the native session anchors it at work_dir (tool.h contract) so the temp
// folder and the child's cwd stay consistent.
kimix::string pyc_temp_dir(kimix::string_view work_dir) {
    // base is work_dir (ANSI/lossy) or a kimix::to_string() product: no narrow
    // path constructor (see pyc_is_regular_file).
    kimix::filesystem::path base;
    const kimix::string base_text = pyc_base_dir(work_dir);
    if (!kimix::path_from_narrow(base_text, base)) {
        kimix::path_from_utf8(base_text, base);
    }
    return kimix::to_string(base / ".kimix_cache" /
                            (kimix::string("tmp_") +
                             kimix::format("{}", pyc_process_id())));
}

// common.py _display_temp_path: paths inside the shared temp folder are shown
// relative to the base directory in forward-slash form
// (".kimix_cache/tmp_<pid>/0.py"); every other path is only slash-normalized.
kimix::string pyc_display_path(kimix::string_view path,
                               kimix::string_view temp_dir) {
    kimix::string out(path.data(), path.size());
    if (!temp_dir.empty() && out.size() > temp_dir.size() &&
        out.compare(0, temp_dir.size(), temp_dir.data(), temp_dir.size()) == 0 &&
        (out[temp_dir.size()] == '\\' || out[temp_dir.size()] == '/')) {
        kimix::string rel = out.substr(temp_dir.size() + 1);
        kimix::string base = kimix::string(temp_dir.data(), temp_dir.size());
        // Short form relative to <base_dir>: take the last two components of
        // the temp dir (".kimix_cache/tmp_<pid>").
        for (auto &c : base) {
            if (c == '\\') {
                c = '/';
            }
        }
        size_t cut = base.rfind('/');
        cut = (cut == kimix::string::npos) ? 0 : base.rfind('/', cut - 1);
        if (cut != kimix::string::npos) {
            base = base.substr(cut + 1);
        }
        for (auto &c : rel) {
            if (c == '\\') {
                c = '/';
            }
        }
        return base + "/" + rel;
    }
    for (auto &c : out) {
        if (c == '\\') {
            c = '/';
        }
    }
    return out;
}

// Join a possibly relative script path with the session work directory.
kimix::string pyc_anchor(kimix::string_view path, kimix::string_view work_dir) {
    // No narrow path constructor (see pyc_is_regular_file): the argument is
    // UTF-8, work_dir is ANSI/lossy; an unrepresentable name stays relative so
    // the subsequent is_regular_file probe fails instead of crashing.
    kimix::filesystem::path p;
    if (!kimix::path_from_utf8(path, p)) {
        kimix::path_from_narrow(path, p);
    }
    if (p.is_relative() && !work_dir.empty()) {
        kimix::filesystem::path wd;
        if (kimix::path_from_narrow(work_dir, wd) ||
            kimix::path_from_utf8(work_dir, wd)) {
            p = wd / p;
        }
    }
    return kimix::to_string(p);
}

const char *pyc_source_label(bool is_file_mode) {
    return is_file_mode ? "File" : "Script";
}

// The interpreter Python the native path can fall back to when the reference's
// sys.executable is not observable: the first candidate found on PATH.
kimix::string pyc_python_from_path() {
    namespace fs = kimix::filesystem;
    static const char *kCandidates[] = {"python.exe", "python3.exe", "python",
                                        "python3"};
    const char *path_env = std::getenv("PATH");
    if (path_env != nullptr) {
        kimix::string_view rest(path_env);
#ifdef KIMIX_PLATFORM_WINDOWS
        const char sep = ';';
#else
        const char sep = ':';
#endif
        while (!rest.empty()) {
            const size_t colon = rest.find(sep);
            const kimix::string_view dir =
                (colon == kimix::string_view::npos) ? rest : rest.substr(0, colon);
            // PATH entries are native-code-page bytes; no narrow path
            // constructor (see pyc_is_regular_file).
            fs::path dir_path;
            if (!kimix::path_from_narrow(dir, dir_path)) {
                if (!kimix::path_from_utf8(dir, dir_path)) {
                    if (colon == kimix::string_view::npos) {
                        break;
                    }
                    rest.remove_prefix(colon + 1);
                    continue;
                }
            }
            for (const char *c : kCandidates) {
                fs::path cand = dir_path / c;
                std::error_code ec;
                if (fs::exists(cand, ec)) {
                    return kimix::to_string(cand);
                }
            }
            if (colon == kimix::string_view::npos) {
                break;
            }
            rest.remove_prefix(colon + 1);
        }
    }
    for (const char *c : kCandidates) {
        if (pyc_is_regular_file(c)) {
            return kimix::string(c);
        }
    }
    return {};
}

} // namespace src_builtin_tools_python_tool_class
using namespace src_builtin_tools_python_tool_class;

Python::Python(kimix::builtin_tools::Session *session)
    : kimix::builtin_tools::Tool(session) {}

bool Python::valid() const {
    const kimix::string_view work_dir =
        (_session != nullptr) ? kimix::string_view(_session->work_dir)
                              : kimix::string_view();
    return tool_valid("python", !detect_python_exe(work_dir).empty());
}

kimix::string Python::detect_python_exe() {
    return detect_python_exe(kimix::string_view());
}

// Decision kernel for py/__init__.py _resolve_python_uncached (see the ported
// resolve_python_exe in python_tool.cpp for the pure version):
//   1. KIMIX_PYTHON_EXECUTABLE when set and an existing file.  (PYTHON_EXE is
//      accepted as a port-compatible alias; the reference only knows the
//      KIMIX_* name.)
//   2. <base>/.venv/Scripts/python.exe then <base>/.venv/bin/python, walking up
//      from the session work dir and the process cwd.
//   3. VIRTUAL_ENV: <venv>/Scripts/python.exe then <venv>/bin/python.
//   4. sys.executable — not observable from C++, so the first interpreter found
//      on PATH stands in for it (the pre-port behaviour of this class).
kimix::string Python::detect_python_exe(kimix::string_view work_dir) {
    const auto exists = [](kimix::string_view p) {
        return pyc_is_regular_file(p);
    };
    kimix::string override_exe;
    if (const char *ovr = std::getenv("KIMIX_PYTHON_EXECUTABLE");
        ovr != nullptr && *ovr != '\0') {
        override_exe = kimix::string(ovr);
    } else if (const char *legacy = std::getenv("PYTHON_EXE");
               legacy != nullptr && *legacy != '\0') {
        override_exe = kimix::string(legacy);
    }
    kimix::vector<kimix::string> search_bases;
    if (!work_dir.empty()) {
        search_bases.emplace_back(work_dir);
    }
    std::error_code ec;
    kimix::filesystem::path cwd = kimix::filesystem::current_path(ec);
    if (!ec) {
        search_bases.push_back(kimix::to_string(cwd));
    }
    kimix::string virtual_env;
    if (const char *venv = std::getenv("VIRTUAL_ENV");
        venv != nullptr && *venv != '\0') {
        virtual_env = kimix::string(venv);
    }
    const kimix::string fallback = pyc_python_from_path();
    const kimix::optional<kimix::string> resolved =
        resolve_python_exe(override_exe, search_bases, virtual_env, fallback, exists);
    if (!resolved.has_value()) {
        return {};
    }
    return *resolved;
}

static const kimix::builtin_tools::param_alias k_python_aliases[] = {
    // `code` also accepts the reference's `file` alias (kimi-agent Params uses
    // AliasChoices("code", "source_code", "file")); the canonical `file` key is
    // read as a fallback spelling below.
    {"code",
     "script source source_code code_snippet python_code file file_path path "
     "script_path filename script_file"},
    {"output_path", "output output_file save_path out_path"},
    {"timeout", "timeout_seconds timeout_sec"},
    {"mode", "run_mode execution_mode"},
    {"run_in_background", "background async run_async in_background"},
    {"task_id", "job_id job task"},
    {"wait_for_pattern", "wait_pattern pattern wait_for wait_until"},
    {"max_lines", "max_output_lines lines"},
};

void Python::operator()(kimix::builtin_tools::ToolParams const *parameters,
                        kimix::string &display_str) {
    const kimix::builtin_tools::tool_display_scope k_display{
        *this, display_str};
    const kimix::builtin_tools::tool_output_spill_scope k_spill{*this, _result};
    // Fuzzy alias matching (tool.h): wrong-but-reasonable argument names
    // ("command" for "cmd") are accepted; the canonical name always wins.
    const kimix::builtin_tools::ToolParams k_resolved =
        kimix::builtin_tools::ToolParams::with_aliases(parameters, k_python_aliases);
    if (parameters != nullptr) {
        parameters = &k_resolved;
    }
    using kimix::builtin_tools::ToolParams;
    using kimix::builtin_tools::ValueElement;
    _result.clear();
    ToolParams result;
    auto serialize_status = [&](tool_status st, kimix::string_view msg) {
        result.values["status"] =
            ValueElement::make_string(kimix::string(pyc_status_string(st)));
        result.values["message"] = ValueElement::make_string(kimix::string(msg));
        result.serialize(_result);
    };
    auto get_string = [&](const char *key) {
        kimix::string out;
        if (const ValueElement *v = parameters->get(key);
            v != nullptr && v->is_string()) {
            out = v->as_string();
        }
        return out;
    };
    auto get_bool = [&](const char *key) {
        if (const ValueElement *v = parameters->get(key);
            v != nullptr && v->is_bool()) {
            return v->as_bool();
        }
        return false;
    };

    if (parameters == nullptr) {
        serialize_status(tool_status::invalid_input, "missing parameters");
        return;
    }
    if (_session == nullptr || !_session->native_io) {
        serialize_status(tool_status::unsupported,
                         "native python execution requires a native_io session");
        return;
    }

    // ---- source -----------------------------------------------------------
    kimix::string code = get_string("code");
    if (code.empty()) {
        code = get_string("file"); // reference alias: file -> code
    }
    const kimix::string task_id = get_string("task_id");
    kimix::string output_path = get_string("output_path");
    kimix::string wait_pattern = get_string("wait_for_pattern");

    // ---- mode (normalize_mode_validator) ----------------------------------
    enum class py_mode : uint8_t { execute, send, interactive };
    py_mode mode = py_mode::execute;
    {
        const kimix::string mode_text = get_string("mode");
        if (mode_text == "send" || mode_text == "background") {
            mode = py_mode::send;
        } else if (mode_text == "interactive") {
            mode = py_mode::interactive;
        }
        // `interactive: true` is the reference's deprecated boolean alias; the
        // `run_in_background` bool is this port's older spelling of mode=send.
        if (get_bool("interactive")) {
            mode = py_mode::interactive;
        } else if (get_bool("run_in_background")) {
            mode = py_mode::send;
        }
    }

    // ---- validation (reference Params._validate_source) -------------------
    if (code.empty() && task_id.empty() && mode != py_mode::interactive) {
        serialize_status(
            tool_status::invalid_input,
            "`code` must be provided (unless mode='interactive' or task_id is "
            "set).");
        return;
    }
    if (!task_id.empty() && code.empty()) {
        serialize_status(tool_status::invalid_input,
                         "code cannot be empty when continuing a session via "
                         "task_id");
        return;
    }

    int64_t timeout_s = 30;
    if (const ValueElement *t = parameters->get("timeout");
        t != nullptr && t->is_int()) {
        timeout_s = t->as_int();
    }
    const int64_t timeout_ms = timeout_s > 0 ? timeout_s * 1000 : 0;

    // max_lines (schema: "Max lines to return. None = unlimited"): fold the
    // RESPONSE output when positive; the output_path tee keeps the full run.
    int64_t max_lines = 0;
    if (const ValueElement *m = parameters->get("max_lines");
        m != nullptr && (m->is_int() || m->is_uint() || m->is_real())) {
        max_lines = m->is_int()    ? m->as_int()
                    : m->is_uint() ? static_cast<int64_t>(m->as_uint())
                                   : static_cast<int64_t>(m->as_real());
    }

    // ---- continuation: send `code` to an existing task --------------------
    if (!task_id.empty()) {
        kimix::string input_text = code;
        if (input_text.empty() || input_text.back() != '\n') {
            input_text.push_back('\n');
        }
        const tool_error send_err = proc::send_task(task_id, input_text, false);
        if (send_err.failed()) {
            serialize_status(send_err.status,
                             kimix::format("Failed to send input to task '{}'",
                                           task_id));
            return;
        }
        const proc::task_wait_result tw =
            proc::wait_task(task_id, wait_pattern, timeout_ms > 0 ? timeout_ms : 3000);
        kimix::string out;
        proc::read_task(task_id, out);
        const proc::task_status_info info = proc::query_task(task_id);
        const bool alive = info.exists && !tw.exited;
        session_output_block block;
        block.task_id = task_id;
        block.status = alive ? "running" : "completed";
        block.output = out;
        if (!alive && info.exit_code.has_value()) {
            block.exit_code = static_cast<int32_t>(*info.exit_code);
        }
        block.wait_matched =
            tw.matched ? kimix::optional<bool>(true) : kimix::optional<bool>();
        const kimix::string hint_exe = detect_python_exe(_session->work_dir);
        const kimix::string hint =
            hint_exe.empty() ? kimix::string()
                             : module_not_found_hint(out, hint_exe);
        result.values["status"] = ValueElement::make_string(kimix::string("ok"));
        result.values["task_id"] = ValueElement::make_string(task_id);
        result.values["message"] = ValueElement::make_string(kimix::format(
            "Data sent to `{}`. Status: {}.", task_id, block.status) + hint);
        result.values["output"] =
            ValueElement::make_string(build_session_output_block(block));
        result.serialize(_result);
        return;
    }

    // ---- script source (_resolve_script_source) ---------------------------
    kimix::string script_path;
    bool is_file_mode = false;
    if (!code.empty()) {
        if (code.size() > 3 && code.compare(code.size() - 3, 3, ".py") == 0) {
            // Priority 1: `code` names an existing .py file -> run it as-is.
            if (pyc_is_regular_file(code)) {
                script_path = code;
                is_file_mode = true;
            } else {
                const kimix::string anchored = pyc_anchor(code, _session->work_dir);
                if (anchored != code && pyc_is_regular_file(anchored)) {
                    script_path = anchored;
                    is_file_mode = true;
                }
            }
        }
        if (script_path.empty()) {
            // Priority 2: inline code -> temp script in the shared temp folder.
        const kimix::string tmp_dir = pyc_temp_dir(_session->work_dir);
        std::error_code ec;
        // tmp_dir is a kimix::to_string() product (UTF-8); no narrow path
        // constructor (see pyc_is_regular_file).
        kimix::filesystem::path tmp_path;
        if (!kimix::path_from_utf8(tmp_dir, tmp_path)) {
            kimix::path_from_narrow(tmp_dir, tmp_path);
        }
        kimix::filesystem::create_directories(tmp_path, ec);
          // A fresh ScriptFileWriter starts its index at 0, so two python
          // calls dispatched in one parallel step would both plan
          // <tmp_dir>/0.py and overwrite each other's script. Seed the writer
          // from a process-wide counter so every execute call in this process
          // plans a distinct <tmp_<pid>>/<n>.py (the tmp_<pid> dir convention
          // and the file lifecycle are unchanged).
          ScriptFileWriter writer(tmp_dir, pyc_next_script_index());
          script_path = writer.plan_path(".py");
            kimix::filesystem::path script_fs_path;
            if (!kimix::path_from_utf8(script_path, script_fs_path)) {
                kimix::path_from_narrow(script_path, script_fs_path);
            }
            kimix::runtime::fs::keyed_lock_guard script_lock(
                kimix::runtime::fs::view_of(
                    kimix::runtime::fs::canonical_key_path(script_fs_path)));
            const kimix::runtime::fs::fs_result sw =
                kimix::runtime::fs::atomic_write_bytes_path(
                    script_fs_path,
                    kimix::span<const std::byte>(
                        reinterpret_cast<const std::byte *>(code.data()),
                        code.size()),
                    true);
            if (!sw.ok()) {
                serialize_status(tool_status::invalid_input,
                                 "cannot write temp script: " + script_path);
                return;
            }
        }
    }
    const kimix::string source_label(pyc_source_label(is_file_mode));
    const kimix::string display_path =
        script_path.empty()
            ? kimix::string()
            : pyc_display_path(script_path, pyc_temp_dir(_session->work_dir));

    // ---- interpreter (after validation + source resolution, like the
    //      reference: _resolve_python_uncached runs inside _execute_code) ----
    const kimix::string python_exe = detect_python_exe(_session->work_dir);
    if (python_exe.empty()) {
        serialize_status(
            tool_status::invalid_input,
            "no python interpreter found (set KIMIX_PYTHON_EXECUTABLE)");
        return;
    }

    proc::run_options opts;
    opts.argv.push_back(python_exe);
    // F-new-15: unbuffered stdout/stderr. Piped Python block-buffers stdout,
    // so a script that prints to stdout then stderr came back REORDERED in
    // the merged capture (stderr first). -u makes the merged stream faithful.
    opts.argv.push_back("-u");
    if (mode == py_mode::interactive) {
        opts.argv.push_back("-i");
    }
    if (!script_path.empty()) {
        opts.argv.push_back(script_path);
    }
    opts.working_directory = _session->work_dir;
    opts.wait_pattern = wait_pattern;
    opts.output_cap_chars = 200000;

    // ---- send / interactive: start a persistent task ----------------------
    if (mode != py_mode::execute) {
        opts.timeout_ms = 0;
        proc::task_handle handle;
        const tool_error terr = proc::start_task(opts, handle);
        if (terr.failed()) {
            serialize_status(terr.status, terr.message);
            return;
        }
        if (mode == py_mode::interactive) {
            result.values["status"] = ValueElement::make_string(kimix::string("ok"));
            result.values["task_id"] = ValueElement::make_string(handle.task_id);
            result.values["message"] = ValueElement::make_string(kimix::format(
                "Interactive Python started. task_id: `{}`. Use task_id to send "
                "commands and job_output to read results. Send 'exit()' to "
                "close the session.",
                handle.task_id));
            // F-new-14: the startup code (`python -u -i <script>` runs it
            // before the REPL) used to surface only in the NEXT send /
            // job_output read. Drain the quiet-idle output now and return it
            // with the start response, the way the bash tool's interactive
            // start includes its startup command's output.
            {
                proc::wait_task_quiet(handle.task_id, "", 5000, 500);
                kimix::string initial;
                proc::read_task(handle.task_id, initial);
                // Drop the interpreter banner line ("Python 3.x.y ...") when
                // the startup produced real output; keep everything else.
                if (const size_t nl = initial.find('\n');
                    nl != kimix::string::npos &&
                    initial.compare(0, 9, "Python 3.") == 0) {
                    initial.erase(0, nl + 1);
                }
                if (!initial.empty()) {
                    session_output_block block;
                    block.task_id = handle.task_id;
                    block.status = "running";
                    block.output = max_lines > 0
                                       ? bash::truncate_lines(initial, max_lines,
                                                              true, 2)
                                       : std::move(initial);
                    result.values["output"] = ValueElement::make_string(
                        build_session_output_block(block));
                }
            }
            result.serialize(_result);
            return;
        }
        session_output_block block;
        block.task_id = handle.task_id;
        block.status = "running";
        result.values["status"] = ValueElement::make_string(kimix::string("ok"));
        result.values["task_id"] = ValueElement::make_string(handle.task_id);
        result.values["message"] = ValueElement::make_string(kimix::format(
            "{} saved to `{}`. Running in background. task_id: `{}`. Use "
            "`job_output` tool to retrieve output.",
            source_label, display_path, handle.task_id));
        result.values["output"] =
            ValueElement::make_string(build_session_output_block(block));
        result.serialize(_result);
        return;
    }

    // ---- execute: bounded foreground run ----------------------------------
    opts.timeout_ms = timeout_ms;
    const proc::run_result rr = proc::run_process(opts);
    if (!rr.spawn_error.empty()) {
        serialize_status(tool_status::invalid_input, rr.spawn_error);
        return;
    }
    const kimix::string hint = module_not_found_hint(rr.output, python_exe);

    bool output_saved = false;
    bool output_outside_work_dir = false;
    if (!output_path.empty()) {
        // No narrow path constructor: it throws std::system_error on bytes the
        // ANSI code page cannot represent (fatal without exceptions). The
        // argument is UTF-8, work_dir is ANSI/lossy; a failed conversion just
        // skips the save.
        kimix::filesystem::path op;
        if (!kimix::path_from_utf8(output_path, op)) {
            kimix::path_from_narrow(output_path, op);
        }
        if (op.is_relative() && !_session->work_dir.empty()) {
            kimix::filesystem::path wd;
            if (kimix::path_from_narrow(_session->work_dir, wd) ||
                kimix::path_from_utf8(_session->work_dir, wd)) {
                op = wd / op;
            }
        }
        std::error_code ec;
        const kimix::filesystem::path parent = op.parent_path();
        if (!parent.empty()) {
            kimix::filesystem::create_directories(parent, ec);
        }
        kimix::runtime::fs::keyed_lock_guard output_lock(
            kimix::runtime::fs::view_of(kimix::runtime::fs::canonical_key_path(op)));
        const kimix::runtime::fs::fs_result ow =
            kimix::runtime::fs::atomic_write_bytes_path(
                op,
                kimix::span<const std::byte>(
                    reinterpret_cast<const std::byte *>(rr.output.data()),
                    rr.output.size()),
                true);
        if (ow.ok()) {
            output_path = kimix::to_string(op);
            output_saved = true;
            // F-new-2: an absolute output_path (or one escaping the work
            // dir) is written as requested, but silently mkdir'ing at e.g. a
            // drive root surprised callers - flag it in the success message.
            if (_session != nullptr && !_session->work_dir.empty()) {
                namespace fs = kimix::filesystem;
                fs::path wd_raw;
                if (!kimix::path_from_narrow(_session->work_dir, wd_raw)) {
                    kimix::path_from_utf8(_session->work_dir, wd_raw);
                }
                const fs::path wd = wd_raw.lexically_normal();
                const fs::path opn = fs::path(op).lexically_normal();
                std::error_code rec;
                const fs::path rel = fs::relative(opn, wd, rec);
                output_outside_work_dir =
                    rec || rel.empty() || *rel.begin() == "..";
            }
        }
    }

    session_output_block block;
    block.task_id = "python";
    block.status = rr.killed ? "timeout" : "completed";
    block.output = rr.output;
    block.exit_code = rr.exit_code.has_value()
                          ? kimix::optional<int32_t>(static_cast<int32_t>(*rr.exit_code))
                          : kimix::optional<int32_t>();
    block.wait_matched = rr.matched ? kimix::optional<bool>(true)
                                    : kimix::optional<bool>();
    block.elapsed_seconds = static_cast<double>(rr.elapsed_ms) / 1000.0;
    block.output_truncated = rr.truncated;
    if (output_saved) {
        // The tee above wrote the file even when the run fails; echo the
        // resolved path in the block (it rendered as null before).
        block.output_path = output_path;
    }
    if (max_lines > 0) {
        int64_t n_lines = 0;
        for (const char c : rr.output) {
            n_lines += (c == '\n');
        }
        if (!rr.output.empty() && rr.output.back() != '\n') {
            ++n_lines;
        }
        if (n_lines > max_lines) {
            block.output =
                bash::truncate_lines(rr.output, max_lines, true, 2);
            block.output_truncated = true;
        }
    }

    if (!rr.killed && rr.exit_code.has_value() && *rr.exit_code == 0) {
        kimix::string message =
            kimix::format("{}: `{}`", source_label, display_path);
        if (output_outside_work_dir) {
            message += " Warning: output_path is outside the session work dir.";
        }
        const kimix::string block_text = build_session_output_block(block);
        result.values["status"] = ValueElement::make_string(kimix::string("ok"));
        result.values["message"] = ValueElement::make_string(message);
        result.values["output"] = ValueElement::make_string(block_text);
        result.values["brief"] = ValueElement::make_string(kimix::format(
            "Python {} executed successfully", is_file_mode ? "file" : "code"));
        if (output_saved) {
            result.values["output_path"] = ValueElement::make_string(output_path);
        }
        result.serialize(_result);
        // CLI display line: exit code, the run's message, the task it belongs
        // to, and the size of the captured output (never the output itself).
        display_str = tool_display_join(
            {"exit 0", message, block.task_id, tool_display_size(block_text)});
        return;
    }

    // Failure / timeout: the reference emits a ToolError whose message carries
    // the interpreter (plus the pip hint for a ModuleNotFoundError).  The block
    // keeps the bash convention (`status: failed` + the exit code) because the
    // native result shape has no is_error flag.
    kimix::string message;
    if (rr.killed) {
        // F-new-1: the old message claimed "Running in background. task_id:
        // `python`. use `job_output`", but a timed-out execute run is killed
        // here and never registered as a job - job_output('python') could not
        // find it. Report the timeout honestly (bash parity: status timeout,
        // partial output, no dead handle).
        message = kimix::format(
            "{}: `{}` timed out after {}s and was killed; partial output below",
            source_label, display_path, timeout_s);
        block.status = "timeout";
    } else {
        message = kimix::format("{}: `{}` failed (interpreter: {})", source_label,
                                display_path, python_exe) +
                  hint;
        block.status = "failed";
    }
    result.values["status"] = ValueElement::make_string(kimix::string("ok"));
    result.values["message"] = ValueElement::make_string(message);
    result.values["output"] =
        ValueElement::make_string(build_session_output_block(block));
    result.values["brief"] = ValueElement::make_string(kimix::string(
        rr.killed ? "Timeout" : "Python execution error"));
    result.serialize(_result);
    // CLI display line: the run's status, the interpreter's verdict
    // and the task it belongs to (the captured stream stays in the
    // payload).
    display_str = tool_display_join({block.status, message,
                                     block.task_id,
                                     tool_display_size(block.output)});
}

KIMIX_REGISTER_TOOL_NAMED_ALIASED(
    Python, "python",
    "Execute Python code or a .py file (auto-detected via `code`). Inline code "
    "runs through a temp script; modes: 'execute' (bounded foreground run), "
    "'send' (background task) and 'interactive' (persistent REPL).",
    R"JSON({"type":"object","properties":{"code":{"type":"string","description":"Inline Python code to execute. Accepts `code`, `source_code` or `file`; a value ending in '.py' that names an existing file is executed as a script."},"output_path":{"type":"string","description":"Save captured output to this file"},"timeout":{"type":"integer","description":"Timeout in seconds (default 30, max 900)"},"mode":{"type":"string","enum":["execute","send","interactive"],"description":"execute: run and wait for completion; send: background, return task_id; interactive: persistent REPL, return task_id"},"task_id":{"type":"string","description":"Continue an existing session. When set, sends 'code' to stdin instead of running a new script"},"wait_for_pattern":{"type":"string","description":"Pattern to wait for in the tool output"},"max_lines":{"type":"integer","description":"Max lines to return. None = unlimited"}}})JSON",
    "Python py");

} // namespace kimix::builtin_tools::python
