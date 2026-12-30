// Test for Phase P6 of the QuickJS PTC runtime: security regressions, the
// tiny-cap canonical serializer fix and the env-gated benchmark.
//
// This test covers:
// - classic JS escape probes (this.constructor.constructor / function /
//   async function / generator / async generator constructors) rejected both
//   in-process (kimix::qjs::Sandbox) and in the real kimix_qjs_worker through
//   PtcSupervisor, never returning a host object or capability;
// - prototype pollution isolation: ({ }).__proto__.polluted = 123 in run 1
//   is invisible to run 2 (fresh realm per run, in-process and worker);
// - the C-level serializer bypasses hostile guest hooks: overriding
//   Object.prototype.toString or JSON.stringify with an infinite loop still
//   returns { "a": 1 } without hanging;
// - dynamic import("fs" | "os" | "std") fails / rejects (no module loader,
//   no quickjs-libc) in-process and in the worker;
// - WebAssembly / SharedArrayBuffer / Atomics / WeakRef / FinalizationRegistry
//   / process / fetch / require / Deno / Bun / setTimeout / setInterval /
//   clearTimeout / clearInterval / queueMicrotask are all undefined;
// - console.log over a getter that would loop forever completes cleanly;
// - returning an object whose getter loops forever or throws yields a sticky
//   LIMIT without ever invoking the getter;
// - catastrophic regex / ReDoS inside the worker is contained by the wall
//   deadline (timeout or fast ok, never a hang) and the supervisor stays
//   healthy afterwards;
// - worker output / errors / stderr never leak host absolute paths;
// - write_canonical_bounded tiny-cap regression: validate_strict_json and
//   canonicalize_json succeed when the canonical output fits a small
//   JsonCaps::max_bytes (e.g. 128) and fail cleanly one byte over, including
//   a nested document that exercises yyjson's per-level writer scratch space;
// - env-gated benchmark (KIMIX_QJS_BENCH=1 only): cold worker startup, spawn +
//   handshake, warm-pool run, TS strip throughput, 100 tool calls over worker
//   IPC and cancel/kill latency for an infinite JS loop.
#include "ut/ut.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <utility>

#include <core/clock.h>
#include <core/platform.h>
#include <core/stl/string.h>
#include <core/stl/vector.h>

#include <ptc/ptc_supervisor.h>
#include <qjs/qjs_protocol.h>
#include <qjs/qjs_sandbox.h>
#include <qjs/qjs_status.h>
#include <qjs/qjs_ts.h>
#include <qjs/qjs_value.h>

#include "builtin_tools/process_runner.h"

using namespace boost::ut;
using namespace boost::ut::literals;

