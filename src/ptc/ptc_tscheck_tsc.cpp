/*
 * ptc_tscheck_tsc.cpp -- default TsStaticChecker adapter: virtual TS harness
 * + independent `tsc --noEmit` process through process_runner.
 *
 * Never calls reproc directly (process creation goes through
 * src/builtin_tools/process_runner.* only), never invokes a shell, and never
 * lets a host temp path reach a diagnostic or summary.
 */
#include <ptc/ptc_tscheck_tsc.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <system_error>
#include <utility>

#include <core/clock.h>
#include <core/stl/filesystem.h>
#include <core/stl/format.h>
#include <core/stl/vector.h>

#include <qjs/qjs_status.h>
#include <qjs/qjs_tscheck.h>

#include "builtin_tools/process_runner.h"

namespace kimix::ptc {

namespace src_ptc_ptc_tscheck_tsc {

using kimix::builtin_tools::proc::run_options;
using kimix::builtin_tools::proc::run_process;
using kimix::builtin_tools::proc::run_result;

constexpr const char *kNotAvailableSummary =
    "TYPECHECK: TypeScript checker (tsc) is not available";

/* ---- small string helpers ---------------------------------------------- */

kimix::string sanitize_chunk(kimix::string_view chunk_name) {
    kimix::string_view view = chunk_name;
    size_t start = 0;
    for (size_t i = 0; i < view.size(); ++i) {
        const char c = view[i];
        if (c == '/' || c == '\\' || c == ':') {
            start = i + 1;
        }
    }
    view = view.substr(start);
    kimix::string out;
    const size_t cap = 80;
    for (size_t i = 0; i < view.size() && out.size() < cap; ++i) {
        unsigned char c = static_cast<unsigned char>(view[i]);
        if (c < 0x20 || c == 0x7F) {
            c = '_';
        }
        out.push_back(static_cast<char>(c));
    }
    if (out.empty()) {
        out.assign("script.ts");
    }
    return out;
}

char lower_ascii(char c) {
    if (c >= 'A' && c <= 'Z') {
        return static_cast<char>(c - 'A' + 'a');
    }
    return c;
}

bool starts_with_ci(kimix::string_view text, size_t pos, kimix::string_view needle) {
    if (pos + needle.size() > text.size()) {
        return false;
    }
    for (size_t i = 0; i < needle.size(); ++i) {
        if (lower_ascii(text[pos + i]) != lower_ascii(needle[i])) {
            return false;
        }
    }
    return true;
}

kimix::string trim_spaces(kimix::string_view text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r')) {
        ++begin;
    }
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r')) {
        --end;
    }
    return kimix::string(text.data() + begin, end - begin);
}

/* Case-insensitive replacement of every occurrence of `needle` with `replacement`. */
kimix::string replace_ci(kimix::string_view text, kimix::string_view needle,
                         kimix::string_view replacement) {
    if (needle.empty() || text.size() < needle.size()) {
        return kimix::string(text.data(), text.size());
    }
    kimix::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        if (i + needle.size() <= text.size() && starts_with_ci(text, i, needle)) {
            out.append(replacement.data(), replacement.size());
            i += needle.size();
        } else {
            out.push_back(text[i]);
            ++i;
        }
    }
    return out;
}

struct path_redactor {
    kimix::vector<kimix::string> needles;
    kimix::string chunk;

    void add(kimix::string needle) {
        if (needle.empty()) {
            return;
        }
        needles.push_back(std::move(needle));
    }

    void build(const kimix::filesystem::path &dir, const kimix::filesystem::path &harness) {
        const kimix::string dir_native = kimix::to_string(dir);
        const kimix::string harness_native = kimix::to_string(harness);
        kimix::string dir_forward = dir_native;
        kimix::string harness_forward = harness_native;
        for (char &c : dir_forward) {
            if (c == '\\') {
                c = '/';
            }
        }
        for (char &c : harness_forward) {
            if (c == '\\') {
                c = '/';
            }
        }
        add(harness_native);
        add(harness_forward);
        add(dir_native);
        add(dir_forward);
        /* Longest first so the harness path is replaced before its directory. */
        for (size_t i = 0; i < needles.size(); ++i) {
            for (size_t j = i + 1; j < needles.size(); ++j) {
                if (needles[j].size() > needles[i].size()) {
                    kimix::string tmp = std::move(needles[i]);
                    needles[i] = std::move(needles[j]);
                    needles[j] = std::move(tmp);
                }
            }
        }
    }

