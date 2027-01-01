/*
 * ffi_qjs.h -- the QuickJS sandbox (kimix-qjs) as a plain C ABI.
 *
 * ===========================================================================
 * IN-PROCESS TRUSTED EMBEDDING ONLY -- NOT AN ISOLATION BOUNDARY
 * ===========================================================================
 * This C ABI links the vendored QuickJS interpreter into the CALLER's process
 * and runs guest JavaScript on the caller's thread.  It is for trusted
 * scripts, tests and trusted host embedding only.  It must NOT be used to
 * execute model-generated or otherwise untrusted PTC (Programmatic Tool
 * Calling) code: QuickJS is C code and an engine memory-safety bug would be a
 * process compromise.  PTC code runs in a throw-away worker process behind
 * src/ptc and the JSON-RPC worker protocol, never through this surface.
 *
 * WHAT THIS FAMILY IS
 * -------------------
 * A foreign caller (C, C#, Zig, Rust, Python ctypes/cffi, Julia, Node
 * ffi-napi) creates ONE opaque sandbox handle and runs JavaScript through it.
 * Every run creates a fresh, budgeted QuickJS runtime and bare raw context: no
 * eval / Function constructors, no SharedArrayBuffer / Atomics / WebAssembly,
 * no module loader, no quickjs-libc, no timers, no file/network/process/env
 * access.  The script sees only the pristine ECMAScript builtins, a captured
 * `console.{log,info,warn,error}`, a deterministic `Math.random`, the frozen
 * `ToolError` class and the frozen `tools.*` namespace tree built from the
 * host-registered tool callbacks.
 *
 * The C++ twin of this surface is <qjs/qjs_sandbox.h>; the full model lives in
 * src/qjs/README.md and .kimix_cache/plan.md.
 *
 * TOOLS (the host surface)
 * ------------------------
 * kimix_qjs_tool_bind() registers one synchronous C callback under a dotted
 * identifier path ("weather.get" -> `await tools.weather.get({...})`).  Tool
 * names are validated strictly (each segment [A-Za-z_$][A-Za-z0-9_$]*, at most
 * 8 segments / 128 bytes, no reserved JS names such as __proto__, constructor,
 * prototype, then; duplicates and prefix collisions such as binding both "foo"
 * and "foo.bar" are refused with KIMIX_ERR_INVALID_ARG).
 *
 * In the script every tool function returns a Promise (`await` it).  The
 * callback receives the tool name and the canonical JSON of the single object
 * argument, and writes the result JSON into the library-supplied result
 * buffer.  Returning 0 resolves the Promise with that JSON; returning non-zero
 * rejects it with a `ToolError` whose `code` / `message` come from the error
 * buffers (a NORMAL, catchable JS error: `try { await tools.x({}); } catch (e)
 * { e.code; e.message; }`).  Illegal argument values (undefined, function,
 * symbol, BigInt, NaN/Infinity, cycles, accessors, symbol keys, Date/Map/Set/
 * RegExp/Error/class instances, oversize values), exhausted call budgets
 * (max_host_calls / max_in_flight_host_calls), oversize results and invalid
 * result JSON are STICKY sandbox violations that a script's try/catch cannot
 * swallow (they surface as KIMIX_QJS_LIMIT).
 *
 * v1 callbacks are synchronous and run inside HostDispatcher::submit on the
 * sandbox's thread; they must not re-enter the same handle (the inner run
 * answers KIMIX_QJS_INTERNAL) and must not keep any pointer they are given.
 * The async Promise bridge is still fully exercised: the sandbox pump waits
 * with HostDispatcher::wait and settles the matching Promise, so Promise.all
 * and out-of-order completion work for dispatchers that reply later.
 *
 * TYPESCRIPT IS A TWO-STEP EXPLICIT PIPELINE
 * ------------------------------------------
 * kimix_qjs_run() executes JAVASCRIPT ONLY; it never accepts TypeScript.
 * TypeScript goes through kimix_qjs_typescript_prepare(), which requires a
 * non-NULL static-checker callback:
 *   1. the shared suppression/size/UTF-8 precheck runs first (rejects
 *      @ts-ignore / @ts-expect-error / @ts-nocheck / /// <reference ...>);
 *   2. the checker callback is invoked; a missing checker or a non-zero return
 *      answers KIMIX_QJS_TYPECHECK and writes NO JavaScript;
 *   3. only after a passing check does strip_typescript() erase the erasable
 *      TypeScript subset into the caller's buffer.
 * The resulting JS is then passed to kimix_qjs_run().  There is deliberately
 * no "skip the checker" entry point.
 *
 * TWO-PHASE, CALLER-OWNED BUFFERS (AND THE NO-RERUN SNAPSHOT)
 * ------------------------------------------------------------
 * There is NO library allocation on any read path.  Every variable-length
 * result (failure message, captured console output, string/JSON value, erased
 * JS) uses the same protocol as the rest of kimix_api: pass NULL/0 to learn
 * the required length, then pass caller storage.  A buffer that is too small
 * answers KIMIX_ERR_OUT_OF_RANGE and STILL reports the required length, so a
 * caller can resize.  Text is copied with a NUL terminator (the reported length
 * excludes it).
 *
 * IMPORTANT: kimix_qjs_run / kimix_qjs_typescript_prepare EXECUTE the script or
 * run the checker; calling either a second time with bigger buffers RE-EXECUTES
 * it (repeating tool side effects and checker calls).  ABI 5 therefore caches
 * the result of the most recent run/prepare on the handle: prefer phase one
 * with NULL buffers (or reusable caller buffers) followed by
 * kimix_qjs_last_message / _last_output / _last_value_text / _last_js, which
 * copy out of THAT snapshot without running anything.  The snapshot is valid
 * until the next run/prepare; a call rejected with KIMIX_ERR_INVALID_ARG leaves
 * it untouched; prepare clears value/output and sets the snapped JS; a fresh
 * handle has every snapshot field empty.
 *
 * OWNERSHIP
 * ---------
 * The ONLY object this area allocates is the sandbox handle
 * (kimix_qjs_sandbox_create); it is released by exactly one
 * kimix_qjs_sandbox_destroy.  The handle is mimalloc memory inside this image
 * (the same heap as every container it holds), so give it back through
 * kimix_qjs_sandbox_destroy, never through the caller's free()/delete.
 * kimix_qjs_status_name returns static storage owned by the library; never
 * free it.  On a successful kimix_qjs_run / kimix_qjs_typescript_prepare a
 * `kimix_qjs_value::text` points at the caller's own value_buf (or is NULL
 * when no buffer was supplied).
 *
 * THREADING
 * ---------
 * A sandbox handle is NOT thread-safe: a run creates and owns a QuickJS
 * runtime on the calling thread.  A concurrent kimix_qjs_run answers
 * KIMIX_QJS_INTERNAL ("concurrent run on one Sandbox").
 * kimix_qjs_sandbox_cancel is the ONLY call that may be made from another
 * thread while a run is in flight; the cancellation flag is cleared at the
 * start of the next run.  One handle per worker thread is the intended
 * deployment.
 *
 * STATUS CONTRACT
 * ---------------
 * - kimix_qjs_sandbox_create / _destroy / _cancel, kimix_qjs_tool_bind,
 *   kimix_qjs_limits_default and the status queries return the house
 *   `kimix_status` (KIMIX_OK == 0).
 * - kimix_qjs_run and kimix_qjs_typescript_prepare return `kimix_status` for
 *   the CALL (bad arguments) and report the OUTCOME in `result->status`, one
 *   of the KIMIX_QJS_* codes below -- KIMIX_QJS_OK == 0, so `if (res.status)`
 *   reads as "the run failed".
 * - kimix_qjs_tool_bind answers KIMIX_ERR_INVALID_ARG for a NULL handle, a
 *   NULL name, a NULL callback, an invalid/reserved/colliding tool name, an
 *   over-long schema or a duplicate binding.
 * - kimix_qjs_run answers KIMIX_ERR_INVALID_ARG for a NULL handle/result, a
 *   NULL src with non-zero length, a NULL chunk_name with non-zero length, or
 *   a `mode` that is not a kimix_qjs_mode value.
 * - kimix_qjs_typescript_prepare answers KIMIX_ERR_OUT_OF_RANGE when js_buf
 *   (on success) or msg_buf is too small, KIMIX_ERR_INVALID_ARG for the same
 *   argument mistakes as kimix_qjs_run, and KIMIX_QJS_TYPECHECK in
 *   result->status when the checker is missing/fails or the precheck rejects
 *   the source (no JS is written in that case: js_len is 0 and js_buf is
 *   untouched).
 *
 * Valid for a C99/C11 compiler and for C++17 or newer; see api/ffi_common.h
 * for the rules shared by the whole surface.  The index is docs/ffi.md.
 */
