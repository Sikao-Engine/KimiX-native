/*
 * ptc_tool_bridge.cpp -- tool registry adapter, host-side argument validation
 * and result normalization for PTC (see ptc_tool_bridge.h).
 *
 * JSON is parsed/written with the vendored yyjson through the
 * kimix::llm::kYYJsonAlcMi gateway allocator.  Strict JSON checking and
 * canonicalization reuse qjs::detail (qjs_value.h), which is QuickJS-free.
 * Schema meta-validation reuses builtin_tools::schema_validate
 * (tool_schema_validate.h).  No process is spawned here and no QuickJS header
 * or engine type is visible.
 */
#include <ptc/ptc_tool_bridge.h>

#include <cmath>
#include <cstddef>
#include <cstring>
#include <utility>

#include <yyjson.h>

#include <llm/common.h>
#include <llm/yyjson_alc.h>

#include <core/memory.h>
#include <core/stl/format.h>

#include <qjs/qjs_protocol.h> /* is_valid_tool_name, kProtocolMaxTools, bounds */
#include <qjs/qjs_value.h>    /* validate_strict_json, canonicalize_json, is_valid_utf8 */

#include <agent/tool_taxonomy.h> /* is_edit_tool / is_shell_tool */

#include "builtin_tools/tool_registry.h"
#include "builtin_tools/tool_schema_validate.h"

namespace kimix::ptc {

namespace src_ptc_ptc_tool_bridge {

using kimix::string_view;
using kimix::builtin_tools::Tool;
using kimix::builtin_tools::ToolMeta;
using kimix::builtin_tools::ToolParams;
using kimix::builtin_tools::ToolRegistry;
using kimix::builtin_tools::Session;

/* ---- small string helpers ---------------------------------------------- */

int ptc_bridge_sv_compare(string_view a, string_view b) noexcept {
    const size_t n = (a.size() < b.size()) ? a.size() : b.size();
    for (size_t i = 0; i < n; ++i) {
        const unsigned char ca = static_cast<unsigned char>(a[i]);
        const unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca != cb) {
            return (ca < cb) ? -1 : 1;
        }
    }
    if (a.size() == b.size()) {
        return 0;
    }
    return (a.size() < b.size()) ? -1 : 1;
}

string_view ptc_bridge_sv_of(const kimix::string &s) noexcept {
    return string_view(s.data(), s.size());
}

string_view ptc_bridge_sv_of_val(yyjson_val *v) noexcept {
    return string_view(yyjson_get_str(v), yyjson_get_len(v));
}

void append_bounded(kimix::string &out, string_view text, size_t cap) {
    const size_t n = (text.size() > cap) ? cap : text.size();
    out.append(text.data(), n);
}

kimix::string tool_error_text(string_view name, string_view what) {
    kimix::string out("tool '");
    append_bounded(out, name, 96);
    out += "': ";
    out.append(what.data(), what.size());
    return out;
}

/* ---- sanitizers ---------------------------------------------------------- */

/* Drop a possibly-truncated UTF-8 sequence at the end of a byte-capped
 * string (the prefix is assumed to have been valid UTF-8 before the cut). */
void trim_utf8_tail(kimix::string &s) {
    size_t cont = 0;
    while (cont < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[s.size() - 1 - cont]);
        if ((c & 0xC0) != 0x80) {
            break;
        }
        ++cont;
    }
    if (cont >= s.size()) {
        s.clear();
        return;
    }
    const unsigned char lead = static_cast<unsigned char>(s[s.size() - 1 - cont]);
    size_t need = 1;
    if ((lead & 0xE0) == 0xC0) {
        need = 2;
    } else if ((lead & 0xF0) == 0xE0) {
        need = 3;
    } else if ((lead & 0xF8) == 0xF0) {
        need = 4;
    }
    if (cont + 1 == need) {
        return; /* the trailing sequence is complete */
    }
    /* Truncated (or stray) sequence: drop the lead and its continuations. */
    s.resize(s.size() - (cont + 1));
}

kimix::string sanitize_error_code(string_view code) {
    kimix::string out;
    const size_t cap = 64;
    for (size_t i = 0; i < code.size() && out.size() < cap; ++i) {
        unsigned char c = static_cast<unsigned char>(code[i]);
        if (c >= 'a' && c <= 'z') {
            c = static_cast<unsigned char>(c - 'a' + 'A');
        }
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
                        c == '-' || c == '.';
        out.push_back(ok ? static_cast<char>(c) : '_');
    }
    if (out.empty()) {
        out.assign("TOOL_ERROR");
    }
    return out;
}

kimix::string sanitize_error_message(string_view msg, size_t cap = 8192) {
    kimix::string valid;
    if (qjs::detail::is_valid_utf8(msg)) {
        valid.assign(msg.data() != nullptr ? msg.data() : "", msg.size());
    } else {
        valid.reserve(msg.size());
        for (size_t i = 0; i < msg.size(); ++i) {
            const unsigned char c = static_cast<unsigned char>(msg[i]);
            valid.push_back(c < 0x80 ? static_cast<char>(c) : '?');
        }
    }
    kimix::string clean;
    clean.reserve(valid.size());
    for (size_t i = 0; i < valid.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(valid[i]);
        if (c == 0 || (c < 0x20 && c != '\n' && c != '\t') || c == 0x7F) {
            clean.push_back(' ');
        } else {
            clean.push_back(static_cast<char>(c));
        }
    }
    if (clean.size() > cap) {
        clean.resize(cap);
        trim_utf8_tail(clean);
    }
    return clean;
}