    kimix::string redact(kimix::string_view text) const {
        kimix::string out(text.data(), text.size());
        for (const kimix::string &needle : needles) {
            out = replace_ci(out, needle, chunk);
        }
        return out;
    }
};

/* ---- executable resolution --------------------------------------------- */

kimix::string env_trimmed(const char *name) {
    const char *value = std::getenv(name);
    if (value == nullptr) {
        return {};
    }
    return trim_spaces(kimix::string_view(value));
}

bool has_js_extension(kimix::string_view path) {
    if (path.size() >= 3 && lower_ascii(path[path.size() - 3]) == '.' &&
        lower_ascii(path[path.size() - 2]) == 'j' &&
        lower_ascii(path[path.size() - 1]) == 's') {
        return true;
    }
    if (path.size() >= 4 && lower_ascii(path[path.size() - 4]) == '.' &&
        lower_ascii(path[path.size() - 3]) == 'c' &&
        lower_ascii(path[path.size() - 2]) == 'j' &&
        lower_ascii(path[path.size() - 1]) == 's') {
        return true;
    }
    if (path.size() >= 4 && lower_ascii(path[path.size() - 4]) == '.' &&
        lower_ascii(path[path.size() - 3]) == 'm' &&
        lower_ascii(path[path.size() - 2]) == 'j' &&
        lower_ascii(path[path.size() - 1]) == 's') {
        return true;
    }
    return false;
}

bool path_is_regular_file(const kimix::filesystem::path &path) {
    std::error_code ec;
    const kimix::filesystem::file_status st = kimix::filesystem::status(path, ec);
    return !ec && kimix::filesystem::is_regular_file(st);
}

/* Search PATH for one of `names` (tried in order) without invoking a shell. */
kimix::string find_on_path(const kimix::vector<kimix::string> &names) {
    const char *path_env = std::getenv("PATH");
    if (path_env == nullptr) {
        return {};
    }
    const kimix::string_view all(path_env);
#ifdef KIMIX_PLATFORM_WINDOWS
    const char separator = ';';
#else
    const char separator = ':';
#endif
    size_t pos = 0;
    while (pos <= all.size()) {
        size_t end = pos;
        while (end < all.size() && all[end] != separator) {
            ++end;
        }
        kimix::string_view dir = all.substr(pos, end - pos);
        if (dir.size() >= 2 && dir.front() == '"' && dir.back() == '"') {
            dir = dir.substr(1, dir.size() - 2);
        }
        if (!dir.empty()) {
            for (const kimix::string &name : names) {
                kimix::string candidate;
                candidate.reserve(dir.size() + 1 + name.size());
                candidate.append(dir.data(), dir.size());
                candidate.push_back('/');
                candidate.append(name.data(), name.size());
                kimix::filesystem::path path;
                if (kimix::path_from_narrow(candidate, path) && path_is_regular_file(path)) {
                    return kimix::to_string(path);
                }
            }
        }
        if (end >= all.size()) {
            break;
        }
        pos = end + 1;
    }
    return {};
}

kimix::string find_node_on_path() {
#ifdef KIMIX_PLATFORM_WINDOWS
    kimix::vector<kimix::string> names;
    names.push_back("node.exe");
    names.push_back("node");
    return find_on_path(names);
#else
    kimix::vector<kimix::string> names;
    names.push_back("node");
    return find_on_path(names);
#endif
}