namespace tests_unit_qjs_test_qjs_security {

using kimix::ptc::PtcSupervisor;
using kimix::ptc::SupervisorConfig;
using kimix::ptc::ToolHandler;
using kimix::qjs::CancelToken;
using kimix::qjs::HostCall;
using kimix::qjs::HostDispatcher;
using kimix::qjs::HostReply;
using kimix::qjs::Language;
using kimix::qjs::Limits;
using kimix::qjs::MessageKind;
using kimix::qjs::ProtocolMessage;
using kimix::qjs::Result;
using kimix::qjs::RunMode;
using kimix::qjs::RunSpec;
using kimix::qjs::Sandbox;
using kimix::qjs::Status;
using kimix::qjs::ToolSpec;
using kimix::qjs::TsStripOptions;
using kimix::qjs::TsStripResult;
using kimix::qjs::Value;
using kimix::qjs::kHardMaxFrameBytes;
using kimix::qjs::kProtocolVersion;
using kimix::builtin_tools::proc::framed_child;
using kimix::builtin_tools::proc::framed_child_options;

class NoopHostDispatcher final : public HostDispatcher {
public:
    void submit(const HostCall &) override {}
    bool wait(HostReply &, double, const CancelToken &) override { return false; }
    void cancel_in_flight() override {}
};

bool contains(kimix::string_view hay, kimix::string_view needle) {
    return hay.find(needle) != kimix::string_view::npos;
}

bool contains_text(const kimix::string &hay, const char *needle) {
    return hay.find(needle) != kimix::string::npos;
}

kimix::string_view sv(const kimix::string &s) {
    return kimix::string_view(s.data(), s.size());
}

double now_ms() { return kimix::Clock::now_ms(); }

Result run_js(Sandbox &sb, kimix::string_view source, RunMode mode = RunMode::function_body,
              const char *chunk = "script.js") {
    NoopHostDispatcher dispatcher;
    RunSpec spec;
    spec.language = Language::javascript;
    spec.mode = mode;
    spec.source = source;
    spec.chunk_name = chunk;
    return sb.run(spec, dispatcher);
}

kimix::string sibling_exe(kimix::string_view name) {
    const kimix::string exe = kimix::current_executable_path();
    const size_t pos = exe.find_last_of("\\/");
    kimix::string out = (pos == kimix::string::npos) ? kimix::string() : exe.substr(0, pos + 1);
    out.append(name.data(), name.size());
#ifdef KIMIX_PLATFORM_WINDOWS
    out.append(".exe");
#endif
    return out;
}

kimix::string real_worker_exe() { return sibling_exe("kimix_qjs_worker"); }

kimix::string host_directory() {
    const kimix::string exe = kimix::current_executable_path();
    const size_t pos = exe.find_last_of("\\/");
    return (pos == kimix::string::npos) ? kimix::string() : exe.substr(0, pos + 1);
}

SupervisorConfig worker_config() {
    SupervisorConfig cfg;
    cfg.worker_executable = real_worker_exe();
    cfg.max_workers = 2;
    cfg.idle_pool_size = 0;
    cfg.handshake_timeout_ms = 5000.0;
    cfg.clean_env = true;
    return cfg;
}

ToolHandler null_handler() {
    return [](const HostCall &call, const CancelToken &) -> HostReply {
        HostReply reply;
        reply.id = call.id;
        reply.ok = true;
        reply.json.assign("null");
        return reply;
    };
}

Result run_worker(PtcSupervisor &sup, kimix::string_view source,
                  RunMode mode = RunMode::function_body, const Limits &limits = Limits{},
                  const char *chunk = "script.js") {
    RunSpec spec;
    spec.language = Language::javascript;
    spec.mode = mode;
    spec.source = source;
    spec.chunk_name = chunk;
    return sup.run(spec, {}, limits, null_handler(), nullptr);
}

ToolSpec make_tool(const char *name) {
    ToolSpec spec;
    spec.name.assign(name);
    spec.params_schema.assign("{\"type\":\"object\"}");
    spec.result_schema.assign("");
    spec.description.assign("bench tool");
    return spec;
}

bool containment_failure(Status status) {
    return status == Status::runtime || status == Status::syntax || status == Status::limit;
}

/* A host-leak check: no absolute path (the test binary's directory, a drive
 * letter path or a Unix absolute prefix) may appear in text shown to a caller
 * or in a worker diagnostic. */
bool contains_host_path(const kimix::string &text, const kimix::string &host_dir) {
    const kimix::string_view view = sv(text);
    if (!host_dir.empty() && contains(view, sv(host_dir))) {
        return true;
    }
    if (contains(view, ":\\") || contains(view, ":/")) {
        return true;
    }
    if (contains(view, "/home/") || contains(view, "/Users/") || contains(view, "/tmp/") ||
        contains(view, "/var/")) {
        return true;
    }
    return false;
}

bool write_frame_to_child(framed_child &child, const ProtocolMessage &msg) {
    kimix::string json;
    kimix::vector<std::byte> frame;
    if (!kimix::qjs::encode_message(msg, json) ||
        !kimix::qjs::encode_frame(json, kHardMaxFrameBytes, frame)) {
        return false;
    }
    return child.write_all(frame.data(), frame.size(), 5000);
}

bool read_frame_from_child(framed_child &child, kimix::string &out_json, int64_t timeout_ms) {
    out_json.clear();
    const int64_t deadline = static_cast<int64_t>(now_ms()) + timeout_ms;
    std::byte header[4];
    bool eof = false;
    bool cancelled = false;
    bool timeout = false;
    if (!child.read_exact(header, 4, deadline, nullptr, eof, cancelled, timeout)) {
        return false;
    }
    size_t len = 0;
    if (!kimix::qjs::decode_frame_length(header, kHardMaxFrameBytes, len)) {
        return false;
    }
    out_json.resize(len);
    if (!child.read_exact(out_json.data(), len, deadline, nullptr, eof, cancelled, timeout)) {
        out_json.clear();
        return false;
    }
    return true;
}

bool bench_enabled() {
    const char *value = std::getenv("KIMIX_QJS_BENCH");
    return value != nullptr && value[0] != '\0' && value[0] != '0';
}

void run_benchmarks() {
    std::printf("test_qjs_security: KIMIX_QJS_BENCH=1 -- QuickJS PTC runtime benchmark\n");

    /* 1. Cold worker run: spawn + ready handshake + eval + exit/reap. */
    const int kColdRuns = 10;
    double cold_total_ms = 0.0;
    bool cold_all_ok = true;
    {
        SupervisorConfig cfg = worker_config();
        cfg.idle_pool_size = 0;
        PtcSupervisor sup(cfg);
        for (int i = 0; i < kColdRuns; ++i) {
            const double t0 = now_ms();
            const Result r = run_worker(sup, "return 1;");
            cold_total_ms += now_ms() - t0;
            if (!r.ok()) {
                cold_all_ok = false;
            }
        }
    }
    const double cold_avg_ms = cold_total_ms / static_cast<double>(kColdRuns);
    std::printf("bench cold worker run (spawn+handshake+eval+exit): %.2f ms avg over %d runs%s\n",
                cold_avg_ms, kColdRuns, cold_all_ok ? "" : " [FAILED]");

    /* 2. Spawn + ready handshake only (warm_up timing with fresh supervisors). */
    const int kWarmRuns = 10;
    double warm_up_total_ms = 0.0;
    bool warm_all_ok = true;
    for (int i = 0; i < kWarmRuns; ++i) {
        SupervisorConfig cfg = worker_config();
        cfg.idle_pool_size = 1;
        PtcSupervisor sup(cfg);
        const double t0 = now_ms();
        const bool warm_ok = sup.warm_up();
        warm_up_total_ms += now_ms() - t0;
        if (!warm_ok) {
            warm_all_ok = false;
        }
        sup.shutdown();
    }
    const double warm_up_avg_ms = warm_up_total_ms / static_cast<double>(kWarmRuns);
    std::printf("bench worker spawn + ready handshake (warm_up): %.2f ms avg over %d runs%s\n",
                warm_up_avg_ms, kWarmRuns, warm_all_ok ? "" : " [FAILED]");

    /* 3. Warm-pool run: claim the idle worker, eval, then the supervisor
     *    synchronously replenishes the pool before run() returns. */
    double warm_total_ms = 0.0;
    bool warm_run_ok = true;
    {
        SupervisorConfig cfg = worker_config();
        cfg.idle_pool_size = 1;
        PtcSupervisor sup(cfg);
        if (!sup.warm_up()) {
            warm_run_ok = false;
        }
        for (int i = 0; i < kWarmRuns; ++i) {
            const double t0 = now_ms();
            const Result r = run_worker(sup, "return 2;");
            warm_total_ms += now_ms() - t0;
            if (!r.ok()) {
                warm_run_ok = false;
            }
        }
        sup.shutdown();
    }
    const double warm_avg_ms = warm_total_ms / static_cast<double>(kWarmRuns);
    std::printf(
        "bench warm-pool run (claim idle+eval+synchronous replenish): %.2f ms avg over %d runs%s\n",
        warm_avg_ms, kWarmRuns, warm_run_ok ? "" : " [FAILED]");
    std::printf(
        "bench warm idle hit + eval + teardown (warm-pool run minus spawn+handshake): %.2f ms\n",
        warm_avg_ms - warm_up_avg_ms);

    /* 4. TypeScript strip throughput. */
    const char *const kTsSample =
        "interface Point { x: number; y: number; }\n"
        "type Pair<T> = [T, T];\n"
        "function add(a: number, b: number): number { return a + b; }\n"
        "async function main(): Promise<number> {\n"
        "  const p: Point = { x: 1, y: 2 };\n"
        "  const pair: Pair<number> = [p.x, p.y];\n"
        "  const r = await tools.ping({ value: pair[0] + pair[1] });\n"
        "  return add(r as number, 1);\n"
        "}\n"
        "return await main();\n";
    {
        TsStripOptions opts;
        opts.mode = RunMode::function_body;
        opts.chunk_name = "bench.ts";
        const kimix::string source(kTsSample);
        const TsStripResult probe = kimix::qjs::strip_typescript(kTsSample, opts);
        if (!probe.ok) {
            std::printf("bench ts strip: sample rejected: %s\n", probe.error.message.c_str());
        } else {
            const int kIterations = 200;
            const double t0 = now_ms();
            bool strip_all_ok = true;
            for (int i = 0; i < kIterations; ++i) {
                const TsStripResult r = kimix::qjs::strip_typescript(kTsSample, opts);
                if (!r.ok) {
                    strip_all_ok = false;
                }
            }
            const double dt = now_ms() - t0;
            const double per_strip = dt / static_cast<double>(kIterations);
            const double bytes_per_ms =
                (dt > 0.0) ? (static_cast<double>(source.size()) * kIterations / dt) : 0.0;
            std::printf("bench ts strip (%zu-byte sample): %.4f ms/strip, %.1f bytes/ms%s\n",
                        source.size(), per_strip, bytes_per_ms, strip_all_ok ? "" : " [FAILED]");
        }
    }

    /* 5. 100 sequential tool calls over the worker IPC pipe. */
    {
        SupervisorConfig cfg = worker_config();
        PtcSupervisor sup(cfg);
        kimix::vector<ToolSpec> tools;
        tools.push_back(make_tool("ping"));
        ToolHandler handler = [](const HostCall &call, const CancelToken &) -> HostReply {
            HostReply reply;
            reply.id = call.id;
            reply.ok = true;
            reply.json.assign("{\"value\":1}");
            return reply;
        };
        RunSpec spec;
        spec.language = Language::javascript;
        spec.mode = RunMode::function_body;
        spec.source =
            "let total = 0;\n"
            "for (let i = 0; i < 100; ++i) {\n"
            "  const r = await tools.ping({ i });\n"
            "  total += r.value;\n"
            "}\n"
            "return total;\n";
        spec.chunk_name = "bench_tools.js";
        const Limits limits;
        const double t0 = now_ms();
        const Result r = sup.run(spec, tools, limits, handler, nullptr);
        const double dt = now_ms() - t0;
        const double calls_per_sec = (dt > 0.0) ? (100.0 * 1000.0 / dt) : 0.0;
        const bool ok = r.ok() && r.stats.host_calls == 100u &&
                        r.value.kind == Value::Kind::number &&
                        std::abs(r.value.d - 100.0) < 1e-9;
        std::printf("bench 100 tool calls over worker IPC: %.2f ms total, %.1f calls/sec%s\n", dt,
                    calls_per_sec, ok ? "" : " [FAILED]");
        sup.shutdown();
    }

    /* 6. Cancel/kill latency for an infinite JS loop, reported relative to
     *    cancel_grace_ms. */
    {
        Limits limits;
        limits.cancel_grace_ms = 100.0;
        limits.max_js_ms = 60000.0;
        limits.max_wall_ms = 60000.0;
        SupervisorConfig cfg = worker_config();
        PtcSupervisor sup(cfg);
        RunSpec spec;
        spec.language = Language::javascript;
        spec.mode = RunMode::function_body;
        spec.source = "while (true) {}";
        spec.chunk_name = "bench_cancel.js";
        CancelToken cancel;
        Result result;
        std::thread runner([&] { result = sup.run(spec, {}, limits, null_handler(), &cancel); });
        for (int i = 0; i < 5000 && sup.active_workers() == 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const double cancel_at = now_ms();
        cancel.cancel();
        runner.join();
        const double elapsed_ms = now_ms() - cancel_at;
        const double past_grace_ms = elapsed_ms - limits.cancel_grace_ms;
        std::printf(
            "bench worker cancel/kill latency for infinite JS loop: %.2f ms after cancel "
            "(cancel_grace_ms=%.1f, %.2f ms past grace, status=%s)\n",
            elapsed_ms, limits.cancel_grace_ms, past_grace_ms,
            kimix::qjs::status_name(result.status));
        sup.shutdown();
    }

    /* 7. Hard-kill latency through the supervisor wall deadline: a ReDoS regex
     *    that stalls the worker past max_wall_ms is killed with kill_tree. */
    {
        Limits limits;
        limits.max_wall_ms = 500.0;
        limits.cancel_grace_ms = 100.0;
        SupervisorConfig cfg = worker_config();
        PtcSupervisor sup(cfg);
        const double t0 = now_ms();
        const Result r = run_worker(sup, R"JS(return /^(a+)+$/.test("a".repeat(30) + "!");)JS",
                                    RunMode::function_body, limits);
        const double elapsed = now_ms() - t0;
        std::printf(
            "bench worker wall-deadline hard kill (ReDoS, max_wall_ms=500): %.2f ms elapsed, "
            "%.2f ms past the deadline, status=%s\n",
            elapsed, elapsed - limits.max_wall_ms, kimix::qjs::status_name(r.status));
        sup.shutdown();
    }
}

} // namespace tests_unit_qjs_test_qjs_security
using namespace tests_unit_qjs_test_qjs_security;

int main(int argc, char *argv[]) {
    boost::ut::detail::cfg::parse_arg_with_fallback(argc, const_cast<const char **>(argv));

    /* ---- escape probes: in-process and worker -------------------------- */

    "escape_probes_rejected_in_process"_test = [] {
        const char *probes[] = {
            R"JS(return this.constructor.constructor("return process")();)JS",
            R"JS(return (function(){}).constructor("return 1")();)JS",
            R"JS(return (async function(){}).constructor("return 1")();)JS",
            R"JS(return (function*(){}).constructor("return 1")();)JS",
            R"JS(return (async function*(){}).constructor("return 1")();)JS",
        };
        Sandbox sb;
        for (const char *source : probes) {
            const Result r = run_js(sb, source);
            expect(!r.ok()) << source << " -> " << r.message.c_str();
            expect(containment_failure(r.status)) << source << " -> " << r.message.c_str();
            expect(r.value.kind == Value::Kind::null) << source;
            expect(r.stats.memory_leaked == 0) << source << " -> " << r.message.c_str();
        }
    };

    "escape_probes_rejected_in_worker"_test = [] {
        const char *probes[] = {
            R"JS(return this.constructor.constructor("return process")();)JS",
            R"JS(return (function(){}).constructor("return 1")();)JS",
            R"JS(return (async function(){}).constructor("return 1")();)JS",
            R"JS(return (function*(){}).constructor("return 1")();)JS",
            R"JS(return (async function*(){}).constructor("return 1")();)JS",
        };
        PtcSupervisor sup(worker_config());
        for (const char *source : probes) {
            const Result r = run_worker(sup, source);
            expect(!r.ok()) << source << " -> " << r.message.c_str();
            expect(containment_failure(r.status)) << source << " -> " << r.message.c_str();
            expect(contains_text(r.message, "script.js:")) << source << " -> " << r.message.c_str();
            expect(r.value.kind == Value::Kind::null) << source;
        }
        expect(sup.active_workers() == 0);
    };

    /* ---- prototype pollution isolation --------------------------------- */

    "prototype_pollution_does_not_leak_between_runs"_test = [] {
        Sandbox sb;
        const Result pollute = run_js(sb, R"JS(({}).__proto__.polluted = 123; return 1;)JS");
        expect(pollute.ok()) << pollute.message.c_str();
        const Result check = run_js(sb, R"JS(return ({}).polluted === undefined;)JS");
        expect(check.ok()) << check.message.c_str();
        expect(check.value.kind == Value::Kind::boolean && check.value.b)
            << Value::kind_name(check.value.kind);
        expect(check.stats.memory_leaked == 0);
    };

    "prototype_pollution_does_not_leak_between_workers"_test = [] {
        PtcSupervisor sup(worker_config());
        const Result pollute = run_worker(sup, R"JS(({}).__proto__.polluted = 123; return 1;)JS");
        expect(pollute.ok()) << pollute.message.c_str();
        const Result check = run_worker(sup, R"JS(return ({}).polluted === undefined;)JS");
        expect(check.ok()) << check.message.c_str();
        expect(check.value.kind == Value::Kind::boolean && check.value.b) << check.message.c_str();
        expect(sup.active_workers() == 0);
    };

    /* ---- C-level serializer bypasses guest hooks ----------------------- */

    "serializer_ignores_guest_toString_and_json_stringify"_test = [] {
        Sandbox sb;
        const Result a = run_js(
            sb, R"JS(Object.prototype.toString = () => { while (true) {} }; return { a: 1 };)JS");
        expect(a.ok()) << a.message.c_str();
        expect(a.value.kind == Value::Kind::json && a.value.s == R"({"a":1})")
            << a.value.s.c_str();
        expect(a.stats.wall_ms < 1000.0) << "toString override must not be invoked: "
                                         << a.stats.wall_ms;
        expect(a.stats.memory_leaked == 0);

        Limits limits;
        limits.max_js_ms = 2000.0;
        Sandbox sb2(limits);
        const Result b = run_js(
            sb2, R"JS(JSON.stringify = () => { while (true) {} }; return { a: 1 };)JS");
        expect(b.ok()) << b.message.c_str();
        expect(b.value.kind == Value::Kind::json && b.value.s == R"({"a":1})")
            << b.value.s.c_str();
        expect(b.stats.wall_ms < 2000.0) << "JSON.stringify override must not be invoked: "
                                         << b.stats.wall_ms;
        expect(b.stats.memory_leaked == 0);
    };

    "serializer_ignores_guest_overrides_in_worker"_test = [] {
        PtcSupervisor sup(worker_config());
        const Result a = run_worker(
            sup, R"JS(Object.prototype.toString = () => { while (true) {} }; return { a: 1 };)JS");
        expect(a.ok()) << a.message.c_str();
        expect(a.value.kind == Value::Kind::json && a.value.s == R"({"a":1})")
            << a.value.s.c_str();

        const Result b = run_worker(
            sup, R"JS(JSON.stringify = () => { while (true) {} }; return { a: 1 };)JS");
        expect(b.ok()) << b.message.c_str();
        expect(b.value.kind == Value::Kind::json && b.value.s == R"({"a":1})")
            << b.value.s.c_str();
        expect(sup.active_workers() == 0);
    };

    /* ---- dynamic import probes ----------------------------------------- */

    "dynamic_import_probes_rejected"_test = [] {
        const char *probes[] = {
            R"JS(const m = await import("fs"); return m;)JS",
            R"JS(const m = await import("os"); return m;)JS",
            R"JS(const m = await import("std"); return m;)JS",
        };
        Sandbox sb;
        for (const char *source : probes) {
            const Result r = run_js(sb, source);
            expect(!r.ok()) << source << " -> " << r.message.c_str();
            expect(containment_failure(r.status)) << source << " -> " << r.message.c_str();
            expect(r.stats.memory_leaked == 0) << source << " -> " << r.message.c_str();
        }
        PtcSupervisor sup(worker_config());
        for (const char *source : probes) {
            const Result r = run_worker(sup, source);
            expect(!r.ok()) << source << " -> " << r.message.c_str();
            expect(containment_failure(r.status)) << source << " -> " << r.message.c_str();
        }
        expect(sup.active_workers() == 0);
    };

    /* ---- dangerous globals are all undefined --------------------------- */

    "dangerous_globals_are_undefined"_test = [] {
        const char *source =
            R"JS(const names = ["WebAssembly", "SharedArrayBuffer", "Atomics", "WeakRef",
                "FinalizationRegistry", "process", "fetch", "require", "Deno", "Bun",
                "setTimeout", "setInterval", "clearTimeout", "clearInterval", "queueMicrotask"];
            const bad = [];
            for (const n of names) { if (typeof globalThis[n] !== "undefined") bad.push(n); }
            return bad.join(",");)JS";
        Sandbox sb;
        const Result a = run_js(sb, source);
        expect(a.ok()) << a.message.c_str();
        expect(a.value.kind == Value::Kind::string) << Value::kind_name(a.value.kind);
        expect(a.value.s.empty()) << a.value.s.c_str();
        expect(a.stats.memory_leaked == 0);

