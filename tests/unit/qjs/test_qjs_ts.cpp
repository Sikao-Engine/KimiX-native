// Test for the erasable TypeScript stripper (src/qjs/qjs_ts.*), Phase P2.
// This test covers:
// - supported erasable TypeScript constructs (annotations, interfaces, type
//   aliases, declare statements, generics, as/satisfies, non-null !, optional
//   ?, class modifiers/implements, this: parameters, type predicates);
// - explicitly rejected constructs (enum/const enum, namespace, module,
//   parameter properties, decorators, JSX, angle-bracket assertions, bodyless
//   overloads, abstract classes/members, import/export incl. type and =);
// - tricky lexer cases: strings/templates (nested ${} with casts), comments,
//   regex literals vs division, CRLF, Unicode, exact line/column errors;
// - contextual keywords as property names;
// - output invariants (byte length <= source, identical \r/\n counts);
// - oversized input, invalid UTF-8, syntax errors;
// - script vs function_body modes and end-to-end execution through
//   qjs::Sandbox after stripping.
#include "ut/ut.hpp"

#include <cstdint>
#include <cstdio>

#include <qjs/qjs_sandbox.h>
#include <qjs/qjs_status.h>
#include <qjs/qjs_ts.h>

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
using kimix::qjs::TsStripOptions;
using kimix::qjs::TsStripResult;

namespace tests_unit_qjs_test_qjs_ts {

class NoopHostDispatcher final : public HostDispatcher {
public:
    void submit(const HostCall &) override {}
    bool wait(HostReply &, double, const CancelToken &) override { return false; }
    void cancel_in_flight() override {}
};

TsStripResult strip(kimix::string_view source, RunMode mode = RunMode::function_body,
                    const char *chunk = "script.ts") {
    TsStripOptions opts;
    opts.mode = mode;
    opts.chunk_name = chunk;
    return kimix::qjs::strip_typescript(source, opts);
}

TsStripResult strip_limited(kimix::string_view source, size_t max_bytes) {
    TsStripOptions opts;
    opts.max_source_bytes = max_bytes;
    return kimix::qjs::strip_typescript(source, opts);
}

bool contains(kimix::string_view text, kimix::string_view needle) {
    return text.find(needle) != kimix::string_view::npos;
}

size_t count_char(kimix::string_view text, char c) {
    size_t n = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == c) {
            ++n;
        }
    }
    return n;
}

bool invariants_hold(kimix::string_view source, const TsStripResult &r) {
    if (!r.ok) {
        return false;
    }
    if (r.js.size() > source.size()) {
        return false;
    }
    return count_char(r.js, '\n') == count_char(source, '\n') &&
           count_char(r.js, '\r') == count_char(source, '\r');
}

Result run_js(kimix::string_view js, RunMode mode, const char *chunk = "script.js") {
    Sandbox sandbox;
    NoopHostDispatcher dispatcher;
    RunSpec spec;
    spec.language = Language::javascript;
    spec.mode = mode;
    spec.source = js;
    spec.chunk_name = chunk;
    return sandbox.run(spec, dispatcher);
}

/* Strip in function_body mode and execute the JS through qjs::Sandbox. */
Result strip_and_run(kimix::string_view source) {
    const TsStripResult stripped = strip(source, RunMode::function_body);
    if (!stripped.ok) {
        Result r;
        r.status = stripped.error.status;
        r.message = stripped.error.message;
        std::printf("strip failed in strip_and_run: %s\n", r.message.c_str());
        return r;
    }
    Result r = run_js(stripped.js, RunMode::function_body);
    if (!r.ok()) {
        std::printf("run failed in strip_and_run: %s\nJS:\n%s\n", r.message.c_str(), stripped.js.c_str());
    }
    return r;
}

/* Assert the stripper accepted `source` with invariants, optionally returning
 * the result for further assertions. */
bool accepted(kimix::string_view source, RunMode mode = RunMode::function_body) {
    const TsStripResult r = strip(source, mode);
    if (!r.ok) {
        std::printf("expected accept but rejected: %s\n", r.error.message.c_str());
        return false;
    }
    if (!invariants_hold(source, r)) {
        std::printf("invariants violated for accepted source\n");
        return false;
    }
    return true;
}

