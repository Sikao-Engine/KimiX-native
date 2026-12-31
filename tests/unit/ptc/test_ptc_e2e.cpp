// End-to-end tests for the QuickJS TypeScript/JavaScript pipeline.
// This test covers, through the REAL kimix_qjs_worker process (PtcSession):
// - JavaScript interpretation: modern ES syntax (classes/private fields/static
//   blocks, optional chaining, destructuring, generators/async generators,
//   BigInt, Map/Set, Proxy/Reflect, tagged templates, logical assignment) and
//   modern ES builtins (Object.groupBy, Map.groupBy, Set methods,
//   Promise.withResolvers, Promise.try, Array.fromAsync, toSorted, findLast,
//   iterator helpers, RegExp lookbehind/unicode sets/`d` flag, String
//   well-formed helpers);
// - JavaScript host tools: Promise.all concurrency, catchable ToolError,
//   host call accounting, console capture;
// - JavaScript modes and result boundary: function_body vs script, syntax
//   errors with line numbers, runtime errors with stack lines, timeout, and
//   the JSON-only result boundary (undefined/function -> LIMIT);
// - TypeScript erasable subset: precheck -> checker -> strip -> worker with a
//   fake approving checker, covering interfaces, type aliases (conditional,
//   mapped, template literal), generics, `as`/`satisfies`/`as const`/non-null,
//   class modifiers/implements, type predicates/asserts, `declare`, and the
//   tool declaration passed verbatim to the checker;
// - TypeScript non-erasable syntax rejected fail-closed with zero workers
//   spawned (enum/const enum/namespace/module/import/export/decorator/JSX/
//   angle assertion/abstract/parameter property/overload/dynamic import);
// - suppression directives rejected before the checker; a null checker fails
//   closed without spawning a worker;
// - real `tsc` end-to-end (skipped when tsc is unavailable on the host):
//   valid TS with `tools.*` type-checks and executes in the worker, type
//   errors (wrong assignment, wrong tool argument, wrong return type, line 2)
//   are rejected with mapped TYPECHECK diagnostics and zero workers/tool
//   calls, and JavaScript never invokes the checker.
#include "ut/ut.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include <core/platform.h>
#include <core/stl/format.h>
#include <core/stl/string.h>

#include <ptc/ptc_session.h>
#include <ptc/ptc_tool_bridge.h>
#include <ptc/ptc_tscheck_tsc.h>

#include <qjs/qjs_sandbox.h>
#include <qjs/qjs_status.h>
#include <qjs/qjs_tscheck.h>

#include <yyjson.h>

using namespace boost::ut;
using namespace boost::ut::literals;