kimix::string find_tsc_on_path() {
    /* Never `.cmd`/`.bat`: spawning those needs a shell, which is forbidden.
     * `tsc.cmd` is still probed last on Windows only so its directory can lead
     * to the npm typescript/lib/tsc.js entry (see resolve_windows_npm_tsc). */
#ifdef KIMIX_PLATFORM_WINDOWS
    kimix::vector<kimix::string> names;
    names.push_back("tsc.exe");
    names.push_back("tsc");
    names.push_back("tsc.cmd");
    return find_on_path(names);
#else
    kimix::vector<kimix::string> names;
    names.push_back("tsc");
    return find_on_path(names);
#endif
}

size_t read_file_prefix(const kimix::string &path, unsigned char *buf, size_t cap) {
    std::FILE *f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) {
        return 0;
    }
    const size_t n = std::fread(buf, 1, cap, f);
    std::fclose(f);
    return n;
}

/* True when the file starts with the PE/COFF "MZ" signature, i.e. Windows can
 * spawn it directly.  An npm-installed `tsc` is a POSIX sh script ("#!") and
 * `tsc.cmd` is a batch file ("@E"), and neither can be CreateProcess'd. */
bool file_is_windows_executable(const kimix::string &path) {
    unsigned char magic[2] = {0, 0};
    return read_file_prefix(path, magic, 2) == 2 && magic[0] == 'M' && magic[1] == 'Z';
}

bool file_is_elf(const kimix::string &path) {
    unsigned char magic[4] = {0, 0, 0, 0};
    return read_file_prefix(path, magic, 4) == 4 && magic[0] == 0x7F && magic[1] == 'E' &&
           magic[2] == 'L' && magic[3] == 'F';
}

/* True when the file starts with a `#!` line naming node (the JS npm tsc entry
 * installed by `npm -g typescript` on POSIX). */
bool file_has_node_shebang(const kimix::string &path) {
    unsigned char buf[256];
    const size_t n = read_file_prefix(path, buf, sizeof(buf));
    if (n < 2 || buf[0] != '#' || buf[1] != '!') {
        return false;
    }
    size_t line_end = 2;
    while (line_end < n && buf[line_end] != '\n' && buf[line_end] != '\r') {
        ++line_end;
    }
    const kimix::string_view line(reinterpret_cast<const char *>(buf) + 2, line_end - 2);
    return line.find("node") != kimix::string_view::npos;
}

/* True when <dir of path>/node_modules/typescript exists: the layout of an npm
 * global prefix whose `tsc` entry on POSIX is a `#!/bin/sh` wrapper script. */
bool file_has_npm_typescript_sibling(const kimix::string &path) {
    kimix::filesystem::path file;
    const kimix::string_view view(path.data(), path.size());
    if (!kimix::path_from_narrow(view, file)) {
        return false;
    }
    const kimix::filesystem::path dir = file.parent_path();
    if (dir.empty()) {
        return false;
    }
    const kimix::filesystem::path pkg = dir / "node_modules/typescript";
    std::error_code ec;
    return !ec && kimix::filesystem::is_directory(pkg, ec);
}

/* Resolve the TypeScript JavaScript entry that lives beside an npm shim
 * (<prefix>/node_modules/typescript/lib/tsc.js, or bin/tsc) and run it through
 * node.  Returns false when no entry or no node is available. */
bool resolve_npm_tsc_shim(const kimix::string &shim_path,
                          kimix::vector<kimix::string> &prefix) {
    kimix::filesystem::path shim;
    const kimix::string_view shim_view(shim_path.data(), shim_path.size());
    if (!kimix::path_from_narrow(shim_view, shim)) {
        return false;
    }
    const kimix::filesystem::path dir = shim.parent_path();
    if (dir.empty()) {
        return false;
    }
    const char *candidates[] = {"node_modules/typescript/lib/tsc.js",
                                "node_modules/typescript/bin/tsc"};
    kimix::filesystem::path script;
    for (const char *rel : candidates) {
        const kimix::filesystem::path candidate = dir / rel;
        if (path_is_regular_file(candidate)) {
            script = candidate;
            break;
        }
    }
    if (script.empty()) {
        return false;
    }
    kimix::string node = env_trimmed("KIMIX_NODE_PATH");
    if (node.empty()) {
        node = find_node_on_path();
    }
    if (node.empty()) {
        return false;
    }
    prefix.clear();
    prefix.push_back(node);
    prefix.push_back(kimix::to_string(script));
    return true;
}