#pragma once
#ifndef KIMIX_API_FFI_QJS_H
#define KIMIX_API_FFI_QJS_H

#include <api/ffi_common.h>

KIMIX_FFI_BEGIN

/* The opaque handle: created by kimix_qjs_sandbox_create and released by
 * exactly one kimix_qjs_sandbox_destroy. */
typedef struct kimix_qjs_sandbox kimix_qjs_sandbox;

/* ===========================================================================
 * 1. Vocabulary
 * ======================================================================== */

/* The outcome of one run / TypeScript preparation.  Numerically identical to
 * kimix::qjs::Status. */
typedef enum kimix_qjs_status {
    KIMIX_QJS_OK = 0,        /* the run (or prepare) succeeded */
    KIMIX_QJS_SYNTAX = 1,    /* the source did not compile as JavaScript */
    KIMIX_QJS_TYPECHECK = 2, /* TypeScript static checking rejected the source */
    KIMIX_QJS_RUNTIME = 3,   /* an ordinary JS error thrown by the script */
    KIMIX_QJS_MEMORY = 4,    /* the memory budget was exhausted */
    KIMIX_QJS_TIMEOUT = 5,   /* the JS-time or wall-time budget was exhausted */
    KIMIX_QJS_CANCELLED = 6, /* kimix_qjs_sandbox_cancel was called during the run */
    KIMIX_QJS_LIMIT = 7,     /* a source/output/result/host-call cap was exceeded */
    KIMIX_QJS_WORKER = 8,    /* worker process failure (supervisor layer only) */
    KIMIX_QJS_INTERNAL = 9   /* host misuse or an engine failure (never script-reachable) */
} kimix_qjs_status;

