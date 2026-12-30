/*
 * qjs_engine.h -- INTERNAL: the single include point for the vendored QuickJS C API.
 *
 * Only translation units inside src/qjs include this header; every other
 * header of the module (qjs_sandbox.h, qjs_status.h) is QuickJS-free.  The
 * public surface never sees JSValue / JSContext and no consumer outside
 * src/qjs may include <quickjs.h> (enforced by scripts/check_quickjs_sandbox.py).
 *
 * This header declares the internal entry point of qjs_run.cpp (the single
 * evaluation/event-pump boundary) and is the include boundary for the internal
 * modules qjs_alloc.*, qjs_error.*, qjs_env.*, qjs_host.*, qjs_state.h,
 * qjs_value.h and qjs_value_js.h.
 */
#pragma once
#ifndef KIMIX_QJS_ENGINE_H
#define KIMIX_QJS_ENGINE_H

#include <cstdint>

/* QuickJS-ng v0.19.0, included from the src/ext/quickjs-ng submodule.  This is
 * the ONLY header in the module allowed to include it. */
#include <quickjs.h>

#include <core/stl/vector.h>

#include <qjs/qjs_sandbox.h>
#include <qjs/qjs_status.h>

namespace kimix::qjs::detail {

/* INTERNAL: run one JavaScript request on a fresh JSRuntime/JSContext.
 * `tools` are the bound ToolSpecs (sorted by the host installer), `cancel` is
 * the sandbox's cancellation token (also handed to HostDispatcher::wait), and
 * `next_call_id` is the Sandbox-owned monotonic HostCall id counter so a stale
 * reply from an earlier run can never match a later call.  Implemented in
 * qjs_run.cpp. */
Result run_script(const Limits &limits, const RunSpec &spec, const kimix::vector<ToolSpec> &tools,
                  CancelToken &cancel, uint64_t *next_call_id, HostDispatcher &dispatcher);

} // namespace kimix::qjs::detail

#endif /* KIMIX_QJS_ENGINE_H */