bool resolve_command(const TscCheckerConfig &config, kimix::vector<kimix::string> &prefix) {
    prefix.clear();
    if (!config.node_executable.empty() && !config.tsc_script.empty()) {
        prefix.push_back(config.node_executable);
        prefix.push_back(config.tsc_script);
        return true;
    }
    if (!config.node_executable.empty() && !config.tsc_executable.empty() &&
        has_js_extension(config.tsc_executable)) {
        prefix.push_back(config.node_executable);
        prefix.push_back(config.tsc_executable);
        return true;
    }
    if (!config.tsc_executable.empty()) {
        if (has_js_extension(config.tsc_executable)) {
            kimix::string node = env_trimmed("KIMIX_NODE_PATH");
            if (node.empty()) {
                node = find_node_on_path();
            }
            if (node.empty()) {
                return false;
            }
            prefix.push_back(node);
            prefix.push_back(config.tsc_executable);
            return true;
        }
        prefix.push_back(config.tsc_executable);
        return true;
    }
    const kimix::string env_path = env_trimmed("KIMIX_TSC_PATH");
    if (!env_path.empty()) {
        if (has_js_extension(env_path)) {
            kimix::string node = env_trimmed("KIMIX_NODE_PATH");
            if (node.empty()) {
                node = find_node_on_path();
            }
            if (node.empty()) {
                return false;
            }
            prefix.push_back(node);
            prefix.push_back(env_path);
            return true;
        }
        prefix.push_back(env_path);
        return true;
    }
    const kimix::string found = find_tsc_on_path();
    if (found.empty()) {
        return false;
    }
#ifdef KIMIX_PLATFORM_WINDOWS
    if (!file_is_windows_executable(found)) {
        return resolve_npm_tsc_shim(found, prefix);
    }
#else
    /* POSIX: an npm global `tsc` entry is either a JS file with a
     * `#!/usr/bin/env node` shebang (a symlink into typescript/bin/tsc) or a
     * `#!/bin/sh` shim beside node_modules/typescript.  Run both through the
     * resolved node binary, and report the checker unavailable when node is
     * missing (instead of spawning a script that exits 127). */
    if (file_has_node_shebang(found)) {
        kimix::string node = env_trimmed("KIMIX_NODE_PATH");
        if (node.empty()) {
            node = find_node_on_path();
        }
        if (node.empty()) {
            return false;
        }
        prefix.clear();
        prefix.push_back(node);
        prefix.push_back(found);
        return true;
    }
    if (!file_is_elf(found) && file_has_npm_typescript_sibling(found)) {
        return resolve_npm_tsc_shim(found, prefix);
    }
#endif
    prefix.push_back(found);
    return true;
}

/* ---- temp dir / files --------------------------------------------------- */

bool make_temp_dir(kimix::filesystem::path &out_dir) {
    std::error_code ec;
    const kimix::filesystem::path base = kimix::filesystem::temp_directory_path(ec);
    if (ec) {
        return false;
    }
    static std::atomic<uint64_t> seq{0};
    const uint64_t n = seq.fetch_add(1, std::memory_order_relaxed);
    const uint64_t stamp = static_cast<uint64_t>(kimix::Clock::now_ms());
    for (int attempt = 0; attempt < 32; ++attempt) {
        const kimix::string name = kimix::format("kimix_tsc_{}_{}_{}", stamp, n, attempt);
        const kimix::filesystem::path candidate = base / name.c_str();
        ec.clear();
        if (kimix::filesystem::create_directory(candidate, ec)) {
            out_dir = candidate;
            return true;
        }
    }
    return false;
}