/* How the source is wrapped before evaluation:
 *   FUNCTION_BODY -- `(async () => { "use strict";\n<source>\n})()`, supporting
 *                    top-level await/return and returning a Promise;
 *   SCRIPT        -- global script evaluation, completion value (no top-level
 *                    await/return). */
typedef enum kimix_qjs_mode {
    KIMIX_QJS_MODE_FUNCTION_BODY = 0,
    KIMIX_QJS_MODE_SCRIPT = 1
} kimix_qjs_mode;

/* The value kinds a run can return.  undefined / function / symbol / BigInt
 * NEVER cross this boundary (the run answers KIMIX_QJS_LIMIT instead). */
typedef enum kimix_qjs_value_kind {
    KIMIX_QJS_VALUE_NULL = 0,
    KIMIX_QJS_VALUE_BOOL = 1,
    KIMIX_QJS_VALUE_NUMBER = 2,
    KIMIX_QJS_VALUE_STRING = 3,
    KIMIX_QJS_VALUE_JSON = 4 /* an object/array, re-emitted as canonical JSON text */
} kimix_qjs_value_kind;

/* Longest error code / message buffer a tool callback is handed.  A callback
 * writes a NUL-terminated UTF-8 string into each; the sandbox sanitizes and
 * caps them again before building the ToolError. */