void sanitize_error_fields(qjs::HostReply &reply) {
    reply.error_code = sanitize_error_code(ptc_bridge_sv_of(reply.error_code));
    reply.error_message = sanitize_error_message(ptc_bridge_sv_of(reply.error_message));
    if (reply.error_message.empty()) {
        reply.error_message.assign("tool call failed");
    }
    reply.json.clear();
}

qjs::HostReply make_error_reply(uint64_t id, const char *code, const char *message) {
    qjs::HostReply reply;
    reply.id = id;
    reply.ok = false;
    reply.error_code.assign(code);
    reply.error_message.assign(message);
    return reply;
}

/* ---- strict JSON helpers ------------------------------------------------- */

bool ptc_bridge_parse_json_doc(string_view text, yyjson_doc *&out_doc) {
    out_doc = nullptr;
    kimix::string buffer(text.data() != nullptr ? text.data() : "", text.size());
    yyjson_read_err rerr;
    yyjson_doc *doc = yyjson_read_opts(buffer.data(), buffer.size(), YYJSON_READ_NOFLAG,
                                       &kimix::llm::kYYJsonAlcMi, &rerr);
    if (doc == nullptr) {
        return false;
    }
    out_doc = doc;
    return true;
}

bool json_numbers_equal(yyjson_val *a, yyjson_val *b) {
    const bool a_sint = yyjson_is_sint(a);
    const bool a_uint = yyjson_is_uint(a);
    const bool b_sint = yyjson_is_sint(b);
    const bool b_uint = yyjson_is_uint(b);
    if ((a_sint || a_uint) && (b_sint || b_uint)) {
        if (a_uint && b_uint) {
            return yyjson_get_uint(a) == yyjson_get_uint(b);
        }
        if (a_sint && b_sint) {
            return yyjson_get_sint(a) == yyjson_get_sint(b);
        }
        yyjson_val *u = a_uint ? a : b;
        yyjson_val *s = a_sint ? a : b;
        const uint64_t uv = yyjson_get_uint(u);
        const int64_t sv = yyjson_get_sint(s);
        return sv >= 0 && static_cast<uint64_t>(sv) == uv;
    }
    const double da = yyjson_get_num(a);
    const double db = yyjson_get_num(b);
    return da == db;
}

bool json_values_equal(yyjson_val *a, yyjson_val *b) {
    if (a == nullptr || b == nullptr) {
        return false;
    }
    if (yyjson_is_null(a) || yyjson_is_null(b)) {
        return yyjson_is_null(a) && yyjson_is_null(b);
    }
    if (yyjson_is_bool(a) || yyjson_is_bool(b)) {
        return yyjson_is_bool(a) && yyjson_is_bool(b) &&
               yyjson_get_bool(a) == yyjson_get_bool(b);
    }
    if (yyjson_is_num(a) && yyjson_is_num(b)) {
        return json_numbers_equal(a, b);
    }
    if (yyjson_is_str(a) && yyjson_is_str(b)) {
        const size_t la = yyjson_get_len(a);
        const size_t lb = yyjson_get_len(b);
        return la == lb && (la == 0 || std::memcmp(yyjson_get_str(a), yyjson_get_str(b), la) == 0);
    }
    if (yyjson_is_arr(a) && yyjson_is_arr(b)) {
        if (yyjson_arr_size(a) != yyjson_arr_size(b)) {
            return false;
        }
        yyjson_arr_iter ia;
        yyjson_arr_iter ib;
        yyjson_arr_iter_init(a, &ia);
        yyjson_arr_iter_init(b, &ib);
        yyjson_val *va = nullptr;
        while ((va = yyjson_arr_iter_next(&ia)) != nullptr) {
            yyjson_val *vb = yyjson_arr_iter_next(&ib);
            if (!json_values_equal(va, vb)) {
                return false;
            }
        }
        return true;
    }
    if (yyjson_is_obj(a) && yyjson_is_obj(b)) {
        if (yyjson_obj_size(a) != yyjson_obj_size(b)) {
            return false;
        }
        yyjson_obj_iter it;
        yyjson_obj_iter_init(a, &it);
        yyjson_val *key = nullptr;
        while ((key = yyjson_obj_iter_next(&it)) != nullptr) {
            const string_view key_name = ptc_bridge_sv_of_val(key);
            yyjson_val *other = yyjson_obj_getn(b, key_name.data(), key_name.size());
            if (other == nullptr) {
                return false;
            }
            if (!json_values_equal(yyjson_obj_iter_get_val(key), other)) {
                return false;
            }
        }
        return true;
    }
    return false;
}

/* ---- host-side argument validation -------------------------------------- */

constexpr uint32_t kArgSchemaMaxDepth = 32;
constexpr size_t kArgErrorMaxBytes = 512;

bool fail_arg(kimix::string &err, const kimix::string &path, const char *message) {
    err = path;
    err += ": ";
    err += message;
    if (err.size() > kArgErrorMaxBytes) {
        err.resize(kArgErrorMaxBytes);
        trim_utf8_tail(err);
    }
    return false;
}

bool match_json_type(yyjson_val *value, string_view type) {
    if (type == "object") {
        return yyjson_is_obj(value);
    }
    if (type == "array") {
        return yyjson_is_arr(value);
    }
    if (type == "string") {
        return yyjson_is_str(value);
    }
    if (type == "boolean") {
        return yyjson_is_bool(value);
    }
    if (type == "null") {
        return yyjson_is_null(value);
    }
    if (type == "number") {
        return yyjson_is_num(value);
    }
    if (type == "integer") {
        if (yyjson_is_sint(value) || yyjson_is_uint(value)) {
            return true;
        }
        if (yyjson_is_real(value)) {
            const double d = yyjson_get_real(value);
            return std::isfinite(d) && std::trunc(d) == d;
        }
        return false;
    }
    return false;
}