namespace tests_unit_ptc_test_ptc_e2e {

using kimix::ptc::PtcResult;
using kimix::ptc::PtcSession;
using kimix::ptc::PtcSessionConfig;
using kimix::ptc::PtcToolEntry;
using kimix::ptc::TscProcessChecker;
using kimix::qjs::CancelToken;
using kimix::qjs::HostCall;
using kimix::qjs::HostReply;
using kimix::qjs::Language;
using kimix::qjs::Limits;
using kimix::qjs::RunMode;
using kimix::qjs::RunSpec;
using kimix::qjs::Status;
using kimix::qjs::ToolSpec;
using kimix::qjs::TsCheckRequest;
using kimix::qjs::TsCheckResult;
using kimix::qjs::TsStaticChecker;
using kimix::qjs::Value;

/* ---- small helpers ------------------------------------------------------ */

bool contains(kimix::string_view hay, kimix::string_view needle) {
    return hay.find(needle) != kimix::string_view::npos;
}

kimix::string_view sv(const kimix::string &s) {
    return kimix::string_view(s.data(), s.size());
}

kimix::string kstr(std::string_view s) {
    return kimix::string(s.data(), s.size());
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

ToolSpec make_spec(std::string_view name, std::string_view params_schema,
                   std::string_view result_schema = "", std::string_view description = "") {
    ToolSpec s;
    s.name.assign(name.data(), name.size());
    s.params_schema.assign(params_schema.data(), params_schema.size());
    s.result_schema.assign(result_schema.data(), result_schema.size());
    s.description.assign(description.data(), description.size());
    return s;
}

PtcToolEntry make_entry(const ToolSpec &spec,
                        kimix::function<HostReply(const HostCall &, const CancelToken &)> handler) {
    PtcToolEntry e;
    e.spec = spec;
    e.read_only = true;
    e.requires_approval = false;
    e.handler = std::move(handler);
    return e;
}

HostReply ok_reply(const HostCall &call, kimix::string_view json) {
    HostReply r;
    r.id = call.id;
    r.ok = true;
    r.json.assign(json.data(), json.size());
    return r;
}

HostReply error_reply(const HostCall &call, kimix::string_view code,
                      kimix::string_view message) {
    HostReply r;
    r.id = call.id;
    r.ok = false;
    r.error_code.assign(code.data(), code.size());
    r.error_message.assign(message.data(), message.size());
    return r;
}

PtcSessionConfig make_session_config() {
    PtcSessionConfig cfg;
    cfg.supervisor.worker_executable = real_worker_exe();
    cfg.supervisor.max_workers = 2;
    cfg.supervisor.idle_pool_size = 0;
    cfg.supervisor.handshake_timeout_ms = 5000.0;
    cfg.supervisor.clean_env = true;
    cfg.limits.max_js_ms = 10000.0;
    cfg.limits.max_wall_ms = 15000.0;
    cfg.limits.cancel_grace_ms = 100.0;
    return cfg;
}

RunSpec make_run_spec(Language language, RunMode mode, kimix::string_view source,
                      kimix::string_view chunk_name) {
    RunSpec spec;
    spec.language = language;
    spec.mode = mode;
    spec.source = source;
    spec.chunk_name = chunk_name;
    return spec;
}

/* ---- checkers ----------------------------------------------------------- */

/* Records every check and approves (or rejects, when configured). */
class RecordingChecker final : public TsStaticChecker {
public:
    TsCheckResult result;
    int calls = 0;
    kimix::string seen_source;
    kimix::string seen_tools;
    RunMode seen_mode = RunMode::function_body;

    void approve() {
        result = TsCheckResult{};
        result.ok = true;
        result.checker_available = true;
    }

    void reject(const char *summary) {
        result = TsCheckResult{};
        result.ok = false;
        result.checker_available = true;
        result.summary = kstr(summary);
    }

    TsCheckResult check(const TsCheckRequest &req) override {
        ++calls;
        seen_source.assign(req.source.data() != nullptr ? req.source.data() : "",
                           req.source.size());
        seen_tools.assign(
            req.tools_declaration.data() != nullptr ? req.tools_declaration.data() : "",
            req.tools_declaration.size());
        seen_mode = req.mode;
        return result;
    }
};

/* Delegates to a real checker and counts calls (JS must never reach it). */
class CountingChecker final : public TsStaticChecker {
public:
    explicit CountingChecker(TsStaticChecker *inner) : _inner(inner) {}

    std::atomic<int> calls{0};

    TsCheckResult check(const TsCheckRequest &req) override {
        calls.fetch_add(1);
        return _inner != nullptr ? _inner->check(req) : TsCheckResult{};
    }

private:
    TsStaticChecker *_inner = nullptr;
};

/* ---- tool fixtures ------------------------------------------------------ */

struct ToolRecorder {
    std::atomic<int> calls{0};
    std::mutex mutex;
    std::string last_args;

    void note(const HostCall &call) {
        calls.fetch_add(1);
        std::lock_guard<std::mutex> lock(mutex);
        last_args.assign(call.args_json.data() != nullptr ? call.args_json.data() : "",
                         call.args_json.size());
    }
};

ToolSpec make_math_spec() {
    return make_spec(
        "math.add",
        R"({"type":"object","properties":{"a":{"type":"number"},"b":{"type":"number"}},)"
        R"("required":["a","b"],"additionalProperties":false})",
        R"({"type":"object","properties":{"sum":{"type":"number"}},)"
        R"("required":["sum"],"additionalProperties":false})",
        "Add two numbers");
}

kimix::function<HostReply(const HostCall &, const CancelToken &)> make_math_handler(
    std::shared_ptr<ToolRecorder> rec) {
    return [rec](const HostCall &call, const CancelToken &) -> HostReply {
        rec->note(call);
        double a = 0.0;
        double b = 0.0;
        yyjson_doc *doc = yyjson_read(call.args_json.data(), call.args_json.size(), 0);
        if (doc != nullptr) {
            yyjson_val *root = yyjson_doc_get_root(doc);
            a = yyjson_get_num(yyjson_obj_get(root, "a"));
            b = yyjson_get_num(yyjson_obj_get(root, "b"));
            yyjson_doc_free(doc);
        }
        const double sum = a + b;
        kimix::string text;
        if (sum == static_cast<double>(static_cast<int64_t>(sum))) {
            text = kimix::format("{{\"sum\":{}}}", static_cast<int64_t>(sum));
        } else {
            text = kimix::format("{{\"sum\":{}}}", sum);
        }
        return ok_reply(call, sv(text));
    };
}

ToolSpec make_weather_spec() {
    return make_spec(
        "weather.get",
        R"({"type":"object","properties":{"city":{"type":"string"}},"required":["city"],)"
        R"("additionalProperties":false})",
        "", "Look up a city temperature");
}

kimix::function<HostReply(const HostCall &, const CancelToken &)> make_weather_handler(
    std::shared_ptr<ToolRecorder> rec) {
    return [rec](const HostCall &call, const CancelToken &) -> HostReply {
        rec->note(call);
        std::string city;
        yyjson_doc *doc = yyjson_read(call.args_json.data(), call.args_json.size(), 0);
        if (doc != nullptr) {
            yyjson_val *root = yyjson_doc_get_root(doc);
            const char *name = yyjson_get_str(yyjson_obj_get(root, "city"));
            if (name != nullptr) {
                city = name;
            }
            yyjson_doc_free(doc);
        }
        const int temp = (city == "paris") ? 21 : 12;
        const kimix::string text = kimix::format("{{\"city\":\"{}\",\"temp\":{}}}", city, temp);
        return ok_reply(call, sv(text));
    };
}

ToolSpec make_clock_spec() {
    return make_spec("clock.now", R"({"type":"object","properties":{}})",
                     R"({"type":"object","properties":{"ms":{"type":"number"}},"required":["ms"]})",
                     "Read the clock");
}

kimix::function<HostReply(const HostCall &, const CancelToken &)> make_clock_handler(
    std::shared_ptr<ToolRecorder> rec) {
    return [rec](const HostCall &call, const CancelToken &) -> HostReply {
        rec->note(call);
        return ok_reply(call, "{\"ms\":1234}");
    };
}

/* ---- JavaScript source used by the modern-ES end-to-end test ----------- */

const char *kModernJsSource = R"JS(
const label = (n) => `v${n}`;
class Counter {
  #n = 0;
  static kind = 'counter';
  static { this.built = true; }
  inc(d = 1) { this.#n += d; return this; }
  get value() { return this.#n; }
}
const c = new Counter().inc(2).inc(3);
const { a, ...rest } = { a: 1, b: 2, c: 3 };
const opt = null;
const grouped = Object.groupBy([1, 2, 3, 4], (n) => (n % 2 === 0 ? 'even' : 'odd'));
const setU = [...new Set([1, 2]).union(new Set([2, 3]))];
const sorted = [3, 1, 2].toSorted();
const wr = Promise.withResolvers();
wr.resolve('ok');
const un = await wr.promise;
function* gen() { yield 1; yield 2; }
async function* agen() { yield 'a'; yield 'b'; }
const aout = [];
for await (const v of agen()) aout.push(v);
const res = {
  at: [1, 2, 3].at(-1),
  big: (1n << 64n).toString(),
  cls: [c.value, Counter.kind, Counter.built],
  dest: [a, rest.b, rest.c],
  gen: [...gen()],
  aout,
  grouped: [grouped.even.join(','), grouped.odd.join(',')],
  hasOwn: Object.hasOwn({ k: 1 }, 'k'),
  isWF: 'ok'.isWellFormed(),
  iter: [...[1, 2].values().map((n) => n * 2)],
  json: JSON.parse(JSON.stringify({ z: [1, { y: true }] })),
  last: [1, 2, 3, 4].findLast((n) => n % 2 === 1),
  map: [...new Map([['k', 'v']]).entries()][0].join(':'),
  math: 2 ** 10,
  num: 1_000_000 + 0x1_0,
  opts: [opt?.x ?? 7, (opt?.y?.z) === undefined],
  re: /(?<=\$)\d+/.exec('$123')[0],
  setU: setU.join(','),
  sorted: sorted.join(','),
  tpl: label(3),
  unicode: /\p{L}+/u.exec('héllo')[0],
  wr: un,
};
console.log('js-e2e', c.value);
return res;
)JS";

const char *kModernJsExpected =
    "{\"aout\":[\"a\",\"b\"],\"at\":3,\"big\":\"18446744073709551616\","
    "\"cls\":[5,\"counter\",true],\"dest\":[1,2,3],\"gen\":[1,2],"
    "\"grouped\":[\"2,4\",\"1,3\"],\"hasOwn\":true,\"isWF\":true,"
    "\"iter\":[2,4],\"json\":{\"z\":[1,{\"y\":true}]},\"last\":3,\"map\":\"k:v\","
    "\"math\":1024,\"num\":1000016,\"opts\":[7,true],\"re\":\"123\","
    "\"setU\":\"1,2,3\",\"sorted\":\"1,2,3\",\"tpl\":\"v3\","
    "\"unicode\":\"héllo\",\"wr\":\"ok\"}";

/* ---- TypeScript sources ------------------------------------------------- */

const char *kErasableTsSource = R"TS(
interface Point { x: number; y: number }
type NumPair = [number, number];
type Box<T> = { readonly value: T };
type Keys = keyof Point;
type Cond<T> = T extends string ? 1 : 0;
type Tpl = `p_${string}`;
declare const hostVersion: string;

function add<T extends number>(a: T, b: T): T {
  return (a + b) as T;
}

class Accumulator implements Box<number> {
  public readonly value: number;
  private extra?: string;
  protected flag!: boolean;
  static readonly kind: string = 'acc';
  #bonus: number = 2;
  constructor(v: number) {
    this.value = v;
  }
  total(extra?: number): number {
    return this.value + this.#bonus + (extra ?? 0);
  }
}

function isPoint(v: unknown): v is Point {
  return typeof v === 'object' && v !== null && 'x' in v && 'y' in v;
}

function assertNum(v: unknown): asserts v is number {
  if (typeof v !== 'number') { throw new Error('not a number'); }
}

function resLabel(q: Point): string { return `${q.x},${q.y}`; }

const p = { x: 3, y: 4 } satisfies Point;
const pair: NumPair = [p.x!, p.y!] as const;
const acc = new Accumulator(add<number>(pair[0], pair[1]));
assertNum(acc.total());
const when = await tools.clock.now({});
const res = {
  isPt: isPoint(p),
  kind: Accumulator.kind,
  sum: acc.total(),
  label: `x=${resLabel(p)}` as const,
  tick: (when as { ms: number }).ms,
};
return res;
)TS";

const char *kErasableTsExpected =
    "{\"isPt\":true,\"kind\":\"acc\",\"label\":\"x=3,4\",\"sum\":9,\"tick\":1234}";

const char *kRealTscValidSource = R"TS(
interface Point { x: number; y: number }
type Pair<T> = [T, T];

function dist2(p: Point, q: Point): number {
  return (p.x - q.x) ** 2 + (p.y - q.y) ** 2;
}

const origin: Point = { x: 0, y: 0 };
const p: Point = { x: 3, y: 4 };
const pair: Pair<number> = [dist2(origin, p), 25];
const sum = await tools.math.add({ a: pair[0], b: pair[1] });
const label = `d2=${pair[0]}` satisfies string;
return { label, sum: sum.sum, ok: true };
)TS";

struct RejectCase {
    const char *name;
    const char *source;
    const char *fragment;
};

const RejectCase kRejectCases[] = {
    {"enum", "enum E { A, B }\nreturn { v: E.A };", "enum declarations are not supported"},
    {"const_enum", "const enum E { A = 1 }\nreturn { v: E.A };", "const enums are not supported"},
    {"namespace", "namespace N { export const x = 1; }\nreturn { v: N.x };",
     "namespace declarations are not supported"},
    {"module", "module M {}\nreturn { v: 1 };", "module declarations are not supported"},
    {"import", "import { x } from 'y';\nreturn { x };", "import declarations are not supported"},
    {"export", "export const x = 1;\nreturn { x };", "export declarations are not supported"},
    {"import_type", "import type { X } from 'y';\nreturn { v: 1 };",
     "import declarations are not supported"},
    {"decorator", "@dec class A {}\nreturn { v: 1 };", "decorators are not supported"},
    {"jsx", "const el = <div>hi</div>;\nreturn { v: el };",
     "JSX and angle-bracket type assertions are not supported"},
    {"angle_assertion", "const y = 1;\nconst x = <number>y;\nreturn { v: x };",
     "JSX and angle-bracket type assertions are not supported"},
    {"abstract_class", "abstract class A {}\nreturn { v: 1 };",
     "abstract classes are not supported"},
    {"param_property", "class A { constructor(public x: number) {} }\nreturn { v: new A(1).x };",
     "parameter properties are not supported"},
    {"overload", "function f(x: number): void;\nfunction f(x: any) {}\nf(1);\nreturn { v: 2 };",
     "overload signatures without a body are not supported"},
    {"dynamic_import", "const m = await import('y');\nreturn { v: m };", "import is not supported"},
    {"declare_module", "declare module 'x' {}\nreturn { v: 1 };",
     "module declarations are not supported"},
};

} // namespace tests_unit_ptc_test_ptc_e2e