/* Assert rejection with the expected status and a message substring. */
bool rejected(kimix::string_view source, Status expected_status, kimix::string_view needle) {
    const TsStripResult r = strip(source, RunMode::function_body);
    if (r.ok) {
        std::printf("expected reject but accepted source\n");
        return false;
    }
    if (r.error.status != expected_status) {
        std::printf("wrong status for reject: %s\n", r.error.message.c_str());
        return false;
    }
    if (!contains(r.error.message, needle)) {
        std::printf("missing '%s' in: %s\n", kimix::string(needle).c_str(),
                    r.error.message.c_str());
        return false;
    }
    if (r.error.line == 0 || r.error.column == 0) {
        std::printf("missing line/column in: %s\n", r.error.message.c_str());
        return false;
    }
    return true;
}

} // namespace tests_unit_qjs_test_qjs_ts
using namespace tests_unit_qjs_test_qjs_ts;

int main(int argc, char *argv[]) {
    boost::ut::detail::cfg::parse_arg_with_fallback(argc, const_cast<const char **>(argv));

    "stripper_basic_annotations"_test = [] {
        const TsStripResult r1 = strip("let x: number = 1;");
        expect(r1.ok);
        expect(invariants_hold("let x: number = 1;", r1));
        expect(!contains(r1.js, ": number"));
        expect(contains(r1.js, "let x"));
        expect(contains(r1.js, "= 1;"));

        const char *src2 = "const a: { b: string } = { b: \"hi\" };";
        const TsStripResult r2 = strip(src2);
        expect(r2.ok);
        expect(invariants_hold(src2, r2));
        expect(!contains(r2.js, "string"));

        const char *src3 =
            "function f<T>(a: T, b?: string): Promise<T> { return a; }";
        const TsStripResult r3 = strip(src3);
        expect(r3.ok);
        expect(invariants_hold(src3, r3));
        expect(!contains(r3.js, "<T>"));
        expect(!contains(r3.js, "Promise"));
        expect(!contains(r3.js, "?:"));
        expect(contains(r3.js, "function f"));
        expect(contains(r3.js, "return a;"));

        const Result run = strip_and_run("const x: number = 2; return x * 3;");
        expect(run.ok());
        expect(run.value.kind == kimix::qjs::Value::Kind::number);
        expect(run.value.d == 6.0);
    };

    "stripper_interfaces_and_type_aliases"_test = [] {
        const char *src = R"TS(
interface Base<T> { id: T; readonly name?: string; }
interface Foo<T extends Base<string>> extends Base<string>, Iterable<T> {
  (x: number): string;
  new (x: T): Foo<T>;
  [key: string]: unknown;
  method<U>(a: U, ...rest: T[]): Promise<U>;
  readonly prop: T;
  [Symbol.iterator](): Iterator<T>;
}
type Mapped<T> = { readonly [K in keyof T as `get${string & K}`]?: T[K] };
type U = string | number | "lit" | 1 | -2 | true | null;
type I = A & B;
type Tup = [a: number, b?: string, ...rest: boolean[]];
type Obj = { a: number; readonly b?: string; method(x: number): void; [k: string]: unknown };
type Fn = (x: number, y?: string) => Promise<void>;
type FnG = <T extends object>(x: T) => T;
type Cond<T> = T extends string ? "s" : T extends infer U extends number ? U : never;
type Q = typeof globalThis;
type K = keyof { a: 1; b: 2 };
type Idx = A["key"];
type TL = `prefix-${string}-${number}`;
type Read = readonly string[];
type Ctor = new (x: number) => object;
const v: number = 1;
)TS";
        expect(accepted(src));
        const TsStripResult r = strip(src);
        expect(r.ok);
        expect(!contains(r.js, "interface"));
        expect(!contains(r.js, "type Mapped"));
        expect(contains(r.js, "const v"));

        const Result run = strip_and_run(
            "interface X { a: number }\ntype Y = X;\nconst v: Y = { a: 1 };\nreturn v.a;");
        expect(run.ok());
        expect(run.value.d == 1.0);

        /* Removing a type/interface declaration must not let ASI merge the
         * previous and next statements. */
        const char *asi_src = "const a = 1\ntype X = number\n(2)";
        const TsStripResult asi = strip(asi_src, RunMode::script);
        expect(asi.ok);
        expect(invariants_hold(asi_src, asi));
        const Result asi_run = run_js(asi.js, RunMode::script);
        expect(asi_run.ok());
        expect(asi_run.value.d == 2.0);

        const Result run2 = strip_and_run(
            "const a = 1\ntype X = number;\nconst b = 2;\nreturn a + b;");
        expect(run2.ok());
        expect(run2.value.d == 3.0);
    };

    "stripper_declare_statements"_test = [] {
        const char *src = R"TS(
declare const x: number;
declare let y: string, z: boolean;
declare function f<T>(a: T): T;
declare interface I { a: number }
declare type Alias = string | number;
declare class C<T> extends Base<T> implements I {
  readonly p: number;
  constructor(x: number);
  m<U>(u: U): Promise<U>;
}
const r: number = 1;
return r;
)TS";
        const TsStripResult r = strip(src);
        expect(r.ok);
        expect(invariants_hold(src, r));
        expect(!contains(r.js, "declare"));
        const Result run = strip_and_run(src);
        expect(run.ok());
        expect(run.value.d == 1.0);
    };

    "stripper_generics_calls_and_assertions"_test = [] {
        const char *comparisons = "const ok = a < b && c > d;";
        const TsStripResult rc = strip(comparisons);
        expect(rc.ok);
        expect(rc.js == comparisons);

        expect(accepted("const x: Array<Array<number>>=[];"));
        expect(accepted("foo<string>(x); new Map<string, Array<Record<string, number>>>();"));
        expect(accepted("obj.method<T>(1); a?.b<T>(x);"));
        expect(accepted("const id = <T>(x: T): T => x;"));
        expect(accepted("const id = async <T>(x: T): Promise<T> => x;"));
        expect(accepted("const f = async (a: number): Promise<number> => { return a; };"));
        expect(accepted("const f = (a: number, b: string): number => a + b.length;"));
        expect(accepted("const f = x => x;"));
        expect(accepted("const v = x as string as unknown as number;"));
        expect(accepted("const v = x as const;"));
        expect(accepted("const v = x satisfies Config;"));
        expect(accepted("const y = a!.b![0]!();"));

        const Result run = strip_and_run(R"TS(
function id<T>(x: T): T { return x; }
const m = new Map<string, number>();
m.set("a", id<number>(41));
const cfg = { a: 1 } as const;
const ok = { a: 1 } satisfies { a: number };
return m.get("a")! + cfg.a + ok.a - 2;
)TS");
        expect(run.ok());
        expect(run.value.d == 41.0);
    };

    "stripper_classes"_test = [] {
        const char *src = R"TS(
interface I { m(): void; }
interface J<T> { v: T; }
class Base<T> {
  static count: number = 0;
  public x: number = 1;
  private y?: string;
  protected readonly z!: number;
  override m(a: number): void {}
  get value(): number { return this.x; }
  set value(v: number) { this.x = v; }
  method<U>(u: U): U { return u; }
}
class Derived<T> extends Base<T> implements I, J<T> {
  v!: T;
  public constructor() { super(); }
  m(a: number): void {}
}
function withThis(this: { x: number }, a: number): number { return this.x + a; }
)TS";
        expect(accepted(src));
        const TsStripResult r = strip(src);
        expect(r.ok);
        expect(!contains(r.js, "public"));
        expect(!contains(r.js, "private"));
        expect(!contains(r.js, "protected"));
        expect(!contains(r.js, "readonly"));
        expect(!contains(r.js, "override"));
        expect(!contains(r.js, "implements"));
        expect(contains(r.js, "static count"));
        expect(contains(r.js, "get value"));
        expect(contains(r.js, "set value"));

        const Result run = strip_and_run(R"TS(
class Counter {
  public value: number = 5;
  private label?: string;
  get double(): number { return this.value * 2; }
}
function add(this: { value: number }, a: number): number { return this.value + a; }
const c = new Counter();
return add.call(c, c.double);
)TS");
        expect(run.ok());
        expect(run.value.d == 15.0);
    };

    "stripper_contextual_keywords_as_property_names"_test = [] {
        const char *src = R"TS(
const o = { type: 1, enum: 2, import: 3, export: 4, namespace: 5, declare: 6,
            as: 7, satisfies: 8, abstract: 9, readonly: 10, public: 11,
            private: 12, protected: 13, override: 14, interface: 15,
            implements: 16, module: 17 };
const v = o.type + o.enum + o.import + o.export + o.namespace + o.declare +
          o.as + o.satisfies + o.abstract + o.readonly + o.public + o.private +
          o.protected + o.override + o.interface + o.implements + o.module;
return v;
)TS";
        const Result run = strip_and_run(src);
        expect(run.ok());
        expect(run.value.d == 153.0);

        const char *cls = R"TS(
