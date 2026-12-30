/*
 * qjs_state.h -- INTERNAL: per-run state shared by the sandbox modules.
 *
 * One RunState lives on the stack of `detail::run_script` for the duration of a
 * single run and is installed as the JSContext opaque pointer
 * (JS_SetContextOpaque).  Every C callback the guest can reach (console.*,
 * Math.random, the interrupt handler through its opaque) reads its per-run
 * state from here -- there is NO global mutable state, so concurrent Sandboxes
 * are fully independent.
 */
#pragma once
#ifndef KIMIX_QJS_STATE_H
#define KIMIX_QJS_STATE_H

#include <atomic>
#include <cstdint>

#include <core/stl/string.h>
#include <core/stl/vector.h>

#include <qjs/qjs_alloc.h>
#include <qjs/qjs_error.h>
#include <qjs/qjs_sandbox.h>
#include <qjs/qjs_status.h>

namespace kimix::qjs::detail {

/* Values captured from the pristine environment before any guest code runs.
 * All are reference-counted JSValues owned by the run; release with
 * env_state_free before JS_FreeContext. */
struct EnvState {
    JSValue object_proto = JS_UNDEFINED; /* %Object.prototype% */
    JSValue array_proto = JS_UNDEFINED;  /* %Array.prototype% */
    JSValue error_stack_getter = JS_UNDEFINED; /* native Error.prototype.stack getter */
    JSClassID object_class_id = 0;       /* class id of a plain object */
    JSClassID array_class_id = 0;        /* class id of an Array */
};

struct HostBridgeState;

struct RunState {
    const Limits *limits = nullptr;
    AllocState *alloc = nullptr;
    StickyState sticky;
    EnvState env;

    /* Host tool surface state (valid only while the run is in flight; owned by
     * run_script's stack frame, see qjs_host.h). */
    HostBridgeState *host = nullptr;

    /* Captured console output (bounded by limits->max_output_bytes). */
    kimix::string output;

    /* Deterministic Math.random state (fixed seed per run, splitmix64). */
    uint64_t rng_state = 0x9E3779B97F4A7C15ull;

    /* Cancellation token owned by Sandbox::Impl (may be flipped from any
     * thread; also handed to HostDispatcher::wait). */
    CancelToken *cancel = nullptr;

    /* Timing: wall clock origin and accumulated JS interpreter slices. */
    double wall_start_ms = 0.0;
    double js_used_ms = 0.0;
    double js_slice_start_ms = 0.0;
    bool in_js = false;

    uint64_t microtasks = 0;
};

/* Start/end one interpreter slice (JS_Eval / JS_EvalFunction /
 * JS_ExecutePendingJob).  While a slice is open the interrupt handler charges
 * the live time against max_js_ms. */
inline void run_begin_js_slice(RunState &state, double now_ms) noexcept {
    state.js_slice_start_ms = now_ms;
    state.in_js = true;
}

inline void run_end_js_slice(RunState &state, double now_ms) noexcept {
    if (state.in_js) {
        if (now_ms > state.js_slice_start_ms) {
            state.js_used_ms += now_ms - state.js_slice_start_ms;
        }
        state.in_js = false;
    }
}

/* Free the captured EnvState values (must run before JS_FreeContext). */
void env_state_free(JSContext *ctx, EnvState &env) noexcept;

} // namespace kimix::qjs::detail

#endif /* KIMIX_QJS_STATE_H */