#define KIMIX_QJS_TOOL_ERR_CODE_MAX 64
#define KIMIX_QJS_TOOL_ERR_MSG_MAX 512

/* Capacity of the diagnostics scratch buffer handed to a TypeScript checker
 * callback (NUL-terminated UTF-8 text written by the callback). */
#define KIMIX_QJS_TS_DIAG_MAX 4096

/* Tool-name / metadata bounds validated by kimix_qjs_tool_bind(). */
#define KIMIX_QJS_TOOL_NAME_MAX_BYTES 128
#define KIMIX_QJS_TOOL_MAX_SEGMENTS 8
#define KIMIX_QJS_TOOL_SCHEMA_MAX_BYTES 65536

/* The resource contract of one run.  sizeof == 112 on x64/arm64.  A NULL
 * pointer passed to kimix_qjs_sandbox_create() uses the defaults reported by
 * kimix_qjs_limits_default(). */
typedef struct kimix_qjs_limits {
    size_t max_source_bytes;    /* the source, in bytes (default 128 KiB) */
    size_t max_memory_bytes;    /* QuickJS runtime heap budget (64 MiB) */
    size_t max_stack_bytes;     /* JS stack limit (2 MiB) */
    size_t max_output_bytes;    /* captured console output (32 KiB) */
    size_t max_result_bytes;    /* marshalled boundary result (256 KiB) */
    size_t max_string_bytes;    /* one string / object key (1 MiB) */
    size_t max_host_arg_bytes;  /* one tool-call argument JSON (64 KiB) */
    size_t max_host_result_bytes; /* one tool result JSON (1 MiB) */
    uint32_t max_result_depth;  /* JSON nesting cap (32) */
    uint32_t max_result_nodes;  /* JSON node cap (100000) */
    uint32_t max_host_calls;    /* tool calls per run (256; 0 = none allowed) */
    uint32_t max_in_flight_host_calls; /* concurrent pending calls (8; 0 = none) */
    double max_js_ms;           /* guest JS execution budget (3000 ms) */
    double max_wall_ms;         /* total wall-clock budget (20000 ms) */
    double cancel_grace_ms;     /* worker cancel grace (200 ms; worker layer) */
    uint64_t max_microtask_jobs; /* JS_ExecutePendingJob calls per run (100000) */
} kimix_qjs_limits;

/* Per-run statistics.  `memory_leaked` is the byte count still live after the
 * context and runtime were freed (expected 0). */
typedef struct kimix_qjs_stats {
    size_t memory_peak;      /* high-water mark of the budgeted allocator */
    size_t memory_leaked;    /* live bytes after teardown (expected 0) */
    uint64_t host_calls;     /* host tool calls submitted during the run */
    uint64_t microtasks;     /* JS_ExecutePendingJob jobs executed */
    double js_ms;            /* time inside the JS interpreter (excludes waits) */
    double wall_ms;          /* total run wall time */
} kimix_qjs_stats;

/* The C-ABI value, 40 bytes on x64/arm64.  Mirrors kimix::qjs::Value.
 * `text` is NUL-terminated for STRING/JSON; text_len excludes the terminator.
 * In a run result `text` points at the caller's value_buf on success (or is
 * NULL when no buffer was supplied); text_len is ALWAYS the required length. */
typedef struct kimix_qjs_value {
    int32_t kind; /* KIMIX_QJS_VALUE_* */
    int32_t _reserved; /* 0 */
    double d; /* finite number when kind == KIMIX_QJS_VALUE_NUMBER */
    uint8_t b; /* boolean when kind == KIMIX_QJS_VALUE_BOOL */
    uint8_t _reserved2[7];
    const char *text; /* string / canonical JSON bytes */
    size_t text_len; /* excludes the terminator, always the required length */
} kimix_qjs_value;