class temp_dir_guard {
public:
    explicit temp_dir_guard(kimix::filesystem::path dir) : _dir(std::move(dir)) {}
    ~temp_dir_guard() {
        if (!_dir.empty()) {
            std::error_code ec;
            kimix::filesystem::remove_all(_dir, ec);
        }
    }
    temp_dir_guard(const temp_dir_guard &) = delete;
    temp_dir_guard &operator=(const temp_dir_guard &) = delete;

private:
    kimix::filesystem::path _dir;
};

bool write_text_file(const kimix::filesystem::path &path, kimix::string_view text) {
    const kimix::string narrow = kimix::to_string(path);
    std::FILE *f = std::fopen(narrow.c_str(), "wb");
    if (f == nullptr) {
        return false;
    }
    bool ok = true;
    if (!text.empty()) {
        const size_t written = std::fwrite(text.data(), 1, text.size(), f);
        ok = (written == text.size());
    }
    if (std::fclose(f) != 0) {
        ok = false;
    }
    return ok;
}

size_t count_newlines(kimix::string_view text) {
    size_t n = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\n') {
            ++n;
        }
    }
    return n;
}

kimix::string build_harness(const qjs::TsCheckRequest &req, uint32_t &user_line_offset) {
    kimix::string text;
    text.reserve(req.source.size() + req.tools_declaration.size() + 512);
    text += "// Kimix PTC TypeScript static-check harness (generated)\n";
    text += "type JsonPrimitive = string | number | boolean | null;\n";
    text += "type JsonValue = JsonPrimitive | JsonValue[] | { [key: string]: JsonValue };\n";
    text += "type JsonObject = { [key: string]: JsonValue };\n";
    text += "type JsonArray = JsonValue[];\n";
    text += "declare const console: { log(...args: unknown[]): void; info(...args: unknown[]): void; warn(...args: unknown[]): void; error(...args: unknown[]): void; };\n";
    if (!req.tools_declaration.empty()) {
        text.append(req.tools_declaration.data(), req.tools_declaration.size());
        if (text.empty() || text.back() != '\n') {
            text.push_back('\n');
        }
    }
    text.push_back('\n');
    if (req.mode == qjs::RunMode::function_body) {
        text += "async function __kimix_ptc_entry__(): Promise<JsonValue> {\n";
    }
    user_line_offset = static_cast<uint32_t>(count_newlines(text));
    if (!req.source.empty()) {
        text.append(req.source.data(), req.source.size());
    }
    if (req.source.empty() || req.source.back() != '\n') {
        text.push_back('\n');
    }
    if (req.mode == qjs::RunMode::function_body) {
        text += "}\n";
    }
    return text;
}

/* ---- tsc output parsing ------------------------------------------------- */

bool is_digit(char c) { return c >= '0' && c <= '9'; }

bool parse_uint_digits(kimix::string_view text, size_t begin, size_t end, uint32_t &out) {
    if (end <= begin || end - begin > 9) {
        return false;
    }
    uint32_t value = 0;
    for (size_t i = begin; i < end; ++i) {
        if (!is_digit(text[i])) {
            return false;
        }
        value = value * 10 + static_cast<uint32_t>(text[i] - '0');
    }
    out = value;
    return true;
}

/* Parse "error TS2322: message" / "warning TS1234: message" from `rest`. */
bool parse_severity_code_message(kimix::string_view rest, qjs::TsDiagnostic &diag) {
    size_t i = 0;
    while (i < rest.size() && (rest[i] == ' ' || rest[i] == '\t')) {
        ++i;
    }
    bool is_error = true;
    if (starts_with_ci(rest, i, "error")) {
        is_error = true;
        i += 5;
    } else if (starts_with_ci(rest, i, "warning")) {
        is_error = false;
        i += 7;
    } else {
        return false;
    }
    if (i >= rest.size() || (rest[i] != ' ' && rest[i] != '\t')) {
        return false;
    }
    while (i < rest.size() && (rest[i] == ' ' || rest[i] == '\t')) {
        ++i;
    }
    if (i + 2 > rest.size() || rest[i] != 'T' || rest[i + 1] != 'S') {
        return false;
    }
    i += 2;
    const size_t digits_begin = i;
    while (i < rest.size() && is_digit(rest[i])) {
        ++i;
    }
    if (i == digits_begin) {
        return false;
    }
    if (i >= rest.size() || rest[i] != ':') {
        return false;
    }
    kimix::string code;
    code.reserve(2 + (i - digits_begin));
    code.append("TS", 2);
    code.append(rest.data() + digits_begin, i - digits_begin);
    ++i; /* ':' */
    while (i < rest.size() && (rest[i] == ' ' || rest[i] == '\t')) {
        ++i;
    }
    diag.code = std::move(code);
    diag.message.assign(rest.data() + i, rest.size() - i);
    diag.is_error = is_error;
    return true;
}

