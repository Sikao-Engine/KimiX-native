/*
 * qjs_ts.h -- erasable TypeScript stripper (kimix-qjs).
 *
 * `strip_typescript()` validates that a TypeScript source uses only the
 * erasable subset supported by the PTC runtime, then erases every type-only
 * construct by replacing its bytes with ASCII spaces while preserving every
 * `\r` and `\n` verbatim.  The output is therefore the same byte length as the
 * input (never larger), every line number matches the original source 1:1, and
 * the result is plain JavaScript for the QuickJS sandbox.
 *
 * This module does NOT type-check: static checking is the separate host-side
 * TsStaticChecker contract in qjs_tscheck.h.  The stripper only lexes, parses
 * the erasable TypeScript grammar subset and whitespace-erases type syntax.
 *
 * Supported erasable syntax:
 *   - variable / parameter / return / class-field type annotations;
 *   - `interface` declarations and `type` aliases (union, intersection,
 *     literal, tuple, object, function, conditional, mapped, `infer`,
 *     `typeof`, `keyof`, `readonly`, indexed access, template literal types);
 *   - `declare` ambient statements (`const`/`let`/`var`/`function`/`class`/
 *     `interface`/`type`);
 *   - generic type parameters on functions, arrows, methods, classes,
 *     interfaces and type aliases, and generic type arguments on calls,
 *     `new`, `extends` and `implements`;
 *   - `as` / `as const` / `satisfies` expressions, postfix non-null `!`,
 *     definite assignment `!:` and optional `?` markers;
 *   - class member modifiers `public`/`private`/`protected`/`readonly`/
 *     `override` (erased; `static`/`get`/`set`/`async` stay) and `implements`;
 *   - `this:` parameters, type predicates (`x is T`, `asserts x is T`).
 *
 * Explicitly rejected (Status::typecheck, "TYPE: <chunk>:<line>:<col>: ..."):
 *   - `enum` / `const enum`, `namespace`, `module`;
 *   - constructor parameter properties;
 *   - decorators (`@decorator`);
 *   - JSX / TSX and angle-bracket type assertions `<T>x`;
 *   - bodyless overload signatures;
 *   - `abstract` classes and `abstract` members;
 *   - `import` / `export` (including `import type`, `export type`,
 *     `import =`, `export =`, dynamic `import(...)` and `import(...)` types).
 *
 * Lexical / grammar errors are reported with Status::syntax and oversized
 * input with Status::limit; every error carries 1-based line/column and a
 * stable prefix (`TYPE: ` / `SYNTAX: ` / `LIMIT: `) plus the chunk name.
 */
#pragma once
#ifndef KIMIX_QJS_TS_H
#define KIMIX_QJS_TS_H

#include <cstddef>
#include <cstdint>

#include <core/stl/string.h>

#include <qjs/qjs_api.h>
#include <qjs/qjs_sandbox.h> /* RunMode */
#include <qjs/qjs_status.h>  /* Status */

namespace kimix::qjs {

struct TsStripError {
    Status status = Status::ok;
    uint32_t line = 0;
    uint32_t column = 0;
    kimix::string message;
};

struct TsStripResult {
    bool ok = false;
    kimix::string js;
    TsStripError error;
};

struct TsStripOptions {
    /* function_body: the source is the body of an async function (top-level
     * await and return are allowed); script: a global script (no top-level
     * await/return). */
    RunMode mode = RunMode::function_body;
    kimix::string_view chunk_name = "script.ts";
    size_t max_source_bytes = 128u * 1024u;
};

/* Validate and whitespace-erase a TypeScript source.  Never throws; all
 * failures are reported through TsStripResult::error. */
[[nodiscard]] KIMIX_QJS_API TsStripResult strip_typescript(
    kimix::string_view source, const TsStripOptions &opts = TsStripOptions{});

} // namespace kimix::qjs

#endif /* KIMIX_QJS_TS_H */
