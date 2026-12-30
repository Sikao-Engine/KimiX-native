// Test for the TypeScript static-checking contract, suppression precheck and
// the default tsc process adapter, Phase P2.
// This test covers:
// - suppression precheck: @ts-ignore/@ts-expect-error/@ts-nocheck (case
//   insensitive, line and block comments), /// <reference>, while allowing the
//   same text inside strings, template literals and regex literals;
// - size and UTF-8 rejection and diagnostic formatting;
// - fake TsStaticChecker pipeline: valid TS stripped + executed in Sandbox,
//   diagnostics -> TYPECHECK summary, checker unavailable/timeout/cancel fail
//   closed, JS source never invokes the checker;
// - TscProcessChecker: missing executable fails closed, precheck/cancel happen
//   before spawning, real child-process round-trips against a node mock tsc
//   (ok, line mapping, flat format, header errors, temp-path redaction,
//   non-zero exit without diagnostics, timeout kill, tools declaration
//   injection), and an optional real tsc run when installed.
#include "ut/ut.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

#include <qjs/qjs_sandbox.h>
#include <qjs/qjs_status.h>
#include <qjs/qjs_ts.h>
#include <qjs/qjs_tscheck.h>

#include <ptc/ptc_tscheck_tsc.h>

using namespace boost::ut;
using namespace boost::ut::literals;

using kimix::qjs::CancelToken;
using kimix::qjs::HostCall;
using kimix::qjs::HostDispatcher;
using kimix::qjs::HostReply;
using kimix::qjs::Language;
using kimix::qjs::Result;
using kimix::qjs::RunMode;
using kimix::qjs::RunSpec;
using kimix::qjs::Sandbox;
using kimix::qjs::Status;
using kimix::qjs::TsCheckRequest;
using kimix::qjs::TsCheckResult;
using kimix::qjs::TsDiagnostic;
using kimix::qjs::TsStaticChecker;

namespace tests_unit_qjs_test_qjs_tscheck {

class NoopHostDispatcher final : public HostDispatcher {
public:
    void submit(const HostCall &) override {}
    bool wait(HostReply &, double, const CancelToken &) override { return false; }
    void cancel_in_flight() override {}
};

bool contains(kimix::string_view text, kimix::string_view needle) {
    return text.find(needle) != kimix::string_view::npos;
}

kimix::string_view sv(const kimix::string &s) {
    return kimix::string_view(s.data(), s.size());
}

kimix::string to_kstr(kimix::string_view s) {
    return kimix::string(s.data(), s.size());
}

kimix::string path_to_kstr(const std::filesystem::path &p) {
    const std::string s = p.string();
    return to_kstr(kimix::string_view(s.data(), s.size()));
}

/* ---- precheck tests ----------------------------------------------------- */

bool precheck(kimix::string_view source, const char *chunk, size_t max_bytes,
              TsCheckResult &out) {
    return kimix::qjs::precheck_typescript_source(source, chunk, max_bytes, out);
}

/* ---- fake checker / pipeline ------------------------------------------- */

class FakeChecker final : public TsStaticChecker {
public:
    TsCheckResult result;
    int calls = 0;
    kimix::string seen_source;
    kimix::string seen_chunk;
    kimix::string seen_tools;
    RunMode seen_mode = RunMode::function_body;