bool validate_instance(yyjson_val *schema, yyjson_val *value, uint32_t depth,
                       const kimix::string &path, kimix::string &out_err) {
    if (depth > kArgSchemaMaxDepth || schema == nullptr) {
        return true;
    }
    if (yyjson_is_bool(schema)) {
        if (yyjson_get_bool(schema)) {
            return true;
        }
        return fail_arg(out_err, path, "is not allowed");
    }
    if (!yyjson_is_obj(schema)) {
        return true; /* the meta-validator rejects this shape at add time */
    }
    if (yyjson_val *c = yyjson_obj_get(schema, "const")) {
        if (!json_values_equal(value, c)) {
            return fail_arg(out_err, path, "does not equal the required const value");
        }
    }
    if (yyjson_val *e = yyjson_obj_get(schema, "enum")) {
        if (yyjson_is_arr(e)) {
            bool found = false;
            yyjson_arr_iter it;
            yyjson_arr_iter_init(e, &it);
            yyjson_val *item = nullptr;
            while ((item = yyjson_arr_iter_next(&it)) != nullptr) {
                if (json_values_equal(value, item)) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                return fail_arg(out_err, path, "is not one of the allowed enum values");
            }
        }
    }
    if (yyjson_val *t = yyjson_obj_get(schema, "type")) {
        if (yyjson_is_str(t)) {
            if (!match_json_type(value, ptc_bridge_sv_of_val(t))) {
                return fail_arg(out_err, path, "has the wrong type");
            }
        } else if (yyjson_is_arr(t)) {
            bool any = false;
            yyjson_arr_iter it;
            yyjson_arr_iter_init(t, &it);
            yyjson_val *item = nullptr;
            while ((item = yyjson_arr_iter_next(&it)) != nullptr) {
                if (yyjson_is_str(item) && match_json_type(value, ptc_bridge_sv_of_val(item))) {
                    any = true;
                    break;
                }
            }
            if (!any) {
                return fail_arg(out_err, path, "has the wrong type");
            }
        }
    }
    if (yyjson_val *list = yyjson_obj_get(schema, "anyOf")) {
        if (yyjson_is_arr(list) && yyjson_arr_size(list) > 0) {
            bool any = false;
            yyjson_arr_iter it;
            yyjson_arr_iter_init(list, &it);
            yyjson_val *sub = nullptr;
            while ((sub = yyjson_arr_iter_next(&it)) != nullptr) {
                kimix::string sub_err;
                if (validate_instance(sub, value, depth + 1, path, sub_err)) {
                    any = true;
                    break;
                }
            }
            if (!any) {
                return fail_arg(out_err, path, "does not match any anyOf schema");
            }
        }
    }
    if (yyjson_val *list = yyjson_obj_get(schema, "oneOf")) {
        if (yyjson_is_arr(list) && yyjson_arr_size(list) > 0) {
            int matches = 0;
            yyjson_arr_iter it;
            yyjson_arr_iter_init(list, &it);
            yyjson_val *sub = nullptr;
            while ((sub = yyjson_arr_iter_next(&it)) != nullptr) {
                kimix::string sub_err;
                if (validate_instance(sub, value, depth + 1, path, sub_err)) {
                    ++matches;
                }
            }
            if (matches != 1) {
                return fail_arg(out_err, path, "must match exactly one oneOf schema");
            }
        }
    }
    if (yyjson_val *list = yyjson_obj_get(schema, "allOf")) {
        if (yyjson_is_arr(list)) {
            yyjson_arr_iter it;
            yyjson_arr_iter_init(list, &it);
            yyjson_val *sub = nullptr;
            while ((sub = yyjson_arr_iter_next(&it)) != nullptr) {
                if (!validate_instance(sub, value, depth + 1, path, out_err)) {
                    return false;
                }
            }
        }
    }
    if (yyjson_val *n = yyjson_obj_get(schema, "not")) {
        kimix::string sub_err;
        if (validate_instance(n, value, depth + 1, path, sub_err)) {
            return fail_arg(out_err, path, "matches a disallowed 'not' schema");
        }
    }

    if (yyjson_is_obj(value)) {
        yyjson_val *props = yyjson_obj_get(schema, "properties");
        if (props != nullptr && !yyjson_is_obj(props)) {
            props = nullptr;
        }
        if (yyjson_val *req = yyjson_obj_get(schema, "required")) {
            if (yyjson_is_arr(req)) {
                yyjson_arr_iter it;
                yyjson_arr_iter_init(req, &it);
                yyjson_val *key = nullptr;
                while ((key = yyjson_arr_iter_next(&it)) != nullptr) {
                    if (!yyjson_is_str(key)) {
                        continue;
                    }
                    const string_view key_name = ptc_bridge_sv_of_val(key);
                    if (yyjson_obj_getn(value, key_name.data(), key_name.size()) == nullptr) {
                        kimix::string child_path(path);
                        child_path.push_back('.');
                        child_path.append(key_name.data(), key_name.size());
                        return fail_arg(out_err, child_path, "required property is missing");
                    }
                }
            }
        }
        if (props != nullptr) {
            yyjson_obj_iter it;
            yyjson_obj_iter_init(props, &it);
            yyjson_val *key = nullptr;
            while ((key = yyjson_obj_iter_next(&it)) != nullptr) {
                const string_view key_name = ptc_bridge_sv_of_val(key);
                yyjson_val *pv = yyjson_obj_getn(value, key_name.data(), key_name.size());
                if (pv == nullptr) {
                    continue;
                }
                kimix::string child_path(path);
                child_path.push_back('.');
                child_path.append(key_name.data(), key_name.size());
                if (!validate_instance(yyjson_obj_iter_get_val(key), pv, depth + 1, child_path,
                                        out_err)) {
                    return false;
                }
            }
        }
        if (yyjson_val *ap = yyjson_obj_get(schema, "additionalProperties")) {
            bool allow = true;
            yyjson_val *ap_schema = nullptr;
            if (yyjson_is_bool(ap)) {
                allow = yyjson_get_bool(ap);
            } else if (yyjson_is_obj(ap)) {
                ap_schema = ap;
            }
            yyjson_obj_iter it;
            yyjson_obj_iter_init(value, &it);
            yyjson_val *key = nullptr;
            while ((key = yyjson_obj_iter_next(&it)) != nullptr) {
                const string_view key_name = ptc_bridge_sv_of_val(key);
                if (props != nullptr &&
                    yyjson_obj_getn(props, key_name.data(), key_name.size()) != nullptr) {
                    continue;
                }
                kimix::string child_path(path);
                child_path.push_back('.');
                child_path.append(key_name.data(), key_name.size());
                if (!allow) {
                    return fail_arg(out_err, child_path, "additional property is not allowed");
                }
                if (ap_schema != nullptr &&
                    !validate_instance(ap_schema, yyjson_obj_iter_get_val(key), depth + 1,
                                       child_path, out_err)) {
                    return false;
                }
            }
        }
    }

    if (yyjson_is_arr(value)) {
        if (yyjson_val *items = yyjson_obj_get(schema, "items")) {
            if (yyjson_is_bool(items) || yyjson_is_obj(items)) {
                yyjson_arr_iter it;
                yyjson_arr_iter_init(value, &it);
                yyjson_val *item = nullptr;
                size_t idx = 0;
                while ((item = yyjson_arr_iter_next(&it)) != nullptr) {
                    kimix::string child_path(path);
                    child_path += kimix::format("[{}]", idx);
                    if (!validate_instance(items, item, depth + 1, child_path, out_err)) {
                        return false;
                    }
                    ++idx;
                }
            } else if (yyjson_is_arr(items)) {
                const size_t tuple_count = yyjson_arr_size(items);
                yyjson_arr_iter it;
                yyjson_arr_iter_init(value, &it);
                yyjson_val *item = nullptr;
                size_t idx = 0;
                while ((item = yyjson_arr_iter_next(&it)) != nullptr) {
                    if (idx < tuple_count) {
                        kimix::string child_path(path);
                        child_path += kimix::format("[{}]", idx);
                        if (!validate_instance(yyjson_arr_get(items, idx), item, depth + 1,
                                                child_path, out_err)) {
                            return false;
                        }
                    }
                    ++idx;
                }
            }
        }
    }
    return true;
}