/* What one run (or TypeScript preparation) produced, 120 bytes on x64/arm64.
 * Variable-length payloads (message, output, value text, prepared JS) are
 * copied into the caller buffers passed to the call; the `*_len` fields always
 * carry the required byte length (NUL excluded) so a caller can do two-phase
 * sizing. */
typedef struct kimix_qjs_result {
    int32_t status; /* one of KIMIX_QJS_* */
    int32_t _reserved; /* 0 */
    kimix_qjs_value value; /* run result value (KIMIX_QJS_VALUE_NULL on failure) */
    kimix_qjs_stats stats;
    size_t message_len; /* required bytes of the failure message (NUL excluded) */
    size_t output_len; /* required bytes of captured console output (NUL excluded) */
    size_t js_len; /* prepared TypeScript -> JS bytes (prepare only; NUL excluded) */
} kimix_qjs_result;

/* ===========================================================================
 * 2. Callbacks
 * ======================================================================== */

/* Synchronous host tool callback.
 *
 *   name            the tool's dotted path, NUL-terminated
 *   args_json       canonical JSON of the single object argument (NUL-terminated
 *                   at args_len); empty arguments are "{}"
 *   args_len        bytes in args_json
 *   result_buf      library-owned scratch; capacity `result_cap` bytes
 *   result_cap      max bytes a successful result JSON may occupy
 *                   (== limits.max_host_result_bytes)
 *   out_result_len  write the result JSON byte length here
 *   err_code_buf    on failure, write a NUL-terminated code (cap
 *                   KIMIX_QJS_TOOL_ERR_CODE_MAX); empty becomes "TOOL_ERROR"
 *   err_msg_buf     on failure, write a NUL-terminated message (cap
 *                   KIMIX_QJS_TOOL_ERR_MSG_MAX)
 *   user            the pointer passed to kimix_qjs_tool_bind, verbatim
 *
 * Return 0 to resolve the guest Promise with the JSON written into result_buf
 * (it must be strict JSON; malformed JSON, duplicate keys, NaN or a value past
 * limits.max_host_result_bytes is a sticky KIMIX_QJS_LIMIT run failure).
 * Return non-zero to reject the guest Promise with a catchable ToolError
 * carrying err_code / err_msg.  Must not call back into the same sandbox and
 * must not retain any pointer it receives. */
typedef int32_t (*kimix_qjs_tool_fn)(const char *name, const char *args_json, size_t args_len,
                                    char *result_buf, size_t result_cap, size_t *out_result_len,
                                    char *err_code_buf, size_t err_code_cap, char *err_msg_buf,
                                    size_t err_msg_cap, void *user);

/* TypeScript static-checker callback (mandatory for
 * kimix_qjs_typescript_prepare).
 *
 *   source      the user TypeScript source, NUL-terminated at source_len
 *   source_len  bytes in source
 *   chunk_name  sanitized chunk name, NUL-terminated
 *   mode        the kimix_qjs_mode the source will be run with
 *   diag_buf    library scratch (cap KIMIX_QJS_TS_DIAG_MAX): on failure write a
 *               NUL-terminated diagnostic text here
 *   diag_cap    its capacity in bytes
 *   out_diag_len write the diagnostic length (NUL excluded) here
 *   user        the pointer passed to kimix_qjs_typescript_prepare, verbatim
 *
 * Return 0 only when the source passed static type checking with zero error
 * diagnostics; any non-zero return (or a NULL checker callback) fails the
 * prepare with KIMIX_QJS_TYPECHECK and produces NO JavaScript.  The callback
 * runs on the caller's thread, must be fail-closed, and must not call back
 * into the same sandbox. */