    TsCheckResult check(const TsCheckRequest &req) override {
        ++calls;
        seen_source.assign(req.source.data(), req.source.size());
        seen_chunk.assign(req.chunk_name.data(), req.chunk_name.size());
        seen_tools.assign(req.tools_declaration.data(), req.tools_declaration.size());
        seen_mode = req.mode;
        return result;
    }
};

struct PipelineOutcome {
    bool executed = false;
    bool ok = false;
    kimix::string summary;
    Result run;
};

PipelineOutcome run_pipeline(Language language, kimix::string_view source,
                             kimix::string_view tools_declaration, TsStaticChecker &checker) {
    PipelineOutcome out;
    if (language == Language::typescript) {
        TsCheckRequest req;
        req.mode = RunMode::function_body;
        req.source = source;
        req.chunk_name = "script.ts";
        req.tools_declaration = tools_declaration;
        const TsCheckResult checked = checker.check(req);
        if (!checked.ok || !checked.checker_available || checked.timed_out || checked.cancelled) {
            out.ok = false;
            out.summary = checked.summary;
            return out;
        }
        const kimix::qjs::TsStripResult stripped = kimix::qjs::strip_typescript(source);
        if (!stripped.ok) {
            out.ok = false;
            out.summary = stripped.error.message;
            return out;
        }
        Sandbox sandbox;
        NoopHostDispatcher dispatcher;
        RunSpec spec;
        spec.language = Language::javascript;
        spec.mode = RunMode::function_body;
        spec.source = sv(stripped.js);
        spec.chunk_name = "script.ts";
        out.run = sandbox.run(spec, dispatcher);
        out.executed = true;
        out.ok = out.run.ok();
        out.summary = out.run.message;
        return out;
    }
    Sandbox sandbox;
    NoopHostDispatcher dispatcher;
    RunSpec spec;
    spec.language = Language::javascript;
    spec.mode = RunMode::function_body;
    spec.source = source;
    spec.chunk_name = "script.js";
    out.run = sandbox.run(spec, dispatcher);
    out.executed = true;
    out.ok = out.run.ok();
    out.summary = out.run.message;
    return out;
}

/* ---- temp dir + node helpers ------------------------------------------- */

class TestTempDir {
public:
    TestTempDir() {
        std::error_code ec;
        const std::filesystem::path base = std::filesystem::temp_directory_path(ec);
        if (ec) {
            return;
        }
        const auto stamp = static_cast<unsigned long long>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        for (int attempt = 0; attempt < 64; ++attempt) {
            const std::string name = "kimix_test_tscheck_" + std::to_string(stamp) + "_" +
                                     std::to_string(attempt);
            const std::filesystem::path candidate = base / name;
            ec.clear();
            if (std::filesystem::create_directory(candidate, ec)) {
                _path = candidate;
                _ok = true;
                return;
            }
        }
    }

    ~TestTempDir() {
        if (_ok) {
            std::error_code ec;
            std::filesystem::remove_all(_path, ec);
        }
    }