/* Try `path(line,col): error TSxxxx: message`. */
bool parse_parenthesized_diag(kimix::string_view line, qjs::TsDiagnostic &diag) {
    for (size_t p = line.find('('); p != kimix::string_view::npos;
         p = line.find('(', p + 1)) {
        size_t i = p + 1;
        const size_t d1 = i;
        while (i < line.size() && is_digit(line[i])) {
            ++i;
        }
        if (i == d1 || i >= line.size() || line[i] != ',') {
            continue;
        }
        const size_t comma = i;
        ++i;
        const size_t d2 = i;
        while (i < line.size() && is_digit(line[i])) {
            ++i;
        }
        if (i == d2 || i + 1 >= line.size() || line[i] != ')' || line[i + 1] != ':') {
            continue;
        }
        uint32_t ln = 0;
        uint32_t col = 0;
        if (!parse_uint_digits(line, d1, comma, ln) ||
            !parse_uint_digits(line, d2, i, col)) {
            continue;
        }
        qjs::TsDiagnostic parsed;
        if (!parse_severity_code_message(line.substr(i + 2), parsed)) {
            continue;
        }
        parsed.line = ln;
        parsed.column = col;
        diag = std::move(parsed);
        return true;
    }
    return false;
}

/* Try `file:line:col - error TSxxxx: message` (and global `error TSxxxx: ...`). */
bool parse_flat_diag(kimix::string_view line, qjs::TsDiagnostic &diag, bool &has_location) {
    has_location = false;
    size_t pos = kimix::string_view::npos;
    for (size_t i = 0; i < line.size(); ++i) {
        if (i > 0) {
            const char prev = line[i - 1];
            const bool ident = (prev >= '0' && prev <= '9') || (prev >= 'A' && prev <= 'Z') ||
                               (prev >= 'a' && prev <= 'z') || prev == '_';
            if (ident) {
                continue;
            }
        }
        if (starts_with_ci(line, i, "error TS") || starts_with_ci(line, i, "warning TS")) {
            pos = i;
            break;
        }
    }
    if (pos == kimix::string_view::npos) {
        return false;
    }
    qjs::TsDiagnostic parsed;
    if (!parse_severity_code_message(line.substr(pos), parsed)) {
        return false;
    }
    kimix::string prefix = trim_spaces(line.substr(0, pos));
    if (!prefix.empty() && prefix.back() == '-') {
        prefix.pop_back();
        prefix = trim_spaces(prefix);
    }
    if (!prefix.empty() && prefix.back() == ':') {
        prefix.pop_back();
        prefix = trim_spaces(prefix);
    }
    if (!prefix.empty()) {
        /* Parse a trailing `:line:col`. */
        const size_t colon2 = prefix.rfind(':');
        if (colon2 == kimix::string::npos) {
            return false;
        }
        uint32_t col = 0;
        if (!parse_uint_digits(prefix, colon2 + 1, prefix.size(), col)) {
            return false;
        }
        const size_t colon1 = prefix.rfind(':', colon2 == 0 ? 0 : colon2 - 1);
        if (colon1 == kimix::string::npos) {
            return false;
        }
        uint32_t ln = 0;
        if (!parse_uint_digits(prefix, colon1 + 1, colon2, ln)) {
            return false;
        }
        parsed.line = ln;
        parsed.column = col;
        has_location = true;
    } else {
        parsed.line = 1;
        parsed.column = 1;
    }
    diag = std::move(parsed);
    return true;
}

