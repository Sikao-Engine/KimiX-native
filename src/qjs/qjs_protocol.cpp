/*
 * qjs_protocol.cpp -- wire-frame and message codec of the PTC worker protocol
 * (see qjs_protocol.h).
 *
 * Everything here is QuickJS-free and uses the vendored yyjson library with a
 * kimix::allocate / kimix::deallocate allocator.  Decoding is fail-closed:
 * invalid UTF-8, invalid strict JSON, duplicate or unknown keys, missing
 * fields, wrong types, unknown message types, wrong protocol version,
 * non-finite doubles and out-of-range limits / bounds all reject the message
 * with a short bounded reason.
 */
#include <qjs/qjs_protocol.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>

#include <yyjson.h>

#include <core/memory.h>

#include <qjs/qjs_value.h>

namespace kimix::qjs {

namespace src_qjs_qjs_protocol {

/* ---- gateway-backed yyjson allocator ------------------------------------ */

void *qjs_proto_yy_malloc(void *, size_t size) { return kimix::allocate(size); }

void *qjs_proto_yy_realloc(void *, void *ptr, size_t, size_t size) {
    return kimix::reallocate(ptr, size);
}

void qjs_proto_yy_free(void *, void *ptr) { kimix::deallocate(ptr); }

const yyjson_alc kQjsProtoAlc = {qjs_proto_yy_malloc, qjs_proto_yy_realloc, qjs_proto_yy_free,
                                 nullptr};

using QjsProtoDoc = std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)>;
using QjsProtoMutDoc = std::unique_ptr<yyjson_mut_doc, decltype(&yyjson_mut_doc_free)>;

/* ---- bounded error details ---------------------------------------------- */

void qjs_proto_detail_lit(kimix::string *detail, const char *text) noexcept {
    if (detail != nullptr) {
        detail->assign(text);
    }
}

void qjs_proto_detail_key(kimix::string *detail, const char *what, kimix::string_view key) noexcept {
    if (detail == nullptr) {
        return;
    }
    detail->assign(what);
    const size_t cap = (key.size() > 48) ? 48 : key.size();
    detail->append(key.data(), cap);
}

void qjs_proto_detail_cat(kimix::string *detail, const char *prefix,
                          kimix::string_view extra) noexcept {
    if (detail == nullptr) {
        return;
    }
    detail->assign(prefix);
    const size_t cap = (extra.size() > 96) ? 96 : extra.size();
    detail->append(extra.data(), cap);
}

/* ---- numeric / enum helpers --------------------------------------------- */

bool qjs_proto_range_u64(uint64_t v, uint64_t lo, uint64_t hi) noexcept { return v >= lo && v <= hi; }

bool qjs_proto_range_double(double v, double lo, double hi) noexcept {
    return std::isfinite(v) && v >= lo && v <= hi;
}

const char *qjs_proto_value_kind_name(Value::Kind kind) noexcept {
    switch (kind) {
    case Value::Kind::null: return "null";
    case Value::Kind::boolean: return "boolean";
    case Value::Kind::number: return "number";
    case Value::Kind::string: return "string";
    case Value::Kind::json: return "json";
    }
    return nullptr;
}

bool qjs_proto_value_kind_from_name(kimix::string_view name, Value::Kind &out) noexcept {
    static const Value::Kind kKinds[] = {Value::Kind::null, Value::Kind::boolean,
                                         Value::Kind::number, Value::Kind::string,
                                         Value::Kind::json};
    for (Value::Kind kind : kKinds) {
        const char *text = qjs_proto_value_kind_name(kind);
        if (text != nullptr && name == kimix::string_view(text)) {
            out = kind;
            return true;
        }
    }
    return false;
}

const char *qjs_proto_run_mode_name(RunMode mode) noexcept {
    switch (mode) {
    case RunMode::function_body: return "function_body";
    case RunMode::script: return "script";
    }
    return nullptr;
}

bool qjs_proto_run_mode_from_name(kimix::string_view name, RunMode &out) noexcept {
    if (name == kimix::string_view("function_body")) {
        out = RunMode::function_body;
        return true;
    }
    if (name == kimix::string_view("script")) {
        out = RunMode::script;
        return true;
    }
    return false;
}

bool qjs_proto_status_known(Status status) noexcept {
    static const Status kStatuses[] = {
        Status::ok,        Status::syntax,  Status::typecheck, Status::runtime, Status::memory,
        Status::timeout,   Status::cancelled, Status::limit,   Status::worker,  Status::internal,
    };
    for (Status known : kStatuses) {
        if (known == status) {
            return true;
        }
    }
    return false;
}

bool qjs_proto_status_from_name(kimix::string_view name, Status &out) noexcept {
    static const Status kStatuses[] = {
        Status::ok,        Status::syntax,  Status::typecheck, Status::runtime, Status::memory,
        Status::timeout,   Status::cancelled, Status::limit,   Status::worker,  Status::internal,
    };
    for (Status known : kStatuses) {
        if (name == kimix::string_view(status_name(known))) {
            out = known;
            return true;
        }
    }
    return false;
}

/* ---- tool-name / tool-list validation ----------------------------------- */

bool qjs_proto_segment_reserved(kimix::string_view segment) noexcept {
    static const kimix::string_view kReserved[] = {
        "__proto__", "constructor", "prototype", "toString",
        "valueOf",   "hasOwnProperty", "then",
    };
    for (kimix::string_view reserved : kReserved) {
        if (segment == reserved) {
            return true;
        }
    }
    return false;
}

bool qjs_proto_validate_tool_name(kimix::string_view name) noexcept {
    if (name.empty() || name.size() > kToolNameMaxBytes) {
        return false;
    }
    uint32_t segment_depth = 0;
    size_t segment_start = 0;
    for (size_t i = 0; i <= name.size(); ++i) {
        const bool end = (i == name.size());
        const bool dot = (!end && name[i] == '.');
        if (!end && !dot) {
            continue;
        }
        const size_t len = i - segment_start;
        if (len == 0) {
            return false;
        }
        ++segment_depth;
        if (segment_depth > kToolMaxSegments) {
            return false;
        }
        const char first = name[segment_start];
        const bool first_ok = (first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z') ||
                              first == '_' || first == '$';
        if (!first_ok) {
            return false;
        }
        for (size_t j = segment_start + 1; j < i; ++j) {
            const char c = name[j];
            const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                            (c >= '0' && c <= '9') || c == '_' || c == '$';
            if (!ok) {
                return false;
            }
        }
        if (qjs_proto_segment_reserved(kimix::string_view(name.data() + segment_start, len))) {
            return false;
        }
        segment_start = i + 1;
    }
    return segment_depth > 0;
}

bool qjs_proto_tool_paths_collide(kimix::string_view a, kimix::string_view b) noexcept {
    if (a == b) {
        return true;
    }
    const auto under = [](kimix::string_view prefix, kimix::string_view full) {
        return full.size() > prefix.size() + 1 && full[prefix.size()] == '.' &&
               full.substr(0, prefix.size()) == prefix;
    };
    return under(a, b) || under(b, a);
}

bool qjs_proto_tools_valid_impl(const kimix::vector<ToolSpec> &tools,
                                kimix::string *detail) noexcept {
    if (tools.size() > kProtocolMaxTools) {
        qjs_proto_detail_lit(detail, "too many tools");
        return false;
    }
    for (size_t i = 0; i < tools.size(); ++i) {
        const ToolSpec &spec = tools[i];
        if (!qjs_proto_validate_tool_name(kimix::string_view(spec.name.data(), spec.name.size()))) {
            qjs_proto_detail_lit(detail, "invalid tool name");
            return false;
        }
        if (spec.params_schema.size() > kToolSchemaMaxBytes ||
            spec.result_schema.size() > kToolSchemaMaxBytes) {
            qjs_proto_detail_lit(detail, "tool schema exceeds kToolSchemaMaxBytes");
            return false;
        }
        if (spec.description.size() > kToolDescriptionMaxBytes) {
            qjs_proto_detail_lit(detail, "tool description exceeds kToolDescriptionMaxBytes");
            return false;
        }
        for (size_t j = 0; j < i; ++j) {
            if (qjs_proto_tool_paths_collide(
                    kimix::string_view(tools[j].name.data(), tools[j].name.size()),
                    kimix::string_view(spec.name.data(), spec.name.size()))) {
                qjs_proto_detail_lit(detail, "duplicate or colliding tool names");
                return false;
            }
        }
    }
    return true;
}

/* ---- Limits bounds ------------------------------------------------------ */

bool qjs_proto_limits_valid_impl(const Limits &limits, kimix::string *detail) noexcept {
    const uint64_t gib = 1024ull * 1024ull * 1024ull;
    const uint64_t mib = 1024ull * 1024ull;
    if (!qjs_proto_range_u64(limits.max_source_bytes, 1, kProtocolMaxSourceBytes)) {
        qjs_proto_detail_lit(detail, "limits.max_source_bytes out of range");
        return false;
    }
    if (!qjs_proto_range_u64(limits.max_memory_bytes, 1, 8 * gib)) {
        qjs_proto_detail_lit(detail, "limits.max_memory_bytes out of range");
        return false;
    }
    if (!qjs_proto_range_u64(limits.max_stack_bytes, 1, 256 * mib)) {
        qjs_proto_detail_lit(detail, "limits.max_stack_bytes out of range");
        return false;
    }
    if (!qjs_proto_range_u64(limits.max_output_bytes, 0, 4 * mib)) {
        qjs_proto_detail_lit(detail, "limits.max_output_bytes out of range");
        return false;
    }
    if (!qjs_proto_range_u64(limits.max_result_bytes, 1, kProtocolMaxTextBytes)) {
        qjs_proto_detail_lit(detail, "limits.max_result_bytes out of range");
        return false;
    }
    if (!qjs_proto_range_u64(limits.max_string_bytes, 1, kProtocolMaxTextBytes)) {
        qjs_proto_detail_lit(detail, "limits.max_string_bytes out of range");
        return false;
    }
    if (!qjs_proto_range_u64(limits.max_result_depth, 0, detail::kQjsJsonDepthLimit)) {
        qjs_proto_detail_lit(detail, "limits.max_result_depth out of range");
        return false;
    }
    if (!qjs_proto_range_u64(limits.max_result_nodes, 0, 2'000'000)) {
        qjs_proto_detail_lit(detail, "limits.max_result_nodes out of range");
        return false;
    }
    if (!qjs_proto_range_u64(limits.max_host_calls, 0, 100'000)) {
        qjs_proto_detail_lit(detail, "limits.max_host_calls out of range");
        return false;
    }
    if (!qjs_proto_range_u64(limits.max_host_arg_bytes, 0, 4 * mib)) {
        qjs_proto_detail_lit(detail, "limits.max_host_arg_bytes out of range");
        return false;
    }
    if (!qjs_proto_range_u64(limits.max_host_result_bytes, 0, 4 * mib)) {
        qjs_proto_detail_lit(detail, "limits.max_host_result_bytes out of range");
        return false;
    }
    if (!qjs_proto_range_u64(limits.max_in_flight_host_calls, 0, 64)) {
        qjs_proto_detail_lit(detail, "limits.max_in_flight_host_calls out of range");
        return false;
    }
    if (!qjs_proto_range_double(limits.max_js_ms, -1.0, 3'600'000.0)) {
        qjs_proto_detail_lit(detail, "limits.max_js_ms out of range or non-finite");
        return false;
    }
    if (!qjs_proto_range_double(limits.max_wall_ms, -1.0, 3'600'000.0)) {
        qjs_proto_detail_lit(detail, "limits.max_wall_ms out of range or non-finite");
        return false;
    }
    if (!qjs_proto_range_double(limits.cancel_grace_ms, 0.0, 60'000.0)) {
        qjs_proto_detail_lit(detail, "limits.cancel_grace_ms out of range or non-finite");
        return false;
    }
    if (!qjs_proto_range_u64(limits.max_microtask_jobs, 0, 10'000'000)) {
        qjs_proto_detail_lit(detail, "limits.max_microtask_jobs out of range");
        return false;
    }
    return true;
}

/* ---- embedded JSON payloads ("args", "result") -------------------------- */

bool qjs_proto_payload_json_valid(kimix::string_view text, kimix::string *detail) {
    detail::JsonCaps caps;
    caps.max_bytes = kProtocolMaxTextBytes;
    caps.max_string = kProtocolMaxTextBytes;
    caps.max_depth = detail::kQjsJsonDepthLimit;
    caps.max_nodes = 1'000'000;
    return detail::validate_strict_json(text, caps, detail);
}

/* ---- strict object key scan (duplicate / unknown / missing) ------------- */

bool qjs_proto_scan_keys(yyjson_val *obj, const char *const *names, size_t count,
                         kimix::string *detail, const char *what) noexcept {
    if (obj == nullptr || !yyjson_is_obj(obj)) {
        if (detail != nullptr) {
            detail->assign(what);
            detail->append(" must be a JSON object");
        }
        return false;
    }
    uint64_t seen = 0;
    yyjson_obj_iter iter = yyjson_obj_iter_with(obj);
    yyjson_val *key = nullptr;
    while ((key = yyjson_obj_iter_next(&iter)) != nullptr) {
        const kimix::string_view k(yyjson_get_str(key), yyjson_get_len(key));
        size_t idx = count;
        for (size_t i = 0; i < count; ++i) {
            if (k == kimix::string_view(names[i])) {
                idx = i;
                break;
            }
        }
        if (idx == count) {
            qjs_proto_detail_key(detail, "unknown key '", k);
            return false;
        }
        const uint64_t bit = 1ull << idx;
        if ((seen & bit) != 0) {
            qjs_proto_detail_cat(detail, "duplicate key '", k);
            return false;
        }
        seen |= bit;
    }
    for (size_t i = 0; i < count; ++i) {
        if ((seen & (1ull << i)) == 0) {
            qjs_proto_detail_cat(detail, "missing required key '", names[i]);
            return false;
        }
    }
    return true;
}

/* ---- typed field readers ------------------------------------------------ */

bool qjs_proto_get_u64(yyjson_val *obj, const char *key, uint64_t &out) noexcept {
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (v == nullptr || !yyjson_is_uint(v)) {
        return false;
    }
    out = yyjson_get_uint(v);
    return true;
}

bool qjs_proto_get_bool(yyjson_val *obj, const char *key, bool &out) noexcept {
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (v == nullptr || !yyjson_is_bool(v)) {
        return false;
    }
    out = yyjson_get_bool(v);
    return true;
}

bool qjs_proto_get_double(yyjson_val *obj, const char *key, double &out) noexcept {
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (v == nullptr || !yyjson_is_num(v)) {
        return false;
    }
    const double d = yyjson_get_num(v);
    if (!std::isfinite(d)) {
        return false;
    }
    out = d;
    return true;
}

bool qjs_proto_get_string(yyjson_val *obj, const char *key, size_t cap,
                          kimix::string &out) {
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (v == nullptr || !yyjson_is_str(v)) {
        return false;
    }
    const size_t n = yyjson_get_len(v);
    if (n > cap) {
        return false;
    }
    if (n == 0) {
        out.clear();
        return true;
    }
    const char *p = yyjson_get_str(v);
    if (p == nullptr || !detail::is_valid_utf8(kimix::string_view(p, n))) {
        return false;
    }
    out.assign(p, n);
    return true;
}

/* ---- encode helpers ----------------------------------------------------- */

void qjs_proto_add_u64(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *key, uint64_t v,
                       bool &ok) {
    if (!yyjson_mut_obj_add_uint(doc, obj, key, v)) {
        ok = false;
    }
}

void qjs_proto_add_bool(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *key, bool v,
                        bool &ok) {
    if (!yyjson_mut_obj_add_bool(doc, obj, key, v)) {
        ok = false;
    }
}

void qjs_proto_add_real(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *key, double v,
                        bool &ok) {
    if (!yyjson_mut_obj_add_real(doc, obj, key, v)) {
        ok = false;
    }
}

void qjs_proto_add_str(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *key,
                       kimix::string_view v, bool &ok) {
    const char *data = v.empty() ? "" : v.data();
    if (!yyjson_mut_obj_add_strn(doc, obj, key, data, v.size())) {
        ok = false;
    }
}

yyjson_mut_val *qjs_proto_encode_limits(yyjson_mut_doc *doc, const Limits &limits, bool &ok) {
    yyjson_mut_val *obj = yyjson_mut_obj(doc);
    if (obj == nullptr) {
        ok = false;
        return nullptr;
    }
    qjs_proto_add_u64(doc, obj, "max_source_bytes", limits.max_source_bytes, ok);
    qjs_proto_add_u64(doc, obj, "max_memory_bytes", limits.max_memory_bytes, ok);
    qjs_proto_add_u64(doc, obj, "max_stack_bytes", limits.max_stack_bytes, ok);
    qjs_proto_add_u64(doc, obj, "max_output_bytes", limits.max_output_bytes, ok);
    qjs_proto_add_u64(doc, obj, "max_result_bytes", limits.max_result_bytes, ok);
    qjs_proto_add_u64(doc, obj, "max_string_bytes", limits.max_string_bytes, ok);
    qjs_proto_add_u64(doc, obj, "max_result_depth", limits.max_result_depth, ok);
    qjs_proto_add_u64(doc, obj, "max_result_nodes", limits.max_result_nodes, ok);
    qjs_proto_add_u64(doc, obj, "max_host_calls", limits.max_host_calls, ok);
    qjs_proto_add_u64(doc, obj, "max_host_arg_bytes", limits.max_host_arg_bytes, ok);
    qjs_proto_add_u64(doc, obj, "max_host_result_bytes", limits.max_host_result_bytes, ok);
    qjs_proto_add_u64(doc, obj, "max_in_flight_host_calls", limits.max_in_flight_host_calls, ok);
    qjs_proto_add_real(doc, obj, "max_js_ms", limits.max_js_ms, ok);
    qjs_proto_add_real(doc, obj, "max_wall_ms", limits.max_wall_ms, ok);
    qjs_proto_add_real(doc, obj, "cancel_grace_ms", limits.cancel_grace_ms, ok);
    qjs_proto_add_u64(doc, obj, "max_microtask_jobs", limits.max_microtask_jobs, ok);
    return obj;
}

yyjson_mut_val *qjs_proto_encode_stats(yyjson_mut_doc *doc, const Stats &stats, bool &ok) {
    yyjson_mut_val *obj = yyjson_mut_obj(doc);
    if (obj == nullptr) {
        ok = false;
        return nullptr;
    }
    qjs_proto_add_u64(doc, obj, "memory_peak", stats.memory_peak, ok);
    qjs_proto_add_u64(doc, obj, "memory_leaked", stats.memory_leaked, ok);
    qjs_proto_add_u64(doc, obj, "host_calls", stats.host_calls, ok);
    qjs_proto_add_u64(doc, obj, "microtasks", stats.microtasks, ok);
    qjs_proto_add_real(doc, obj, "js_ms", stats.js_ms, ok);
    qjs_proto_add_real(doc, obj, "wall_ms", stats.wall_ms, ok);
    return obj;
}

bool qjs_proto_encode_tools(yyjson_mut_doc *doc, yyjson_mut_val *root,
                            const kimix::vector<ToolSpec> &tools, bool &ok) {
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    if (arr == nullptr) {
        ok = false;
        return false;
    }
    for (const ToolSpec &spec : tools) {
        yyjson_mut_val *item = yyjson_mut_obj(doc);
        if (item == nullptr) {
            ok = false;
            return false;
        }
        qjs_proto_add_str(doc, item, "name", spec.name, ok);
        qjs_proto_add_str(doc, item, "params_schema", spec.params_schema, ok);
        qjs_proto_add_str(doc, item, "result_schema", spec.result_schema, ok);
        qjs_proto_add_str(doc, item, "description", spec.description, ok);
        if (!yyjson_mut_arr_add_val(arr, item)) {
            ok = false;
            return false;
        }
    }
    if (!yyjson_mut_obj_add_val(doc, root, "tools", arr)) {
        ok = false;
        return false;
    }
    return true;
}

bool qjs_proto_encode_body(yyjson_mut_doc *doc, yyjson_mut_val *root,
                           const ProtocolMessage &msg) {
    const char *type_name = message_kind_name(msg.kind);
    if (type_name == nullptr) {
        return false;
    }
    bool ok = true;
    qjs_proto_add_str(doc, root, "type", kimix::string_view(type_name), ok);
    qjs_proto_add_u64(doc, root, "protocol", kProtocolVersion, ok);

    switch (msg.kind) {
    case MessageKind::ready: {
        if (msg.pid == 0) {
            return false;
        }
        qjs_proto_add_u64(doc, root, "pid", msg.pid, ok);
        break;
    }
    case MessageKind::run: {
        if (msg.run_id == 0) {
            return false;
        }
        const char *mode_name = qjs_proto_run_mode_name(msg.mode);
        if (mode_name == nullptr) {
            return false;
        }
        if (!qjs_proto_limits_valid_impl(msg.limits, nullptr)) {
            return false;
        }
        if (!qjs_proto_tools_valid_impl(msg.tools, nullptr)) {
            return false;
        }
        if (msg.source.size() > kProtocolMaxSourceBytes ||
            msg.source.size() > msg.limits.max_source_bytes) {
            return false;
        }
        if (msg.chunk_name.empty() || msg.chunk_name.size() > kProtocolMaxChunkNameBytes ||
            msg.chunk_name.find('\0') != kimix::string::npos) {
            return false;
        }
        qjs_proto_add_u64(doc, root, "run_id", msg.run_id, ok);
        qjs_proto_add_str(doc, root, "mode", kimix::string_view(mode_name), ok);
        qjs_proto_add_str(doc, root, "source", msg.source, ok);
        qjs_proto_add_str(doc, root, "chunk_name", msg.chunk_name, ok);
        yyjson_mut_val *limits_obj = qjs_proto_encode_limits(doc, msg.limits, ok);
        if (limits_obj == nullptr || !yyjson_mut_obj_add_val(doc, root, "limits", limits_obj)) {
            ok = false;
        }
        if (!qjs_proto_encode_tools(doc, root, msg.tools, ok)) {
            ok = false;
        }
        break;
    }
    case MessageKind::tool_call: {
        if (msg.run_id == 0 || msg.call_id == 0) {
            return false;
        }
        if (!qjs_proto_validate_tool_name(kimix::string_view(msg.name.data(), msg.name.size()))) {
            return false;
        }
        if (msg.args.size() > kProtocolMaxTextBytes ||
            !qjs_proto_payload_json_valid(msg.args, nullptr)) {
            return false;
        }
        qjs_proto_add_u64(doc, root, "run_id", msg.run_id, ok);
        qjs_proto_add_u64(doc, root, "call_id", msg.call_id, ok);
        qjs_proto_add_u64(doc, root, "ordinal", msg.ordinal, ok);
        qjs_proto_add_str(doc, root, "name", msg.name, ok);
        qjs_proto_add_str(doc, root, "args", msg.args, ok);
        break;
    }
    case MessageKind::tool_result: {
        if (msg.run_id == 0 || msg.call_id == 0) {
            return false;
        }
        if (msg.result.size() > kProtocolMaxTextBytes ||
            msg.error_code.size() > kProtocolMaxDetailBytes ||
            msg.error_message.size() > kProtocolMaxMessageBytes) {
            return false;
        }
        if (msg.ok) {
            if (!qjs_proto_payload_json_valid(msg.result, nullptr)) {
                return false;
            }
        } else if (msg.error_code.empty()) {
            return false;
        }
        qjs_proto_add_u64(doc, root, "run_id", msg.run_id, ok);
        qjs_proto_add_u64(doc, root, "call_id", msg.call_id, ok);
        qjs_proto_add_bool(doc, root, "ok", msg.ok, ok);
        qjs_proto_add_str(doc, root, "result", msg.result, ok);
        qjs_proto_add_str(doc, root, "error_code", msg.error_code, ok);
        qjs_proto_add_str(doc, root, "error_message", msg.error_message, ok);
        break;
    }
    case MessageKind::cancel: {
        if (msg.run_id == 0) {
            return false;
        }
        qjs_proto_add_u64(doc, root, "run_id", msg.run_id, ok);
        break;
    }
    case MessageKind::result: {
        if (msg.run_id == 0) {
            return false;
        }
        if (!qjs_proto_status_known(msg.status)) {
            return false;
        }
        const char *kind_name = qjs_proto_value_kind_name(msg.value.kind);
        if (kind_name == nullptr) {
            return false;
        }
        if (msg.message.size() > kProtocolMaxMessageBytes ||
            msg.value.s.size() > kProtocolMaxTextBytes ||
            msg.output.size() > kProtocolMaxTextBytes) {
            return false;
        }
        if (!std::isfinite(msg.value.d) || !std::isfinite(msg.stats.js_ms) ||
            !std::isfinite(msg.stats.wall_ms)) {
            return false;
        }
        if (msg.stats.js_ms < 0.0 || msg.stats.wall_ms < 0.0) {
            return false;
        }
        if (!detail::is_valid_utf8(kimix::string_view(msg.message.data(), msg.message.size())) ||
            !detail::is_valid_utf8(kimix::string_view(msg.output.data(), msg.output.size()))) {
            return false;
        }
        if (msg.value.kind == Value::Kind::json) {
            if (msg.value.s.empty() || msg.value.s.size() > kProtocolMaxTextBytes ||
                !qjs_proto_payload_json_valid(msg.value.s, nullptr)) {
                return false;
            }
        } else if (msg.value.kind == Value::Kind::string) {
            if (!detail::is_valid_utf8(kimix::string_view(msg.value.s.data(), msg.value.s.size()))) {
                return false;
            }
        }
        qjs_proto_add_u64(doc, root, "run_id", msg.run_id, ok);
        qjs_proto_add_str(doc, root, "status", kimix::string_view(status_name(msg.status)), ok);
        qjs_proto_add_str(doc, root, "message", msg.message, ok);
        qjs_proto_add_str(doc, root, "value_kind", kimix::string_view(kind_name), ok);
        qjs_proto_add_bool(doc, root, "value_bool", msg.value.b, ok);
        qjs_proto_add_real(doc, root, "value_num", msg.value.d, ok);
        qjs_proto_add_str(doc, root, "value_text", msg.value.s, ok);
        qjs_proto_add_str(doc, root, "output", msg.output, ok);
        yyjson_mut_val *stats_obj = qjs_proto_encode_stats(doc, msg.stats, ok);
        if (stats_obj == nullptr || !yyjson_mut_obj_add_val(doc, root, "stats", stats_obj)) {
            ok = false;
        }
        break;
    }
    case MessageKind::shutdown: {
        break;
    }
    default:
        return false;
    }
    return ok;
}

/* ---- decode helpers ----------------------------------------------------- */

const char *const kQjsProtoLimitsKeys[] = {
    "max_source_bytes", "max_memory_bytes", "max_stack_bytes", "max_output_bytes",
    "max_result_bytes", "max_string_bytes", "max_result_depth", "max_result_nodes",
    "max_host_calls",   "max_host_arg_bytes", "max_host_result_bytes",
    "max_in_flight_host_calls", "max_js_ms", "max_wall_ms", "cancel_grace_ms",
    "max_microtask_jobs",
};

bool qjs_proto_decode_limits(yyjson_val *obj, Limits &out, kimix::string *detail) {
    if (!qjs_proto_scan_keys(obj, kQjsProtoLimitsKeys,
                             sizeof(kQjsProtoLimitsKeys) / sizeof(kQjsProtoLimitsKeys[0]), detail,
                             "limits")) {
        return false;
    }
    Limits limits;
    uint64_t u = 0;
    double d = 0.0;
    const auto fail_u = [&](const char *field) {
        qjs_proto_detail_key(detail, "invalid unsigned integer field '", field);
        return false;
    };
    const auto fail_d = [&](const char *field) {
        qjs_proto_detail_key(detail, "invalid finite number field '", field);
        return false;
    };
    if (!qjs_proto_get_u64(obj, "max_source_bytes", u)) return fail_u("max_source_bytes");
    limits.max_source_bytes = static_cast<size_t>(u);
    if (!qjs_proto_get_u64(obj, "max_memory_bytes", u)) return fail_u("max_memory_bytes");
    limits.max_memory_bytes = static_cast<size_t>(u);
    if (!qjs_proto_get_u64(obj, "max_stack_bytes", u)) return fail_u("max_stack_bytes");
    limits.max_stack_bytes = static_cast<size_t>(u);
    if (!qjs_proto_get_u64(obj, "max_output_bytes", u)) return fail_u("max_output_bytes");
    limits.max_output_bytes = static_cast<size_t>(u);
    if (!qjs_proto_get_u64(obj, "max_result_bytes", u)) return fail_u("max_result_bytes");
    limits.max_result_bytes = static_cast<size_t>(u);
    if (!qjs_proto_get_u64(obj, "max_string_bytes", u)) return fail_u("max_string_bytes");
    limits.max_string_bytes = static_cast<size_t>(u);
    if (!qjs_proto_get_u64(obj, "max_result_depth", u)) return fail_u("max_result_depth");
    limits.max_result_depth = static_cast<uint32_t>(u);
    if (!qjs_proto_get_u64(obj, "max_result_nodes", u)) return fail_u("max_result_nodes");
    limits.max_result_nodes = static_cast<uint32_t>(u);
    if (!qjs_proto_get_u64(obj, "max_host_calls", u)) return fail_u("max_host_calls");
    limits.max_host_calls = static_cast<uint32_t>(u);
    if (!qjs_proto_get_u64(obj, "max_host_arg_bytes", u)) return fail_u("max_host_arg_bytes");
    limits.max_host_arg_bytes = static_cast<size_t>(u);
    if (!qjs_proto_get_u64(obj, "max_host_result_bytes", u)) return fail_u("max_host_result_bytes");
    limits.max_host_result_bytes = static_cast<size_t>(u);
    if (!qjs_proto_get_u64(obj, "max_in_flight_host_calls", u)) {
        return fail_u("max_in_flight_host_calls");
    }
    limits.max_in_flight_host_calls = static_cast<uint32_t>(u);
    if (!qjs_proto_get_double(obj, "max_js_ms", d)) return fail_d("max_js_ms");
    limits.max_js_ms = d;
    if (!qjs_proto_get_double(obj, "max_wall_ms", d)) return fail_d("max_wall_ms");
    limits.max_wall_ms = d;
    if (!qjs_proto_get_double(obj, "cancel_grace_ms", d)) return fail_d("cancel_grace_ms");
    limits.cancel_grace_ms = d;
    if (!qjs_proto_get_u64(obj, "max_microtask_jobs", u)) return fail_u("max_microtask_jobs");
    limits.max_microtask_jobs = u;
    if (!qjs_proto_limits_valid_impl(limits, detail)) {
        return false;
    }
    out = limits;
    return true;
}

bool qjs_proto_decode_stats(yyjson_val *obj, Stats &out, kimix::string *detail) {
    static const char *const kKeys[] = {"memory_peak", "memory_leaked", "host_calls",
                                        "microtasks",  "js_ms",         "wall_ms"};
    if (!qjs_proto_scan_keys(obj, kKeys, 6, detail, "stats")) {
        return false;
    }
    Stats stats;
    uint64_t u = 0;
    double d = 0.0;
    if (!qjs_proto_get_u64(obj, "memory_peak", u)) {
        qjs_proto_detail_lit(detail, "invalid stats.memory_peak");
        return false;
    }
    stats.memory_peak = static_cast<size_t>(u);
    if (!qjs_proto_get_u64(obj, "memory_leaked", u)) {
        qjs_proto_detail_lit(detail, "invalid stats.memory_leaked");
        return false;
    }
    stats.memory_leaked = static_cast<size_t>(u);
    if (!qjs_proto_get_u64(obj, "host_calls", u)) {
        qjs_proto_detail_lit(detail, "invalid stats.host_calls");
        return false;
    }
    stats.host_calls = u;
    if (!qjs_proto_get_u64(obj, "microtasks", u)) {
        qjs_proto_detail_lit(detail, "invalid stats.microtasks");
        return false;
    }
    stats.microtasks = u;
    if (!qjs_proto_get_double(obj, "js_ms", d) || d < 0.0) {
        qjs_proto_detail_lit(detail, "invalid stats.js_ms");
        return false;
    }
    stats.js_ms = d;
    if (!qjs_proto_get_double(obj, "wall_ms", d) || d < 0.0) {
        qjs_proto_detail_lit(detail, "invalid stats.wall_ms");
        return false;
    }
    stats.wall_ms = d;
    out = stats;
    return true;
}

bool qjs_proto_decode_tools(yyjson_val *obj, kimix::vector<ToolSpec> &out,
                            kimix::string *detail) {
    yyjson_val *arr = yyjson_obj_get(obj, "tools");
    if (arr == nullptr || !yyjson_is_arr(arr)) {
        qjs_proto_detail_lit(detail, "run.tools must be an array");
        return false;
    }
    if (yyjson_arr_size(arr) > kProtocolMaxTools) {
        qjs_proto_detail_lit(detail, "run.tools has too many entries");
        return false;
    }
    static const char *const kToolKeys[] = {"name", "params_schema", "result_schema",
                                            "description"};
    kimix::vector<ToolSpec> tools;
    yyjson_arr_iter iter = yyjson_arr_iter_with(arr);
    yyjson_val *item = nullptr;
    while ((item = yyjson_arr_iter_next(&iter)) != nullptr) {
        if (!qjs_proto_scan_keys(item, kToolKeys, 4, detail, "tool")) {
            return false;
        }
        ToolSpec spec;
        if (!qjs_proto_get_string(item, "name", kToolNameMaxBytes, spec.name) ||
            !qjs_proto_get_string(item, "params_schema", kToolSchemaMaxBytes, spec.params_schema) ||
            !qjs_proto_get_string(item, "result_schema", kToolSchemaMaxBytes, spec.result_schema) ||
            !qjs_proto_get_string(item, "description", kToolDescriptionMaxBytes,
                                  spec.description)) {
            qjs_proto_detail_lit(detail, "tool entry has an invalid or oversized field");
            return false;
        }
        tools.push_back(static_cast<ToolSpec &&>(spec));
    }
    if (!qjs_proto_tools_valid_impl(tools, detail)) {
        return false;
    }
    out = static_cast<kimix::vector<ToolSpec> &&>(tools);
    return true;
}

bool qjs_proto_decode_root(yyjson_val *root, MessageKind kind, ProtocolMessage &out,
                           kimix::string *detail) {
    out.kind = kind;
    out.protocol = kProtocolVersion;
    switch (kind) {
    case MessageKind::ready: {
        uint64_t pid = 0;
        if (!qjs_proto_get_u64(root, "pid", pid) || pid == 0) {
            qjs_proto_detail_lit(detail, "ready.pid must be a positive integer");
            return false;
        }
        out.pid = pid;
        return true;
    }
    case MessageKind::run: {
        uint64_t run_id = 0;
        if (!qjs_proto_get_u64(root, "run_id", run_id) || run_id == 0) {
            qjs_proto_detail_lit(detail, "run.run_id must be a positive integer");
            return false;
        }
        out.run_id = run_id;
        kimix::string mode_str;
        if (!qjs_proto_get_string(root, "mode", 32, mode_str) ||
            !qjs_proto_run_mode_from_name(mode_str, out.mode)) {
            qjs_proto_detail_lit(detail, "run.mode must be \"function_body\" or \"script\"");
            return false;
        }
        if (!qjs_proto_get_string(root, "chunk_name", kProtocolMaxChunkNameBytes,
                                  out.chunk_name) ||
            out.chunk_name.empty() || out.chunk_name.find('\0') != kimix::string::npos) {
            qjs_proto_detail_lit(detail, "run.chunk_name is invalid");
            return false;
        }
        yyjson_val *limits_val = yyjson_obj_get(root, "limits");
        if (limits_val == nullptr || !qjs_proto_decode_limits(limits_val, out.limits, detail)) {
            return false;
        }
        if (!qjs_proto_decode_tools(root, out.tools, detail)) {
            return false;
        }
        if (!qjs_proto_get_string(root, "source", kProtocolMaxSourceBytes, out.source)) {
            qjs_proto_detail_lit(detail, "run.source is invalid or too large");
            return false;
        }
        if (out.source.size() > out.limits.max_source_bytes) {
            qjs_proto_detail_lit(detail, "run.source exceeds limits.max_source_bytes");
            return false;
        }
        return true;
    }
    case MessageKind::tool_call: {
        uint64_t run_id = 0;
        uint64_t call_id = 0;
        if (!qjs_proto_get_u64(root, "run_id", run_id) || run_id == 0) {
            qjs_proto_detail_lit(detail, "tool_call.run_id must be a positive integer");
            return false;
        }
        if (!qjs_proto_get_u64(root, "call_id", call_id) || call_id == 0) {
            qjs_proto_detail_lit(detail, "tool_call.call_id must be a positive integer");
            return false;
        }
        out.run_id = run_id;
        out.call_id = call_id;
        if (!qjs_proto_get_u64(root, "ordinal", out.ordinal)) {
            qjs_proto_detail_lit(detail, "tool_call.ordinal must be an unsigned integer");
            return false;
        }
        if (!qjs_proto_get_string(root, "name", kToolNameMaxBytes, out.name) ||
            !qjs_proto_validate_tool_name(
                kimix::string_view(out.name.data(), out.name.size()))) {
            qjs_proto_detail_lit(detail, "tool_call.name is not a valid tool name");
            return false;
        }
        if (!qjs_proto_get_string(root, "args", kProtocolMaxTextBytes, out.args)) {
            qjs_proto_detail_lit(detail, "tool_call.args is invalid or too large");
            return false;
        }
        if (!qjs_proto_payload_json_valid(out.args, nullptr)) {
            qjs_proto_detail_lit(detail, "tool_call.args is not strict JSON");
            return false;
        }
        return true;
    }
    case MessageKind::tool_result: {
        uint64_t run_id = 0;
        uint64_t call_id = 0;
        if (!qjs_proto_get_u64(root, "run_id", run_id) || run_id == 0) {
            qjs_proto_detail_lit(detail, "tool_result.run_id must be a positive integer");
            return false;
        }
        if (!qjs_proto_get_u64(root, "call_id", call_id) || call_id == 0) {
            qjs_proto_detail_lit(detail, "tool_result.call_id must be a positive integer");
            return false;
        }
        out.run_id = run_id;
        out.call_id = call_id;
        if (!qjs_proto_get_bool(root, "ok", out.ok)) {
            qjs_proto_detail_lit(detail, "tool_result.ok must be a boolean");
            return false;
        }
        if (!qjs_proto_get_string(root, "result", kProtocolMaxTextBytes, out.result) ||
            !qjs_proto_get_string(root, "error_code", kProtocolMaxDetailBytes, out.error_code) ||
            !qjs_proto_get_string(root, "error_message", kProtocolMaxMessageBytes,
                                  out.error_message)) {
            qjs_proto_detail_lit(detail, "tool_result has an invalid or oversized field");
            return false;
        }
        if (out.ok) {
            if (!qjs_proto_payload_json_valid(out.result, nullptr)) {
                qjs_proto_detail_lit(detail, "tool_result.result is not strict JSON");
                return false;
            }
        } else if (out.error_code.empty()) {
            qjs_proto_detail_lit(detail, "tool_result.error_code must not be empty");
            return false;
        }
        return true;
    }
    case MessageKind::cancel: {
        uint64_t run_id = 0;
        if (!qjs_proto_get_u64(root, "run_id", run_id) || run_id == 0) {
            qjs_proto_detail_lit(detail, "cancel.run_id must be a positive integer");
            return false;
        }
        out.run_id = run_id;
        return true;
    }
    case MessageKind::result: {
        uint64_t run_id = 0;
        if (!qjs_proto_get_u64(root, "run_id", run_id) || run_id == 0) {
            qjs_proto_detail_lit(detail, "result.run_id must be a positive integer");
            return false;
        }
        out.run_id = run_id;
        kimix::string status_str;
        if (!qjs_proto_get_string(root, "status", 32, status_str) ||
            !qjs_proto_status_from_name(status_str, out.status)) {
            qjs_proto_detail_lit(detail, "result.status is unknown");
            return false;
        }
        if (!qjs_proto_get_string(root, "message", kProtocolMaxMessageBytes, out.message)) {
            qjs_proto_detail_lit(detail, "result.message is invalid or too large");
            return false;
        }
        kimix::string kind_str;
        if (!qjs_proto_get_string(root, "value_kind", 32, kind_str) ||
            !qjs_proto_value_kind_from_name(kind_str, out.value.kind)) {
            qjs_proto_detail_lit(detail, "result.value_kind is unknown");
            return false;
        }
        if (!qjs_proto_get_bool(root, "value_bool", out.value.b)) {
            qjs_proto_detail_lit(detail, "result.value_bool must be a boolean");
            return false;
        }
        if (!qjs_proto_get_double(root, "value_num", out.value.d)) {
            qjs_proto_detail_lit(detail, "result.value_num must be a finite number");
            return false;
        }
        if (!qjs_proto_get_string(root, "value_text", kProtocolMaxTextBytes, out.value.s)) {
            qjs_proto_detail_lit(detail, "result.value_text is invalid or too large");
            return false;
        }
        if (!qjs_proto_get_string(root, "output", kProtocolMaxTextBytes, out.output)) {
            qjs_proto_detail_lit(detail, "result.output is invalid or too large");
            return false;
        }
        yyjson_val *stats_val = yyjson_obj_get(root, "stats");
        if (stats_val == nullptr || !qjs_proto_decode_stats(stats_val, out.stats, detail)) {
            return false;
        }
        if (out.value.kind == Value::Kind::json) {
            if (out.value.s.empty()) {
                qjs_proto_detail_lit(detail, "result.value_text is empty for json kind");
                return false;
            }
            if (!qjs_proto_payload_json_valid(out.value.s, nullptr)) {
                qjs_proto_detail_lit(detail, "result.value_text is not strict JSON");
                return false;
            }
        }
        return true;
    }
    case MessageKind::shutdown:
        return true;
    default:
        qjs_proto_detail_lit(detail, "unknown message kind");
        return false;
    }
}

bool qjs_proto_decode_impl(kimix::string_view json, ProtocolMessage &out,
                           kimix::string *err_detail) {
    if (json.empty()) {
        qjs_proto_detail_lit(err_detail, "empty message");
        return false;
    }
    if (json.size() > kHardMaxFrameBytes) {
        qjs_proto_detail_lit(err_detail, "message exceeds the hard frame cap");
        return false;
    }
    if (!detail::is_valid_utf8(json)) {
        qjs_proto_detail_lit(err_detail, "message is not valid UTF-8");
        return false;
    }
    yyjson_read_err rerr{};
    QjsProtoDoc doc(yyjson_read_opts(const_cast<char *>(json.data()), json.size(),
                                     YYJSON_READ_NOFLAG, &kQjsProtoAlc, &rerr),
                    &yyjson_doc_free);
    if (!doc) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "invalid strict JSON (byte %zu)",
                      static_cast<size_t>(rerr.pos));
        qjs_proto_detail_lit(err_detail, buf);
        return false;
    }
    yyjson_val *root = yyjson_doc_get_root(doc.get());
    if (root == nullptr || !yyjson_is_obj(root)) {
        qjs_proto_detail_lit(err_detail, "message must be a JSON object");
        return false;
    }
    yyjson_val *type_val = yyjson_obj_get(root, "type");
    if (type_val == nullptr || !yyjson_is_str(type_val)) {
        qjs_proto_detail_lit(err_detail, "message is missing a string \"type\"");
        return false;
    }
    MessageKind kind = MessageKind::ready;
    const kimix::string_view type_view(yyjson_get_str(type_val), yyjson_get_len(type_val));
    if (!message_kind_from_name(type_view, kind)) {
        qjs_proto_detail_lit(err_detail, "unknown message type");
        return false;
    }

    static const char *const kReadyKeys[] = {"type", "protocol", "pid"};
    static const char *const kRunKeys[] = {"type",    "protocol",  "run_id", "mode",
                                           "source",  "chunk_name", "limits", "tools"};
    static const char *const kToolCallKeys[] = {"type",  "protocol", "run_id", "call_id",
                                                "ordinal", "name",  "args"};
    static const char *const kToolResultKeys[] = {"type",     "protocol", "run_id",     "call_id",
                                                  "ok",       "result",   "error_code", "error_message"};
    static const char *const kCancelKeys[] = {"type", "protocol", "run_id"};
    static const char *const kResultKeys[] = {
        "type",     "protocol", "run_id",   "status",    "message",   "value_kind",
        "value_bool", "value_num", "value_text", "output", "stats"};
    static const char *const kShutdownKeys[] = {"type", "protocol"};

    const char *const *keys = nullptr;
    size_t key_count = 0;
    const char *what = "message";
    switch (kind) {
    case MessageKind::ready:
        keys = kReadyKeys;
        key_count = sizeof(kReadyKeys) / sizeof(kReadyKeys[0]);
        what = "ready";
        break;
    case MessageKind::run:
        keys = kRunKeys;
        key_count = sizeof(kRunKeys) / sizeof(kRunKeys[0]);
        what = "run";
        break;
    case MessageKind::tool_call:
        keys = kToolCallKeys;
        key_count = sizeof(kToolCallKeys) / sizeof(kToolCallKeys[0]);
        what = "tool_call";
        break;
    case MessageKind::tool_result:
        keys = kToolResultKeys;
        key_count = sizeof(kToolResultKeys) / sizeof(kToolResultKeys[0]);
        what = "tool_result";
        break;
    case MessageKind::cancel:
        keys = kCancelKeys;
        key_count = sizeof(kCancelKeys) / sizeof(kCancelKeys[0]);
        what = "cancel";
        break;
    case MessageKind::result:
        keys = kResultKeys;
        key_count = sizeof(kResultKeys) / sizeof(kResultKeys[0]);
        what = "result";
        break;
    case MessageKind::shutdown:
        keys = kShutdownKeys;
        key_count = sizeof(kShutdownKeys) / sizeof(kShutdownKeys[0]);
        what = "shutdown";
        break;
    default:
        qjs_proto_detail_lit(err_detail, "unknown message kind");
        return false;
    }
    if (!qjs_proto_scan_keys(root, keys, key_count, err_detail, what)) {
        return false;
    }
    uint64_t protocol = 0;
    if (!qjs_proto_get_u64(root, "protocol", protocol)) {
        qjs_proto_detail_lit(err_detail, "protocol must be an unsigned integer");
        return false;
    }
    if (protocol != kProtocolVersion) {
        qjs_proto_detail_lit(err_detail, "unsupported protocol version");
        return false;
    }
    return qjs_proto_decode_root(root, kind, out, err_detail);
}

} // namespace src_qjs_qjs_protocol
using namespace src_qjs_qjs_protocol;

/* ---- public surface ----------------------------------------------------- */

const char *message_kind_name(MessageKind kind) noexcept {
    switch (kind) {
    case MessageKind::ready: return "ready";
    case MessageKind::run: return "run";
    case MessageKind::tool_call: return "tool_call";
    case MessageKind::tool_result: return "tool_result";
    case MessageKind::cancel: return "cancel";
    case MessageKind::result: return "result";
    case MessageKind::shutdown: return "shutdown";
    }
    return nullptr;
}

bool message_kind_from_name(kimix::string_view name, MessageKind &out) noexcept {
    static const MessageKind kKinds[] = {MessageKind::ready,    MessageKind::run,
                                         MessageKind::tool_call, MessageKind::tool_result,
                                         MessageKind::cancel,    MessageKind::result,
                                         MessageKind::shutdown};
    for (MessageKind kind : kKinds) {
        const char *text = message_kind_name(kind);
        if (text != nullptr && name == kimix::string_view(text)) {
            out = kind;
            return true;
        }
    }
    return false;
}

bool is_valid_tool_name(kimix::string_view name) noexcept {
    return qjs_proto_validate_tool_name(name);
}

bool limits_in_range(const Limits &limits) noexcept {
    return qjs_proto_limits_valid_impl(limits, nullptr);
}

bool tools_valid(const kimix::vector<ToolSpec> &tools) noexcept {
    return qjs_proto_tools_valid_impl(tools, nullptr);
}

bool encode_frame(kimix::string_view json, size_t max_frame_bytes, kimix::vector<std::byte> &out) {
    out.clear();
    if (json.empty()) {
        return false;
    }
    const size_t effective_max = (max_frame_bytes == 0)
                                     ? kDefaultMaxFrameBytes
                                     : (max_frame_bytes > kHardMaxFrameBytes ? kHardMaxFrameBytes
                                                                             : max_frame_bytes);
    if (json.size() > effective_max || json.size() > 0x7FFFFFFFull) {
        return false;
    }
    if (!detail::is_valid_utf8(json)) {
        return false;
    }
    const uint32_t len = static_cast<uint32_t>(json.size());
    out.resize(4 + json.size());
    out[0] = static_cast<std::byte>((len >> 24) & 0xFFu);
    out[1] = static_cast<std::byte>((len >> 16) & 0xFFu);
    out[2] = static_cast<std::byte>((len >> 8) & 0xFFu);
    out[3] = static_cast<std::byte>(len & 0xFFu);
    std::memcpy(out.data() + 4, json.data(), json.size());
    return true;
}

bool decode_frame_length(const std::byte header[4], size_t max_frame_bytes, size_t &out_len) noexcept {
    out_len = 0;
    if (header == nullptr) {
        return false;
    }
    const uint32_t len = (static_cast<uint32_t>(std::to_integer<uint8_t>(header[0])) << 24) |
                         (static_cast<uint32_t>(std::to_integer<uint8_t>(header[1])) << 16) |
                         (static_cast<uint32_t>(std::to_integer<uint8_t>(header[2])) << 8) |
                         static_cast<uint32_t>(std::to_integer<uint8_t>(header[3]));
    if (len == 0) {
        return false;
    }
    const size_t effective_max = (max_frame_bytes == 0)
                                     ? kDefaultMaxFrameBytes
                                     : (max_frame_bytes > kHardMaxFrameBytes ? kHardMaxFrameBytes
                                                                             : max_frame_bytes);
    if (static_cast<size_t>(len) > effective_max) {
        return false;
    }
    out_len = static_cast<size_t>(len);
    return true;
}

bool encode_message(const ProtocolMessage &msg, kimix::string &out_json) {
    out_json.clear();
    if (msg.protocol != kProtocolVersion) {
        return false;
    }
    if (message_kind_name(msg.kind) == nullptr) {
        return false;
    }
    QjsProtoMutDoc doc(yyjson_mut_doc_new(&kQjsProtoAlc), &yyjson_mut_doc_free);
    if (!doc) {
        return false;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc.get());
    if (root == nullptr) {
        return false;
    }
    yyjson_mut_doc_set_root(doc.get(), root);
    if (!qjs_proto_encode_body(doc.get(), root, msg)) {
        return false;
    }
    yyjson_write_err werr{};
    size_t len = 0;
    char *text = yyjson_mut_write_opts(doc.get(), 0, &kQjsProtoAlc, &len, &werr);
    if (text == nullptr) {
        return false;
    }
    out_json.assign(text, len);
    kimix::deallocate(text);
    if (!detail::is_valid_utf8(kimix::string_view(out_json.data(), out_json.size()))) {
        out_json.clear();
        return false;
    }
    return true;
}

bool decode_message(kimix::string_view json, ProtocolMessage &out, kimix::string *err_detail) {
    out = ProtocolMessage{};
    if (err_detail != nullptr) {
        err_detail->clear();
    }
    const bool ok = qjs_proto_decode_impl(json, out, err_detail);
    if (!ok) {
        out = ProtocolMessage{};
    }
    return ok;
}

} // namespace kimix::qjs
