// python_tool.cpp - implementations for python_tool.h.
//
// See the header for the source-of-truth mapping.  All kernels are pure CPU
// work: the filesystem is only reached through the injected `exists` /
// `is_file` probes (the reference's Path.is_file() calls), so every kernel is
// deterministically unit-testable without fixtures.

#include "builtin_tools/python_tool.h"

#include <charconv>
#include <cmath>
#include <limits>
#include <system_error>

#include <core/stl/format.h>
#include <core/string_scratch.h>
#include <runtime/common/utf8.h>

namespace kimix::builtin_tools::python {

namespace src_builtin_tools_python_tool {

constexpr char k_host_sep =
#ifdef KIMIX_PLATFORM_WINDOWS
    '\\';
#else
    '/';
#endif

// Join a directory and a single path component the way `Path / child` does
// for a simple child (no leading separator in `child`).
kimix::string join_path(kimix::string_view dir, kimix::string_view child) {
    kimix::string out;
    out.reserve(dir.size() + 1 + child.size());
    out.append(dir.data(), dir.size());
    if (!out.empty() && out.back() != k_host_sep && out.back() != '/') {
        out.push_back(k_host_sep);
    }
    out.append(child.data(), child.size());
    return out;
}

// Python str.upper() for ASCII names (the scrub mirror gates on isascii()).
char ascii_upper(char c) {
    return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
}

bool starts_with(kimix::string_view s, kimix::string_view prefix) {
    return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

// security.py _SAFE_ENV_EXACT / _SAFE_AUTH_PREFIXES (kimi-agent 1.11.1).
constexpr kimix::string_view k_safe_env_exact[] = {
    "PATH", "HOME", "USER", "VIRTUAL_ENV", "SSH_AUTH_SOCK", "SSH_AGENT_PID",
    "SSH_CONNECTION", "SSH_CLIENT", "SSH_TTY"};
constexpr kimix::string_view k_safe_auth_prefixes[] = {"GIT_AUTHOR_",
                                                       "GIT_COMMITTER_"};

// security.py _ENV_SECRET_PARTS.
constexpr kimix::string_view k_secret_substrings[] = {
    "KEY",    "TOKEN",   "SECRET",   "PASSWORD",  "PASSWD", "CREDENTIAL",
    "AUTH",   "DSN",     "WEBHOOK",  "CREDS",     "BEARER", "APIKEY"};

// Python regex `\s` on UTF-8 input (Unicode White_Space, plus ASCII).
bool is_unicode_space(uint32_t cp) noexcept {
    if (cp < 0x80u) {
        return cp == 0x20u || (cp >= 0x09u && cp <= 0x0Du);
    }
    return cp == 0x85u || cp == 0xA0u || cp == 0x1680u ||
           (cp >= 0x2000u && cp <= 0x200Au) || cp == 0x2028u || cp == 0x2029u ||
           cp == 0x202Fu || cp == 0x205Fu || cp == 0x3000u;
}

// security.py::_has_url_credentials: true if any `scheme://` occurrence has
// `@` in its authority (authority ends at `/`, `?`, `#`, or whitespace).
bool has_url_credentials(kimix::string_view value) noexcept {
    const size_t n = value.size();
    size_t cursor = 0;
    while (cursor < n) {
        size_t marker = kimix::string_view::npos;
        for (size_t i = cursor; i + 3 <= n; ++i) {
            if (value[i] == ':' && value[i + 1] == '/' && value[i + 2] == '/') {
                marker = i;
                break;
            }
        }
        if (marker == kimix::string_view::npos) {
            return false;
        }
        const char* p = value.data() + marker + 3;
        const char* end = value.data() + n;
        while (p < end) {
            const unsigned char b = static_cast<unsigned char>(*p);
            if (b < 0x80u) {
                const char c = static_cast<char>(b);
                if (c == '@') {
                    return true;
                }
                if (c == '/' || c == '?' || c == '#' || c == ' ' || c == '\t' ||
                    c == '\n' || c == '\r' || c == '\f' || c == '\v') {
                    break;
                }
                ++p;
            } else {
                const uint32_t cp = kimix::runtime::common::decode_cp(p, end);
                if (is_unicode_space(cp)) {
                    break;
                }
            }
        }
        cursor = marker + 3;
    }
    return false;
}
} // namespace src_builtin_tools_python_tool
using namespace src_builtin_tools_python_tool;

// ---------------------------------------------------------------------------
// 1. Script path planning
// ---------------------------------------------------------------------------

ScriptFileWriter::ScriptFileWriter(kimix::string_view base_dir, uint64_t start_index)
    : _base_dir(base_dir.data(), base_dir.size()), _next_index(start_index) {}

kimix::string ScriptFileWriter::plan_path(kimix::string_view ext) {
    uint64_t index = 0;
    {
        std::lock_guard<kimix::spin_mutex> lock(_mutex);
        index = _next_index;
        _next_index += 1;
    }
    return plan_script_path(_base_dir, index, ext);
}

uint64_t ScriptFileWriter::next_index() const {
    std::lock_guard<kimix::spin_mutex> lock(_mutex);
    return _next_index;
}

kimix::string plan_script_path(kimix::string_view base_dir, uint64_t index,
                               kimix::string_view ext) {
    // <base_dir>/<index><ext> — mirrors `_temp_folder / (str(id) + ext)`.
    kimix::string name;
    name.reserve(24 + ext.size());
    {
        char buf[24];
        auto res = std::to_chars(buf, buf + sizeof(buf), index);
        name.append(buf, static_cast<size_t>(res.ptr - buf));
    }
    name.append(ext.data(), ext.size());
    return join_path(base_dir, name);
}

// ---------------------------------------------------------------------------
// 2. Interpreter resolution
// ---------------------------------------------------------------------------

kimix::optional<kimix::string>
resolve_python_exe(kimix::string_view override,
                   kimix::span<const kimix::string> search_bases,
                   kimix::string_view virtual_env,
                   kimix::string_view fallback,
                   const kimix::function<bool(kimix::string_view)> &exists) {
    // 1. explicit override (KIMIX_PYTHON_EXECUTABLE)
    if (!override.empty() && exists(override)) {
        return kimix::string(override.data(), override.size());
    }
    // 2. project .venv next to each base, walking up.  The reference probes
    //    <parent>/.venv/Scripts/python.exe (Windows) then
    //    <parent>/.venv/bin/python (POSIX) for the base itself and every
    //    ancestor (Path.parents stops at the filesystem root).  Candidate
    //    paths are built with the host separator, exactly like pathlib does.
    const kimix::string k_venv_win =
        kimix::string(".venv") + k_host_sep + "Scripts" + k_host_sep + "python.exe";
    const kimix::string k_venv_posix =
        kimix::string(".venv") + k_host_sep + "bin" + k_host_sep + "python";
    const kimix::string_view k_venv_candidates[] = {k_venv_win, k_venv_posix};
    for (const auto &base : search_bases) {
        // Normalise a trailing separator away so the strip loop sees the last
        // component (pathlib treats "C:\dev\" and "C:\dev" identically).
        kimix::string dir(base.data(), base.size());
        while (dir.size() > 1 && (dir.back() == k_host_sep || dir.back() == '/')) {
            dir.pop_back();
        }
        for (;;) {
            for (auto cand : k_venv_candidates) {
                kimix::string full = join_path(dir, cand);
                if (exists(full)) {
                    return full;
                }
            }
            // Move to the parent: cut the last component.
            size_t cut = dir.size();
            while (cut > 0 && dir[cut - 1] != k_host_sep && dir[cut - 1] != '/') {
                --cut;
            }
            if (cut == 0) {
                break; // no separator found -> no more parents
            }
            // Drop the separator(s) at the cut point, keeping a bare root
            // ("/" or "C:\") intact so join_path still works.
            size_t keep = cut;
            while (keep > 1 && (dir[keep - 1] == k_host_sep || dir[keep - 1] == '/')) {
                --keep;
            }
            if (keep == dir.size()) {
                break; // defensive: no progress
            }
            dir.resize(keep);
            if (dir.empty()) {
                break;
            }
        }
    }
    // 3. VIRTUAL_ENV: probe <venv>/Scripts/python.exe then <venv>/bin/python
    //    directly (no ".venv" prefix — the variable already points at the
    //    virtualenv root).
    const kimix::string k_venv_direct_win =
        kimix::string("Scripts") + k_host_sep + "python.exe";
    const kimix::string k_venv_direct_posix =
        kimix::string("bin") + k_host_sep + "python";
    const kimix::string_view k_venv_direct_candidates[] = {k_venv_direct_win,
                                                           k_venv_direct_posix};
    if (!virtual_env.empty()) {
        for (auto cand : k_venv_direct_candidates) {
            kimix::string full = join_path(virtual_env, cand);
            if (exists(full)) {
                return full;
            }
        }
    }
    // 4. fallback (sys.executable)
    if (!fallback.empty()) {
        return kimix::string(fallback.data(), fallback.size());
    }
    return kimix::nullopt;
}

// ---------------------------------------------------------------------------
// 3. Child environment assembly
// ---------------------------------------------------------------------------

kimix::vector<named_value> scrub_child_env(kimix::span<const named_value> env) {
    kimix::vector<named_value> scrubbed;
    scrubbed.reserve(env.size());
    for (const auto &entry : env) {
        kimix::string upper;
        upper.reserve(entry.name.size());
        for (char c : entry.name) {
            upper.push_back(ascii_upper(c));
        }
        const kimix::string_view upper_view(upper);
        bool keep = false;
        for (auto exact : k_safe_env_exact) {
            if (upper_view == exact) {
                keep = true;
                break;
            }
        }
        if (!keep) {
            for (auto prefix : k_safe_auth_prefixes) {
                if (starts_with(upper_view, prefix)) {
                    keep = true;
                    break;
                }
            }
        }
        if (keep) {
            scrubbed.push_back(entry);
            continue;
        }
        bool secret = false;
        for (auto sub : k_secret_substrings) {
            if (upper_view.find(sub) != kimix::string_view::npos) {
                secret = true;
                break;
            }
        }
        if (secret) {
            continue;
        }
        if (has_url_credentials(entry.value)) {
            continue;
        }
        scrubbed.push_back(entry);
    }
    return scrubbed;
}

kimix::optional<kimix::vector<env_change>>
prepare_python_env(kimix::string_view python_exe,
                   kimix::string_view share_bin_dir,
                   kimix::string_view current_path,
                   kimix::string_view path_sep,
                   const kimix::function<bool(kimix::string_view)> &is_file) {
    // already_first — the reference checks the raw parent PATH:
    //   current_path.startswith(bin_dir + path_sep) or current_path == bin_dir
    const bool already_first =
        current_path == share_bin_dir ||
        (current_path.size() > share_bin_dir.size() &&
         starts_with(current_path, share_bin_dir) &&
         current_path.substr(share_bin_dir.size(), path_sep.size()) == path_sep);

    // venv detection: exe.parent.name in ("Scripts", "bin") and
    // (exe.parent.parent / "pyvenv.cfg").is_file()
    kimix::string exe(python_exe.data(), python_exe.size());
    size_t sep_pos = exe.size();
    while (sep_pos > 0 && exe[sep_pos - 1] != k_host_sep && exe[sep_pos - 1] != '/') {
        --sep_pos;
    }
    kimix::string parent_dir;
    if (sep_pos > 0) {
        parent_dir.assign(exe.data(), sep_pos - 1); // drop the separator too
    }
    // parent name (last component of parent_dir)
    kimix::string_view parent_name(parent_dir);
    if (!parent_name.empty()) {
        size_t last = parent_name.size();
        while (last > 0 && parent_name[last - 1] != k_host_sep &&
               parent_name[last - 1] != '/') {
            --last;
        }
        parent_name.remove_prefix(last);
    }
    // grandparent directory (parent of parent_dir)
    kimix::string grandparent_dir;
    {
        size_t p = parent_dir.size();
        while (p > 0 && parent_dir[p - 1] != k_host_sep && parent_dir[p - 1] != '/') {
            --p;
        }
        if (p > 0) {
            grandparent_dir.assign(parent_dir.data(), p - 1);
        }
    }
    const bool is_venv =
        (parent_name == "Scripts" || parent_name == "bin") &&
        is_file(join_path(grandparent_dir, "pyvenv.cfg"));

    // PATH assembly helper: prepend entries then the current PATH split on
    // path_sep with empty entries and bin_dir itself removed.
    auto build_path = [&](kimix::span<const kimix::string_view> prepend) {
        kimix::string out;
        bool first = true;
        auto append_entry = [&](kimix::string_view e) {
            if (!first) {
                out.append(path_sep.data(), path_sep.size());
            }
            out.append(e.data(), e.size());
            first = false;
        };
        for (auto e : prepend) {
            append_entry(e);
        }
        size_t pos = 0;
        while (pos <= current_path.size()) {
            size_t next = current_path.find(path_sep, pos);
            kimix::string_view entry =
                next == kimix::string_view::npos
                    ? current_path.substr(pos)
                    : current_path.substr(pos, next - pos);
            if (!entry.empty() && entry != share_bin_dir) {
                append_entry(entry);
            }
            if (next == kimix::string_view::npos) {
                break;
            }
            pos = next + path_sep.size();
        }
        return out;
    };

    if (!is_venv) {
        if (already_first) {
            return kimix::nullopt; // zero-copy fast path (_build_env -> None)
        }
        kimix::vector<env_change> delta;
        kimix::string_view prepend[] = {share_bin_dir};
        delta.push_back(env_change{kimix::string("PATH"), build_path(prepend)});
        return delta;
    }

    // venv case: VIRTUAL_ENV first, then PATH = [bin_dir, venv_bin] + entries
    kimix::vector<env_change> delta;
    delta.push_back(env_change{kimix::string("VIRTUAL_ENV"), grandparent_dir});
    kimix::string_view prepend[] = {share_bin_dir, kimix::string_view(parent_dir)};
    delta.push_back(env_change{kimix::string("PATH"), build_path(prepend)});
    return delta;
}

// ---------------------------------------------------------------------------
// 4. Module-not-found hint
// ---------------------------------------------------------------------------

kimix::string module_not_found_hint(kimix::string_view output,
                                    kimix::string_view python_exe) {
    // re.search(r"ModuleNotFoundError: No module named ['"]([^'"]+)['"]", out)
    static constexpr kimix::string_view k_marker =
        "ModuleNotFoundError: No module named ";
    size_t pos = output.find(k_marker);
    while (pos != kimix::string_view::npos) {
        size_t q = pos + k_marker.size();
        if (q < output.size() && (output[q] == '\'' || output[q] == '"')) {
            size_t end = q + 1;
            while (end < output.size() && output[end] != '\'' &&
                   output[end] != '"') {
                ++end;
            }
            if (end < output.size()) {
                kimix::string_view module_name = output.substr(q + 1, end - q - 1);
                // The Python regex requires [^'"]+ (non-empty module name).
                if (!module_name.empty()) {
                    kimix::StringScratch s;
                    s << " Hint: retry with '" << python_exe
                      << "' -m pip install " << module_name
                      << " (plain 'pip install' may target a different "
                         "environment).";
                    return kimix::string(s.string());
                }
            }
        }
        pos = output.find(k_marker, pos + 1);
    }
    return {};
}

// ---------------------------------------------------------------------------
// 5. Session output block
// ---------------------------------------------------------------------------

namespace src_builtin_tools_python_tool {

// Render an optional string field with Python truthiness: nullopt OR empty
// string -> "null", else the value verbatim.
kimix::string_view field_or_null(const kimix::optional<kimix::string> &v) {
    if (v.has_value() && !v->empty()) {
        return *v;
    }
    return "null";
}

// Format a double exactly like Python's f"{v:.2f}".  CPython delegates to
// correctly-rounded decimal formatting; std::format("{:.2f}") (C++20,
// P0677R1 no-precision-loss rule) produces the same result on every
// conforming implementation, so we delegate directly.
kimix::string format_elapsed(double v) {
    return kimix::format("{:.2f}", v);
}

// Python str.splitlines() restricted to the ASCII separators (\n, \r\n, \r,
// \x0b, \x0c).  Non-ASCII separators (\x1c-\x1e, \x85, U+2028/2029) are left
// inside the line — callers gate on ASCII when that matters.
kimix::vector<kimix::string_view> splitlines_ascii(kimix::string_view text) {
    kimix::vector<kimix::string_view> lines;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t start = pos;
        while (pos < text.size() && text[pos] != '\n' && text[pos] != '\r' &&
               text[pos] != '\x0b' && text[pos] != '\x0c') {
            ++pos;
        }
        lines.push_back(text.substr(start, pos - start));
        if (pos < text.size()) {
            if (text[pos] == '\r' && pos + 1 < text.size() &&
                text[pos + 1] == '\n') {
                pos += 2;
            } else {
                pos += 1;
            }
        }
    }
    return lines;
}

// textwrap.indent indents only lines that contain at least one non-whitespace
// character.  Python's predicate: any(c not in string.whitespace for c in line)
// where whitespace = " \t\n\r\x0b\x0c".
bool has_non_whitespace(kimix::string_view line) {
    for (char c : line) {
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r' && c != '\x0b' &&
            c != '\x0c') {
            return true;
        }
    }
    return false;
}

} // namespace src_builtin_tools_python_tool
using namespace src_builtin_tools_python_tool;