/* Append a synthesized error diagnostic and rebuild the summary (fail closed). */
kimix::string fail_summary(qjs::TsCheckResult &res, const kimix::string &chunk,
                           uint32_t line, uint32_t col, const char *code,
                           const kimix::string &message) {
    qjs::TsDiagnostic diag;
    diag.file = chunk;
    diag.line = line == 0 ? 1 : line;
    diag.column = col == 0 ? 1 : col;
    diag.code = code;
    diag.message = message;
    diag.is_error = true;
    res.diagnostics.push_back(std::move(diag));
    return qjs::format_ts_diagnostics(res, chunk);
}

} // namespace src_ptc_ptc_tscheck_tsc
using namespace src_ptc_ptc_tscheck_tsc;

TscProcessChecker::TscProcessChecker(TscCheckerConfig config) : _config(std::move(config)) {}

qjs::TsCheckResult TscProcessChecker::check(const qjs::TsCheckRequest &req) {
    qjs::TsCheckResult res;
    const kimix::Clock clock;
    const kimix::string chunk = sanitize_chunk(req.chunk_name);

    if (req.cancel != nullptr && req.cancel->cancelled()) {
        res.ok = false;
        res.cancelled = true;
        res.summary = "CANCELLED: the host cancelled TypeScript checking";
        res.elapsed_ms = clock.toc();
        return res;
    }

    if (!qjs::precheck_typescript_source(req.source, req.chunk_name, req.max_source_bytes, res)) {
        res.elapsed_ms = clock.toc();
        return res;
    }

    kimix::vector<kimix::string> prefix;
    if (!resolve_command(_config, prefix)) {
        res.ok = false;
        res.checker_available = false;
        res.summary = kNotAvailableSummary;
        res.elapsed_ms = clock.toc();
        return res;
    }

    kimix::filesystem::path temp_dir;
    if (!make_temp_dir(temp_dir)) {
        res.ok = false;
        res.checker_available = false;
        res.summary = "TYPECHECK: failed to create a temporary directory for the TypeScript checker";
        res.elapsed_ms = clock.toc();
        return res;
    }
    temp_dir_guard guard(temp_dir);

    const kimix::filesystem::path harness_path = temp_dir / "__kimix_ptc_harness__.ts";
    uint32_t user_line_offset = 0;
    const kimix::string harness = build_harness(req, user_line_offset);
    if (!write_text_file(harness_path, harness)) {
        res.ok = false;
        res.checker_available = false;
        res.summary = "TYPECHECK: failed to write the TypeScript checker harness";
        res.elapsed_ms = clock.toc();
        return res;
    }

    run_options opts;
    opts.argv = prefix;
    opts.argv.push_back("--noEmit");
    opts.argv.push_back("--strict");
    opts.argv.push_back("--target");
    opts.argv.push_back("ES2022");
    opts.argv.push_back("--module");
    opts.argv.push_back("none");
    /* The vendored QuickJS-ng exposes ES2023/ES2024 library APIs
     * (Object.groupBy, Map.groupBy, Promise.withResolvers, Array.prototype
     * toSorted/findLast/toReversed/with, String well-formed helpers, ...);
     * pinning the checker to es2022 would reject valid runtime-supported
     * code, so the lib is the newest the compiler offers. */
    opts.argv.push_back("--lib");
    opts.argv.push_back("esnext");
    opts.argv.push_back("--skipLibCheck");
    opts.argv.push_back("--noResolve");
    opts.argv.push_back("--pretty");
    opts.argv.push_back("false");
    opts.argv.push_back("--typeRoots");
    opts.argv.push_back(kimix::to_string(temp_dir));
    opts.argv.push_back(kimix::to_string(harness_path));
    opts.working_directory = kimix::to_string(temp_dir);
    opts.inactivity_timeout_ms = 0;
    double timeout = req.timeout_ms;
    if (!(timeout > 0.0)) {
        timeout = 10000.0;
    }
    if (timeout > 600000.0) {
        timeout = 600000.0;
    }
    int64_t timeout_ms = static_cast<int64_t>(std::ceil(timeout));
    if (timeout_ms < 1) {
        timeout_ms = 1;
    }
    opts.timeout_ms = timeout_ms;
    size_t output_cap = req.max_output_bytes == 0 ? (64u * 1024u) : req.max_output_bytes;
    if (output_cap < 1024u) {
        output_cap = 1024u;
    }
    if (output_cap > 4u * 1024u * 1024u) {
        output_cap = 4u * 1024u * 1024u;
    }
    opts.output_cap_chars = static_cast<int64_t>(output_cap);

    const run_result rr = run_process(opts);
    res.elapsed_ms = clock.toc();

    if (req.cancel != nullptr && req.cancel->cancelled()) {
        res.ok = false;
        res.cancelled = true;
        res.summary = "CANCELLED: the host cancelled TypeScript checking";
        return res;
    }
    if (!rr.spawn_error.empty()) {
        res.ok = false;
        res.checker_available = false;
        res.summary = kNotAvailableSummary;
        return res;
    }
    if (rr.killed) {
        res.ok = false;
        res.timed_out = true;
        res.summary = "TYPECHECK: TypeScript checker timed out";
        return res;
    }
    if (rr.still_running) {
        res.ok = false;
        res.checker_available = false;
        res.summary = "TYPECHECK: TypeScript checker did not terminate";
        return res;
    }

    path_redactor redactor;
    redactor.chunk = chunk;
    redactor.build(temp_dir, harness_path);

    const size_t max_diags = req.max_diagnostics == 0 ? 1 : req.max_diagnostics;
    bool any_error = false;
    const kimix::string &output = rr.output;
    size_t pos = 0;
    while (pos < output.size() && res.diagnostics.size() < max_diags) {
        size_t end = pos;
        while (end < output.size() && output[end] != '\n') {
            ++end;
        }
        kimix::string_view raw(output.data() + pos, end - pos);
        pos = end < output.size() ? end + 1 : output.size();
        while (!raw.empty() && (raw.back() == '\r' || raw.back() == ' ' || raw.back() == '\t')) {
            raw.remove_suffix(1);
        }
        if (raw.empty()) {
            continue;
        }
        qjs::TsDiagnostic diag;
        bool has_location = false;
        bool matched = parse_parenthesized_diag(raw, diag);
        if (matched) {
            has_location = true;
        } else {
            matched = parse_flat_diag(raw, diag, has_location);
        }
        if (!matched) {
            continue;
        }
        diag.file = chunk;
        if (has_location) {
            if (diag.line == 0) {
                diag.line = 1;
            }
            if (diag.column == 0) {
                diag.column = 1;
            }
            if (diag.line <= user_line_offset) {
                /* Error inside the generated harness header. */
                diag.line = 1;
                diag.message = kimix::string("(harness) ") + redactor.redact(diag.message);
            } else {
                diag.line -= user_line_offset;
                diag.message = redactor.redact(diag.message);
            }
        } else {
            diag.line = 1;
            diag.column = 1;
            diag.message = redactor.redact(diag.message);
        }
        if (diag.is_error) {
            any_error = true;
        }
        res.diagnostics.push_back(std::move(diag));
    }

    const int exit_code = rr.exit_code.has_value() ? static_cast<int>(*rr.exit_code) : -1;
    if (exit_code == 0 && !any_error) {
        res.ok = true;
        res.summary.clear();
        return res;
    }
    res.ok = false;
    if (!any_error) {
        /* Non-zero exit (or an unexpected error status) with no parseable
         * diagnostics: synthesize a sanitized diagnostic so callers always
         * see a TYPECHECK summary (fail-closed). */
        const kimix::string message = kimix::format(
            "tsc failed without diagnostics (exit code {})", exit_code);
        res.summary = fail_summary(res, chunk, 1, 1, "TSC",
                                   redactor.redact(kimix::string_view(message.data(), message.size())));
        return res;
    }
    res.summary = qjs::format_ts_diagnostics(res, chunk);
    return res;
}

} // namespace kimix::ptc