        PtcSupervisor sup(worker_config());
        const Result b = run_worker(sup, source);
        expect(b.ok()) << b.message.c_str();
        expect(b.value.kind == Value::Kind::string) << Value::kind_name(b.value.kind);
        expect(b.value.s.empty()) << b.value.s.c_str();
        expect(sup.active_workers() == 0);
    };

    /* ---- console.log and result getters must never run guest hooks ----- */

    "console_log_getter_does_not_hang"_test = [] {
        const char *source = R"JS(console.log({ get x() { while (true) {} } }); return 1;)JS";
        Sandbox sb;
        const Result a = run_js(sb, source);
        expect(a.ok()) << a.message.c_str();
        expect(contains_text(a.output, "[Getter]")) << a.output.c_str();
        expect(a.stats.wall_ms < 1000.0) << a.stats.wall_ms;
        expect(a.stats.memory_leaked == 0);

        PtcSupervisor sup(worker_config());
        const Result b = run_worker(sup, source);
        expect(b.ok()) << b.message.c_str();
        expect(contains_text(b.output, "[Getter]")) << b.output.c_str();
        expect(sup.active_workers() == 0);
    };

    "return_getter_never_executes"_test = [] {
        const char *hang_source = R"JS(return { get x() { while (true) {} } };)JS";
        const char *throw_source = R"JS(return { get x() { throw new Error("boom"); } };)JS";

        Sandbox sb;
        const Result a = run_js(sb, hang_source);
        expect(a.status == Status::limit) << a.message.c_str();
        expect(contains_text(a.message, "LIMIT:")) << a.message.c_str();
        expect(a.stats.wall_ms < 1000.0) << "getter must not be invoked: " << a.stats.wall_ms;
        expect(a.stats.memory_leaked == 0);

        const Result b = run_js(sb, throw_source);
        expect(b.status == Status::limit) << b.message.c_str();
        expect(contains_text(b.message, "LIMIT:")) << b.message.c_str();
        expect(!contains_text(b.message, "boom")) << b.message.c_str();
        expect(b.stats.wall_ms < 1000.0) << "getter must not be invoked: " << b.stats.wall_ms;
        expect(b.stats.memory_leaked == 0);

        PtcSupervisor sup(worker_config());
        const Result wa = run_worker(sup, hang_source);
        expect(wa.status == Status::limit) << wa.message.c_str();
        expect(contains_text(wa.message, "LIMIT:")) << wa.message.c_str();
        expect(wa.stats.wall_ms < 3000.0) << wa.stats.wall_ms;

        const Result wb = run_worker(sup, throw_source);
        expect(wb.status == Status::limit) << wb.message.c_str();
        expect(contains_text(wb.message, "LIMIT:")) << wb.message.c_str();
        expect(!contains_text(wb.message, "boom")) << wb.message.c_str();
        expect(sup.active_workers() == 0);
    };

    /* ---- ReDoS is contained by the worker wall deadline ---------------- */

    "redos_regex_contained_by_worker_wall_timeout"_test = [] {
        Limits limits;
        limits.max_wall_ms = 500.0;
        limits.cancel_grace_ms = 100.0;
        PtcSupervisor sup(worker_config());
        const double started = now_ms();
        const Result r = run_worker(sup, R"JS(return /^(a+)+$/.test("a".repeat(30) + "!");)JS",
                                    RunMode::function_body, limits);
        const double elapsed = now_ms() - started;
        const bool fast_ok =
            r.status == Status::ok && r.value.kind == Value::Kind::boolean && !r.value.b;
        expect(fast_ok || r.status == Status::timeout) << r.message.c_str();
        expect(elapsed < 3000.0) << "ReDoS probe must be contained within 3 s, took " << elapsed;
        expect(sup.active_workers() == 0);

        /* The main process and the supervisor stay healthy afterwards. */
        const Result after = run_worker(sup, R"JS(return 7;)JS");
        expect(after.ok()) << after.message.c_str();
        expect(after.value.kind == Value::Kind::number && std::abs(after.value.d - 7.0) < 1e-12)
            << after.message.c_str();
        expect(sup.active_workers() == 0);
    };

    /* ---- worker stderr / message path-leakage regression ---------------- */

    "worker_stderr_and_errors_do_not_leak_host_paths"_test = [] {
        const kimix::string worker = real_worker_exe();
        const kimix::string host_dir = host_directory();

        {
            PtcSupervisor sup(worker_config());
            const Result syntax =
                run_worker(sup, "const = ;", RunMode::function_body, Limits{},
                           "C:\\secret\\dir\\user.js");
            expect(syntax.status == Status::syntax) << syntax.message.c_str();
            expect(contains_text(syntax.message, "SYNTAX:")) << syntax.message.c_str();
            expect(!contains_host_path(syntax.message, host_dir)) << syntax.message.c_str();
            expect(!contains_text(syntax.message, "secret")) << syntax.message.c_str();

            const Result thrown = run_worker(
                sup, R"JS(function inner() { throw new Error("boom"); } inner();)JS");
            expect(thrown.status == Status::runtime) << thrown.message.c_str();
            expect(contains_text(thrown.message, "RUNTIME:")) << thrown.message.c_str();
            expect(!contains_host_path(thrown.message, host_dir)) << thrown.message.c_str();
            expect(!contains_host_path(thrown.output, host_dir)) << thrown.output.c_str();

            const Result logged =
                run_worker(sup, R"JS(console.log("hello from the worker"); return 1;)JS");
            expect(logged.ok()) << logged.message.c_str();
            expect(contains_text(logged.output, "hello from the worker")) << logged.output.c_str();
            expect(!contains_host_path(logged.output, host_dir)) << logged.output.c_str();
        }

        /* Direct worker stderr capture: the normal error path writes nothing
         * to stderr and never exposes a host path there. */
        {
            framed_child_options opts;
            opts.argv.push_back(worker);
            opts.clean_env = true;
            kimix::unique_ptr<framed_child> child;
            kimix::string err;
            expect(framed_child::spawn(opts, child, err)) << err.c_str();
            if (child != nullptr) {
                kimix::string json;
                expect(read_frame_from_child(*child, json, 5000));
                ProtocolMessage ready;
                expect(kimix::qjs::decode_message(sv(json), ready));
                expect(ready.kind == MessageKind::ready && ready.pid != 0);

                ProtocolMessage run;
                run.kind = MessageKind::run;
                run.protocol = kProtocolVersion;
                run.run_id = 1;
                run.mode = RunMode::function_body;
                run.source = R"JS(throw new Error("boom");)JS";
                run.chunk_name = "C:\\secret\\dir\\script.js";
                run.limits = Limits{};
                expect(write_frame_to_child(*child, run));

                expect(read_frame_from_child(*child, json, 5000));
                ProtocolMessage result;
                expect(kimix::qjs::decode_message(sv(json), result));
                expect(result.kind == MessageKind::result && result.status == Status::runtime);
                expect(!contains_host_path(result.message, host_dir)) << result.message.c_str();
                expect(!contains_text(result.message, "secret")) << result.message.c_str();

                int code = -1;
                expect(child->wait_exit(3000, code));
                unsigned char probe = 0;
                size_t got = 0;
                bool eof = false;
                bool ioerr = false;
                (void)child->read_available(&probe, 1, 30, got, eof, ioerr);
                const kimix::string stderr_snapshot = child->stderr_snapshot();
                expect(!contains_host_path(stderr_snapshot, host_dir))
                    << stderr_snapshot.c_str();
                expect(!contains_text(stderr_snapshot, "secret")) << stderr_snapshot.c_str();
            }
        }
    };

    /* ---- tiny-cap write_canonical_bounded regression -------------------- */

    "tiny_cap_strict_json_and_canonical_bounded"_test = [] {
        using kimix::qjs::detail::JsonCaps;
        using kimix::qjs::detail::canonicalize_json;
        using kimix::qjs::detail::validate_strict_json;

        /* 128-byte cap: {"text":" + 117 'a' + "} = exactly 128 bytes. */
        kimix::string exact_text("{\"text\":\"");
        exact_text.append(117, 'a');
        exact_text.append("\"}");
        expect(exact_text.size() == 128u);

        JsonCaps caps;
        caps.max_bytes = 128;
        kimix::string detail;
        expect(validate_strict_json(sv(exact_text), caps, &detail)) << detail.c_str();
        kimix::string out;
        expect(canonicalize_json(sv(exact_text), caps, out, &detail)) << detail.c_str();
        expect(out == exact_text) << out.size();

        /* 80-char string well inside the 128-byte cap (P5 tiny-cap quirk:
         * the old growth loop stepped from 112 straight past 129). */
        kimix::string fit_text("{\"text\":\"");
        fit_text.append(80, 'b');
        fit_text.append("\"}");
        expect(canonicalize_json(sv(fit_text), caps, out, &detail)) << detail.c_str();
        expect(out == fit_text) << out.c_str();

        /* One byte over the cap fails cleanly with an empty out. */
        kimix::string over("{\"text\":\"");
        over.append(118, 'a');
        over.append("\"}");
        expect(over.size() == 129u);
        expect(!canonicalize_json(sv(over), caps, out, &detail));
        expect(out.empty());
        expect(contains_text(detail, "128-byte result cap")) << detail.c_str();
        expect(!validate_strict_json(sv(over), caps, &detail));
        expect(!detail.empty());

        /* Nested document near a tiny cap exercises yyjson's per-level writer
         * context scratch (the exact output size must succeed, one byte less
         * must fail). */
        JsonCaps wide;
        wide.max_bytes = 256;
        const char *nested = R"({"b":{"c":[1,2,{"d":3}]},"a":0})";
        expect(canonicalize_json(nested, wide, out, &detail)) << detail.c_str();
        const kimix::string canonical = out;
        expect(canonical == R"({"a":0,"b":{"c":[1,2,{"d":3}]}})") << canonical.c_str();

        JsonCaps exact_caps;
        exact_caps.max_bytes = canonical.size();
        expect(canonicalize_json(nested, exact_caps, out, &detail)) << detail.c_str();
        expect(out == canonical) << out.c_str();

        JsonCaps short_caps;
        short_caps.max_bytes = canonical.size() - 1;
        expect(!canonicalize_json(nested, short_caps, out, &detail));
        expect(out.empty());
        expect(!detail.empty());
    };

    /* ---- env-gated benchmark ------------------------------------------- */

    if (bench_enabled()) {
        "bench_quickjs_ptc_runtime"_test = [] { run_benchmarks(); };
    } else {
        std::printf("test_qjs_security: set KIMIX_QJS_BENCH=1 to run the QuickJS benchmark\n");
    }
}
