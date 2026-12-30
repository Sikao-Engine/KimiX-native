/*
 * qjs_value_js.h -- INTERNAL: JS <-> boundary Value marshalling declarations
 * (includes the QuickJS boundary header qjs_engine.h via qjs_state.h).
 *
 * Implemented in qjs_value.cpp:
 *   - js_value_to_boundary: C-level JS -> canonical JSON serializer.  Never
 *     calls guest JSON.stringify / toString.  Rejects (sticky Status::limit):
 *     undefined, function, symbol, BigInt, NaN/+-Infinity, cyclic objects,
 *     accessor properties (without invoking them), symbol keys, non-plain
 *     objects (Date/Map/Set/RegExp/Error/Promise/Proxy/TypedArray/ArrayBuffer,
 *     class instances, arrays whose prototype is not Array.prototype) and
 *     anything past the byte / string / depth / node budgets.
 *   - json_to_js_value: strict JSON reader (host -> JS).  Same strict rules
 *     and caps as qjs_value.h; checks memory headroom before materialising JS
 *     values.
 */
#pragma once
#ifndef KIMIX_QJS_VALUE_JS_H
#define KIMIX_QJS_VALUE_JS_H

#include <qjs/qjs_state.h>
#include <qjs/qjs_value.h>

namespace kimix::qjs::detail {

/* JsonCaps derived from Limits for a boundary result. */
inline JsonCaps json_caps_from_limits(const Limits &limits) noexcept {
    JsonCaps caps;
    caps.max_bytes = limits.max_result_bytes;
    caps.max_string = limits.max_string_bytes;
    caps.max_depth = limits.max_result_depth;
    caps.max_nodes = limits.max_result_nodes;
    return caps;
}

/* JsonCaps for the two host-tool directions: arguments are bounded by
 * max_host_arg_bytes, replies by max_host_result_bytes; both share the string
 * / depth / node caps of a boundary result. */
inline JsonCaps host_arg_caps_from_limits(const Limits &limits) noexcept {
    JsonCaps caps;
    caps.max_bytes = limits.max_host_arg_bytes;
    caps.max_string = limits.max_string_bytes;
    caps.max_depth = limits.max_result_depth;
    caps.max_nodes = limits.max_result_nodes;
    return caps;
}

inline JsonCaps host_result_caps_from_limits(const Limits &limits) noexcept {
    JsonCaps caps;
    caps.max_bytes = limits.max_host_result_bytes;
    caps.max_string = limits.max_string_bytes;
    caps.max_depth = limits.max_result_depth;
    caps.max_nodes = limits.max_result_nodes;
    return caps;
}

/* Convert `value` into `out` (scalars stay scalar; objects/arrays become
 * Value::Kind::json with canonical JSON text).  On failure returns false with
 * `state.sticky` latched (Status::limit, or Status::memory when the sandbox
 * allocator ran out of memory) and `out` cleared. */
[[nodiscard]] bool js_value_to_boundary(JSContext *ctx, JSValueConst value, RunState &state,
                                        Value &out);

/* Serialize `value` into canonical JSON under explicit caps (host tool
 * arguments).  `scope` names the value in generic limit messages ("result" when
 * null); `byte_limit_detail`, when non-null, is the exact detail reported for a
 * byte-cap overflow.  On failure returns false with state.sticky latched and
 * `out` cleared. */
[[nodiscard]] bool js_value_to_json_capped(JSContext *ctx, JSValueConst value, RunState &state,
                                           const JsonCaps &caps, const char *scope,
                                           const char *byte_limit_detail, kimix::string &out);

/* Parse strict JSON text and materialise it as a JS value in `*out` (owned).
 * On failure returns false, sets `*out = JS_UNDEFINED` and latches a sticky
 * error (Status::limit for malformed/over-cap text, Status::memory when the
 * estimated JS heap does not fit the remaining budget). */
[[nodiscard]] bool json_to_js_value(JSContext *ctx, kimix::string_view json, const JsonCaps &caps,
                                    RunState &state, JSValue *out);

/* Largest estimated JS heap cost (bytes) of the strict JSON text, or 0 when
 * the text is invalid (detail says why).  Exposed for internal callers that
 * want to pre-check memory before calling json_to_js_value. */
[[nodiscard]] bool estimate_json_build_bytes(kimix::string_view json, const JsonCaps &caps,
                                             size_t *out_bytes, kimix::string *detail) noexcept;

} // namespace kimix::qjs::detail

#endif /* KIMIX_QJS_VALUE_JS_H */
