/*
 * qjs_run.cpp -- THE single evaluation / event-pump boundary of the QuickJS
 * sandbox (kimix-qjs).
 *
 * One run:
 *   1. validates the request (language / source length / pre-cancel),
 *   2. creates a fresh JSRuntime through the budgeted allocator, sets the
 *      memory limit, max stack size and interrupt handler,
 *   3. creates a raw JSContext, builds the bare environment (qjs_env) and
 *      installs ToolError + the frozen `tools.*` tree (qjs_host),
 *   4. compiles (COMPILE_ONLY) and executes the wrapped source,
 *   5. pumps the event loop: drains pending microtask jobs under the JS/wall
 *      budgets, microtask cap and cancellation flag; while the function_body
 *      result Promise is still pending and host calls are in flight it waits
 *      via HostDispatcher::wait (wait time is NOT charged to max_js_ms) and
 *      settles the matching Promise on this thread (host_apply_reply),
 *   6. extracts the completion value (function_body: the settled Promise
 *      result; script: the completion value) into the boundary Value,
 *   7. tears down: cancels still-pending host calls, releases every JSValue,
 *      frees the context and runtime in reverse order and records stats
 *      (including memory_leaked == live bytes left after free).
 *
 * Every interpreter call is bracketed by run_begin/end_js_slice so the
 * interrupt handler charges only real JS execution time against max_js_ms;
 * max_wall_ms, cancel() and the microtask cap are checked by the pump too.
 * The sticky violation (qjs_error.h) always wins over a caught JS exception.
 */
#include <atomic>
#include <cmath>
#include <cstring>

#include <core/clock.h>

#include <qjs/qjs_env.h>
#include <qjs/qjs_error.h>
#include <qjs/qjs_engine.h>
#include <qjs/qjs_host.h>
#include <qjs/qjs_state.h>
#include <qjs/qjs_value_js.h>