    bool ok() const { return _ok; }
    const std::filesystem::path &path() const { return _path; }

private:
    std::filesystem::path _path;
    bool _ok = false;
};

bool write_text(const std::filesystem::path &path, kimix::string_view text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(out);
}

bool file_exists(const std::filesystem::path &path) {
    std::error_code ec;
    return std::filesystem::exists(path, ec);
}

std::string find_node_executable() {
    const char *path_env = std::getenv("PATH");
    if (path_env == nullptr) {
        return {};
    }
    const std::string all(path_env);
#ifdef _WIN32
    const char separator = ';';
    const char *names[] = {"node.exe", "node"};
#else
    const char separator = ':';
    const char *names[] = {"node"};
#endif
    size_t pos = 0;
    while (pos <= all.size()) {
        size_t end = pos;
        while (end < all.size() && all[end] != separator) {
            ++end;
        }
        std::string dir = all.substr(pos, end - pos);
        if (dir.size() >= 2 && dir.front() == '"' && dir.back() == '"') {
            dir = dir.substr(1, dir.size() - 2);
        }
        if (!dir.empty()) {
            for (const char *name : names) {
                std::error_code ec;
                const std::filesystem::path candidate = std::filesystem::path(dir) / name;
                if (std::filesystem::is_regular_file(candidate, ec) && !ec) {
                    return candidate.string();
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

bool set_env_var(const char *name, const char *value) {
#ifdef _WIN32
    return ::_putenv_s(name, value) == 0;
#else
    return ::setenv(name, value, 1) == 0;
#endif
}

const char *kMockTscScript = R"JS(
const fs = require('fs');
const path = require('path');
const args = process.argv.slice(2);
const harness = args[args.length - 1];
let src = '';
try {
  src = fs.readFileSync(harness, 'utf8');
} catch (e) {
  console.log('error TS1: cannot read harness');
  process.exit(2);
}
const marker = src.match(/MOCK_WRITE_MARKER:([^\r\n]+)/);
if (marker) {
  try { fs.writeFileSync(marker[1].trim(), 'ran'); } catch (e) {}
}
if (src.includes('MOCK_HANG')) {
  const end = Date.now() + 60000;
  while (Date.now() < end) {}
  process.exit(0);
}
if (src.includes('MOCK_CRASH')) {
  console.error('fatal internal crash details from mock tsc');
  process.exit(3);
}
if (src.includes('MOCK_OK')) {
  process.exit(0);
}
const lines = src.split('\n');
function findLine(m) {
  for (let i = 0; i < lines.length; i++) {
    if (lines[i].includes(m)) return i + 1;
  }
  return 1;
}
if (src.includes('MOCK_HEADER_ERR')) {
  console.log(harness + '(3,4): error TS2304: header problem');
  process.exit(1);
}
if (src.includes('MOCK_MANY_ERR')) {
  const ln = findLine('MOCK_MANY_ERR');
  console.log(harness + '(' + ln + ',1): error TS1001: first');
  console.log(harness + '(' + ln + ',2): error TS1002: second');
  console.log(harness + '(' + ln + ',3): error TS1003: third');
  process.exit(1);
}
if (src.includes('MOCK_PATH_LEAK')) {
  const ln = findLine('MOCK_PATH_LEAK');
  console.log(harness + '(' + ln + ',1): error TS2322: failed in ' + path.dirname(harness) + ' and ' + harness);
  process.exit(1);
}
if (src.includes('MOCK_FLAT_ERR')) {
  const ln = findLine('MOCK_FLAT_ERR');
  console.log(harness + ':' + ln + ':9 - error TS2304: Cannot find name \'x\'.');
  process.exit(1);
}
if (src.includes('MOCK_LINE_ERR')) {
  const ln = findLine('MOCK_LINE_ERR');
  console.log(harness + '(' + ln + ',7): error TS2322: Type \'string\' is not assignable to type \'number\'.');
  process.exit(1);
}
if (src.includes('MOCK_TOOLS_CHECK')) {
  if (!src.includes('declare const tools: { ping(): Promise<string> }')) {
    console.log('error TS1: tools declaration missing');
    process.exit(1);
  }
  process.exit(0);
}
process.exit(0);
)JS";

struct MockTscFixture {
    TestTempDir dir;
    std::filesystem::path script;
    std::filesystem::path marker;
    std::string node;

    bool setup() {
        node = find_node_executable();
        if (node.empty() || !dir.ok()) {
            return false;
        }
        script = dir.path() / "mock_tsc.js";
        marker = dir.path() / "marker.txt";
        return write_text(script, kimix::string_view(kMockTscScript));
    }

    kimix::ptc::TscCheckerConfig config() const {
        kimix::ptc::TscCheckerConfig cfg;
        cfg.node_executable = to_kstr(kimix::string_view(node.data(), node.size()));
        const kimix::string script_k = path_to_kstr(script);
        cfg.tsc_script = script_k;
        return cfg;
    }

    kimix::string marker_source_prefix() const {
        const kimix::string marker_k = path_to_kstr(marker);
        return kimix::string("// MOCK_WRITE_MARKER:") + marker_k + "\n";
    }
};

} // namespace tests_unit_qjs_test_qjs_tscheck
using namespace tests_unit_qjs_test_qjs_tscheck;

int main(int argc, char *argv[]) {
    boost::ut::detail::cfg::parse_arg_with_fallback(argc, const_cast<const char **>(argv));

    "precheck_rejects_suppression_directives"_test = [] {
        TsCheckResult out;
        expect(!precheck("// @ts-ignore\nconst x = 1;", "script.ts", 1024, out));
        expect(!out.ok);
        expect(out.checker_available);
        expect(out.diagnostics.size() == 1u);
        expect(out.diagnostics[0].line == 1u);
        expect(out.diagnostics[0].column == 4u);
        expect(out.diagnostics[0].code == "TS-SUPPRESS");
        expect(out.diagnostics[0].is_error);
        expect(out.summary ==
               "TYPECHECK: script.ts:1:4: TS-SUPPRESS: TypeScript suppression directive '@ts-ignore' is not allowed");

        expect(!precheck("/* @ts-expect-error */", "script.ts", 1024, out));
        expect(out.diagnostics.size() == 1u);
        expect(out.diagnostics[0].line == 1u);
        expect(out.diagnostics[0].column == 4u);
        expect(contains(out.summary, "@ts-expect-error"));

        expect(!precheck("// @ts-nocheck", "script.ts", 1024, out));
        expect(contains(out.summary, "@ts-nocheck"));

        expect(!precheck("//@TS-IGNORE\n", "script.ts", 1024, out));
        expect(out.diagnostics.size() == 1u);
        expect(out.diagnostics[0].column == 3u);
        expect(contains(out.summary, "TS-SUPPRESS"));

        expect(!precheck("/// <reference path=\"x.d.ts\" />", "script.ts", 1024, out));
        expect(out.diagnostics.size() == 1u);
        expect(out.diagnostics[0].code == "TS-REFERENCE");
        expect(out.diagnostics[0].line == 1u);
        expect(out.diagnostics[0].column == 5u);
        expect(contains(out.summary, "TYPECHECK: script.ts:1:5: TS-REFERENCE:"));

        expect(!precheck("const a = 1;\n/*\n * @ts-expect-error\n */\n", "script.ts", 1024, out));
        expect(out.diagnostics.size() == 1u);
        expect(out.diagnostics[0].line == 3u);
        expect(out.diagnostics[0].column == 4u);

        expect(!precheck("// @ts-ignore\n// @ts-nocheck\n", "script.ts", 1024, out));
        expect(out.diagnostics.size() == 2u);
        expect(contains(out.summary, "\nTYPECHECK: script.ts:2:4: TS-SUPPRESS:"));

        /* Chunk name is sanitized: no directory leaks. */
        expect(!precheck("// @ts-ignore\n", "C:\\secret\\dir\\script.ts", 1024, out));
        expect(out.diagnostics[0].file == "script.ts");
        expect(!contains(out.summary, "secret"));
    };

    "precheck_allows_directives_in_strings_templates_regex"_test = [] {
        TsCheckResult out;
        const char *allowed[] = {
            "const s = \"@ts-ignore\";",
            "const s = '/* @ts-expect-error */';",
            "const t = `@ts-nocheck ${\"@ts-ignore\"}`;",
            "const r = /\\/\\/ @ts-ignore/;",
            "const r = /@ts-expect-error/g;",
            "// @ts-check\nconst x = 1;",
            "/* @ts-check */\nconst x = 1;",
            "const s = `a ${ { k: \"@ts-ignore\" }.k } b`;",
            "const s = \"/// <reference path=\\\"x.d.ts\\\" />\";",
        };
        bool all_ok = true;
        for (const char *source : allowed) {
            if (!precheck(source, "script.ts", 4096, out)) {
                std::printf("precheck unexpectedly rejected: %s -- %s\n", source,
                            out.summary.c_str());
                all_ok = false;
            }
        }
        expect(all_ok);

        /* A real comment after code is still rejected; fail closed even when
         * text trails the directive name. */
        expect(!precheck("const x = 1; // @ts-ignore", "script.ts", 1024, out));
        expect(out.diagnostics.size() == 1u);
        expect(out.diagnostics[0].line == 1u);
        expect(!precheck("// @ts-ignore-extra\nconst x = 1;", "script.ts", 1024, out));
        expect(out.diagnostics.size() == 1u);
        expect(out.diagnostics[0].code == "TS-SUPPRESS");

        /* A comment inside a template expression is still a real comment. */
        expect(!precheck("const x = `${1 // @ts-ignore\n}`;", "script.ts", 1024, out));
        expect(out.diagnostics.size() == 1u);
        expect(out.diagnostics[0].code == "TS-SUPPRESS");

        /* Exactly max_source_bytes is accepted. */
        expect(precheck("const x=1;", "script.ts", 10, out));
    };

    "precheck_size_utf8_and_reset"_test = [] {
        TsCheckResult out;
        out.ok = true;
        out.checker_available = false;
        out.summary = "stale";
        TsDiagnostic stale;
        stale.code = "STALE";
        out.diagnostics.push_back(stale);
        expect(precheck("const x = 1;", "script.ts", 1024, out));
        expect(out.ok);
        expect(out.checker_available);
        expect(out.diagnostics.empty());
        expect(out.summary.empty());

        expect(!precheck("const xyz = 1;", "script.ts", 4, out));
        expect(out.diagnostics.size() == 1u);
        expect(contains(out.summary, "TYPECHECK: script.ts:1:1: TS-PRECHECK:"));
        expect(contains(out.summary, "max_source_bytes"));

        kimix::string bad = "const s = \"";
        bad.push_back(static_cast<char>(0xFF));
        bad += "\";";
        expect(!precheck(sv(bad), "script.ts", 1024, out));
        expect(contains(out.summary, "TS-PRECHECK"));
        expect(contains(out.summary, "UTF-8"));
    };

    "format_ts_diagnostics_stable"_test = [] {
        TsCheckResult res;
        TsDiagnostic d1;
        d1.file = "";
        d1.line = 0;
        d1.column = 0;
        d1.code = "TS1";
        d1.message = "first";
        res.diagnostics.push_back(d1);
        TsDiagnostic d2;
        d2.file = "C:/secret/foo.ts";
        d2.line = 2;
        d2.column = 3;
        d2.code = "";
        d2.message = "second";
        res.diagnostics.push_back(d2);
        const kimix::string text = kimix::qjs::format_ts_diagnostics(res, "C:\\x\\script.ts");
        expect(text ==
               "TYPECHECK: script.ts:1:1: TS1: first\nTYPECHECK: foo.ts:2:3: second");
        TsCheckResult empty;
        empty.summary = "TYPECHECK: kept";
        expect(kimix::qjs::format_ts_diagnostics(empty, "script.ts") == "TYPECHECK: kept");
    };

    "fake_checker_pipeline"_test = [] {
        FakeChecker checker;
        checker.result.ok = true;
        checker.result.checker_available = true;
        const kimix::string source = "const x: number = 1;\nreturn x + 1;";
        const kimix::string tools = "declare const tools: { ping(): Promise<string> };";
        const PipelineOutcome ok_out =
            run_pipeline(Language::typescript, sv(source), sv(tools), checker);
        expect(ok_out.executed);
        expect(ok_out.ok);
        expect(ok_out.run.value.d == 2.0);
        expect(checker.calls == 1);
        expect(checker.seen_source == source);
        expect(checker.seen_chunk == "script.ts");
        expect(checker.seen_tools == tools);
        expect(checker.seen_mode == RunMode::function_body);

        /* Diagnostic failure: summary rendered, source never executed. */
        FakeChecker bad;
        bad.result.ok = false;
        bad.result.checker_available = true;
        TsDiagnostic diag;
        diag.file = "script.ts";
        diag.line = 2;
        diag.column = 3;
        diag.code = "TS2322";
        diag.message = "Type 'string' is not assignable to type 'number'.";
        bad.result.diagnostics.push_back(diag);
        bad.result.summary = kimix::qjs::format_ts_diagnostics(bad.result, "script.ts");
        const PipelineOutcome bad_out =
            run_pipeline(Language::typescript, "const n: number = \"x\";\nreturn n;", {}, bad);
        expect(!bad_out.executed);
        expect(!bad_out.ok);
        expect(bad_out.summary ==
               "TYPECHECK: script.ts:2:3: TS2322: Type 'string' is not assignable to type 'number'.");

        /* Checker unavailable: fail closed, never executes. */
        FakeChecker missing;
        missing.result.ok = false;
        missing.result.checker_available = false;
        missing.result.summary = "TYPECHECK: TypeScript checker (tsc) is not available";
        const PipelineOutcome missing_out =
            run_pipeline(Language::typescript, "return 1;", {}, missing);
        expect(!missing_out.executed);
        expect(!missing_out.ok);
        expect(missing_out.summary ==
               "TYPECHECK: TypeScript checker (tsc) is not available");

        /* Timeout / cancel: fail closed, never executes. */
        FakeChecker timed_out;
        timed_out.result.ok = false;
        timed_out.result.timed_out = true;
        timed_out.result.summary = "TYPECHECK: TypeScript checker timed out";
        const PipelineOutcome to_out = run_pipeline(Language::typescript, "return 1;", {}, timed_out);
        expect(!to_out.executed);
        expect(!to_out.ok);

        FakeChecker cancelled;
        cancelled.result.ok = false;
        cancelled.result.cancelled = true;
        cancelled.result.summary = "CANCELLED: the host cancelled TypeScript checking";
        const PipelineOutcome c_out = run_pipeline(Language::typescript, "return 1;", {}, cancelled);
        expect(!c_out.executed);
        expect(!c_out.ok);

        /* JavaScript source does not invoke the checker at all. */
        FakeChecker js_checker;
        js_checker.result.ok = false; /* would fail if called */
        const PipelineOutcome js_out =
            run_pipeline(Language::javascript, "const x = 1; return x + 1;", {}, js_checker);
        expect(js_checker.calls == 0);
        expect(js_out.executed);
        expect(js_out.ok);
        expect(js_out.run.value.d == 2.0);

        /* Structural rule: qjs::Sandbox itself only executes JavaScript and
         * rejects TypeScript with Status::typecheck. */
        Sandbox sandbox;
        NoopHostDispatcher dispatcher;
        RunSpec spec;
        spec.language = Language::typescript;
        spec.mode = RunMode::script;
        spec.source = "const x: number = 1; x;";
        spec.chunk_name = "script.ts";
        const Result ts_in_sandbox = sandbox.run(spec, dispatcher);
        expect(ts_in_sandbox.status == Status::typecheck);
        expect(contains(sv(ts_in_sandbox.message), "TYPECHECK:"));
    };

    "tsc_checker_missing_executable_fails_closed"_test = [] {
        kimix::ptc::TscCheckerConfig cfg;
        cfg.tsc_executable = "C:/kimix_no_such_dir/kimix_no_such_tsc_binary_xyz";
        kimix::ptc::TscProcessChecker checker(cfg);
        TsCheckRequest req;
        req.source = "const x: number = 1;\nreturn x;";
        req.chunk_name = "script.ts";
        const TsCheckResult r = checker.check(req);
        expect(!r.ok);
        expect(!r.checker_available);
        expect(r.summary == "TYPECHECK: TypeScript checker (tsc) is not available");
        expect(r.elapsed_ms >= 0.0);
    };

    "tsc_checker_mock_roundtrip"_test = [] {
        MockTscFixture fx;
        if (!fx.setup()) {
            std::printf("skipping tsc mock roundtrip: node not available\n");
            return;
        }
        kimix::ptc::TscProcessChecker checker(fx.config());

        /* 1. success + tools declaration injection + marker proves spawn. */
        {
            const kimix::string prefix = fx.marker_source_prefix();
            const kimix::string source = prefix + "const x: number = 1;\nreturn x;\n// MOCK_OK\n";
            TsCheckRequest req;
            req.source = sv(source);
            req.chunk_name = "script.ts";
            req.tools_declaration = "declare const tools: { ping(): Promise<string> };";
            const TsCheckResult r = checker.check(req);
            expect(r.ok);
            expect(r.checker_available);
            expect(!r.timed_out);
            expect(!r.cancelled);
            expect(r.diagnostics.empty());
            expect(r.summary.empty());
            expect(file_exists(fx.marker)) << "mock tsc must actually have run";
        }
        {
            /* tools_declaration reaches the generated harness. */
            const kimix::string source =
                "const x: number = 1;\nreturn x;\n// MOCK_TOOLS_CHECK\n";
            TsCheckRequest req;
            req.source = sv(source);
            req.chunk_name = "script.ts";
            req.tools_declaration = "declare const tools: { ping(): Promise<string> };";
            const TsCheckResult r = checker.check(req);
            expect(r.ok) << r.summary.c_str();
        }

        /* 2. parenthesized diagnostic line mapping + temp-path redaction. */
        {
            const kimix::string source =
                "const a: number = 1;\nconst b: string = 12; // MOCK_LINE_ERR\nreturn a;\n";
            TsCheckRequest req;
            req.source = sv(source);
            req.chunk_name = "dir/script.ts";
            const TsCheckResult r = checker.check(req);
            expect(!r.ok);
            expect(r.checker_available);
            expect(r.diagnostics.size() == 1u);
            expect(r.diagnostics[0].file == "script.ts");
            expect(r.diagnostics[0].line == 2u);
            expect(r.diagnostics[0].column == 7u);
            expect(r.diagnostics[0].code == "TS2322");
            expect(r.diagnostics[0].is_error);
            expect(contains(sv(r.summary), "TYPECHECK: script.ts:2:7: TS2322:"));
            expect(!contains(sv(r.summary), "kimix_tsc_"));
            expect(!contains(sv(r.summary), "__kimix_ptc_harness__"));
        }

        /* 3. flat `file:line:col - error TSxxxx` format. */
        {
            const kimix::string source =
                "const a: number = 1;\nconst y = 1; // MOCK_FLAT_ERR\nreturn a;\n";
            TsCheckRequest req;
            req.source = sv(source);
            req.chunk_name = "script.ts";
            const TsCheckResult r = checker.check(req);
            expect(!r.ok);
            expect(r.diagnostics.size() == 1u);
            expect(r.diagnostics[0].line == 2u);
            expect(r.diagnostics[0].column == 9u);
            expect(r.diagnostics[0].code == "TS2304");
            expect(contains(sv(r.summary), "TYPECHECK: script.ts:2:9: TS2304:"));
        }

        /* 4. error inside the generated harness header maps to line 1 and is
         *    annotated as a harness problem. */
        {
            const kimix::string source =
                "const a: number = 1;\n// MOCK_HEADER_ERR\nreturn a;\n";
            TsCheckRequest req;
            req.source = sv(source);
            req.chunk_name = "script.ts";
            const TsCheckResult r = checker.check(req);
            expect(!r.ok);
            expect(r.diagnostics.size() == 1u);
            expect(r.diagnostics[0].line == 1u);
            expect(contains(sv(r.diagnostics[0].message), "(harness)"));
        }

        /* 5. temp paths inside messages are redacted. */
        {
            const kimix::string source =
                "const a: number = 1;\n// MOCK_PATH_LEAK\nreturn a;\n";
            TsCheckRequest req;
            req.source = sv(source);
            req.chunk_name = "script.ts";
            const TsCheckResult r = checker.check(req);
            expect(!r.ok);
            expect(r.diagnostics.size() == 1u);
            expect(!contains(sv(r.diagnostics[0].message), "kimix_tsc_"));
            expect(!contains(sv(r.diagnostics[0].message), "__kimix_ptc_harness__"));
            expect(contains(sv(r.diagnostics[0].message), "script.ts"));
            expect(!contains(sv(r.summary), "kimix_tsc_"));
        }

        /* 6. non-zero exit without parseable diagnostics: fail closed with a
         *    sanitized synthesized diagnostic. */
        {
            const kimix::string source =
                "const a: number = 1;\n// MOCK_CRASH\nreturn a;\n";
            TsCheckRequest req;
            req.source = sv(source);
            req.chunk_name = "script.ts";
            const TsCheckResult r = checker.check(req);
            expect(!r.ok);
            expect(r.checker_available);
            expect(r.diagnostics.size() == 1u);
            expect(r.diagnostics[0].code == "TSC");
            expect(contains(sv(r.summary), "TYPECHECK: script.ts:1:1: TSC:"));
            expect(contains(sv(r.summary), "exit code 3"));
            expect(!contains(sv(r.summary), "fatal internal crash"));
        }

        /* 6b. diagnostics are capped at max_diagnostics. */
        {
            const kimix::string source =
                "const a: number = 1;\n// MOCK_MANY_ERR\nreturn a;\n";
            TsCheckRequest req;
            req.source = sv(source);
            req.chunk_name = "script.ts";
            req.max_diagnostics = 1;
            const TsCheckResult r = checker.check(req);
            expect(!r.ok);
            expect(r.diagnostics.size() == 1u);
            expect(r.diagnostics[0].code == "TS1001");
            expect(r.diagnostics[0].line == 2u);
            expect(!contains(sv(r.summary), "second"));
        }

        /* 7. timeout kills the child and fails closed. */
        {
            const kimix::string source =
                "const a: number = 1;\n// MOCK_HANG\nreturn a;\n";
            TsCheckRequest req;
            req.source = sv(source);
            req.chunk_name = "script.ts";
            req.timeout_ms = 250.0;
            const TsCheckResult r = checker.check(req);
            expect(!r.ok);
            expect(r.timed_out);
            expect(!r.cancelled);
            expect(contains(sv(r.summary), "timed out"));
            expect(r.elapsed_ms < 10000.0);
        }

        /* 8. precheck rejections happen before any child process is spawned. */
        {
            std::error_code ec;
            std::filesystem::remove(fx.marker, ec);
            const kimix::string prefix = fx.marker_source_prefix();
            const kimix::string source = "// @ts-ignore\n" + prefix +
                                         "const a: number = 1;\nreturn a;\n";
            TsCheckRequest req;
            req.source = sv(source);
            req.chunk_name = "script.ts";
            const TsCheckResult r = checker.check(req);
            expect(!r.ok);
            expect(r.checker_available);
            expect(contains(sv(r.summary), "TS-SUPPRESS"));
            expect(!file_exists(fx.marker)) << "precheck must precede the tsc spawn";
        }

        /* 9. a pre-cancelled request never spawns. */
        {
            std::error_code ec;
            std::filesystem::remove(fx.marker, ec);
            const kimix::string prefix = fx.marker_source_prefix();
            const kimix::string source = prefix + "const a: number = 1;\nreturn a;\n";
            CancelToken token;
            token.cancel();
            TsCheckRequest req;
            req.source = sv(source);
            req.chunk_name = "script.ts";
            req.cancel = &token;
            const TsCheckResult r = checker.check(req);
            expect(!r.ok);
            expect(r.cancelled);
            expect(!file_exists(fx.marker)) << "cancelled check must precede the tsc spawn";
        }
    };

    "tsc_checker_env_path"_test = [] {
        MockTscFixture fx;
        if (!fx.setup()) {
            std::printf("skipping tsc env test: node not available\n");
            return;
        }
        /* Preserve an externally configured KIMIX_TSC_PATH for the optional
         * real-tsc test that runs later in this suite. */
        std::string saved_env;
        if (const char *existing = std::getenv("KIMIX_TSC_PATH"); existing != nullptr) {
            saved_env = existing;
        }
        const kimix::string script_path = path_to_kstr(fx.script);
        if (!set_env_var("KIMIX_TSC_PATH", script_path.c_str())) {
            std::printf("skipping tsc env test: cannot set KIMIX_TSC_PATH\n");
            return;
        }
        kimix::ptc::TscProcessChecker checker; /* default: env resolution */
        TsCheckRequest req;
        const char *source = "// MOCK_OK\nconst x: number = 1;\nreturn x;\n";
        req.source = source;
        req.chunk_name = "script.ts";
        const TsCheckResult r = checker.check(req);
        set_env_var("KIMIX_TSC_PATH", saved_env.c_str());
        expect(r.ok) << r.summary.c_str();
        expect(r.checker_available);
    };

    "real_tsc_unavailable_or_verified"_test = [] {
        kimix::ptc::TscProcessChecker checker;
        TsCheckRequest req;
        req.source = "const x: number = 1;\nreturn x;";
        req.chunk_name = "script.ts";
        const TsCheckResult probe = checker.check(req);
        if (!probe.checker_available) {
            std::printf("skipping real tsc test: tsc is not installed or KIMIX_TSC_PATH is unset\n");
            expect(!probe.ok);
            expect(probe.summary == "TYPECHECK: TypeScript checker (tsc) is not available");
            return;
        }
        expect(probe.ok) << probe.summary.c_str();

        std::printf("real tsc is available: running validation cases\n");
        TsCheckRequest bad;
        bad.source = "const n: number = \"x\";\nreturn n;";
        bad.chunk_name = "script.ts";
        const TsCheckResult bad_res = checker.check(bad);
        expect(!bad_res.ok);
        expect(bad_res.checker_available);
        expect(contains(sv(bad_res.summary), "TYPECHECK: script.ts:1:"));
        expect(contains(sv(bad_res.summary), "TS2322"));
        expect(!contains(sv(bad_res.summary), "kimix_tsc_"));
        expect(!contains(sv(bad_res.summary), "__kimix_ptc_harness__"));

        TsCheckRequest missing_return;
        missing_return.source = "const x: number = 1;\n";
        missing_return.chunk_name = "script.ts";
        const TsCheckResult mr = checker.check(missing_return);
        expect(!mr.ok);

        TsCheckRequest unknown_ident;
        unknown_ident.source = "return noSuchVariable;";
        unknown_ident.chunk_name = "script.ts";
        const TsCheckResult ui = checker.check(unknown_ident);
        expect(!ui.ok);
        expect(contains(sv(ui.summary), "TS2304"));

        TsCheckRequest bad_return;
        bad_return.source = "return () => 1;";
        bad_return.chunk_name = "script.ts";
        const TsCheckResult br = checker.check(bad_return);
        expect(!br.ok);

        TsCheckRequest console_req;
        console_req.source =
            "console.log(\"hi\");\nreturn { a: 1, b: [true, null] };";
        console_req.chunk_name = "script.ts";
        const TsCheckResult cr = checker.check(console_req);
        expect(cr.ok) << cr.summary.c_str();

        TsCheckRequest script_ok;
        script_ok.mode = RunMode::script;
        script_ok.source = "const x: number = 1; x;";
        script_ok.chunk_name = "script.ts";
        const TsCheckResult sok = checker.check(script_ok);
        expect(sok.ok) << sok.summary.c_str();

        TsCheckRequest script_bad;
        script_bad.mode = RunMode::script;
        script_bad.source = "const x: number = \"no\";";
        script_bad.chunk_name = "script.ts";
        const TsCheckResult sbad = checker.check(script_bad);
        expect(!sbad.ok);

        TsCheckRequest no_tools;
        no_tools.source = "const v = await tools.read();\nreturn v;";
        no_tools.chunk_name = "script.ts";
        const TsCheckResult nt = checker.check(no_tools);
        expect(!nt.ok);
        expect(contains(sv(nt.summary), "TS2304"));

        TsCheckRequest tools_req;
        tools_req.source = "const v: string = await tools.read();\nreturn v;";
        tools_req.tools_declaration =
            "declare const tools: { read(): Promise<string>; };";
        tools_req.chunk_name = "script.ts";
        const TsCheckResult tr = checker.check(tools_req);
        expect(tr.ok) << tr.summary.c_str();

        TsCheckRequest tools_bad;
        tools_bad.source = "const v = await tools.read(1);\nreturn v;";
        tools_bad.tools_declaration = "declare const tools: { read(): Promise<string>; };";
        tools_bad.chunk_name = "script.ts";
        const TsCheckResult tb = checker.check(tools_bad);
        expect(!tb.ok);
        expect(contains(sv(tb.summary), "TYPECHECK: script.ts:1:"));
    };
}