class K {
  type = 1;
  enum = 2;
  as = 3;
  abstract = 4;
  readonly = 5;
  public = 6;
  get() { return 1; }
  async() { return 2; }
}
const k = new K();
return k.type + k.enum + k.as + k.abstract + k.readonly + k.public + k.get() + k.async();
)TS";
        const Result run_cls = strip_and_run(cls);
        expect(run_cls.ok());
        expect(run_cls.value.d == 24.0);

        expect(accepted("namespace = 1;"));
        expect(accepted("type = 1; declare = 2; interface = 3;"));
    };

    "stripper_rejected_constructs"_test = [] {
        expect(rejected("enum Color { Red, Green }", Status::typecheck, "enum"));
        expect(rejected("const enum E { A }", Status::typecheck, "enum"));
        expect(rejected("namespace Foo { const x = 1; }", Status::typecheck, "namespace"));
        expect(rejected("module Foo { const x = 1; }", Status::typecheck, "module"));
        expect(rejected("declare namespace N {}", Status::typecheck, "namespace"));
        expect(rejected("declare module \"m\" {}", Status::typecheck, "module"));
        expect(rejected("declare enum E { A }", Status::typecheck, "enum"));
        expect(rejected("declare abstract class A {}", Status::typecheck, "abstract"));
        expect(rejected("class A { constructor(public x: number) {} }", Status::typecheck,
                        "parameter properties"));
        expect(rejected("class A { constructor(private readonly x: number) {} }",
                        Status::typecheck, "parameter properties"));
        expect(rejected("@sealed class A {}", Status::typecheck, "decorators"));
        expect(rejected("class A { @dec m() {} }", Status::typecheck, "decorators"));
        expect(rejected("const el = <div className=\"x\">hi</div>;", Status::typecheck, "JSX"));
        expect(rejected("const v = <number>x;", Status::typecheck, "angle-bracket"));
        expect(rejected("function f(x: number): void;", Status::typecheck, "overload"));
        expect(rejected("class A { m(): void; }", Status::typecheck, "overload"));
        expect(rejected("abstract class A { m(): void {} }", Status::typecheck, "abstract"));
        expect(rejected("class A { abstract m(): void; }", Status::typecheck, "abstract"));
        expect(rejected("import x from \"y\";", Status::typecheck, "import"));
        expect(rejected("import type { X } from \"y\";", Status::typecheck, "import"));
        expect(rejected("import x = require(\"y\");", Status::typecheck, "import"));
        expect(rejected("export const x = 1;", Status::typecheck, "export"));
        expect(rejected("export type X = number;", Status::typecheck, "export"));
        expect(rejected("export = foo;", Status::typecheck, "export"));
        expect(rejected("const p = import(\"./x\");", Status::typecheck, "import"));
        expect(rejected("type X = import(\"./x\").Y;", Status::typecheck, "import"));

        /* Exact line/column on a multiline rejection. */
        const TsStripResult r = strip("const a = 1;\nconst b = 2;\nenum E { A }\n");
        expect(!r.ok);
        expect(r.error.status == Status::typecheck);
        expect(r.error.line == 3u);
        expect(r.error.column == 1u);
        expect(contains(r.error.message, "TYPE: script.ts:3:1:"));
    };

    "stripper_tricky_lexer"_test = [] {
        const char *strings_src =
            "const s: string = \"let x: number = 1; @ts-ignore\";\n"
            "const u: string = 'interface X { a: number }';\n"
            "return s.length + u.length;";
        const Result run = strip_and_run(strings_src);
        expect(run.ok());
        expect(run.value.d == 54.0);

        const char *tpl_src = R"TS(
const t: string = `a${ { k: 1 as number }.k }b${`inner ${2 as number}`}`;
return t;
)TS";
        const Result tpl_run = strip_and_run(tpl_src);
        expect(tpl_run.ok());
        expect(tpl_run.value.kind == kimix::qjs::Value::Kind::string);
        expect(tpl_run.value.s == "a1binner 2");

        const char *comment_src = R"TS(
