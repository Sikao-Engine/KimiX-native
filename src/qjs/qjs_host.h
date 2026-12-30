/*
 * qjs_host.h -- INTERNAL: the host tool surface of the QuickJS sandbox
 * (kimix-qjs): the frozen `tools.*` namespace tree, the `ToolError` class and
 * the Promise bridge.
 *
 * One HostBridgeState lives on the stack of `detail::run_script` for the
 * duration of a single run and is pointed at by RunState::host.  The install
 * step (host_install) builds:
 *
 *   - `globalThis.ToolError`: an Error subclass (Error class objects with a
 *     ToolError.prototype in the chain), whose instances carry own `name`,
 *     `code` and `message` properties.  The class is frozen; the global is
 *     enumerable, non-writable and non-configurable.
 *   - `globalThis.tools`: a recursively frozen tree of null-prototype namespace
 *     objects built from the bound ToolSpecs in deterministic sorted order.
 *     Each leaf is a C function created with JS_NewCFunctionData2 carrying its
 *     tool index; the root is always present (an empty frozen object when no
 *     tool is bound) and there is NO dynamic `tools.call(name, args)` entry.
 *
 * Calling a leaf returns a Promise created with JS_NewPromiseCapability and
 * submits a HostCall to the dispatcher (host_apply_reply settles it later on
 * the same QuickJS thread when the matching HostReply arrives).  Host business
 * failures reject with ToolError (catchable); sandbox violations (bad argument
 * values, call budgets, invalid host JSON, oversized results) latch a sticky
 * Status and are never catchable.
 *
 * No public header includes this one: it is internal to src/qjs and includes
 * the engine boundary through qjs_state.h.
 */
#pragma once
#ifndef KIMIX_QJS_HOST_H
#define KIMIX_QJS_HOST_H

#include <cstdint>

#include <core/stl/string.h>
#include <core/stl/unordered_map.h>
#include <core/stl/vector.h>

#include <qjs/qjs_sandbox.h>
#include <qjs/qjs_state.h>

namespace kimix::qjs::detail {

/* One pending tool Promise waiting for its HostReply. */
struct PendingHostCall {
    uint64_t id = 0;
    uint64_t ordinal = 0;
    JSValue resolve_fn = JS_UNDEFINED;
    JSValue reject_fn = JS_UNDEFINED;
};

struct HostBridgeState {
    const kimix::vector<ToolSpec> *tools = nullptr;
    HostDispatcher *dispatcher = nullptr;
    const CancelToken *cancel = nullptr;
    /* Shared with Sandbox::Impl; monotonic across runs so a late reply from an
     * earlier run can never match a call of a later run. */
    uint64_t *next_call_id = nullptr;
    /* Owned references to the installed ToolError constructor / prototype. */
    JSValue tool_error_ctor = JS_UNDEFINED;
    JSValue tool_error_proto = JS_UNDEFINED;
    /* Pending promises keyed by HostCall::id. */
    kimix::unordered_map<uint64_t, PendingHostCall> pending;
    uint64_t host_calls = 0;
};

/* Install `ToolError` and the frozen `tools.*` namespace tree on an already
 * built environment (qjs_env::build_environment ran first).  Returns false on
 * failure with a short reason in `error_detail`; the caller tears the context
 * down. */
[[nodiscard]] bool host_install(JSContext *ctx, RunState &state, HostBridgeState &bridge,
                                kimix::string &error_detail);

/* Settle the pending Promise matching `reply.id` on the QuickJS thread.
 * Unknown / duplicate / late ids are silently discarded (returns true).
 * Returns false when a sticky violation was latched (oversized or invalid
 * result JSON, OOM, or an already-latched violation). */
[[nodiscard]] bool host_apply_reply(JSContext *ctx, RunState &state, HostBridgeState &bridge,
                                    HostReply &reply);

/* Free every JSValue the bridge owns (remaining pending resolving functions and
 * the ToolError references).  Must run before JS_FreeContext. */
void host_release(JSContext *ctx, HostBridgeState &bridge) noexcept;

} // namespace kimix::qjs::detail

#endif /* KIMIX_QJS_HOST_H */