typedef int32_t (*kimix_qjs_tscheck_fn)(const char *source, size_t source_len, const char *chunk_name,
                                        int32_t mode, char *diag_buf, size_t diag_cap,
                                        size_t *out_diag_len, void *user);

/* ===========================================================================
 * 3. Library / limits / status queries
 * ======================================================================== */

/* The KIMIX_API_ABI_VERSION this image was compiled with (ABI 5 on this
 * header's generation).  Never fails. */
KIMIX_FFI uint32_t kimix_qjs_abi_version(void);

/* The kimix-core version string this image was built against; static storage,
 * never free it.  Never fails. */
KIMIX_FFI const char *kimix_qjs_version_string(void);

/* Write the library default limits into `out`.  KIMIX_OK, or
 * KIMIX_ERR_INVALID_ARG when `out` is NULL. */
KIMIX_FFI kimix_status kimix_qjs_limits_default(KIMIX_OUT kimix_qjs_limits *out);

/* The textual name of a KIMIX_QJS_* code ("ok", "syntax", "typecheck", ...);
 * an unknown code answers "unknown".  Static storage; never free it. */
KIMIX_FFI const char *kimix_qjs_status_name(KIMIX_IN int32_t status);

/* ===========================================================================
 * 4. Sandbox lifecycle
 * ======================================================================== */

/* Create one sandbox -- the ONLY allocation of this family.  A NULL `limits`
 * uses the defaults.  `*out` is written only on KIMIX_OK.  Release with exactly
 * one kimix_qjs_sandbox_destroy.  KIMIX_ERR_INVALID_ARG for a NULL `out`. */
KIMIX_FFI kimix_status kimix_qjs_sandbox_create(KIMIX_IN KIMIX_NULLABLE const kimix_qjs_limits *limits,
                                                KIMIX_OUT kimix_qjs_sandbox **out);

/* Destroy the handle (a run in flight must have finished; cancel it first and
 * join your own thread).  A NULL handle is ignored. */
KIMIX_FFI kimix_status kimix_qjs_sandbox_destroy(KIMIX_TRANSFER kimix_qjs_sandbox *sb);

/* Ask the in-flight run to abort -- the only cross-thread call.  The JS
 * interrupt handler and a blocked host dispatcher wait both observe it and the
 * run ends KIMIX_QJS_CANCELLED; the flag is cleared at the start of the next
 * run.  KIMIX_ERR_INVALID_ARG for a NULL handle. */
KIMIX_FFI kimix_status kimix_qjs_sandbox_cancel(KIMIX_IN kimix_qjs_sandbox *sb);

/* ===========================================================================
 * 5. Tool binding
 * ======================================================================== */

/* Bind one synchronous C callback under a dotted tool name.  The name is
 * copied and validated by the sandbox rules (see the header comment); the
 * params schema is optional metadata bounded by the sandbox schema cap.  Must
 * not be called concurrently with a run on the same handle.
 *
 * KIMIX_OK, or KIMIX_ERR_INVALID_ARG for a NULL handle/name/function, an
 * invalid/empty/reserved name, a duplicate or prefix-colliding name, or an
 * over-long schema. */
KIMIX_FFI kimix_status kimix_qjs_tool_bind(KIMIX_IN kimix_qjs_sandbox *sb, KIMIX_IN const char *name,
                                           KIMIX_IN size_t name_len,
                                           KIMIX_IN KIMIX_NULLABLE const char *params_schema_json,
                                           KIMIX_IN size_t params_schema_len, KIMIX_IN kimix_qjs_tool_fn fn,
                                           KIMIX_IN KIMIX_NULLABLE void *user);

/* ===========================================================================
 * 6. Running JavaScript
 * ======================================================================== */