kimix::string build_session_output_block(const session_output_block &block) {
    kimix::StringScratch s;
    s << "task_id: " << block.task_id << "\n";
    s << "status: " << block.status << "\n";
    s << "exit_code: ";
    if (block.exit_code.has_value()) {
        s << *block.exit_code;
    } else {
        s << "null";
    }
    s << "\n";
    s << "exit_code_meaning: " << field_or_null(block.exit_code_meaning) << "\n";
    s << "failure_hint: " << field_or_null(block.failure_hint) << "\n";
    s << "output: |\n";
    if (!block.output.empty()) {
        // textwrap.indent(output.rstrip("\n"), "  ").splitlines()
        kimix::string_view body = block.output;
        while (!body.empty() && body.back() == '\n') {
            body.remove_suffix(1);
        }
        for (auto line : splitlines_ascii(body)) {
            if (has_non_whitespace(line)) {
                s << "  ";
            }
            s << line << "\n";
        }
    } else {
        s << "  (no output)\n";
    }
    s << "output_truncated: " << (block.output_truncated ? "true" : "false")
      << "\n";
    s << "output_path: " << field_or_null(block.output_path) << "\n";
    s << "wait_matched: ";
    if (block.wait_matched.has_value()) {
        s << (*block.wait_matched ? "true" : "false");
    } else {
        s << "null";
    }
    s << "\n";
    s << "elapsed_seconds: ";
    if (block.elapsed_seconds.has_value()) {
        s << format_elapsed(*block.elapsed_seconds);
    } else {
        s << "null";
    }
    s << "\n";
    s << "original_path: " << field_or_null(block.original_path);
    return kimix::string(s.string());
}