using namespace tests_unit_ptc_test_ptc_e2e;

int main(int argc, char *argv[]) {
    boost::ut::detail::cfg::parse_arg_with_fallback(argc, const_cast<const char **>(argv));

    // =====================================================================
    // JavaScript: interpretation end-to-end through the real worker
    // =====================================================================

    "js_modern_es_through_worker_e2e"_test = [] {
        RecordingChecker poison;
        poison.reject("TYPECHECK: JavaScript must never invoke the checker");
        PtcSession session(make_session_config());
        session.set_checker(&poison);

        const RunSpec spec = make_run_spec(Language::javascript, RunMode::function_body,
                                           kModernJsSource, "e2e.js");
        const PtcResult res = session.run(spec);
        expect(res.ok()) << res.run.message.c_str();
        expect(res.status() == Status::ok);
        expect(poison.calls == 0) << "JavaScript must bypass the TypeScript checker";
        expect(res.run.value.kind == Value::Kind::json);
        expect(res.run.value.s == kModernJsExpected) << res.run.value.s.c_str();
        expect(contains(sv(res.run.output), "js-e2e 5")) << res.run.output.c_str();
        expect(res.run.stats.memory_leaked == 0u);
        expect(res.run.stats.microtasks > 0u);
        expect(session.supervisor().total_workers_spawned() == 1u);
    };

    "js_tools_promise_all_and_tool_error_e2e"_test = [] {
        auto weather_rec = std::make_shared<ToolRecorder>();
        auto math_rec = std::make_shared<ToolRecorder>();
        auto fail_rec = std::make_shared<ToolRecorder>();

        RecordingChecker poison;
        poison.reject("TYPECHECK: JavaScript must never invoke the checker");
        PtcSession session(make_session_config());
        session.set_checker(&poison);

        kimix::string err;
        expect(session.toolset().add_tool(
            make_entry(make_weather_spec(), make_weather_handler(weather_rec)), &err))
            << err.c_str();
        expect(session.toolset().add_tool(
            make_entry(make_math_spec(), make_math_handler(math_rec)), &err))
            << err.c_str();
        ToolSpec fail_spec = make_spec("svc.fail", R"({"type":"object"})");
        expect(session.toolset().add_tool(
            make_entry(fail_spec, [fail_rec](const HostCall &call, const CancelToken &) {
                fail_rec->note(call);
                return error_reply(call, "E_BOOM", "boom");
            }), &err))
            << err.c_str();

        const char *source = R"JS(
const [w1, w2] = await Promise.all([
  tools.weather.get({ city: 'paris' }),
  tools.weather.get({ city: 'tokyo' }),
]);
let caught = null;
try {
  await tools.svc.fail({});
} catch (e) {
  caught = { name: e.name, code: e.code, msg: e.message };
}
const sum = await tools.math.add({ a: w1.temp, b: w2.temp });
return { w1, w2, sum, caught };
)JS";
        const RunSpec spec = make_run_spec(Language::javascript, RunMode::function_body, source,
                                           "tools.js");
        const PtcResult res = session.run(spec);
        expect(res.ok()) << res.run.message.c_str();
        expect(poison.calls == 0);
        expect(res.run.value.kind == Value::Kind::json);
        const char *expected =
            "{\"caught\":{\"code\":\"E_BOOM\",\"msg\":\"boom\",\"name\":\"ToolError\"},"
            "\"sum\":{\"sum\":33},"
            "\"w1\":{\"city\":\"paris\",\"temp\":21},"
            "\"w2\":{\"city\":\"tokyo\",\"temp\":12}}";
        expect(res.run.value.s == expected) << res.run.value.s.c_str();
        expect(weather_rec->calls.load() == 2);
        expect(math_rec->calls.load() == 1);
        expect(fail_rec->calls.load() == 1);
        expect(res.run.stats.host_calls == 4u);
        expect(res.run.stats.memory_leaked == 0u);
    };

    "js_modes_errors_and_result_boundary_e2e"_test = [] {
        PtcSession session(make_session_config());

        /* script mode: completion value, no top-level return/await. */
        {
            const RunSpec spec = make_run_spec(Language::javascript, RunMode::script,
                                               "const n = 41; n + 1;", "script.js");
            const PtcResult res = session.run(spec);
            expect(res.ok()) << res.run.message.c_str();
            expect(res.run.value.kind == Value::Kind::number);
            expect(res.run.value.d == 42.0);
        }
        /* function_body mode: top-level await + return. */
        {
            const RunSpec spec = make_run_spec(Language::javascript, RunMode::function_body,
                                               "const n = await Promise.resolve(41);\nreturn n + 1;",
                                               "body.js");
            const PtcResult res = session.run(spec);
            expect(res.ok()) << res.run.message.c_str();
            expect(res.run.value.kind == Value::Kind::number);
            expect(res.run.value.d == 42.0);
        }
        /* console capture. */
        {
            const RunSpec spec = make_run_spec(
                Language::javascript, RunMode::function_body,
                "console.log('hello', 42);\nconsole.error('err-line');\nreturn 1;", "log.js");
            const PtcResult res = session.run(spec);
            expect(res.ok()) << res.run.message.c_str();
            expect(res.run.value.kind == Value::Kind::number);
            expect(contains(sv(res.run.output), "hello 42")) << res.run.output.c_str();
            expect(contains(sv(res.run.output), "err-line")) << res.run.output.c_str();
        }
        /* syntax error: stable prefix + chunk/line. */
        {
            const RunSpec spec = make_run_spec(Language::javascript, RunMode::function_body,
                                               "const x = ;", "e2e.js");
            const PtcResult res = session.run(spec);
            expect(!res.ok());
            expect(res.status() == Status::syntax);
            expect(contains(sv(res.run.message), "SYNTAX:")) << res.run.message.c_str();
            expect(contains(sv(res.run.message), "e2e.js:1:")) << res.run.message.c_str();
        }
        /* runtime error: stable prefix, message and stack line. */
        {
            const RunSpec spec = make_run_spec(
                Language::javascript, RunMode::function_body,
                "function inner() { throw new Error('boom'); }\ninner();", "e2e.js");
            const PtcResult res = session.run(spec);
            expect(!res.ok());
            expect(res.status() == Status::runtime);
            expect(contains(sv(res.run.message), "RUNTIME:")) << res.run.message.c_str();
            expect(contains(sv(res.run.message), "boom")) << res.run.message.c_str();
            expect(contains(sv(res.run.message), "e2e.js:2")) << res.run.message.c_str();
        }
        /* result boundary: undefined and functions never cross as JSON. */
        {
            const RunSpec spec = make_run_spec(Language::javascript, RunMode::function_body,
                                               "const x = 1;", "e2e.js");
            const PtcResult res = session.run(spec);
            expect(!res.ok());
            expect(res.status() == Status::limit);
            expect(contains(sv(res.run.message), "LIMIT:")) << res.run.message.c_str();
            expect(contains(sv(res.run.message), "undefined")) << res.run.message.c_str();
        }
        {
            const RunSpec spec = make_run_spec(Language::javascript, RunMode::function_body,
                                               "return () => 1;", "e2e.js");
            const PtcResult res = session.run(spec);
            expect(!res.ok());
            expect(res.status() == Status::limit);
            expect(contains(sv(res.run.message), "function")) << res.run.message.c_str();
        }
        /* JS-time budget: an infinite loop times out with the stable prefix. */
        {
            Limits limits = session.limits();
            limits.max_js_ms = 50.0;
            limits.max_wall_ms = 5000.0;
            const RunSpec spec = make_run_spec(Language::javascript, RunMode::function_body,
                                               "while (true) {}", "loop.js");
            const PtcResult res = session.run(spec, limits);
            expect(!res.ok());
            expect(res.status() == Status::timeout) << res.run.message.c_str();
            expect(contains(sv(res.run.message), "TIMEOUT:")) << res.run.message.c_str();
        }
    };

    // =====================================================================
    // TypeScript: erasable subset through check -> strip -> worker
    // =====================================================================

    "ts_erasable_pipeline_through_worker_e2e"_test = [] {
        auto clock_rec = std::make_shared<ToolRecorder>();
        RecordingChecker checker;
        checker.approve();

        PtcSessionConfig cfg = make_session_config();
        cfg.checker = &checker;
        PtcSession session(cfg);

        kimix::string err;
        expect(session.toolset().add_tool(
            make_entry(make_clock_spec(), make_clock_handler(clock_rec)), &err))
            << err.c_str();

        const kimix::string source = kstr(kErasableTsSource);
        const RunSpec spec =
            make_run_spec(Language::typescript, RunMode::function_body, sv(source), "script.ts");
        const PtcResult res = session.run(spec);
        expect(res.ok()) << res.run.message.c_str();
        expect(res.status() == Status::ok);
        expect(res.typechecked);
        expect(res.typecheck_diagnostics == 0u);
        expect(checker.calls == 1);
        expect(checker.seen_source == source);
        expect(checker.seen_tools == session.toolset().tools_declaration());
        expect(checker.seen_mode == RunMode::function_body);
        expect(res.run.value.kind == Value::Kind::json);
        expect(res.run.value.s == kErasableTsExpected) << res.run.value.s.c_str();
        expect(clock_rec->calls.load() == 1);
        expect(res.run.stats.host_calls == 1u);
        expect(res.run.stats.memory_leaked == 0u);
        expect(res.strip_ms >= 0.0);
        expect(session.supervisor().total_workers_spawned() == 1u);

        /* TypeScript also works in script mode (completion value). */
        const kimix::string script_src = "const x: number = 1; x + 2;";
        const RunSpec script_spec =
            make_run_spec(Language::typescript, RunMode::script, sv(script_src), "script.ts");
        const PtcResult script_res = session.run(script_spec);
        expect(script_res.ok()) << script_res.run.message.c_str();
        expect(script_res.typechecked);
        expect(checker.seen_mode == RunMode::script);
        expect(script_res.run.value.kind == Value::Kind::number);
        expect(script_res.run.value.d == 3.0);
    };

    "ts_non_erasable_rejected_without_worker_e2e"_test = [] {
        auto clock_rec = std::make_shared<ToolRecorder>();
        RecordingChecker checker;
        checker.approve();

        PtcSessionConfig cfg = make_session_config();
        cfg.checker = &checker;
        PtcSession session(cfg);

        kimix::string err;
        expect(session.toolset().add_tool(
            make_entry(make_clock_spec(), make_clock_handler(clock_rec)), &err))
            << err.c_str();

        int expected_checks = 0;
        for (const RejectCase &c : kRejectCases) {
            const kimix::string source = kstr(c.source);
            const RunSpec spec =
                make_run_spec(Language::typescript, RunMode::function_body, sv(source),
                              "script.ts");
            const PtcResult res = session.run(spec);
            expect(!res.ok()) << c.name;
            expect(res.status() == Status::typecheck) << c.name << ": " << res.run.message.c_str();
            expect(contains(sv(res.run.message), c.fragment))
                << c.name << ": " << res.run.message.c_str();
            expect(contains(sv(res.run.message), "script.ts:")) << res.run.message.c_str();
            expect(res.typechecked) << c.name
                << " (the fake static check passed; the stripper rejected the source)";
            ++expected_checks; /* the checker ran (and approved) before the stripper */
            expect(checker.calls == expected_checks) << c.name;
            expect(clock_rec->calls.load() == 0) << c.name;
            expect(session.supervisor().total_workers_spawned() == 0u) << c.name;
        }

        /* Suppression directives are rejected by the precheck, before the
         * checker is invoked and before any worker exists. */
        {
            const int calls_before = checker.calls;
            const kimix::string source = "// @ts-ignore\nconst x: number = 1;\nreturn { x };";
            const RunSpec spec =
                make_run_spec(Language::typescript, RunMode::function_body, sv(source),
                              "script.ts");
            const PtcResult res = session.run(spec);
            expect(!res.ok());
            expect(res.status() == Status::typecheck);
            expect(contains(sv(res.run.message), "TS-SUPPRESS")) << res.run.message.c_str();
            expect(checker.calls == calls_before);
            expect(session.supervisor().total_workers_spawned() == 0u);
        }

        /* A null checker fails closed with zero workers spawned. */
        {
            PtcSessionConfig null_cfg = make_session_config();
            null_cfg.checker = nullptr;
            PtcSession null_session(null_cfg);
            const kimix::string source = "const x: number = 1;\nreturn { x };";
            const RunSpec spec =
                make_run_spec(Language::typescript, RunMode::function_body, sv(source),
                              "script.ts");
            const PtcResult res = null_session.run(spec);
            expect(!res.ok());
            expect(res.status() == Status::typecheck);
            expect(contains(sv(res.run.message), "checker unavailable"))
                << res.run.message.c_str();
            expect(null_session.supervisor().total_workers_spawned() == 0u);
        }
    };

    // =====================================================================
    // TypeScript: real tsc static check + strip + worker end-to-end
    // =====================================================================

    "ts_real_tsc_compile_and_execute_e2e"_test = [] {
        TscProcessChecker real_checker;
        TsCheckRequest probe_req;
        probe_req.source = "const x: number = 1;\nreturn { x };";
        probe_req.chunk_name = "script.ts";
        const TsCheckResult probe = real_checker.check(probe_req);
        if (!probe.checker_available) {
            std::printf("skipping real tsc end-to-end test: tsc is not installed or "
                        "KIMIX_TSC_PATH is unset\n");
            return;
        }
        expect(probe.ok) << probe.summary.c_str();

        CountingChecker checker(&real_checker);
        auto math_rec = std::make_shared<ToolRecorder>();

        PtcSessionConfig cfg = make_session_config();
        cfg.checker = &checker;
        PtcSession session(cfg);
        kimix::string err;
        expect(session.toolset().add_tool(
            make_entry(make_math_spec(), make_math_handler(math_rec)), &err))
            << err.c_str();

        /* 1. A type-correct TypeScript script using tools.* type-checks against
         *    the generated declaration, is stripped and runs in the worker. */
        {
            const kimix::string source = kstr(kRealTscValidSource);
            const RunSpec spec =
                make_run_spec(Language::typescript, RunMode::function_body, sv(source),
                              "script.ts");
            const PtcResult res = session.run(spec);
            expect(res.ok()) << res.run.message.c_str();
            expect(res.typechecked);
            expect(res.typecheck_diagnostics == 0u);
            expect(checker.calls.load() == 1);
            expect(res.run.value.kind == Value::Kind::json);
            expect(res.run.value.s == "{\"label\":\"d2=25\",\"ok\":true,\"sum\":50}")
                << res.run.value.s.c_str();
            expect(math_rec->calls.load() == 1);
            expect(session.supervisor().total_workers_spawned() == 1u);
        }

        /* 1b. ES2023/ES2024 library APIs the QuickJS runtime provides are
         *     accepted by the checker (lib follows the engine, not es2022). */
        {
            TsCheckRequest es_probe;
            es_probe.source =
                "const g = Object.groupBy([1], (n) => n);\nreturn { n: (g[1] ?? []).length };";
            es_probe.chunk_name = "script.ts";
            if (real_checker.check(es_probe).ok) {
                const kimix::string source =
                    "const grouped = Object.groupBy([1, 2, 3, 4], (n: number) => "
                    "(n % 2 === 0 ? 'even' : 'odd'));\n"
                    "const sorted = [3, 1, 2].toSorted();\n"
                    "const wr = Promise.withResolvers<string>();\n"
                    "wr.resolve('ok');\n"
                    "return { even: (grouped.even ?? []).length, sorted: sorted.join(','), "
                    "s: await wr.promise };\n";
                const RunSpec spec =
                    make_run_spec(Language::typescript, RunMode::function_body, sv(source),
                                  "script.ts");
                const PtcResult res = session.run(spec);
                expect(res.ok()) << res.run.message.c_str();
                expect(res.typechecked);
                expect(res.run.value.kind == Value::Kind::json);
                expect(res.run.value.s == "{\"even\":2,\"s\":\"ok\",\"sorted\":\"1,2,3\"}")
                    << res.run.value.s.c_str();
            } else {
                std::printf(
                    "skipping ES2023/ES2024 lib alignment check: tsc lib lacks Object.groupBy\n");
            }
        }

        const uint64_t workers_after_ok = session.supervisor().total_workers_spawned();
        const int tool_calls_after_ok = math_rec->calls.load();

        /* 2. A type error is rejected with a mapped TYPECHECK diagnostic and
         *    never reaches the worker or the tools. */
        {
            const kimix::string source = "const x: number = 'no';\nreturn { x };";
            const RunSpec spec =
                make_run_spec(Language::typescript, RunMode::function_body, sv(source),
                              "script.ts");
            const PtcResult res = session.run(spec);
            expect(!res.ok());
            expect(res.status() == Status::typecheck);
            expect(contains(sv(res.run.message), "TYPECHECK: script.ts:1:"))
                << res.run.message.c_str();
            expect(contains(sv(res.run.message), "TS2322")) << res.run.message.c_str();
            expect(!contains(sv(res.run.message), "kimix_tsc_")) << res.run.message.c_str();
            expect(!contains(sv(res.run.message), "__kimix_ptc_harness__"))
                << res.run.message.c_str();
            expect(!res.typechecked);
            expect(session.supervisor().total_workers_spawned() == workers_after_ok);
            expect(math_rec->calls.load() == tool_calls_after_ok);
        }

        /* 3. A wrong tool argument type is a type error against the generated
         *    tools declaration. */
        {
            const kimix::string source =
                "const r = await tools.math.add({ a: 'three', b: 4 });\nreturn { sum: 1 };";
            const RunSpec spec =
                make_run_spec(Language::typescript, RunMode::function_body, sv(source),
                              "script.ts");
            const PtcResult res = session.run(spec);
            expect(!res.ok());
            expect(res.status() == Status::typecheck);
            expect(contains(sv(res.run.message), "TYPECHECK: script.ts:1:"))
                << res.run.message.c_str();
            expect(contains(sv(res.run.message), "TS2322")) << res.run.message.c_str();
            expect(session.supervisor().total_workers_spawned() == workers_after_ok);
            expect(math_rec->calls.load() == tool_calls_after_ok);
        }

        /* 4. A non-JsonValue return (a function) is rejected. */
        {
            const kimix::string source = "return () => 1;";
            const RunSpec spec =
                make_run_spec(Language::typescript, RunMode::function_body, sv(source),
                              "script.ts");
            const PtcResult res = session.run(spec);
            expect(!res.ok());
            expect(res.status() == Status::typecheck);
            expect(contains(sv(res.run.message), "TYPECHECK: script.ts:"))
                << res.run.message.c_str();
            expect(contains(sv(res.run.message), "TS")) << res.run.message.c_str();
            expect(session.supervisor().total_workers_spawned() == workers_after_ok);
        }

        /* 5. A diagnostic on user line 2 maps back to line 2. */
        {
            const kimix::string source =
                "const ok: number = 1;\nconst bad: string = 2;\nreturn { ok, bad };";
            const RunSpec spec =
                make_run_spec(Language::typescript, RunMode::function_body, sv(source),
                              "script.ts");
            const PtcResult res = session.run(spec);
            expect(!res.ok());
            expect(res.status() == Status::typecheck);
            expect(contains(sv(res.run.message), "TYPECHECK: script.ts:2:"))
                << res.run.message.c_str();
            expect(contains(sv(res.run.message), "TS2322")) << res.run.message.c_str();
            expect(session.supervisor().total_workers_spawned() == workers_after_ok);
        }

        /* 6. Suppression directives are rejected by the precheck: the real tsc
         *    process is never spawned. */
        {
            const int calls_before = checker.calls.load();
            const kimix::string source = "// @ts-ignore\nconst x: number = 1;\nreturn { x };";
            const RunSpec spec =
                make_run_spec(Language::typescript, RunMode::function_body, sv(source),
                              "script.ts");
            const PtcResult res = session.run(spec);
            expect(!res.ok());
            expect(res.status() == Status::typecheck);
            expect(contains(sv(res.run.message), "TS-SUPPRESS")) << res.run.message.c_str();
            expect(checker.calls.load() == calls_before);
            expect(session.supervisor().total_workers_spawned() == workers_after_ok);
        }

        /* 7. JavaScript in the same session never invokes the checker and runs
         *    in a fresh worker. */
        {
            const int calls_before = checker.calls.load();
            const kimix::string source = "return { v: 1 + 1 };";
            const RunSpec spec =
                make_run_spec(Language::javascript, RunMode::function_body, sv(source),
                              "script.js");
            const PtcResult res = session.run(spec);
            expect(res.ok()) << res.run.message.c_str();
            expect(checker.calls.load() == calls_before);
            expect(res.run.value.kind == Value::Kind::json);
            expect(res.run.value.s == "{\"v\":2}") << res.run.value.s.c_str();
            expect(session.supervisor().total_workers_spawned() == workers_after_ok + 1);
        }
    };
}
