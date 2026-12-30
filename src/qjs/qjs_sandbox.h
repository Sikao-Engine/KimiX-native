/*
 * qjs_sandbox.h -- the public C++ surface of the QuickJS sandbox (kimix-qjs).
 *
 * WHAT THIS IS (P1 + P3: BARE JS SANDBOX + HOST SURFACE)
 * -----------------------------------
 * `kimix::qjs::Sandbox` is the public C++ facade over the vendored QuickJS-ng
 * interpreter.  Every `run()` creates a fresh budgeted runtime and a bare raw
 * context (no eval/Function/SAB/Atomics/WASM/WeakRef/timers, no module loader,
 * no quickjs-libc), evaluates a script or a strict-mode async function body,
 * marshals the result into canonical JSON through `qjs_value.*`, captures
 * console output into `Result::output`, and destroys context + runtime.
 *
 * P1 enforced the resource contract (memory, stack, source, output, result,
 * string, depth, node, JS-time, wall-time and microtask budgets), cancellation
 * and sticky violations (timeout / cancelled / memory / limit) that a script's
 * try/catch cannot swallow, and reports exact allocator statistics including
 * `Stats::memory_leaked` (live bytes after teardown; expected 0).
 *
 * P2 added the erasable TypeScript pipeline (qjs_ts.h / qjs_tscheck.h); the
 * sandbox itself still executes JavaScript only and rejects Language::typescript
 * with Status::typecheck.
 *
 * P3 (this phase) adds the host surface: `bind_tool()` validates dotted tool
 * names and `run()` installs a frozen `tools.*` namespace tree of asynchronous
 * C functions plus the `ToolError` class (qjs_host.*).  A guest call returns a
 * Promise, the sandbox submits a HostCall to the HostDispatcher, and the event
 * pump resolves/rejects the pending Promise when the dispatcher returns the
 * matching HostReply (out-of-order completion is supported by `HostReply::id`).
 * Host business errors reject the Promise with a catchable `ToolError`; sandbox
 * violations remain sticky and uncatchable.
 *
 * NOT AN ISOLATION BOUNDARY FOR UNTRUSTED CODE
 * --------------------------------------------
 * The in-process kimix-qjs library is for trusted scripts, unit tests and the
 * trusted C ABI embedding surface only.  It must NOT be linked into the agent
 * process to execute model-generated PTC code: PTC runs in a throw-away worker
 * process (src/ptc).  See src/qjs/README.md.
 *
 * NO ENGINE TYPES IN THIS HEADER
 * ------------------------------
 * This header (and qjs_status.h) never includes the vendored engine C header
 * and never mentions an interpreter handle, value type or constructor symbol;
 * the only engine include in the module is the internal qjs_engine.h.
 *
 * THREADING
 * ---------
 * A Sandbox is NOT thread-safe: one run at a time.  `cancel()` is the only
 * call that may be made from another thread while a run is in flight; `busy()`
 * is the read-only probe.
 */
#pragma once
#ifndef KIMIX_QJS_SANDBOX_H
#define KIMIX_QJS_SANDBOX_H

#include <atomic>
#include <cstddef>
#include <cstdint>

#include <core/stl/memory.h> /* kimix::unique_ptr */
#include <core/stl/string.h>
#include <core/stl/vector.h>

#include <qjs/qjs_api.h>
#include <qjs/qjs_status.h>

namespace kimix::qjs {

/* Input language of a run.  qjs::Sandbox only executes JavaScript: a request
 * with Language::typescript must be statically checked and erased by the host
 * (src/ptc) before it reaches the sandbox; there is no TypeScript execution
 * path inside kimix-qjs. */
enum class Language : uint8_t { javascript, typescript };

/* How the source is wrapped before evaluation:
 *   function_body -- `(async () => { "use strict";\n<source>\n})()`, supporting
 *                    top-level await/return and returning a Promise;
 *   script        -- global script evaluation, completion value. */
enum class RunMode : uint8_t { function_body, script };

/* The resource contract of one run.  Defaults follow the plan's initial table
 * (section 4.7).  Every limit is enforced by the sandbox, including the host
 * call budgets (max_host_calls / max_host_arg_bytes / max_host_result_bytes /
 * max_in_flight_host_calls). */
struct Limits {
    size_t max_source_bytes = 128u * 1024u;
    size_t max_memory_bytes = 64u * 1024u * 1024u;
    size_t max_stack_bytes = 2u * 1024u * 1024u;
    size_t max_output_bytes = 32u * 1024u;
    size_t max_result_bytes = 256u * 1024u;
    size_t max_string_bytes = 1024u * 1024u;
    uint32_t max_result_depth = 32;
    uint32_t max_result_nodes = 100'000;
    uint32_t max_host_calls = 256;
    size_t max_host_arg_bytes = 64u * 1024u;
    size_t max_host_result_bytes = 1024u * 1024u;
    uint32_t max_in_flight_host_calls = 8;
    double max_js_ms = 3000.0;
    double max_wall_ms = 20000.0;
    double cancel_grace_ms = 200.0;
    uint64_t max_microtask_jobs = 100'000;
};

/* One tool the host exposes to the script: a dotted identifier path whose
 * leaf becomes an async function under the frozen global `tools` object (e.g.
 * "weather.get" -> `await tools.weather.get({...})`).  The schema fields are
 * bounded metadata; validation/execution stays on the host side. */
struct ToolSpec {
    kimix::string name;          /* dotted path, e.g. "weather.get" */
    kimix::string params_schema; /* JSON Schema text */
    kimix::string result_schema; /* optional JSON Schema text */
    kimix::string description;
};

/* Tool-name / metadata bounds enforced by Sandbox::bind_tool(). */
constexpr size_t kToolNameMaxBytes = 128;
constexpr uint32_t kToolMaxSegments = 8;
constexpr size_t kToolSchemaMaxBytes = 64u * 1024u;
constexpr size_t kToolDescriptionMaxBytes = 4u * 1024u;

/* One run request.  `source` must be JavaScript; `chunk_name` appears in
 * errors/stack traces and must not contain host absolute paths. */
struct RunSpec {
    Language language = Language::javascript;
    RunMode mode = RunMode::function_body;
    kimix::string_view source;
    kimix::string_view chunk_name = "script.js";
};

/* A host tool invocation, as the sandbox sees it.  Pure data: no engine
 * handle or value type, no pointer into the interpreter.  `id` is unique for
 * the lifetime of a Sandbox (monotonically increasing across runs, so a stale
 * reply from an earlier run can never match a later call); `ordinal` is the
 * 1-based call index within the current run.  `name` and `args_json` are
 * borrowed views valid only for the duration of HostDispatcher::submit(). */
struct HostCall {
    uint64_t id = 0;
    uint64_t ordinal = 0;
    kimix::string_view name;
    kimix::string_view args_json;
};

/* The host's answer to one HostCall.  `id` MUST be the HostCall::id it answers
 * so out-of-order completions (Promise.all) settle the right pending Promise;
 * an unknown / duplicate / late id is silently discarded. */
struct HostReply {
    uint64_t id = 0;
    bool ok = false;
    kimix::string json;          /* result JSON when ok */
    kimix::string error_code;    /* business error code when !ok */
    kimix::string error_message; /* human-readable business error when !ok */
};

/* A thread-safe cancellation flag.  `cancel()` may be called from any thread;
 * `cancelled()` is the read side handed to HostDispatcher::wait(). */
class KIMIX_QJS_API CancelToken {
public:
    CancelToken() noexcept = default;
    ~CancelToken() = default;
    CancelToken(const CancelToken &) = delete;
    CancelToken &operator=(const CancelToken &) = delete;