// ---------------------------------------------------------------------------
// 6. Export-path extraction
// ---------------------------------------------------------------------------

kimix::optional<kimix::string> extract_export_path(kimix::string_view output) {
    if (output.empty()) {
        return kimix::nullopt;
    }
    // kimi-agent common.py _extract_export_path (the ground truth) uses these
    // four markers, in this order; the first two carry a BACKTICK.  (The port
    // plan had dropped it, which made
    // "exported to file `C:/t/0.txt`" return "`C:/t/0.txt" — a leading backtick
    // the reference strips.)
    static constexpr kimix::string_view k_markers[] = {
        "exported to file `",
        "added to file `",
        "exported to file: ",
        "added to file: ",
    };
    for (auto marker : k_markers) {
        size_t pos = output.find(marker);
        if (pos != kimix::string_view::npos) {
            // output.split(marker, 1)[-1] -> everything after the first marker
            kimix::string_view tail = output.substr(pos + marker.size());
            // .rstrip("]`")
            while (!tail.empty() && (tail.back() == ']' || tail.back() == '`')) {
                tail.remove_suffix(1);
            }
            return kimix::string(tail.data(), tail.size());
        }
    }
    return kimix::nullopt;
}

// ---------------------------------------------------------------------------
// 7. wait_for_pattern matching
// ---------------------------------------------------------------------------