/* Compile and run `src` (JavaScript ONLY -- never raw TypeScript) in a fresh
 * runtime + context, with the bound `tools.*` tree and the fresh cancellation
 * flag.  `chunk_name` defaults to "script.js" when NULL/empty.
 *
 *   sb           the handle (KIMIX_ERR_INVALID_ARG when NULL)
 *   src          the JavaScript source; NULL is treated as an empty script
 *   src_len      its length in bytes
 *   chunk_name   optional chunk name for errors/stack traces (no host paths)
 *   mode         KIMIX_QJS_MODE_FUNCTION_BODY (0) or KIMIX_QJS_MODE_SCRIPT (1)
 *   res          REQUIRED out-parameter filled on KIMIX_OK and on
 *                KIMIX_ERR_OUT_OF_RANGE
 *   msg_buf/cap  caller buffer for the failure message (NUL-terminated);
 *                NULL/0 asks for the length only (res->message_len)
 *   output_buf/cap caller buffer for the captured console output;
 *                NULL/0 asks for the length only (res->output_len)
 *   value_buf/cap caller buffer for a STRING/JSON value payload;
 *                NULL/0 asks for the length only (res->value.text_len)
 *
 * Returns KIMIX_OK when the call itself succeeded (inspect res->status for the
 * run outcome), KIMIX_ERR_OUT_OF_RANGE when a supplied buffer is too small
 * (res is fully filled, including every required length), or
 * KIMIX_ERR_INVALID_ARG for a NULL handle/result or an invalid argument.
 *
 * NOTE (ABI 5): this call EXECUTES the script.  Calling it again with larger
 * buffers RE-EXECUTES the script (repeating tool side effects).  Prefer NULL
 * buffers (or reusable buffers) plus kimix_qjs_last_* to copy payloads out of
 * the handle snapshot without re-running. */
KIMIX_FFI kimix_status kimix_qjs_run(KIMIX_IN kimix_qjs_sandbox *sb,
                                     KIMIX_IN KIMIX_NULLABLE const char *src, KIMIX_IN size_t src_len,
                                     KIMIX_IN KIMIX_NULLABLE const char *chunk_name,
                                     KIMIX_IN size_t chunk_name_len, KIMIX_IN int32_t mode,
                                     KIMIX_OUT kimix_qjs_result *res,
                                     KIMIX_OUT KIMIX_NULLABLE char *msg_buf, KIMIX_IN size_t msg_cap,
                                     KIMIX_OUT KIMIX_NULLABLE char *output_buf, KIMIX_IN size_t output_cap,
                                     KIMIX_OUT KIMIX_NULLABLE char *value_buf, KIMIX_IN size_t value_cap);

/* ===========================================================================
 * 7. TypeScript: mandatory static check + erasure
 * ======================================================================== */

/* Prepare erasable TypeScript for execution: suppression/size/UTF-8 precheck,
 * then a mandatory independent static-checker callback, then whitespace
 * erasure into `js_buf`.  The resulting JavaScript can be passed to
 * kimix_qjs_run with the same `mode`.
 *
 * A NULL `checker` is fail-closed: res->status = KIMIX_QJS_TYPECHECK, no JS is
 * written.  A non-zero checker return also answers KIMIX_QJS_TYPECHECK with
 * the checker's diagnostic text in the message.  A precheck rejection (for
 * example a // @ts-ignore suppression directive) answers KIMIX_QJS_TYPECHECK
 * WITHOUT invoking the checker.  On any failure res->js_len is 0 and js_buf
 * is left untouched.
 *
 * Returns KIMIX_OK when the call itself succeeded (inspect res->status),
 * KIMIX_ERR_OUT_OF_RANGE when js_buf (on success) or msg_buf is too small
 * (res is fully filled), or KIMIX_ERR_INVALID_ARG for a NULL handle/result
 * or an invalid argument.
 *
 * NOTE (ABI 5): this call INVOKES the checker.  Calling it again with larger
 * buffers re-invokes the checker; prefer NULL buffers (or reusable buffers)
 * plus kimix_qjs_last_js / kimix_qjs_last_message to copy the outcome out of
 * the handle snapshot without re-running the pipeline. */
