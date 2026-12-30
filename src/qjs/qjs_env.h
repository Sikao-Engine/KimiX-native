/*
 * qjs_env.h -- INTERNAL: the bare JS environment builder (kimix-qjs).
 *
 * build_environment() installs a SELECTIVE set of QuickJS intrinsics on a raw
 * context (JS_NewContextRaw already created the minimum prototypes):
 *   BaseObjects, Date, RegExp, JSON, Proxy, MapSet, Promise, TypedArrays
 * and deliberately NOT:
 *   Eval (no eval / Function code path, ctx->eval_internal stays NULL),
 *   WeakRef (no WeakRef / FinalizationRegistry),
 *   AToB / Performance (no extra host-ish globals), no quickjs-libc modules,
 *   no module loader (import() rejects).
 *
 * TypedArrays in quickjs-ng v0.19.0 also installs SharedArrayBuffer and (when
 * CONFIG_ATOMICS is on) Atomics, so this builder explicitly deletes both
 * globals and verifies they are gone.
 *
 * It also severs the dynamic-code constructor references (Function.prototype
 * .constructor and the Generator/Async/AsyncGenerator function prototypes'
 * constructor properties), deletes every dangerous global, installs
 * `console.{log,info,warn,error}` capturing into Result::output without
 * touching stdout/stderr, replaces Math.random with a fixed-seed splitmix64
 * PRNG, and captures the pristine prototypes / native Error.prototype.stack
 * getter used by the value marshaller.
 *
 * The frozen `tools.*` namespace tree and the `ToolError` class are installed
 * right after this builder by qjs_host.* (host_install), so this module never
 * needs to know which tools are bound.
 */
#pragma once
#ifndef KIMIX_QJS_ENV_H
#define KIMIX_QJS_ENV_H

#include <qjs/qjs_state.h>

namespace kimix::qjs::detail {

/* Build the P1 sandbox environment on an already-created raw JSContext whose
 * context opaque is `&state`.  Returns false on failure with a short reason in
 * `error_detail` (a pending QuickJS exception, if any, is left for the caller
 * to clear). */
[[nodiscard]] bool build_environment(JSContext *ctx, RunState &state, kimix::string &error_detail);

} // namespace kimix::qjs::detail

#endif /* KIMIX_QJS_ENV_H */