namespace src_builtin_tools_python_tool {

// Every metacharacter of the reference engine (`regex`, i.e. the Python
// `re`-compatible syntax the tools compile wait_for_pattern with).  A pattern
// containing any of them cannot be reproduced by a literal substring search,
// so the native kernel must refuse it instead of guessing.
//
// NOTES
// * '*' '?' '[' are listed here on purpose.  An earlier revision matched them
//   with fnmatch/glob semantics, which silently disagrees with the reference:
//   regex "ready*" matches "read done" (the '*' quantifies the preceding 'y'),
//   while glob "ready*" requires the literal "ready".  This mirrors
//   bash_tool.cpp capture_machine::pattern_matches, which the process runner
//   (i.e. the real execution path) uses for the same reason.
// * ']' and '}' are deliberately NOT listed: they are inert closers.  A
//   character class needs a leading '[' and a counted quantifier needs a
//   leading '{', and both of those ARE listed, so a native (literal) pattern
//   can never contain an *active* ']' or '}'.  Empirically verified against
//   the reference engine: 60k random patterns over the allowed alphabet all
//   matched literal-substring semantics.
constexpr bool is_regex_meta(char c) {
    switch (c) {
    case '.':
    case '^':
    case '$':
    case '*':
    case '+':
    case '?':
    case '{':
    case '(':
    case ')':
    case '[':
    case '|':
    case '\\':
        return true;
    default:
        return false;
    }
}

} // namespace src_builtin_tools_python_tool
using namespace src_builtin_tools_python_tool;

wait_pattern_kind classify_wait_pattern(kimix::string_view pattern) {
    for (char c : pattern) {
        if (static_cast<unsigned char>(c) > 0x7F) {
            return wait_pattern_kind::unsupported; // Unicode-aware engine needed
        }
        if (is_regex_meta(c)) {
            return wait_pattern_kind::unsupported;
        }
    }
    return wait_pattern_kind::literal;
}

tool_error match_wait_pattern(kimix::string_view pattern,
                              kimix::string_view buffer, bool &matched) {
    matched = false;
    if (pattern.empty()) {
        return tool_error{tool_status::invalid_input,
                          kimix::string("wait_for_pattern must not be empty")};
    }
    switch (classify_wait_pattern(pattern)) {
    case wait_pattern_kind::literal:
        // regex.search over a pattern with no special characters is an exact
        // substring search.
        matched = buffer.find(pattern) != kimix::string_view::npos;
        return tool_error{tool_status::ok, {}};
    case wait_pattern_kind::unsupported:
        return tool_error{
            tool_status::unsupported,
            kimix::string("wait_for_pattern needs the Python regex engine")};
    }
    return tool_error{tool_status::unsupported, {}};
}

} // namespace kimix::builtin_tools::python