KIMIX_FFI kimix_status kimix_qjs_typescript_prepare(
    KIMIX_IN kimix_qjs_sandbox *sb, KIMIX_IN KIMIX_NULLABLE const char *src, KIMIX_IN size_t src_len,
    KIMIX_IN KIMIX_NULLABLE const char *chunk_name, KIMIX_IN size_t chunk_name_len,
    KIMIX_IN int32_t mode, KIMIX_IN KIMIX_NULLABLE kimix_qjs_tscheck_fn checker,
    KIMIX_IN KIMIX_NULLABLE void *user, KIMIX_OUT kimix_qjs_result *res,
    KIMIX_OUT KIMIX_NULLABLE char *js_buf, KIMIX_IN size_t js_cap,
    KIMIX_OUT KIMIX_NULLABLE char *msg_buf, KIMIX_IN size_t msg_cap);

/* ===========================================================================
 * 8. Reading the last run / prepare snapshot (ABI 5, two-phase, NO re-run)
 * ======================================================================== */

/* Every accessor below copies a payload out of the handle's snapshot of the
 * MOST RECENT successful call to kimix_qjs_run or kimix_qjs_typescript_prepare
 * (including a call that answered KIMIX_ERR_OUT_OF_RANGE, whose snapshot was
 * still updated) and NEVER executes the script or checker again.  Prefer:
 * call run/prepare once with NULL buffers (or reusable buffers), then copy
 * what did not fit through these accessors instead of re-running run/prepare
 * (which repeats side effects and checker calls).
 *
 * Snapshot lifetime:
 *   - valid until the next run/prepare on the same handle;
 *   - a call rejected with KIMIX_ERR_INVALID_ARG leaves the snapshot untouched;
 *   - prepare clears value and output and sets the prepared JS;
 *   - a fresh handle has every snapshot field empty.
 *
 * Copy semantics are the house two-phase protocol: NULL `buf` returns KIMIX_OK
 * and reports the required byte length (excluding the NUL) in `*out_len`;
 * a non-NULL buffer with cap < length + 1 answers KIMIX_ERR_OUT_OF_RANGE and
 * still reports the required length; `out_len` may be NULL.  A NULL handle
 * answers KIMIX_ERR_INVALID_ARG. */
KIMIX_FFI kimix_status kimix_qjs_last_message(KIMIX_IN kimix_qjs_sandbox *sb, KIMIX_OUT KIMIX_NULLABLE char *buf,
                                              KIMIX_IN size_t cap, KIMIX_OUT KIMIX_NULLABLE size_t *out_len);

KIMIX_FFI kimix_status kimix_qjs_last_output(KIMIX_IN kimix_qjs_sandbox *sb, KIMIX_OUT KIMIX_NULLABLE char *buf,
                                             KIMIX_IN size_t cap, KIMIX_OUT KIMIX_NULLABLE size_t *out_len);

/* The STRING/JSON payload of the snapshot's result value (empty for every
 * other kind). */
KIMIX_FFI kimix_status kimix_qjs_last_value_text(KIMIX_IN kimix_qjs_sandbox *sb,
                                                 KIMIX_OUT KIMIX_NULLABLE char *buf, KIMIX_IN size_t cap,
                                                 KIMIX_OUT KIMIX_NULLABLE size_t *out_len);

/* The erased JavaScript of the snapshot's prepare (empty after a run or a
 * prepare that produced no JS). */
KIMIX_FFI kimix_status kimix_qjs_last_js(KIMIX_IN kimix_qjs_sandbox *sb, KIMIX_OUT KIMIX_NULLABLE char *buf,
                                         KIMIX_IN size_t cap, KIMIX_OUT KIMIX_NULLABLE size_t *out_len);

KIMIX_FFI_END

#endif /* KIMIX_API_FFI_QJS_H */