    void cancel() noexcept { _cancelled.store(true, std::memory_order_release); }
    [[nodiscard]] bool cancelled() const noexcept {
        return _cancelled.load(std::memory_order_acquire);
    }
    void reset() noexcept { _cancelled.store(false, std::memory_order_release); }

private:
    std::atomic<bool> _cancelled{false};
};

/* Host-side dispatcher for asynchronous tool calls.  `submit` and `wait` are
 * called on the sandbox's thread; `cancel_in_flight` is called during teardown
 * (also on the sandbox's thread) whenever calls are still pending when the run
 * ends, fails or settles early. */
class KIMIX_QJS_API HostDispatcher {
public:
    virtual ~HostDispatcher() = default;

    /* Called on the sandbox's thread when the script invokes a tool.  The call
     * views are valid only for the duration of this call; copy what you need. */
    virtual void submit(const HostCall &call) = 0;

    /* Called on the sandbox's thread to wait for the next tool reply until the
     * absolute `deadline_ms` (kimix::Clock::now_ms() epoch; a huge value when
     * max_wall_ms < 0).  Returns false on timeout or when `cancel.cancelled()`
     * becomes true.  A late or unknown reply id is simply ignored by the
     * sandbox. */
    virtual bool wait(HostReply &out, double deadline_ms, const CancelToken &cancel) = 0;

    /* Cancel all in-flight host calls at the end of a run. */
    virtual void cancel_in_flight() = 0;
};

class KIMIX_QJS_API Sandbox {
public:
    explicit Sandbox(const Limits &limits = Limits{});
    ~Sandbox();

    /* Move-only (the implementation owns the per-sandbox state). */
    Sandbox(Sandbox &&other) noexcept;
    Sandbox &operator=(Sandbox &&other) noexcept;
    Sandbox(const Sandbox &) = delete;
    Sandbox &operator=(const Sandbox &) = delete;

    /* Register one tool under its dotted identifier path.  Strict validation:
     *   - non-empty, at most kToolNameMaxBytes bytes, at most kToolMaxSegments
     *     segments separated by '.', each matching [A-Za-z_$][A-Za-z0-9_$]*;
     *   - a segment must not be one of the reserved JS names (__proto__,
     *     constructor, prototype, toString, valueOf, hasOwnProperty, then);
     *   - duplicate names and prefix collisions (binding both "foo" and
     *     "foo.bar") are rejected;
     *   - params_schema / result_schema are bounded by kToolSchemaMaxBytes and
     *     description by kToolDescriptionMaxBytes.
     * Returns false without changing the bound set when any rule fails.  Must
     * not be called concurrently with a run on the same Sandbox. */
    [[nodiscard]] bool bind_tool(const ToolSpec &spec);

    /* Compile and run `spec.source` in a fresh runtime and context.  Never
     * throws; a concurrent call on the same Sandbox returns Status::internal.
     * Language::typescript is rejected with Status::typecheck (the caller must
     * statically check and erase TypeScript first). */
    Result run(const RunSpec &spec, HostDispatcher &dispatcher);

    /* Ask the in-flight run to abort (thread-safe).  This flips the CancelToken
     * passed to HostDispatcher::wait(), so a run blocked on a host reply wakes
     * immediately.  Cleared at the start of the next run. */
    void cancel() noexcept;

    /* true while a run() is in flight on this Sandbox. */
    [[nodiscard]] bool busy() const noexcept;

    [[nodiscard]] const Limits &limits() const noexcept;

private:
    struct Impl;
    kimix::unique_ptr<Impl> _impl;
};

} // namespace kimix::qjs

#endif /* KIMIX_QJS_SANDBOX_H */
