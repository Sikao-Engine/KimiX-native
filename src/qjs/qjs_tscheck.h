/*
 * qjs_tscheck.h -- TypeScript static checking contract and suppression
 * precheck (kimix-qjs).
 *
 * WHAT THIS IS
 * ------------
 * `TsStaticChecker` is the host-side contract for the mandatory TypeScript
 * static check that runs before any TypeScript source may be erased and
 * executed.  It is a pure interface: kimix-qjs never creates a process.  The
 * default implementation (TscProcessChecker in src/ptc/ptc_tscheck_tsc.*)
 * spawns `tsc --noEmit` through the repository's process_runner layer.
 *
 * Flow (P2 contract):
 *   1. `precheck_typescript_source()` enforces the source byte cap, strict
 *      UTF-8, and rejects type-checking suppression directives
 *      (`@ts-ignore`, `@ts-expect-error`, `@ts-nocheck`, case-insensitive,
 *      line or block comments) as well as `/// <reference ...>` directives.
 *      It works on real lexer tokens, so the same text inside strings,
 *      template literals, regex literals or comments-that-are-not-comments is
 *      not a directive.
 *   2. `TsStaticChecker::check(req)` runs the actual check (a missing checker
 *      is fail-closed: `ok = false, checker_available = false`).  Zero error
 *      diagnostics are required; any failure/timeout/cancel/unavailable
 *      checker keeps `ok = false`.
 *   3. Only after a passing check does the caller erase the TS with
 *      `strip_typescript()` (qjs_ts.h) and hand the JS to the sandbox.
 *
 * `format_ts_diagnostics()` renders stable
 * `TYPECHECK: <chunk>:<line>:<col>: <code>: <message>` lines with host temp
 * paths already redacted by the checker adapter.
 *
 * No QuickJS header or engine type is ever visible here.
 */
#pragma once
#ifndef KIMIX_QJS_TSCHECK_H
#define KIMIX_QJS_TSCHECK_H

#include <cstddef>
#include <cstdint>

#include <core/stl/string.h>
#include <core/stl/vector.h>

#include <qjs/qjs_api.h>
#include <qjs/qjs_sandbox.h> /* RunMode, CancelToken */
#include <qjs/qjs_status.h>  /* Status */

namespace kimix::qjs {

/* One mapped diagnostic.  `file` is a sanitized chunk name, never a host path;
 * `line`/`column` are 1-based; `is_error = false` marks warnings only. */
struct TsDiagnostic {
    kimix::string file;
    uint32_t line = 0;
    uint32_t column = 0;
    kimix::string code;
    kimix::string message;
    bool is_error = true;
};

struct TsCheckRequest {
    RunMode mode = RunMode::function_body;
    kimix::string_view source;
    kimix::string_view chunk_name = "script.ts";
    /* The generated `declare const tools: { ... }` TypeScript text injected
     * into the checking harness. */
    kimix::string_view tools_declaration;
    size_t max_source_bytes = 128u * 1024u;
    double timeout_ms = 10000.0;
    size_t max_diagnostics = 32;
    size_t max_output_bytes = 64u * 1024u;
    const CancelToken *cancel = nullptr;
};

struct TsCheckResult {
    bool ok = false;
    bool checker_available = true;
    kimix::vector<TsDiagnostic> diagnostics;
    /* Formatted `TYPECHECK: ...` error text (host temp paths stripped). */
    kimix::string summary;
    double elapsed_ms = 0.0;
    bool timed_out = false;
    bool cancelled = false;
};

/* The pluggable static checker contract.  Implementations must be fail-closed:
 * any internal failure (spawn error, timeout, cancel, crash, unavailable
 * toolchain) returns ok = false. */
class KIMIX_QJS_API TsStaticChecker {
public:
    virtual ~TsStaticChecker() = default;
    virtual TsCheckResult check(const TsCheckRequest &req) = 0;
};

/* Pure suppression/size/UTF-8 precheck.  Resets `out` (ok = true,
 * checker_available = true, empty diagnostics/summary) and returns true when
 * the source passes.  On failure returns false, fills `out.diagnostics` with
 * a `TYPECHECK: <chunk>:<line>:<col>: <code>: <message>` summary and keeps
 * `out.checker_available = true` (the source itself was rejected). */
[[nodiscard]] KIMIX_QJS_API bool precheck_typescript_source(
    kimix::string_view source, kimix::string_view chunk_name,
    size_t max_source_bytes, TsCheckResult &out);

/* Render `res.diagnostics` as newline-separated stable
 * `TYPECHECK: <chunk>:<line>:<col>: <code>: <message>` lines.  When
 * `diagnostics` is empty, returns `res.summary` unchanged. */
[[nodiscard]] KIMIX_QJS_API kimix::string format_ts_diagnostics(
    const TsCheckResult &res, kimix::string_view chunk_name);

} // namespace kimix::qjs

#endif /* KIMIX_QJS_TSCHECK_H */