// type Fake = number; @ts-ignore is fine for the stripper
/* interface Nope { x: number } */
const x: number = 1; // trailing: string
return x;
)TS";
        const TsStripResult cr = strip(comment_src);
        expect(cr.ok);
        expect(contains(cr.js, "// type Fake = number; @ts-ignore is fine for the stripper"));
        expect(contains(cr.js, "/* interface Nope { x: number } */"));
        const Result cr_run = run_js(cr.js, RunMode::function_body);
        expect(cr_run.ok());
        expect(cr_run.value.d == 1.0);

        const char *regex_src = R"TS(
const a = 12, b = 4;
const q = a / b;
const r = /foo: bar\d+/g;
const r2 = /a\/\/b/;
const ok = r.test("foo: bar123");
return q + (ok ? 1 : 0) + (r2.test("a//b") ? 1 : 0);
)TS";
        const Result rr = strip_and_run(regex_src);
        expect(rr.ok());
        expect(rr.value.d == 5.0);

        /* CRLF line endings: invariants and exact line numbers. */
        const kimix::string crlf =
            "const a: number = 1;\r\ninterface I { x: number }\r\nenum E { A }\r\n";
        TsStripResult crlf_bad = strip(crlf);
        expect(!crlf_bad.ok);
        expect(crlf_bad.error.line == 3u);
        expect(crlf_bad.error.column == 1u);
        const kimix::string crlf_ok =
            "const a: number = 1;\r\ninterface I { x: number }\r\nreturn a;\r\n";
        const TsStripResult crlf_res = strip(crlf_ok);
        expect(crlf_res.ok);
        expect(invariants_hold(crlf_ok, crlf_res));
        expect(count_char(crlf_res.js, '\r') == 3u);
        expect(count_char(crlf_res.js, '\n') == 3u);
        const Result crlf_run = run_js(crlf_res.js, RunMode::function_body);
        expect(crlf_run.ok());
        expect(crlf_run.value.d == 1.0);

        /* Unicode strings / identifiers and errors after multibyte text. */
        const char *unicode_src = "const 名前: string = \"日本語\";\nreturn 名前.length;";
        const Result ur = strip_and_run(unicode_src);
        expect(ur.ok());
        expect(ur.value.d == 3.0);

        const kimix::string uni_bad =
            "const s = \"日本語\"; enum E { A }\n";
        const TsStripResult ub = strip(uni_bad);
        expect(!ub.ok);
        expect(ub.error.line == 1u);
        /* `const s = "` (11) + 3 code points + `"; ` (3) + 1 = column 18. */
        expect(ub.error.column == 18u);
    };

    "stripper_limits_utf8_and_syntax_errors"_test = [] {
        const TsStripResult over = strip_limited("const xyz = 1;", 4);
        expect(!over.ok);
        expect(over.error.status == Status::limit);
        expect(contains(over.error.message, "LIMIT:"));
        expect(contains(over.error.message, "max_source_bytes"));

        kimix::string bad_utf8 = "const s = \"";
        bad_utf8.push_back(static_cast<char>(0xFF));
        bad_utf8 += "\";";
        const TsStripResult utf = strip(bad_utf8);
        expect(!utf.ok);
        expect(utf.error.status == Status::syntax);
        expect(contains(utf.error.message, "UTF-8"));

        const TsStripResult unterminated = strip("const s = \"abc;\nconst t = 1;");
        expect(!unterminated.ok);
        expect(unterminated.error.status == Status::syntax);
        expect(unterminated.error.line == 1u);

        const TsStripResult block = strip("/* unterminated");
        expect(!block.ok);
        expect(block.error.status == Status::syntax);
        expect(contains(block.error.message, "block comment"));

        const TsStripResult template_err = strip("const s = `abc ${1");
        expect(!template_err.ok);
        expect(template_err.error.status == Status::syntax);
    };

    "stripper_modes_and_js_constructs"_test = [] {
        /* script mode: completion value, no top-level return/await. */
        const TsStripResult script = strip("const x: number = 1; x;", RunMode::script);
        expect(script.ok);
        const Result sr = run_js(script.js, RunMode::script);
        expect(sr.ok());
        expect(sr.value.d == 1.0);

        {
            const TsStripResult r = strip("return 1;", RunMode::script);
            expect(!r.ok);
            expect(r.error.status == Status::syntax);
            expect(contains(r.error.message, "return"));
        }
        {
            const TsStripResult r = strip("await foo();", RunMode::script);
            expect(!r.ok);
        }

        /* function_body: top-level await and return. */
        const Result fb = strip_and_run("const x: number = await Promise.resolve(3); return x;");
        expect(fb.ok());
        expect(fb.value.d == 3.0);

        /* Other JavaScript constructs that must pass through unrejected. */
        const char *js_src = R"TS(
const { a, b: c = 2 }: { a: number; b: number } = { a: 1, b: 3 };
const [p, q]: [number, string] = [4, "x"];
let sum: number = a + c + p;
for (let i: number = 0; i < 3; i++) { sum += 1; }
for (const item of [1, 2]) { sum += item; }
for (const k in { z: 1 }) { sum += 1; }
switch (sum) { case 16: sum += 0; break; default: sum += 0; }
try { throw new Error("x"); } catch (e: unknown) { sum += 0; }
const g = (x: number): number => x + 1;
const h = async (x: number): Promise<number> => x * 2;
const obj = { m<T>(v: T): T { return v; }, get v(): number { return 1; } };
sum += g(1) + (await h(1)) + obj.m<number>(0) + obj.v;
const maybe: { x?: number } | null = null;
sum += maybe?.x ?? 0;
return sum;
)TS";
        const Result js_run = strip_and_run(js_src);
        expect(js_run.ok());
        /* 1+3+4 = 8; +3 = 11; +3 (for-of) = 14; +1 (for-in) = 15;
         * +0 switch; +0 catch; +g(1)=2 -> 17; +h(1)=2 -> 19;
         * +obj.m=0; +obj.v=1 -> 20; +0 -> 20. */
        expect(js_run.value.d == 20.0);
    };

    "stripper_type_predicates_and_this_params"_test = [] {
        expect(accepted("function isString(x: unknown): x is string { return typeof x === \"string\"; }"));
        expect(accepted("function assertNumber(x: unknown): asserts x is number { if (typeof x !== \"number\") throw new Error(); }"));
        expect(accepted("function assertDefined(x: unknown): asserts x { if (x == null) throw new Error(); }"));
        const Result r = strip_and_run(R"TS(
function isNum(x: unknown): x is number { return typeof x === "number"; }
function add(this: { v: number }, n: number): number { return this.v + n; }
const o = { v: 10 };
return isNum(3) ? add.call(o, 5) : 0;
)TS");
        expect(r.ok());
        expect(r.value.d == 15.0);
    };

    "stripper_extra_edge_cases"_test = [] {
        /* Async / generator class methods must parse await / yield correctly
         * and erase their annotations. */
        const char *cls_src = R"TS(
class Worker {
  async run(x: number): Promise<number> { return await Promise.resolve(x + 1); }
  *items(): Iterable<number> { yield 1; yield 2; }
  static async create(): Promise<Worker> { return new Worker(); }
}
const w = new Worker();
const items: number[] = [];
for (const it of w.items()) { items.push(it); }
const created = await Worker.create();
return (await created.run(items.length)) + items.length;
)TS";
        const Result cls_run = strip_and_run(cls_src);
        expect(cls_run.ok());
        expect(cls_run.value.d == 5.0);

        /* Async function expression. */
        const Result fn_expr = strip_and_run(
            "const f = async function (x: number): Promise<number> { return x * 2; };\n"
            "return await f(4);");
        expect(fn_expr.ok());
        expect(fn_expr.value.d == 8.0);

        /* Parenthesised expressions in ternary positions must not be
         * mistaken for arrow parameter lists. */
        const Result ternary = strip_and_run(
            "const a = true, b = 2, c = 3;\n"
            "const t = a ? (b) : c;\n"
            "const f = (x: number): number => x;\n"
            "return t + f(1);");
        expect(ternary.ok());
        expect(ternary.value.d == 3.0);

        /* Generic arguments are actually erased on calls, new and optional
         * member chains (including nested `>>` splits). */
        const TsStripResult gen = strip(
            "new Map<string, number>(); obj.m<T>(x); a?.b<T>(y); class C<T> extends B<T> {}");
        expect(gen.ok);
        expect(!contains(gen.js, "<"));
        expect(!contains(gen.js, ">"));
        const TsStripResult nested_gen = strip("foo<Array<Array<number>>>(x);");
        expect(nested_gen.ok);
        expect(!contains(nested_gen.js, "<"));
        expect(!contains(nested_gen.js, ">"));
        expect(contains(nested_gen.js, "foo"));
        expect(contains(nested_gen.js, "(x);"));
        const TsStripResult fn_type_arg = strip("foo<(x: number) => void, { a: string }>(cb);");
        expect(fn_type_arg.ok);
        expect(!contains(fn_type_arg.js, "=> void"));
        expect(!contains(fn_type_arg.js, "a: string"));

        /* Regex literal after `return` and division after `)`. */
        const Result regex_run = strip_and_run(R"TS(
function starts(s: string): boolean { return /^a[bc]/.test(s); }
const q = (8) / 2;
const r = /[/]/;
return (starts("abc") ? 1 : 0) + q + (r.test("/") ? 1 : 0);
)TS");
        expect(regex_run.ok());
        expect(regex_run.value.d == 6.0);

        /* Definite assignment and declarations without semicolons. */
        expect(accepted("let x!: number; x = 5;"));
        expect(accepted("declare const q: number\nconst y: number = 2\n"));
        const Result definite = strip_and_run("let x!: number;\nx = 5;\nreturn x;");
        expect(definite.ok());
        expect(definite.value.d == 5.0);

        /* Contextual keyword member names inside an interface. */
        expect(accepted(
            "interface I { import: string; export: number; type: boolean; "
            "readonly: string; new(): I; check(x: unknown): x is string; }"));

        /* Placeholder ';' protects ASI when the next line starts with '['. */
        const char *asi_bracket = "const a = 1\ntype X = number\n[2]";
        const TsStripResult ab = strip(asi_bracket, RunMode::script);
        expect(ab.ok);
        expect(invariants_hold(asi_bracket, ab));
        expect(count_char(ab.js, ';') == 1u);
    };

    "stripper_nesting_depth_limit"_test = [] {
        kimix::string parens(2000, '(');
        parens += "1";
        parens += kimix::string(2000, ')');
        const TsStripResult r1 = strip(parens);
        expect(!r1.ok);
        expect(r1.error.status == Status::limit);
        expect(contains(r1.error.message, "nesting depth"));

        kimix::string unary(2000, '!');
        unary += "x;";
        const TsStripResult r2 = strip(unary);
        expect(!r2.ok);
        expect(r2.error.status == Status::limit);

        kimix::string deep_type = "type X = ";
        for (int i = 0; i < 400; ++i) {
            deep_type += "Array<";
        }
        deep_type += "number";
        for (int i = 0; i < 400; ++i) {
            deep_type += ">";
        }
        deep_type += ";";
        const TsStripResult r3 = strip(deep_type);
        expect(!r3.ok);
        expect(r3.error.status == Status::limit);

        kimix::string blocks(2000, '{');
        blocks += kimix::string(2000, '}');
        const TsStripResult r4 = strip(blocks);
        expect(!r4.ok);
        expect(r4.error.status == Status::limit);
    };

    "stripper_all_passing_cases_preserve_length_and_newlines"_test = [] {
        struct vec {
            const char *source;
        };
        const vec cases[] = {
            {"let x: number = 1;\n"},
            {"interface I { a: number; }\nconst y: I = { a: 2 };\nreturn y.a;\n"},
            {"type T = { a: string };\nconst t: T = { a: \"x\" };\n"},
            {"const f = <T>(x: T): T => x;\n"},
            {"const v = (1 as number) + (2 satisfies number);\n"},
            {"class A { public readonly x: number = 1; }\n"},
            {"function g(this: {}, a?: number): void {}\n"},
            {"const r = /a\\/b/g; const q = 10 / 2;\n"},
            {"const s = `x${1 as number}y${`z${2 as number}`}`;\n"},
        };
        bool all_ok = true;
        for (const vec &c : cases) {
            const kimix::string_view src(c.source);
            const TsStripResult r = strip(src);
            if (!r.ok) {
                std::printf("unexpected reject: %s -- %s\n", c.source, r.error.message.c_str());
                all_ok = false;
                continue;
            }
            if (!invariants_hold(src, r)) {
                std::printf("invariant violated: %s\n", c.source);
                all_ok = false;
            }
        }
        expect(all_ok);
    };
}