bool validate_call_args(const qjs::ToolSpec &spec, string_view args,
                        const PtcToolsetConfig &config, kimix::string &out_error) {
    if (args.size() > config.max_args_bytes) {
        out_error.assign("arguments exceed max_args_bytes");
        return false;
    }
    if (args.empty()) {
        out_error.assign("arguments must be a JSON object");
        return false;
    }
    qjs::detail::JsonCaps caps;
    caps.max_bytes = config.max_args_bytes;
    caps.max_string = config.max_args_bytes;
    caps.max_depth = 32;
    caps.max_nodes = 100'000;
    kimix::string detail;
    if (!qjs::detail::validate_strict_json(args, caps, &detail)) {
        out_error.assign("arguments are not valid JSON");
        if (!detail.empty()) {
            out_error += ": ";
            out_error.append(detail.data(), detail.size());
        }
        return false;
    }
    yyjson_doc *doc = nullptr;
    if (!ptc_bridge_parse_json_doc(args, doc)) {
        out_error.assign("arguments are not valid JSON");
        return false;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (root == nullptr || !yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        out_error.assign("arguments must be a JSON object");
        return false;
    }
    if (spec.params_schema.empty()) {
        yyjson_doc_free(doc);
        return true;
    }
    yyjson_doc *sdoc = nullptr;
    if (!ptc_bridge_parse_json_doc(string_view(spec.params_schema.data(), spec.params_schema.size()), sdoc)) {
        yyjson_doc_free(doc);
        out_error.assign("tool parameters schema is invalid");
        return false;
    }
    kimix::string path("args");
    const bool ok = validate_instance(yyjson_doc_get_root(sdoc), root, 0, path, out_error);
    yyjson_doc_free(sdoc);
    yyjson_doc_free(doc);
    if (!ok) {
        if (out_error.size() > kArgErrorMaxBytes) {
            out_error.resize(kArgErrorMaxBytes);
            trim_utf8_tail(out_error);
        }
        return false;
    }
    return true;
}

/* ---- result normalization ------------------------------------------------ */

bool normalize_ok_result(string_view payload, size_t max_result_bytes, kimix::string &out,
                         kimix::string &out_error) {
    out.clear();
    if (payload.size() > max_result_bytes) {
        out_error.assign("tool result exceeds max_result_bytes");
        return false;
    }
    qjs::detail::JsonCaps caps;
    caps.max_bytes = max_result_bytes;
    caps.max_string = max_result_bytes;
    caps.max_depth = 32;
    caps.max_nodes = 100'000;
    kimix::string detail;
    if (qjs::detail::canonicalize_json(payload, caps, out, &detail)) {
        return true;
    }
    if (!qjs::detail::is_valid_utf8(payload)) {
        out_error.assign("tool result is not valid UTF-8");
        return false;
    }
    /* Valid strict JSON that merely exceeded the configured limits is a
     * failure, not text. */
    {
        qjs::detail::JsonCaps relaxed;
        relaxed.max_bytes = payload.size() + 1;
        relaxed.max_string = payload.size() + 1;
        relaxed.max_depth = qjs::detail::kQjsJsonDepthLimit;
        relaxed.max_nodes = 500'000;
        kimix::string relaxed_detail;
        if (qjs::detail::validate_strict_json(payload, relaxed, &relaxed_detail)) {
            out_error.assign("tool result exceeds the JSON limits");
            return false;
        }
    }
    /* Text-only output: wrap into canonical { "text": "..." }. */
    yyjson_mut_doc *doc = yyjson_mut_doc_new(&kimix::llm::kYYJsonAlcMi);
    if (doc == nullptr) {
        out_error.assign("could not allocate the wrapped tool result");
        return false;
    }
    yyjson_mut_val *obj = yyjson_mut_obj(doc);
    if (obj == nullptr) {
        yyjson_mut_doc_free(doc);
        out_error.assign("could not allocate the wrapped tool result");
        return false;
    }
    yyjson_mut_doc_set_root(doc, obj);
    kimix::llm::add_json_str(doc, obj, "text", payload);
    kimix::string write_error;
    const kimix::string wrapped = kimix::llm::write_json_doc(doc, write_error);
    if (wrapped.empty()) {
        out_error.assign("could not serialize the wrapped tool result");
        return false;
    }
    if (wrapped.size() > max_result_bytes) {
        out_error.assign("tool result exceeds max_result_bytes");
        return false;
    }
    /* The wrapped object is already a minified single-key JSON object:
     * `{"text":"..."}` is canonical by construction. */
    out = wrapped;
    return true;
}

/* A built-in tool result payload is a JSON object carrying a string "status";
 * any value other than "ok" is a business failure (soul_parse_tool_result
 * convention).  Maps it to a ToolError code/message pair. */
bool extract_tool_error_payload(string_view payload, kimix::string &out_code,
                                kimix::string &out_message) {
    if (payload.empty()) {
        return false;
    }
    yyjson_doc *doc = nullptr;
    if (!ptc_bridge_parse_json_doc(payload, doc)) {
        return false;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (root == nullptr || !yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return false;
    }
    yyjson_val *status_val = yyjson_obj_get(root, "status");
    if (!yyjson_is_str(status_val)) {
        yyjson_doc_free(doc);
        return false;
    }
    const string_view status = ptc_bridge_sv_of_val(status_val);
    if (status == "ok") {
        yyjson_doc_free(doc);
        return false;
    }
    if (status == "error") {
        out_code.assign("TOOL_ERROR");
    } else {
        out_code = sanitize_error_code(status);
    }
    if (yyjson_val *msg_val = yyjson_obj_get(root, "message")) {
        if (yyjson_is_str(msg_val)) {
            out_message.assign(yyjson_get_str(msg_val), yyjson_get_len(msg_val));
        }
    }
    if (out_message.empty()) {
        if (yyjson_val *brief_val = yyjson_obj_get(root, "brief")) {
            if (yyjson_is_str(brief_val)) {
                out_message.assign(yyjson_get_str(brief_val), yyjson_get_len(brief_val));
            }
        }
    }
    if (out_message.empty()) {
        out_message.assign("tool failed with status '");
        out_message.append(status.data(), status.size());
        out_message.push_back('\'');
    }
    yyjson_doc_free(doc);
    return true;
}

/* ---- registry entry construction ---------------------------------------- */

bool registry_tool_in_readonly_set(string_view name) noexcept {
    static const string_view kReadOnly[] = {
        "read", "grep", "read_image", "retrieve", "list_agents", "readplan",
    };
    for (string_view entry : kReadOnly) {
        if (name == entry) {
            return !kimix::agent::is_edit_tool(name) && !kimix::agent::is_shell_tool(name);
        }
    }
    return false;
}

bool tool_paths_collide(string_view a, string_view b) noexcept {
    if (a == b) {
        return true;
    }
    const auto under = [](string_view prefix, string_view full) {
        return full.size() > prefix.size() + 1 && full[prefix.size()] == '.' &&
               full.substr(0, prefix.size()) == prefix;
    };
    return under(a, b) || under(b, a);
}

PtcToolEntry build_registry_entry(const ToolMeta &meta, const PtcRegistryClassification &cls,
                                  const Session *session) {
    PtcToolEntry entry;
    entry.read_only = cls.read_only;
    entry.requires_approval = cls.requires_approval;
    entry.spec.name = cls.name.empty() ? meta.name : cls.name;
    entry.spec.params_schema = meta.parameters_json;
    entry.spec.result_schema.clear();
    entry.spec.description = meta.description;
    kimix::string exposed = entry.spec.name;

    if (meta.external) {
        kimix::builtin_tools::ExternalToolCall call_fn = meta.external_call;
        entry.handler = [call_fn = std::move(call_fn),
                         exposed = std::move(exposed)](const qjs::HostCall &call,
                                                       const qjs::CancelToken &cancel) {
            qjs::HostReply reply;
            reply.id = call.id;
            if (cancel.cancelled()) {
                reply.ok = false;
                reply.error_code.assign("CANCELLED");
                reply.error_message.assign("the host cancelled this call");
                return reply;
            }
            if (!call_fn) {
                reply.ok = false;
                reply.error_code.assign("TOOL_UNAVAILABLE");
                reply.error_message.assign("external tool '");
                reply.error_message.append(exposed.data(), exposed.size());
                reply.error_message += "' has no host handler";
                return reply;
            }
            kimix::string result_json;
            kimix::string error;
            const bool ok = call_fn(call.args_json, result_json, error);
            if (!ok) {
                reply.ok = false;
                reply.error_code.assign("TOOL_ERROR");
                reply.error_message = std::move(error);
                return reply;
            }
            reply.ok = true;
            reply.json = std::move(result_json);
            return reply;
        };
        return entry;
    }

    ToolMeta meta_copy = meta;
    Session base_session;
    if (session != nullptr) {
        base_session = *session;
    }
    entry.handler = [meta_copy = std::move(meta_copy), base_session = std::move(base_session),
                     exposed = std::move(exposed)](const qjs::HostCall &call,
                                                   const qjs::CancelToken &cancel) {
        qjs::HostReply reply;
        reply.id = call.id;
        if (cancel.cancelled()) {
            reply.ok = false;
            reply.error_code.assign("CANCELLED");
            reply.error_message.assign("the host cancelled this call");
            return reply;
        }
        Session local = base_session;
        kimix::unique_ptr<Tool> tool;
        if (meta_copy.factory) {
            tool = meta_copy.factory(&local);
        }
        if (!tool) {
            reply.ok = false;
            reply.error_code.assign("TOOL_UNAVAILABLE");
            reply.error_message.assign("tool '");
            reply.error_message.append(exposed.data(), exposed.size());
            reply.error_message += "' could not be created";
            return reply;
        }
        if (!tool->valid()) {
            reply.ok = false;
            reply.error_code.assign("UNSUPPORTED");
            reply.error_message.assign("tool '");
            reply.error_message.append(exposed.data(), exposed.size());
            reply.error_message += "' is not available in this environment";
            return reply;
        }
        ToolParams params;
        kimix::string parse_error;
        if (!params.try_deserialize(
                kimix::span<char const>(call.args_json.data(), call.args_json.size()),
                parse_error)) {
            reply.ok = false;
            reply.error_code.assign("INVALID_ARGS");
            reply.error_message.assign("tool arguments could not be parsed as a JSON object");
            return reply;
        }
        kimix::builtin_tools::tool_invoke(*tool, &params);
        kimix::vector<char> buf;
        tool->result_json(buf);
        kimix::string payload(buf.data(), buf.size());
        kimix::string code;
        kimix::string message;
        if (extract_tool_error_payload(ptc_bridge_sv_of(payload), code, message)) {
            reply.ok = false;
            reply.error_code = std::move(code);
            reply.error_message = std::move(message);
            return reply;
        }
        reply.ok = true;
        reply.json = std::move(payload);
        return reply;
    };
    return entry;
}

size_t lower_bound_entry(const kimix::vector<PtcToolEntry> &entries, string_view name) noexcept {
    size_t lo = 0;
    size_t hi = entries.size();
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (ptc_bridge_sv_compare(ptc_bridge_sv_of(entries[mid].spec.name), name) < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

} // namespace src_ptc_ptc_tool_bridge
using namespace src_ptc_ptc_tool_bridge;

/* ---- public: classifier / classification -------------------------------- */

void default_ptc_registry_classifier(const ToolMeta &meta, PtcRegistryClassification &out) {
    out.name = meta.name;
    const string_view name(meta.name.data(), meta.name.size());
    out.read_only = registry_tool_in_readonly_set(name);
    out.requires_approval = meta.external || kimix::agent::is_edit_tool(name);
}

const char *ptc_status_code(qjs::Status status) noexcept {
    switch (status) {
    case qjs::Status::ok: return "OK";
    case qjs::Status::syntax: return "SYNTAX";
    case qjs::Status::typecheck: return "TYPECHECK";
    case qjs::Status::runtime: return "RUNTIME";
    case qjs::Status::memory: return "MEMORY";
    case qjs::Status::timeout: return "TIMEOUT";
    case qjs::Status::cancelled: return "CANCELLED";
    case qjs::Status::limit: return "LIMIT";
    case qjs::Status::worker: return "WORKER";
    case qjs::Status::internal: return "INTERNAL";
    }
    return "INTERNAL";
}

PtcErrorClassification classify_ptc_error(qjs::Status status) noexcept {
    PtcErrorClassification out;
    out.code = kimix::string_view(ptc_status_code(status));
    switch (status) {
    case qjs::Status::ok:
        out.status = kimix::builtin_tools::tool_status::ok;
        break;
    case qjs::Status::syntax:
    case qjs::Status::typecheck:
    case qjs::Status::runtime:
        out.status = kimix::builtin_tools::tool_status::invalid_input;
        break;
    case qjs::Status::memory:
    case qjs::Status::timeout:
    case qjs::Status::limit:
        out.status = kimix::builtin_tools::tool_status::too_large;
        break;
    case qjs::Status::cancelled:
        out.status = kimix::builtin_tools::tool_status::blocked;
        break;
    case qjs::Status::worker:
    case qjs::Status::internal:
        out.status = kimix::builtin_tools::tool_status::external_library;
        break;
    }
    return out;
}

/* ---- PtcToolset ---------------------------------------------------------- */

PtcToolset::PtcToolset(const PtcToolsetConfig &config) : _config(config) {
    SignatureResult init = generate_tools_declaration({}, SignatureOptions{});
    if (init.ok) {
        _declaration = std::move(init.declaration);
    } else {
        _declaration.assign("declare const tools: {};\n");
    }
}

PtcToolset::~PtcToolset() = default;

bool PtcToolset::contains(kimix::string_view name) const noexcept {
    const size_t pos = lower_bound_entry(_entries, name);
    return pos < _entries.size() && ptc_bridge_sv_compare(ptc_bridge_sv_of(_entries[pos].spec.name), name) == 0;
}

const qjs::ToolSpec *PtcToolset::find_spec(kimix::string_view name) const noexcept {
    const size_t pos = lower_bound_entry(_entries, name);
    if (pos < _entries.size() && ptc_bridge_sv_compare(ptc_bridge_sv_of(_entries[pos].spec.name), name) == 0) {
        return &_entries[pos].spec;
    }
    return nullptr;
}

void PtcToolset::clear() {
    _entries.clear();
    _specs.clear();
    _declaration.assign("declare const tools: {};\n");
}

bool PtcToolset::add_tool(const PtcToolEntry &entry, kimix::string *err) {
    return add_tool_with_config(entry, _config, err);
}

bool PtcToolset::add_tool_with_config(const PtcToolEntry &entry,
                                      const PtcToolsetConfig &config, kimix::string *err) {
    if (err != nullptr) {
        err->clear();
    }
    const qjs::ToolSpec &spec = entry.spec;
    const string_view name(spec.name.data(), spec.name.size());
    const auto fail = [err](kimix::string &&message) {
        if (err != nullptr) {
            *err = std::move(message);
        }
        return false;
    };

    if (!qjs::is_valid_tool_name(name)) {
        return fail(tool_error_text(name, "invalid tool name (expected a dotted identifier path)"));
    }
    if (!entry.handler) {
        return fail(tool_error_text(name, "no handler is installed"));
    }
    if (!entry.read_only && config.access_policy == ToolAccessPolicy::read_only_only) {
        return fail(tool_error_text(name, "is mutating and the toolset only allows read-only tools"));
    }
    if (entry.requires_approval && config.approval_mode == ApprovalMode::exclude) {
        return fail(tool_error_text(name, "requires host approval and is excluded"));
    }
    if (spec.params_schema.size() > qjs::kToolSchemaMaxBytes) {
        return fail(tool_error_text(name, "parameters schema exceeds kToolSchemaMaxBytes"));
    }
    if (spec.result_schema.size() > qjs::kToolSchemaMaxBytes) {
        return fail(tool_error_text(name, "result schema exceeds kToolSchemaMaxBytes"));
    }
    if (spec.description.size() > qjs::kToolDescriptionMaxBytes) {
        return fail(tool_error_text(name, "description exceeds kToolDescriptionMaxBytes"));
    }
    if (_entries.size() >= qjs::kProtocolMaxTools) {
        return fail(tool_error_text(name, "too many tools (kProtocolMaxTools)"));
    }
    kimix::string schema_error;
    if (!kimix::builtin_tools::schema_validate::validate_parameters_schema(
            string_view(spec.params_schema.data(), spec.params_schema.size()), schema_error)) {
        kimix::string message("parameters schema is invalid: ");
        message += schema_error;
        return fail(tool_error_text(name, ptc_bridge_sv_of(message)));
    }
    if (!spec.result_schema.empty() &&
        !kimix::builtin_tools::schema_validate::validate_parameters_schema(
            string_view(spec.result_schema.data(), spec.result_schema.size()), schema_error)) {
        kimix::string message("result schema is invalid: ");
        message += schema_error;
        return fail(tool_error_text(name, ptc_bridge_sv_of(message)));
    }
    for (const PtcToolEntry &existing : _entries) {
        const string_view other(existing.spec.name.data(), existing.spec.name.size());
        if (other == name) {
            return fail(tool_error_text(name, "duplicate tool name"));
        }
        if (tool_paths_collide(other, name)) {
            kimix::string message("collides with existing tool '");
            message.append(other.data(), other.size());
            message.push_back('\'');
            return fail(tool_error_text(name, ptc_bridge_sv_of(message)));
        }
    }

    const size_t pos = lower_bound_entry(_entries, name);
    kimix::vector<qjs::ToolSpec> candidate;
    candidate.reserve(_specs.size() + 1);
    size_t inserted = false;
    for (const qjs::ToolSpec &existing : _specs) {
        if (!inserted && ptc_bridge_sv_compare(name, ptc_bridge_sv_of(existing.name)) < 0) {
            candidate.push_back(spec);
            inserted = true;
        }
        candidate.push_back(existing);
    }
    if (!inserted) {
        candidate.push_back(spec);
    }

    SignatureOptions sopts;
    sopts.strict_schemas = config.strict_schemas;
    SignatureResult sig = generate_tools_declaration(candidate, sopts);
    if (!sig.ok) {
        kimix::string message("could not generate the tools declaration: ");
        message += sig.error;
        return fail(tool_error_text(name, ptc_bridge_sv_of(message)));
    }

    _entries.insert(_entries.begin() + static_cast<ptrdiff_t>(pos), entry);
    _specs = std::move(candidate);
    _declaration = std::move(sig.declaration);
    return true;
}

bool PtcToolset::add_from_registry(const ToolRegistry &registry,
                                   const kimix::vector<kimix::string> &allowlist,
                                   const Session *session, kimix::string *err) {
    PtcRegistryOptions options;
    options.access_policy = _config.access_policy;
    options.approval_mode = _config.approval_mode;
    return add_from_registry(registry, allowlist, session, options, err);
}

bool PtcToolset::add_from_registry(const ToolRegistry &registry,
                                   const kimix::vector<kimix::string> &allowlist,
                                   const Session *session, ToolAccessPolicy policy,
                                   kimix::string *err) {
    PtcRegistryOptions options;
    options.access_policy = policy;
    options.approval_mode = _config.approval_mode;
    return add_from_registry(registry, allowlist, session, options, err);
}

bool PtcToolset::add_from_registry(const ToolRegistry &registry,
                                   const kimix::vector<kimix::string> &allowlist,
                                   const Session *session, const PtcRegistryOptions &options,
                                   kimix::string *err) {
    if (err != nullptr) {
        err->clear();
    }
    PtcToolsetConfig effective = _config;
    effective.access_policy = options.access_policy;
    effective.approval_mode = options.approval_mode;

    kimix::vector<PtcToolEntry> saved_entries = _entries;
    kimix::vector<qjs::ToolSpec> saved_specs = _specs;
    kimix::string saved_declaration = _declaration;
    const auto rollback = [&]() {
        _entries = std::move(saved_entries);
        _specs = std::move(saved_specs);
        _declaration = std::move(saved_declaration);
    };

    kimix::vector<kimix::string> seen;
    for (const kimix::string &requested : allowlist) {
        bool duplicate_request = false;
        for (const kimix::string &prior : seen) {
            if (prior == requested) {
                duplicate_request = true;
                break;
            }
        }
        if (duplicate_request) {
            continue;
        }
        seen.push_back(requested);
        const string_view requested_sv(requested.data(), requested.size());
        const ToolMeta *meta = registry.find(requested_sv);
        if (meta == nullptr) {
            if (err != nullptr) {
                err->assign("unknown tool '");
                append_bounded(*err, requested_sv, 96);
                err->append("' in allowlist");
            }
            rollback();
            return false;
        }
        PtcRegistryClassification cls;
        cls.name = meta->name;
        if (options.classifier) {
            options.classifier(*meta, cls);
        } else {
            default_ptc_registry_classifier(*meta, cls);
        }
        if (cls.name.empty()) {
            cls.name = meta->name;
        }
        if (!cls.read_only && effective.access_policy == ToolAccessPolicy::read_only_only) {
            continue; /* policy-filtered: not exposed */
        }
        if (cls.requires_approval && effective.approval_mode == ApprovalMode::exclude) {
            continue; /* approval-gated: v1 does not expose it */
        }
        if (meta->external && !meta->external_call) {
            if (err != nullptr) {
                *err = tool_error_text(string_view(meta->name.data(), meta->name.size()),
                                       "external tool has no host handler");
            }
            rollback();
            return false;
        }
        if (!meta->external && !meta->factory) {
            if (err != nullptr) {
                *err = tool_error_text(string_view(meta->name.data(), meta->name.size()),
                                       "registry tool has no factory");
            }
            rollback();
            return false;
        }
        PtcToolEntry entry = build_registry_entry(*meta, cls, session);
        kimix::string add_err;
        if (!add_tool_with_config(entry, effective, &add_err)) {
            if (err != nullptr) {
                *err = std::move(add_err);
            }
            rollback();
            return false;
        }
    }
    return true;
}

qjs::HostReply PtcToolset::dispatch(const qjs::HostCall &call,
                                    const qjs::CancelToken &cancel) const {
    const string_view name(call.name.data() != nullptr ? call.name.data() : "", call.name.size());
    const size_t pos = lower_bound_entry(_entries, name);
    if (pos >= _entries.size() || ptc_bridge_sv_compare(ptc_bridge_sv_of(_entries[pos].spec.name), name) != 0) {
        qjs::HostReply reply;
        reply.id = call.id;
        reply.ok = false;
        reply.error_code.assign("UNKNOWN_TOOL");
        reply.error_message.assign("unknown tool '");
        append_bounded(reply.error_message, name, 96);
        reply.error_message.push_back('\'');
        return reply;
    }
    const PtcToolEntry &entry = _entries[pos];
    if (entry.requires_approval) {
        qjs::HostReply reply;
        reply.id = call.id;
        reply.ok = false;
        reply.error_code.assign("APPROVAL_REQUIRED");
        reply.error_message.assign("tool '");
        append_bounded(reply.error_message, name, 96);
        reply.error_message += "' requires host approval and cannot run inside a PTC script";
        return reply;
    }
    if (cancel.cancelled()) {
        return make_error_reply(call.id, "CANCELLED", "the host cancelled this call");
    }

    kimix::string arg_error;
    if (!validate_call_args(entry.spec, call.args_json, _config, arg_error)) {
        qjs::HostReply reply;
        reply.id = call.id;
        reply.ok = false;
        reply.error_code.assign("INVALID_ARGS");
        reply.error_message = sanitize_error_message(ptc_bridge_sv_of(arg_error), kArgErrorMaxBytes);
        if (reply.error_message.empty()) {
            reply.error_message.assign("arguments failed schema validation");
        }
        return reply;
    }

    qjs::HostReply reply = entry.handler(call, cancel);
    reply.id = call.id;
    if (!reply.ok) {
        sanitize_error_fields(reply);
        return reply;
    }
    kimix::string normalized;
    kimix::string norm_error;
    if (!normalize_ok_result(ptc_bridge_sv_of(reply.json), _config.max_result_bytes, normalized,
                             norm_error)) {
        reply.ok = false;
        reply.json.clear();
        reply.error_code.assign("INVALID_RESULT");
        reply.error_message = sanitize_error_message(ptc_bridge_sv_of(norm_error), 512);
        if (reply.error_message.empty()) {
            reply.error_message.assign("tool returned an invalid result");
        }
        return reply;
    }
    reply.json = std::move(normalized);
    reply.error_code.clear();
    reply.error_message.clear();
    return reply;
}

kimix::function<qjs::HostReply(const qjs::HostCall &call, const qjs::CancelToken &cancel)>
PtcToolset::dispatcher() const {
    return [this](const qjs::HostCall &call, const qjs::CancelToken &cancel) {
        return dispatch(call, cancel);
    };
}

} // namespace kimix::ptc