namespace kimix::qjs::detail {

namespace src_qjs_qjs_run {

constexpr const char *kFunctionBodyPrefix = "(async () => { \"use strict\";\n";
constexpr const char *kFunctionBodySuffix = "\n})()";
constexpr uint32_t kFunctionBodyLineOffset = 1; /* one newline in the prefix */

/* QuickJS calls this periodically from bytecode loops (and compiled regexp
 * execution).  Returning non-zero throws an uncatchable interruption. */
int run_interrupt_handler(JSContext *ctx, void *opaque) {
    (void)ctx;
    RunState *state = static_cast<RunState *>(opaque);
    if (state == nullptr) {
        return 0;
    }
    if (state->sticky.is_set()) {
        return 1;
    }
    if (state->cancel != nullptr && state->cancel->cancelled()) {
        sticky_set(state->sticky, Status::cancelled, "the host cancelled this run");
        return 1;
    }
    const double now = kimix::Clock::now_ms();
    if (state->limits->max_wall_ms >= 0.0 && now - state->wall_start_ms > state->limits->max_wall_ms) {
        sticky_set(state->sticky, Status::timeout, "wall time budget exceeded");
        return 1;
    }
    if (state->in_js && state->limits->max_js_ms >= 0.0) {
        const double slice = (now > state->js_slice_start_ms) ? (now - state->js_slice_start_ms) : 0.0;
        if (state->js_used_ms + slice > state->limits->max_js_ms) {
            sticky_set(state->sticky, Status::timeout, "JS time budget exceeded");
            return 1;
        }
    }
    return 0;
}

void run_clear_pending_exception(JSContext *ctx) noexcept {
    if (JS_HasException(ctx)) {
        JSValue exc = JS_GetException(ctx);
        JS_FreeValue(ctx, exc);
    }
}

/* Latch Status::memory when the budgeted allocator denied any allocation and
 * no earlier sticky violation exists. */
void latch_oom_if_needed(RunState &state, const AllocState &alloc) noexcept {
    if (alloc.oom_sticky && !state.sticky.is_set()) {
        sticky_set(state.sticky, Status::memory, "the QuickJS runtime exhausted the memory budget");
    }
}

/* Same, but also recognises QuickJS's own out-of-memory exception thrown when
 * JS_SetMemoryLimit rejects a request before it reaches our allocator. */
void latch_oom_exception(JSContext *ctx, JSValueConst exc, RunState &state, const AllocState &alloc) {
    if (state.sticky.is_set()) {
        return;
    }
    if (alloc.oom_sticky || js_exception_is_oom(ctx, exc)) {
        sticky_set(state.sticky, Status::memory, "the QuickJS runtime exhausted the memory budget");
    }
}

uint32_t user_line(const JsExceptionInfo &info, const RunSpec &spec) noexcept {
    uint32_t line = info.line;
    if (spec.mode == RunMode::function_body && line > kFunctionBodyLineOffset) {
        line -= kFunctionBodyLineOffset;
    }
    return line;
}

/* Fill result.status/message from a JS exception unless a sticky violation is
 * already latched (the sticky value wins). */
void fill_exception_result(JSContext *ctx, JSValueConst exc, RunState &state, const RunSpec &spec,
                           const kimix::string &chunk, Status status, Result &result) {
    JsExceptionInfo info;
    read_js_exception(ctx, exc, state.env.error_stack_getter, info);
    if (state.sticky.is_set()) {
        return;
    }
    const uint32_t line = user_line(info, spec);
    result.status = status;
    result.message = compose_message(
        chunk, line, status,
        info.detail.empty() ? kimix::string_view("uncaught exception") : kimix::string_view(info.detail));
}

/* `-- Event pump helpers ------------------------------------------------ */

/* Check the sticky-external budgets shared by every pump step (cancel flag,
 * wall deadline, accumulated JS time).  Returns false when a sticky violation
 * was latched. */
bool pump_check_budgets(RunState &state, const Limits &limits, const CancelToken &cancel_token) {
    if (state.sticky.is_set()) {
        return false;
    }
    if (cancel_token.cancelled()) {
        sticky_set(state.sticky, Status::cancelled, "the host cancelled this run");
        return false;
    }
    const double now = kimix::Clock::now_ms();
    if (limits.max_wall_ms >= 0.0 && now - state.wall_start_ms > limits.max_wall_ms) {
        sticky_set(state.sticky, Status::timeout, "wall time budget exceeded");
        return false;
    }
    if (limits.max_js_ms >= 0.0 && state.js_used_ms > limits.max_js_ms) {
        sticky_set(state.sticky, Status::timeout, "JS time budget exceeded");
        return false;
    }
    return true;
}

/* Drain pending microtask jobs one at a time.  Returns false when the run
 * must stop (sticky violation or a job threw an exception, with `result` /
 * `failed` updated). */
bool pump_drain_microtasks(JSContext *ctx, JSRuntime *rt, RunState &state, const Limits &limits,
                           const CancelToken &cancel_token, const RunSpec &spec, const kimix::string &chunk,
                           AllocState &alloc, Result &result, bool &failed) {
    while (JS_IsJobPending(rt)) {
        if (!pump_check_budgets(state, limits, cancel_token)) {
            failed = true;
            return false;
        }
        if (state.microtasks >= limits.max_microtask_jobs) {
            sticky_set(state.sticky, Status::limit, "microtask job budget exceeded");
            failed = true;
            return false;
        }
        const double now = kimix::Clock::now_ms();
        JSContext *job_ctx = nullptr;
        run_begin_js_slice(state, now);
        const int job_ret = JS_ExecutePendingJob(rt, &job_ctx);
        run_end_js_slice(state, kimix::Clock::now_ms());
        latch_oom_if_needed(state, alloc);
        if (job_ret < 0) {
            JSContext *err_ctx = (job_ctx != nullptr) ? job_ctx : ctx;
            JSValue exc = JS_GetException(err_ctx);
            latch_oom_exception(err_ctx, exc, state, alloc);
            if (!state.sticky.is_set()) {
                fill_exception_result(err_ctx, exc, state, spec, chunk, Status::runtime, result);
            }
            JS_FreeValue(err_ctx, exc);
            failed = true;
            return false;
        }
        if (job_ret == 0) {
            break;
        }
        ++state.microtasks;
        if (state.sticky.is_set()) {
            failed = true;
            return false;
        }
        if (limits.max_js_ms >= 0.0 && state.js_used_ms > limits.max_js_ms) {
            sticky_set(state.sticky, Status::timeout, "JS time budget exceeded");
            failed = true;
            return false;
        }
    }
    return true;
}

/* Wait for one host reply and settle the matching pending Promise.  The wait
 * itself is excluded from js_ms; only the resolve/reject call is charged. */
bool pump_wait_and_apply(JSContext *ctx, RunState &state, const Limits &limits, const CancelToken &cancel_token,
                         HostDispatcher &dispatcher, HostBridgeState &bridge, AllocState &alloc,
                         double wall_start_ms, Result &result, bool &failed) {
    if (!pump_check_budgets(state, limits, cancel_token)) {
        failed = true;
        return false;
    }
    const double deadline_ms = (limits.max_wall_ms >= 0.0) ? (wall_start_ms + limits.max_wall_ms) : 1.0e300;
    HostReply reply;
    const bool got = dispatcher.wait(reply, deadline_ms, cancel_token);
    if (!got) {
        if (cancel_token.cancelled()) {
            sticky_set(state.sticky, Status::cancelled, "the host cancelled this run");
        } else if (limits.max_wall_ms >= 0.0 &&
                   kimix::Clock::now_ms() - wall_start_ms >= limits.max_wall_ms) {
            sticky_set(state.sticky, Status::timeout, "wall time budget exceeded");
        } else {
            /* The interface promises false only on timeout/cancel; a dispatcher
             * returning false early must not spin the pump or silently end the
             * run as a success. */
            sticky_set(state.sticky, Status::internal,
                       "host dispatcher wait returned without a reply before the deadline");
        }
        failed = true;
        return false;
    }
    run_begin_js_slice(state, kimix::Clock::now_ms());
    host_apply_reply(ctx, state, bridge, reply);
    run_end_js_slice(state, kimix::Clock::now_ms());
    latch_oom_if_needed(state, alloc);
    if (state.sticky.is_set()) {
        failed = true;
        return false;
    }
    return true;
}

void teardown(JSContext *ctx, JSRuntime *rt, RunState &state, AllocState &alloc, HostBridgeState &bridge,
              HostDispatcher &dispatcher) {
    /* Every still-pending call is cancelled once; its late reply will never
     * reach a JSValue because host_release frees the resolving functions and
     * the context is destroyed right after. */
    if (!bridge.pending.empty()) {
        dispatcher.cancel_in_flight();
    }
    if (ctx != nullptr) {
        host_release(ctx, bridge);
        env_state_free(ctx, state.env);
        JS_FreeContext(ctx);
    }
    if (rt != nullptr) {
        JS_FreeRuntime(rt);
    }
    state.alloc = &alloc; /* kept valid; stats are read by the caller */
}

} // namespace src_qjs_qjs_run
using namespace src_qjs_qjs_run;

Result run_script(const Limits &limits, const RunSpec &spec, const kimix::vector<ToolSpec> &tools,
                  CancelToken &cancel_token, uint64_t *next_call_id, HostDispatcher &dispatcher) {
    Result result;
    kimix::Clock wall_clock;
    const double wall_start_ms = kimix::Clock::now_ms();

    if (spec.language != Language::javascript) {
        result.status = Status::typecheck;
        result.message = compose_message(
            sanitize_chunk_name(spec.chunk_name), 1, Status::typecheck,
            "TypeScript source must be statically checked and erased before reaching qjs::Sandbox");
        result.stats.wall_ms = wall_clock.toc();
        return result;
    }
    const kimix::string chunk = sanitize_chunk_name(spec.chunk_name);
    if (spec.source.size() > limits.max_source_bytes) {
        result.status = Status::limit;
        result.message = compose_message(chunk, 1, Status::limit, "source exceeds max_source_bytes");
        result.stats.wall_ms = wall_clock.toc();
        return result;
    }
    if (cancel_token.cancelled()) {
        result.status = Status::cancelled;
        result.message = compose_message(chunk, 1, Status::cancelled, "the host cancelled this run");
        result.stats.wall_ms = wall_clock.toc();
        return result;
    }

    /* JS_Eval requires a NUL-terminated input buffer. */
    kimix::string source_copy;
    source_copy.assign(spec.source.data(), spec.source.size());
    kimix::string wrapped;
    const char *input = nullptr;
    size_t input_len = 0;
    if (spec.mode == RunMode::function_body) {
        wrapped.reserve(std::strlen(kFunctionBodyPrefix) + source_copy.size() +
                        std::strlen(kFunctionBodySuffix));
        wrapped.append(kFunctionBodyPrefix);
        wrapped.append(source_copy.data(), source_copy.size());
        wrapped.append(kFunctionBodySuffix);
        input = wrapped.c_str();
        input_len = wrapped.size();
    } else {
        input = source_copy.c_str();
        input_len = source_copy.size();
    }

    AllocState alloc;
    alloc_state_init(alloc, limits.max_memory_bytes);
    RunState state;
    state.limits = &limits;
    state.alloc = &alloc;
    state.cancel = &cancel_token;
    state.wall_start_ms = wall_start_ms;

    HostBridgeState bridge;
    bridge.tools = &tools;
    bridge.dispatcher = &dispatcher;
    bridge.cancel = &cancel_token;
    bridge.next_call_id = next_call_id;
    state.host = &bridge;

    JSRuntime *rt = JS_NewRuntime2(&alloc_functions(), &alloc);
    if (rt == nullptr) {
        result.status = Status::memory;
        result.message = compose_message(chunk, 1, Status::memory, "failed to create the QuickJS runtime");
        result.stats.memory_peak = alloc.peak;
        result.stats.memory_leaked = alloc.live;
        result.stats.wall_ms = wall_clock.toc();
        return result;
    }
    JS_SetMemoryLimit(rt, limits.max_memory_bytes);
    JS_SetMaxStackSize(rt, limits.max_stack_bytes);
    JS_SetInterruptHandler(rt, &run_interrupt_handler, &state);

    JSContext *ctx = JS_NewContextRaw(rt);
    if (ctx == nullptr) {
        JS_FreeRuntime(rt);
        result.status = Status::memory;
        result.message = compose_message(chunk, 1, Status::memory, "failed to create the QuickJS context");
        result.stats.memory_peak = alloc.peak;
        result.stats.memory_leaked = alloc.live;
        result.stats.wall_ms = wall_clock.toc();
        return result;
    }
    JS_SetContextOpaque(ctx, &state);

      /* ---- environment + host surface ------------------------------------ */
      kimix::string env_error;
      if (!build_environment(ctx, state, env_error) || !host_install(ctx, state, bridge, env_error)) {
          run_clear_pending_exception(ctx);
          if (state.sticky.is_set()) {
              /* The interrupt handler is installed before the environment is
               * built, so a wall/JS deadline or a host cancel can fire inside
               * the trusted setup probes.  The sticky violation is the real
               * outcome; never mask it as INTERNAL. */
              result.status = state.sticky.status;
              result.message = compose_message(chunk, state.sticky.line, state.sticky.status,
                                               state.sticky.detail);
          } else {
              const Status env_status = alloc.oom_sticky ? Status::memory : Status::internal;
              kimix::string_view detail =
                  env_error.empty()
                      ? kimix::string_view("failed to build the sandbox environment")
                      : kimix::string_view(env_error);
              if (alloc.oom_sticky) {
                  detail = "out of memory while building the sandbox environment";
              }
              result.status = env_status;
              result.message = compose_message(chunk, 1, env_status, detail);
          }
          teardown(ctx, rt, state, alloc, bridge, dispatcher);
          result.stats.memory_peak = alloc.peak;
          result.stats.memory_leaked = alloc.live;
          result.stats.wall_ms = wall_clock.toc();
          return result;
      }

    bool failed = false;
    JSValue eval_result = JS_UNDEFINED;

    /* ---- compile ------------------------------------------------------- */
    run_begin_js_slice(state, kimix::Clock::now_ms());
    JSValue compiled = JS_Eval(ctx, input, input_len, chunk.c_str(),
                               JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY);
    run_end_js_slice(state, kimix::Clock::now_ms());
    latch_oom_if_needed(state, alloc);
    if (JS_IsException(compiled)) {
        failed = true;
        JSValue exc = JS_GetException(ctx);
        latch_oom_exception(ctx, exc, state, alloc);
        if (!state.sticky.is_set()) {
            fill_exception_result(ctx, exc, state, spec, chunk, Status::syntax, result);
        }
        JS_FreeValue(ctx, exc);
    } else if (state.sticky.is_set()) {
        failed = true;
        JS_FreeValue(ctx, compiled);
    } else {
        /* ---- execute --------------------------------------------------- */
        run_begin_js_slice(state, kimix::Clock::now_ms());
        eval_result = JS_EvalFunction(ctx, compiled); /* consumes compiled */
        run_end_js_slice(state, kimix::Clock::now_ms());
        latch_oom_if_needed(state, alloc);
        if (JS_IsException(eval_result)) {
            failed = true;
            JSValue exc = JS_GetException(ctx);
            latch_oom_exception(ctx, exc, state, alloc);
            if (!state.sticky.is_set()) {
                fill_exception_result(ctx, exc, state, spec, chunk, Status::runtime, result);
            }
            JS_FreeValue(ctx, exc);
            eval_result = JS_UNDEFINED;
        } else if (state.sticky.is_set()) {
            failed = true;
        }
    }

    /* ---- event pump: microtasks + async host calls --------------------- */
    while (!failed && !state.sticky.is_set()) {
        if (!pump_drain_microtasks(ctx, rt, state, limits, cancel_token, spec, chunk, alloc, result, failed)) {
            break;
        }
        if (failed || state.sticky.is_set()) {
            break;
        }
        if (spec.mode == RunMode::function_body) {
            if (JS_IsPromise(eval_result)) {
                const JSPromiseStateEnum promise_state = JS_PromiseState(ctx, eval_result);
                if (promise_state == JS_PROMISE_FULFILLED || promise_state == JS_PROMISE_REJECTED) {
                    break;
                }
            } else {
                /* Extraction below reports the internal error; no wait needed. */
                break;
            }
        }
        if (bridge.pending.empty()) {
            /* No in-flight host call can settle the Promise any more. */
            break;
        }
        if (!pump_wait_and_apply(ctx, state, limits, cancel_token, dispatcher, bridge, alloc, wall_start_ms,
                                 result, failed)) {
            break;
        }
    }

    /* ---- extract the completion value ---------------------------------- */
    if (!failed && !state.sticky.is_set()) {
        JSValue scalar = JS_UNDEFINED;
        bool scalar_owned = false;
        if (spec.mode == RunMode::function_body) {
            if (!JS_IsPromise(eval_result)) {
                failed = true;
                result.status = Status::internal;
                result.message =
                    compose_message(chunk, 1, Status::internal, "function body did not produce a Promise");
            } else {
                const JSPromiseStateEnum promise_state = JS_PromiseState(ctx, eval_result);
                if (promise_state == JS_PROMISE_FULFILLED) {
                    scalar = JS_PromiseResult(ctx, eval_result);
                    scalar_owned = true;
                } else if (promise_state == JS_PROMISE_REJECTED) {
                    JSValue reason = JS_PromiseResult(ctx, eval_result);
                    latch_oom_exception(ctx, reason, state, alloc);
                    if (!state.sticky.is_set()) {
                        fill_exception_result(ctx, reason, state, spec, chunk, Status::runtime, result);
                    }
                    JS_FreeValue(ctx, reason);
                    failed = true;
                } else if (promise_state == JS_PROMISE_PENDING) {
                    failed = true;
                    result.status = Status::runtime;
                    result.message = compose_message(
                        chunk, 1, Status::runtime, "promise remained pending with no in-flight host calls");
                } else {
                    failed = true;
                    result.status = Status::internal;
                    result.message =
                        compose_message(chunk, 1, Status::internal, "function body did not return a Promise");
                }
            }
        } else {
            scalar = eval_result; /* borrowed from eval_result */
        }
        if (!failed && !state.sticky.is_set()) {
            Value boundary;
            if (js_value_to_boundary(ctx, scalar, state, boundary) && !state.sticky.is_set() &&
                !alloc.oom_sticky) {
                result.value = static_cast<Value &&>(boundary);
            } else {
                result.value.clear();
                failed = true;
                latch_oom_if_needed(state, alloc);
            }
        }
        if (scalar_owned) {
            JS_FreeValue(ctx, scalar);
        }
    }

    /* ---- sticky violation wins ----------------------------------------- */
    latch_oom_if_needed(state, alloc);
    if (state.sticky.is_set()) {
        result.value.clear();
        result.status = state.sticky.status;
        result.message = compose_message(chunk, state.sticky.line, state.sticky.status, state.sticky.detail);
    } else if (result.status != Status::ok && result.message.empty()) {
        result.message = compose_message(chunk, 1, result.status, "sandbox failure");
    }

    if (!JS_IsException(eval_result)) {
        JS_FreeValue(ctx, eval_result);
    }
    result.output = static_cast<kimix::string &&>(state.output);
    const uint64_t host_calls = bridge.host_calls;
    teardown(ctx, rt, state, alloc, bridge, dispatcher);

    result.stats.memory_peak = alloc.peak;
    result.stats.memory_leaked = alloc.live;
    result.stats.host_calls = host_calls;
    result.stats.microtasks = state.microtasks;
    result.stats.js_ms = state.js_used_ms;
    result.stats.wall_ms = wall_clock.toc();
    return result;
}

} // namespace kimix::qjs::detail
