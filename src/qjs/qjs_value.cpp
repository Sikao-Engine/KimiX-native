/*
 * qjs_value.cpp -- the boundary value layer of the QuickJS sandbox, in both
 * directions (see qjs_value.h and qjs_value_js.h):
 *
 *   JS -> host   C-level walk over the JS heap producing canonical JSON
 *                (minified, object keys byte-sorted).  Never calls guest
 *                JSON.stringify / toString / getters.
 *   host -> JS   strict JSON parse (yyjson, mimalloc-backed alc), validating
 *                walk (duplicate keys, depth, nodes, string length), memory
 *                headroom check, then JS object/array construction.
 *
 * The pure validator/canonicalizer half of this file has no QuickJS types and
 * is covered directly by tests/unit/qjs/test_qjs_sandbox.cpp.
 */
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>

#include <yyjson.h>

#include <core/memory.h>

#include <qjs/qjs_value.h>
#include <qjs/qjs_value_js.h>

namespace kimix::qjs::detail {

namespace src_qjs_qjs_value {

/* ---- shared yyjson allocator over the kimix gateway -------------------- */

void *qjs_yy_malloc(void *ctx, size_t size) {
    (void)ctx;
    return kimix::allocate(size);
}

void *qjs_yy_realloc(void *ctx, void *ptr, size_t old_size, size_t size) {
    (void)ctx;
    (void)old_size;
    return kimix::reallocate(ptr, size);
}

void qjs_yy_free(void *ctx, void *ptr) {
    (void)ctx;
    kimix::deallocate(ptr);
}

const yyjson_alc kQjsYyAlc = {qjs_yy_malloc, qjs_yy_realloc, qjs_yy_free, nullptr};

using JsonDocPtr = std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)>;
using JsonMutDocPtr = std::unique_ptr<yyjson_mut_doc, decltype(&yyjson_mut_doc_free)>;

void set_detail(kimix::string *detail, const char *text) noexcept {
    if (detail != nullptr) {
        detail->assign(text);
    }
}

void set_detailf(kimix::string *detail, const char *fmt, ...) noexcept {
    if (detail == nullptr) {
        return;
    }
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    detail->assign(buf);
}

/* ---- strict UTF-8 validation (shared by the pure and the JS halves) ---- */

size_t strict_utf8_sequence(const char *data, size_t len, size_t i) noexcept {
    const unsigned char b0 = static_cast<unsigned char>(data[i]);
    if (b0 < 0x80) {
        return 1;
    }
    size_t need = 0;
    uint32_t cp = 0;
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        need = 2;
        cp = b0 & 0x1Fu;
    } else if (b0 >= 0xE0 && b0 <= 0xEF) {
        need = 3;
        cp = b0 & 0x0Fu;
    } else if (b0 >= 0xF0 && b0 <= 0xF4) {
        need = 4;
        cp = b0 & 0x07u;
    } else {
        return 0;
    }
    if (i + need > len) {
        return 0;
    }
    for (size_t k = 1; k < need; ++k) {
        const unsigned char bk = static_cast<unsigned char>(data[i + k]);
        if ((bk & 0xC0u) != 0x80u) {
            return 0;
        }
        cp = (cp << 6) | (bk & 0x3Fu);
    }
    if (need == 2 && cp < 0x80u) {
        return 0;
    }
    if (need == 3 && cp < 0x800u) {
        return 0;
    }
    if (need == 4 && cp < 0x10000u) {
        return 0;
    }
    if (cp > 0x10FFFFu) {
        return 0;
    }
    if (cp >= 0xD800u && cp <= 0xDFFFu) {
        return 0;
    }
    return need;
}

bool valid_utf8_impl(kimix::string_view text, size_t *bad_offset) noexcept {
    size_t i = 0;
    while (i < text.size()) {
        const size_t n = strict_utf8_sequence(text.data(), text.size(), i);
        if (n == 0) {
            if (bad_offset != nullptr) {
                *bad_offset = i;
            }
            return false;
        }
        i += n;
    }
    return true;
}

/* ---- strict JSON validation walk -------------------------------------- */

struct JsonWalk {
    const JsonCaps *caps = nullptr;
    uint32_t depth_cap = 0;
    size_t nodes = 0;       /* values + object keys */
    size_t build_bytes = 0; /* conservative JS heap estimate */
    kimix::string *detail = nullptr;
    bool failed = false;

    bool fail(const char *text) noexcept {
        if (!failed) {
            failed = true;
            set_detail(detail, text);
        }
        return false;
    }

    bool failf(const char *fmt, ...) noexcept {
        if (failed) {
            return false;
        }
        failed = true;
        if (detail != nullptr) {
            char buf[256];
            va_list ap;
            va_start(ap, fmt);
            std::vsnprintf(buf, sizeof(buf), fmt, ap);
            va_end(ap);
            detail->assign(buf);
        }
        return false;
    }

    bool charge_node() noexcept {
        if (++nodes > caps->max_nodes) {
            return failf("the JSON value exceeds the %u-node cap", static_cast<unsigned>(caps->max_nodes));
        }
        return true;
    }
};

bool check_json_node(yyjson_val *val, uint32_t depth, JsonWalk &w);

bool check_json_object(yyjson_val *val, uint32_t depth, JsonWalk &w) {
    if (depth >= w.depth_cap) {
        return w.failf("the JSON value exceeds the %u-level nesting cap",
                       static_cast<unsigned>(w.depth_cap));
    }
    const size_t count = yyjson_obj_size(val);
    /* Each key charges at least one node, so reject a wide object up front. */
    if (count > w.caps->max_nodes || w.nodes > w.caps->max_nodes - count) {
        return w.failf("the JSON value exceeds the %u-node cap", static_cast<unsigned>(w.caps->max_nodes));
    }
    kimix::vector<kimix::string> keys;
    const size_t reserve_count = (count < 128) ? count : 128;
    keys.reserve(reserve_count);
    yyjson_obj_iter iter = yyjson_obj_iter_with(val);
    yyjson_val *key = nullptr;
    while ((key = yyjson_obj_iter_next(&iter)) != nullptr) {
        const size_t len = yyjson_get_len(key);
        if (len > w.caps->max_string) {
            return w.failf("a JSON object key of %zu bytes exceeds the %zu-byte string cap", len,
                           w.caps->max_string);
        }
        if (!w.charge_node()) {
            return false;
        }
        kimix::string copy;
        copy.assign(yyjson_get_str(key), len);
        keys.push_back(static_cast<kimix::string &&>(copy));
        w.build_bytes += len * 2 + 96;
        yyjson_val *child = yyjson_obj_iter_get_val(key);
        if (child == nullptr) {
            return w.fail("the JSON object is missing a value");
        }
        if (!check_json_node(child, depth + 1, w)) {
            return false;
        }
    }
    w.build_bytes += 128;
    std::sort(keys.begin(), keys.end());
    for (size_t i = 1; i < keys.size(); ++i) {
        if (keys[i] == keys[i - 1]) {
            char text[192];
            std::snprintf(text, sizeof(text), "duplicate object key '%.64s' in strict JSON", keys[i].c_str());
            return w.fail(text);
        }
    }
    return true;
}

bool check_json_array(yyjson_val *val, uint32_t depth, JsonWalk &w) {
    if (depth >= w.depth_cap) {
        return w.failf("the JSON value exceeds the %u-level nesting cap",
                       static_cast<unsigned>(w.depth_cap));
    }
    const size_t count = yyjson_arr_size(val);
    if (count > w.caps->max_nodes || w.nodes > w.caps->max_nodes - count) {
        return w.failf("the JSON value exceeds the %u-node cap", static_cast<unsigned>(w.caps->max_nodes));
    }
    w.build_bytes += 128 + count * 32;
    yyjson_arr_iter iter = yyjson_arr_iter_with(val);
    yyjson_val *child = nullptr;
    while ((child = yyjson_arr_iter_next(&iter)) != nullptr) {
        if (!check_json_node(child, depth + 1, w)) {
            return false;
        }
    }
    return true;
}

bool check_json_node(yyjson_val *val, uint32_t depth, JsonWalk &w) {
    if (w.failed) {
        return false;
    }
    if (!w.charge_node()) {
        return false;
    }
    switch (yyjson_get_type(val)) {
    case YYJSON_TYPE_OBJ: return check_json_object(val, depth, w);
    case YYJSON_TYPE_ARR: return check_json_array(val, depth, w);
    case YYJSON_TYPE_STR: {
        const size_t len = yyjson_get_len(val);
        if (len > w.caps->max_string) {
            return w.failf("a JSON string of %zu bytes exceeds the %zu-byte string cap", len,
                           w.caps->max_string);
        }
        w.build_bytes += len * 2 + 64;
        return true;
    }
    case YYJSON_TYPE_NUM:
        w.build_bytes += 16;
        return true;
    case YYJSON_TYPE_BOOL:
    case YYJSON_TYPE_NULL:
    case YYJSON_TYPE_NONE:
    default:
        w.build_bytes += 8;
        return true;
    }
}

/* Strict parse + validating walk.  On success the caller owns `*out_doc`. */
bool open_and_validate(kimix::string_view text, const JsonCaps &caps, kimix::string *detail,
                       yyjson_doc **out_doc, JsonWalk *out_walk) noexcept {
    if (detail != nullptr) {
        detail->clear();
    }
    if (text.size() > caps.max_bytes) {
        set_detailf(detail, "the JSON text of %zu bytes exceeds the %zu-byte result cap", text.size(),
                    caps.max_bytes);
        return false;
    }
    if (text.empty()) {
        set_detail(detail, "an empty JSON text holds no value");
        return false;
    }
    yyjson_read_err err{};
    yyjson_doc *raw = yyjson_read_opts(const_cast<char *>(text.data()), text.size(), YYJSON_READ_NOFLAG,
                                       &kQjsYyAlc, &err);
    if (raw == nullptr) {
        set_detailf(detail, "the JSON text is not valid strict JSON: %s (byte %zu)",
                    (err.msg != nullptr) ? err.msg : "parse error", err.pos);
        return false;
    }
    JsonDocPtr doc(raw, &yyjson_doc_free);
    yyjson_val *root = yyjson_doc_get_root(raw);
    if (root == nullptr) {
        set_detail(detail, "the JSON text holds no value");
        return false;
    }
    JsonWalk w;
    w.caps = &caps;
    w.depth_cap = (caps.max_depth > kQjsJsonDepthLimit) ? kQjsJsonDepthLimit : caps.max_depth;
    w.detail = detail;
    if (!check_json_node(root, 0, w)) {
        return false;
    }
    *out_doc = doc.release();
    if (out_walk != nullptr) {
        *out_walk = w;
    }
    return true;
}

/* ---- canonical clone + bounded writer (pure half) --------------------- */

struct JsonKeyRef {
    const char *key = nullptr;
    size_t len = 0;
    yyjson_val *val = nullptr;
};

bool key_ref_less(const JsonKeyRef &a, const JsonKeyRef &b) noexcept {
    const size_t n = (a.len < b.len) ? a.len : b.len;
    const int cmp = (n > 0) ? std::memcmp(a.key, b.key, n) : 0;
    if (cmp != 0) {
        return cmp < 0;
    }
    return a.len < b.len;
}

yyjson_mut_val *clone_json_val(yyjson_mut_doc *doc, yyjson_val *val) {
    switch (yyjson_get_type(val)) {
    case YYJSON_TYPE_NULL:
        return yyjson_mut_null(doc);
    case YYJSON_TYPE_BOOL:
        return yyjson_mut_bool(doc, yyjson_get_bool(val));
    case YYJSON_TYPE_NUM:
        if (yyjson_is_uint(val)) {
            return yyjson_mut_uint(doc, yyjson_get_uint(val));
        }
        if (yyjson_is_sint(val)) {
            return yyjson_mut_sint(doc, yyjson_get_sint(val));
        }
        return yyjson_mut_real(doc, yyjson_get_real(val));
    case YYJSON_TYPE_STR:
        return yyjson_mut_strncpy(doc, yyjson_get_str(val), yyjson_get_len(val));
    case YYJSON_TYPE_ARR: {
        yyjson_mut_val *arr = yyjson_mut_arr(doc);
        if (arr == nullptr) {
            return nullptr;
        }
        yyjson_arr_iter iter = yyjson_arr_iter_with(val);
        yyjson_val *child = nullptr;
        while ((child = yyjson_arr_iter_next(&iter)) != nullptr) {
            yyjson_mut_val *mchild = clone_json_val(doc, child);
            if (mchild == nullptr || !yyjson_mut_arr_append(arr, mchild)) {
                return nullptr;
            }
        }
        return arr;
    }
    case YYJSON_TYPE_OBJ: {
        const size_t count = yyjson_obj_size(val);
        kimix::vector<JsonKeyRef> entries;
        const size_t reserve_count = (count < 128) ? count : 128;
        entries.reserve(reserve_count);
        yyjson_obj_iter iter = yyjson_obj_iter_with(val);
        yyjson_val *key = nullptr;
        while ((key = yyjson_obj_iter_next(&iter)) != nullptr) {
            JsonKeyRef ref;
            ref.key = yyjson_get_str(key);
            ref.len = yyjson_get_len(key);
            ref.val = yyjson_obj_iter_get_val(key);
            entries.push_back(ref);
        }
        std::sort(entries.begin(), entries.end(), key_ref_less);
        yyjson_mut_val *obj = yyjson_mut_obj(doc);
        if (obj == nullptr) {
            return nullptr;
        }
        for (size_t i = 0; i < entries.size(); ++i) {
            yyjson_mut_val *mkey = yyjson_mut_strncpy(doc, entries[i].key, entries[i].len);
            yyjson_mut_val *mchild = clone_json_val(doc, entries[i].val);
            if (mkey == nullptr || mchild == nullptr || !yyjson_mut_obj_add(obj, mkey, mchild)) {
                return nullptr;
            }
        }
        return obj;
    }
    default:
        return nullptr;
    }
}

/* yyjson's mutable writer keeps its per-container context stack (2 *
 * yyjson_mut_write_ctx = 32 bytes per nesting level on 64-bit) at the END of
 * the caller-provided buffer, aligned down, while the JSON text grows from the
 * front.  Sizing the buffer as exactly `cap + 1` therefore rejects documents
 * whose text fits comfortably once the document is nested (or even a flat
 * object when the cap is tiny -- the growth loop could also step straight past
 * cap + 1 without ever trying a fitting size).  The scratch buffer is bounded
 * at `cap_bytes + 1 + kWriterScratchBytes`: the native depth limit
 * (kQjsJsonDepthLimit = 64) bounds the context stack to 64 * 32 = 2048 bytes,
 * leaving headroom for the end alignment and the NUL terminator.  The written
 * length is verified against `cap_bytes` here, so the caller-visible cap stays
 * exact and allocation stays strictly bounded. */
constexpr size_t kWriterScratchBytes = 4096;

/* Write a mutable document into `out` bounded by `cap_bytes`. */
bool write_canonical_bounded(yyjson_mut_doc *doc, size_t cap_bytes, kimix::string &out,
                             kimix::string *detail) noexcept {
    out.clear();
    if (cap_bytes > static_cast<size_t>(-1) - 1 - kWriterScratchBytes) {
        set_detailf(detail, "the canonical JSON text exceeds the %zu-byte result cap", cap_bytes);
        return false;
    }
    const size_t buf_cap = cap_bytes + 1 + kWriterScratchBytes;
    out.resize(buf_cap);
    const size_t written =
        yyjson_mut_write_buf(out.data(), buf_cap, doc, YYJSON_WRITE_NOFLAG, nullptr);
    if (written == 0 || written > cap_bytes) {
        out.resize(0);
        set_detailf(detail, "the canonical JSON text exceeds the %zu-byte result cap", cap_bytes);
        return false;
    }
    out.resize(written);
    return true;
}

/* Format a finite double as JSON text via yyjson (locale-safe). */
bool format_json_number(double d, kimix::string &out, kimix::string *detail) noexcept {
    if (!std::isfinite(d)) {
        set_detail(detail, "a non-finite number cannot become JSON");
        return false;
    }
    if (d == 0.0) {
        out.assign("0");
        return true;
    }
    yyjson_mut_doc *doc = yyjson_mut_doc_new(&kQjsYyAlc);
    if (doc == nullptr) {
        set_detail(detail, "could not allocate the canonical JSON document");
        return false;
    }
    JsonMutDocPtr owner(doc, &yyjson_mut_doc_free);
    yyjson_mut_val *root = nullptr;
    if (d == std::floor(d) && d >= -9007199254740992.0 && d <= 9007199254740992.0) {
        root = yyjson_mut_sint(doc, static_cast<int64_t>(d));
    } else {
        root = yyjson_mut_real(doc, d);
    }
    if (root == nullptr) {
        set_detail(detail, "could not build the JSON number");
        return false;
    }
    yyjson_mut_doc_set_root(doc, root);
    char buf[64];
    const size_t written = yyjson_mut_write_buf(buf, sizeof(buf), doc, YYJSON_WRITE_NOFLAG, nullptr);
    if (written == 0) {
        set_detail(detail, "could not write the JSON number");
        return false;
    }
    out.assign(buf, written);
    return true;
}

/* ---- JS -> host serializer -------------------------------------------- */

bool atom_is_symbol(JSContext *ctx, JSAtom atom) {
    JSValue value = JS_AtomToValue(ctx, atom);
    const bool is_symbol = JS_IsSymbol(value);
    JS_FreeValue(ctx, value);
    return is_symbol;
}

struct KeyEntry {
    kimix::string name;
    uint32_t index = 0;
};

struct KeyEntryLess {
    bool operator()(const KeyEntry &a, const KeyEntry &b) const noexcept {
        const size_t n = (a.name.size() < b.name.size()) ? a.name.size() : b.name.size();
        const int cmp = (n > 0) ? std::memcmp(a.name.data(), b.name.data(), n) : 0;
        if (cmp != 0) {
            return cmp < 0;
        }
        return a.name.size() < b.name.size();
    }
};

struct JsSerializer {
    JSContext *ctx = nullptr;
    RunState *state = nullptr;
    JsonCaps caps;
    uint32_t depth_cap = 0;
    kimix::string out;
    size_t nodes = 0;
    kimix::vector<const void *> path;
    bool failed = false;
    /* Word used in the generic "exceeds the ... limit" details ("result" for a
     * boundary result, "host argument" for a tool-call argument). */
    const char *scope = "result";
    /* When non-null, the exact detail a byte-cap overflow reports (host tool
     * arguments want to name max_host_arg_bytes). */
    const char *byte_limit_detail = nullptr;

    bool fail(Status status, const char *text) {
        if (!failed) {
            failed = true;
            sticky_set(state->sticky, status, text);
        }
        return false;
    }

    bool charge_node() {
        if (++nodes > caps.max_nodes) {
            char buf[160];
            std::snprintf(buf, sizeof(buf), "%s exceeds the %u-node limit", scope,
                          static_cast<unsigned>(caps.max_nodes));
            return fail(Status::limit, buf);
        }
        return true;
    }

    bool append_view(kimix::string_view sv) {
        if (sv.size() > caps.max_bytes || out.size() > caps.max_bytes - sv.size()) {
            if (byte_limit_detail != nullptr) {
                return fail(Status::limit, byte_limit_detail);
            }
            char buf[160];
            std::snprintf(buf, sizeof(buf), "%s exceeds the %zu-byte limit", scope, caps.max_bytes);
            return fail(Status::limit, buf);
        }
        out.append(sv.data(), sv.size());
        return true;
    }

    bool append_char(char c) {
        return append_view(kimix::string_view(&c, 1));
    }

    bool append_json_string(kimix::string_view bytes) {
        if (bytes.size() > caps.max_string) {
            char buf[160];
            std::snprintf(buf, sizeof(buf), "a string of %zu bytes exceeds the %zu-byte string limit",
                          bytes.size(), caps.max_string);
            return fail(Status::limit, buf);
        }
        if (!valid_utf8_impl(bytes, nullptr)) {
            return fail(Status::limit, "a string is not valid UTF-8 (lone surrogate)");
        }
        if (!append_char('"')) {
            return false;
        }
        for (size_t i = 0; i < bytes.size(); ++i) {
            const unsigned char c = static_cast<unsigned char>(bytes[i]);
            char esc[8];
            size_t n = 0;
            switch (c) {
            case '"': esc[0] = '\\'; esc[1] = '"'; n = 2; break;
            case '\\': esc[0] = '\\'; esc[1] = '\\'; n = 2; break;
            case '\b': esc[0] = '\\'; esc[1] = 'b'; n = 2; break;
            case '\f': esc[0] = '\\'; esc[1] = 'f'; n = 2; break;
            case '\n': esc[0] = '\\'; esc[1] = 'n'; n = 2; break;
            case '\r': esc[0] = '\\'; esc[1] = 'r'; n = 2; break;
            case '\t': esc[0] = '\\'; esc[1] = 't'; n = 2; break;
            default:
                if (c < 0x20u) {
                    static const char hex[] = "0123456789abcdef";
                    esc[0] = '\\';
                    esc[1] = 'u';
                    esc[2] = '0';
                    esc[3] = '0';
                    esc[4] = hex[(c >> 4) & 0x0F];
                    esc[5] = hex[c & 0x0F];
                    n = 6;
                } else {
                    esc[0] = static_cast<char>(c);
                    n = 1;
                }
                break;
            }
            if (!append_view(kimix::string_view(esc, n))) {
                return false;
            }
        }
        return append_char('"');
    }

    /* Read a JS string value's UTF-8 bytes, validating length and encoding. */
    bool read_js_string(JSValueConst value, kimix::string &out_bytes) {
        if (!JS_IsString(value)) {
            return fail(Status::limit, "expected a string value");
        }
        size_t len = 0;
        const char *text = JS_ToCStringLen(ctx, &len, value);
        if (text == nullptr) {
            JSValue nested = JS_GetException(ctx);
            JS_FreeValue(ctx, nested);
            if (state->alloc != nullptr && state->alloc->oom_sticky) {
                return fail(Status::memory, "out of memory while reading a string");
            }
            return fail(Status::limit, "failed to read a string value");
        }
        if (len > caps.max_string) {
            char buf[160];
            std::snprintf(buf, sizeof(buf), "a string of %zu bytes exceeds the %zu-byte string limit", len,
                          caps.max_string);
            JS_FreeCString(ctx, text);
            return fail(Status::limit, buf);
        }
        const kimix::string_view view(text, len);
        if (!valid_utf8_impl(view, nullptr)) {
            JS_FreeCString(ctx, text);
            return fail(Status::limit, "a string is not valid UTF-8 (lone surrogate)");
        }
        out_bytes.assign(text, len);
        JS_FreeCString(ctx, text);
        return true;
    }

    bool serialize_number(JSValueConst v) {
        if (JS_VALUE_GET_TAG(v) == JS_TAG_INT) {
            char buf[32];
            const int n = std::snprintf(buf, sizeof(buf), "%d", JS_VALUE_GET_INT(v));
            if (n <= 0) {
                return fail(Status::internal, "failed to format an integer result");
            }
            return append_view(kimix::string_view(buf, static_cast<size_t>(n)));
        }
        double d = 0.0;
        if (JS_ToFloat64(ctx, &d, v) < 0) {
            JSValue nested = JS_GetException(ctx);
            JS_FreeValue(ctx, nested);
            return fail(Status::limit, "failed to read a number result");
        }
        if (!std::isfinite(d)) {
            return fail(Status::limit, "non-finite number cannot cross the sandbox boundary");
        }
        if (d == 0.0) {
            return append_view("0");
        }
        /* JS_ToString on a number primitive is a pure native conversion with
         * no guest hook; it matches ECMAScript canonical number formatting. */
        JSValue str = JS_ToString(ctx, v);
        if (JS_IsException(str)) {
            JSValue nested = JS_GetException(ctx);
            JS_FreeValue(ctx, nested);
            if (state->alloc != nullptr && state->alloc->oom_sticky) {
                return fail(Status::memory, "out of memory while formatting a number");
            }
            return fail(Status::limit, "failed to format a number result");
        }
        size_t len = 0;
        const char *text = JS_ToCStringLen(ctx, &len, str);
        bool ok = false;
        if (text != nullptr) {
            ok = append_view(kimix::string_view(text, len));
            JS_FreeCString(ctx, text);
        } else {
            JSValue nested = JS_GetException(ctx);
            JS_FreeValue(ctx, nested);
            ok = fail(Status::limit, "failed to format a number result");
        }
        JS_FreeValue(ctx, str);
        return ok;
    }

    bool serialize_value(JSValueConst v, uint32_t depth);

    bool serialize_array(JSValueConst v, uint32_t depth) {
        if (depth >= depth_cap) {
            char buf[160];
            std::snprintf(buf, sizeof(buf), "%s exceeds the %u-level nesting limit", scope,
                          static_cast<unsigned>(depth_cap));
            return fail(Status::limit, buf);
        }
        const void *identity = JS_VALUE_GET_PTR(v);
        for (size_t i = 0; i < path.size(); ++i) {
            if (path[i] == identity) {
                return fail(Status::limit, "cyclic array cannot cross the sandbox boundary");
            }
        }
        JSValue proto = JS_GetPrototype(ctx, v);
        if (JS_IsException(proto)) {
            JSValue nested = JS_GetException(ctx);
            JS_FreeValue(ctx, nested);
            return fail(Status::limit, "failed to read an array prototype");
        }
        const bool proto_ok = JS_IsStrictEqual(ctx, proto, state->env.array_proto);
        JS_FreeValue(ctx, proto);
        if (!proto_ok) {
            return fail(Status::limit, "array subclass cannot cross the sandbox boundary");
        }

        /* Reject own symbol keys (enumerable or not) on arrays. */
        JSPropertyEnum *tab = nullptr;
        uint32_t plen = 0;
        if (JS_GetOwnPropertyNames(ctx, &tab, &plen, v,
                                   JS_GPN_STRING_MASK | JS_GPN_SYMBOL_MASK | JS_GPN_SET_ENUM) < 0) {
            JSValue nested = JS_GetException(ctx);
            JS_FreeValue(ctx, nested);
            return fail(Status::limit, "failed to enumerate an array");
        }
        if (plen > caps.max_nodes) {
            JS_FreePropertyEnum(ctx, tab, plen);
            char buf[160];
            std::snprintf(buf, sizeof(buf), "%s exceeds the %u-node limit", scope,
                          static_cast<unsigned>(caps.max_nodes));
            return fail(Status::limit, buf);
        }
        bool has_symbol = false;
        for (uint32_t i = 0; i < plen; ++i) {
            if (atom_is_symbol(ctx, tab[i].atom)) {
                has_symbol = true;
                break;
            }
        }
        JS_FreePropertyEnum(ctx, tab, plen);
        if (has_symbol) {
            return fail(Status::limit, "symbol-keyed property cannot cross the sandbox boundary");
        }

        int64_t arr_len = 0;
        if (JS_GetLength(ctx, v, &arr_len) < 0) {
            JSValue nested = JS_GetException(ctx);
            JS_FreeValue(ctx, nested);
            return fail(Status::limit, "failed to read an array length");
        }
        if (arr_len < 0 || arr_len > 0x7FFFFFFF) {
            return fail(Status::limit, "array length cannot cross the sandbox boundary");
        }
        if (static_cast<uint64_t>(arr_len) > static_cast<uint64_t>(caps.max_nodes - nodes)) {
            char buf[160];
            std::snprintf(buf, sizeof(buf), "%s exceeds the %u-node limit", scope,
                          static_cast<unsigned>(caps.max_nodes));
            return fail(Status::limit, buf);
        }

        path.push_back(identity);
        bool ok = append_char('[');
        for (int64_t i = 0; ok && i < arr_len; ++i) {
            if (i > 0) {
                ok = append_char(',');
                if (!ok) {
                    break;
                }
            }
            JSAtom atom = JS_NewAtomUInt32(ctx, static_cast<uint32_t>(i));
            if (atom == JS_ATOM_NULL) {
                JSValue nested = JS_GetException(ctx);
                JS_FreeValue(ctx, nested);
                ok = fail(Status::limit, "failed to read an array element");
                break;
            }
            JSPropertyDescriptor desc;
            desc.flags = 0;
            desc.value = JS_UNDEFINED;
            desc.getter = JS_UNDEFINED;
            desc.setter = JS_UNDEFINED;
            const int r = JS_GetOwnProperty(ctx, &desc, v, atom);
            JS_FreeAtom(ctx, atom);
            if (r < 0) {
                JSValue nested = JS_GetException(ctx);
                JS_FreeValue(ctx, nested);
                JS_FreeValue(ctx, desc.value);
                JS_FreeValue(ctx, desc.getter);
                JS_FreeValue(ctx, desc.setter);
                ok = fail(Status::limit, "failed to read an array element");
                break;
            }
            if (r == 0) {
                ok = fail(Status::limit, "undefined array element cannot cross the sandbox boundary");
                break;
            }
            if ((desc.flags & JS_PROP_GETSET) != 0) {
                JS_FreeValue(ctx, desc.value);
                JS_FreeValue(ctx, desc.getter);
                JS_FreeValue(ctx, desc.setter);
                ok = fail(Status::limit, "accessor property cannot cross the sandbox boundary");
                break;
            }
            ok = serialize_value(desc.value, depth + 1);
            JS_FreeValue(ctx, desc.value);
            JS_FreeValue(ctx, desc.getter);
            JS_FreeValue(ctx, desc.setter);
        }
        if (ok) {
            ok = append_char(']');
        }
        path.pop_back();
        return ok;
    }

    bool serialize_plain_object(JSValueConst v, uint32_t depth) {
        if (depth >= depth_cap) {
            char buf[160];
            std::snprintf(buf, sizeof(buf), "%s exceeds the %u-level nesting limit", scope,
                          static_cast<unsigned>(depth_cap));
            return fail(Status::limit, buf);
        }
        const void *identity = JS_VALUE_GET_PTR(v);
        for (size_t i = 0; i < path.size(); ++i) {
            if (path[i] == identity) {
                return fail(Status::limit, "cyclic object cannot cross the sandbox boundary");
            }
        }
        JSPropertyEnum *tab = nullptr;
        uint32_t plen = 0;
        if (JS_GetOwnPropertyNames(ctx, &tab, &plen, v,
                                   JS_GPN_STRING_MASK | JS_GPN_SYMBOL_MASK | JS_GPN_SET_ENUM) < 0) {
            JSValue nested = JS_GetException(ctx);
            JS_FreeValue(ctx, nested);
            return fail(Status::limit, "failed to enumerate an object");
        }
        const size_t remaining_nodes = (nodes < caps.max_nodes) ? (caps.max_nodes - nodes) : 0;
        if (static_cast<size_t>(plen) > remaining_nodes) {
            JS_FreePropertyEnum(ctx, tab, plen);
            char buf[160];
            std::snprintf(buf, sizeof(buf), "%s exceeds the %u-node limit", scope,
                          static_cast<unsigned>(caps.max_nodes));
            return fail(Status::limit, buf);
        }

        kimix::vector<KeyEntry> keys;
        keys.reserve((plen < 128) ? plen : 128);
        bool ok = true;
        for (uint32_t i = 0; ok && i < plen; ++i) {
            if (atom_is_symbol(ctx, tab[i].atom)) {
                ok = fail(Status::limit, "symbol-keyed property cannot cross the sandbox boundary");
                break;
            }
            if (!tab[i].is_enumerable) {
                continue;
            }
            size_t klen = 0;
            const char *ktext = JS_AtomToCStringLen(ctx, &klen, tab[i].atom);
            if (ktext == nullptr) {
                JSValue nested = JS_GetException(ctx);
                JS_FreeValue(ctx, nested);
                if (state->alloc != nullptr && state->alloc->oom_sticky) {
                    ok = fail(Status::memory, "out of memory while reading an object key");
                } else {
                    ok = fail(Status::limit, "failed to read an object key");
                }
                break;
            }
            if (klen > caps.max_string) {
                char buf[160];
                std::snprintf(buf, sizeof(buf), "an object key of %zu bytes exceeds the %zu-byte string limit",
                              klen, caps.max_string);
                JS_FreeCString(ctx, ktext);
                ok = fail(Status::limit, buf);
                break;
            }
            const kimix::string_view kview(ktext, klen);
            if (!valid_utf8_impl(kview, nullptr)) {
                JS_FreeCString(ctx, ktext);
                ok = fail(Status::limit, "an object key is not valid UTF-8 (lone surrogate)");
                break;
            }
            if (!charge_node()) {
                JS_FreeCString(ctx, ktext);
                ok = false;
                break;
            }
            KeyEntry entry;
            entry.name.assign(ktext, klen);
            entry.index = i;
            keys.push_back(static_cast<KeyEntry &&>(entry));
            JS_FreeCString(ctx, ktext);
        }
        if (!ok) {
            JS_FreePropertyEnum(ctx, tab, plen);
            return false;
        }
        std::sort(keys.begin(), keys.end(), KeyEntryLess{});

        path.push_back(identity);
        ok = append_char('{');
        for (size_t i = 0; ok && i < keys.size(); ++i) {
            if (i > 0) {
                ok = append_char(',');
                if (!ok) {
                    break;
                }
            }
            ok = append_json_string(keys[i].name);
            if (!ok) {
                break;
            }
            ok = append_char(':');
            if (!ok) {
                break;
            }
            JSPropertyDescriptor desc;
            desc.flags = 0;
            desc.value = JS_UNDEFINED;
            desc.getter = JS_UNDEFINED;
            desc.setter = JS_UNDEFINED;
            const int r = JS_GetOwnProperty(ctx, &desc, v, tab[keys[i].index].atom);
            if (r < 0) {
                JSValue nested = JS_GetException(ctx);
                JS_FreeValue(ctx, nested);
                JS_FreeValue(ctx, desc.value);
                JS_FreeValue(ctx, desc.getter);
                JS_FreeValue(ctx, desc.setter);
                ok = fail(Status::limit, "failed to read an object property");
                break;
            }
            if (r == 0) {
                ok = fail(Status::limit, "object property disappeared during marshalling");
                break;
            }
            if ((desc.flags & JS_PROP_GETSET) != 0) {
                JS_FreeValue(ctx, desc.value);
                JS_FreeValue(ctx, desc.getter);
                JS_FreeValue(ctx, desc.setter);
                ok = fail(Status::limit, "accessor property cannot cross the sandbox boundary");
                break;
            }
            ok = serialize_value(desc.value, depth + 1);
            JS_FreeValue(ctx, desc.value);
            JS_FreeValue(ctx, desc.getter);
            JS_FreeValue(ctx, desc.setter);
        }
        if (ok) {
            ok = append_char('}');
        }
        path.pop_back();
        JS_FreePropertyEnum(ctx, tab, plen);
        return ok;
    }

    bool serialize_object(JSValueConst v, uint32_t depth) {
        if (JS_IsProxy(v)) {
            return fail(Status::limit, "Proxy object cannot cross the sandbox boundary");
        }
        if (JS_IsArray(v)) {
            return serialize_array(v, depth);
        }
        if (JS_IsDate(v)) {
            return fail(Status::limit, "Date object cannot cross the sandbox boundary");
        }
        if (JS_IsMap(v)) {
            return fail(Status::limit, "Map object cannot cross the sandbox boundary");
        }
        if (JS_IsSet(v)) {
            return fail(Status::limit, "Set object cannot cross the sandbox boundary");
        }
        if (JS_IsRegExp(v)) {
            return fail(Status::limit, "RegExp object cannot cross the sandbox boundary");
        }
        if (JS_IsError(v)) {
            return fail(Status::limit, "Error object cannot cross the sandbox boundary");
        }
        if (JS_IsPromise(v)) {
            return fail(Status::limit, "Promise object cannot cross the sandbox boundary");
        }
        if (JS_IsArrayBuffer(v)) {
            return fail(Status::limit, "ArrayBuffer cannot cross the sandbox boundary");
        }
        if (JS_GetTypedArrayType(v) >= 0 || JS_IsDataView(v)) {
            return fail(Status::limit, "TypedArray cannot cross the sandbox boundary");
        }
        if (JS_IsWeakMap(v) || JS_IsWeakSet(v) || JS_IsWeakRef(v)) {
            return fail(Status::limit, "weak collection cannot cross the sandbox boundary");
        }
        if (JS_GetClassID(v) != state->env.object_class_id) {
            return fail(Status::limit, "non-plain object cannot cross the sandbox boundary");
        }
        JSValue proto = JS_GetPrototype(ctx, v);
        if (JS_IsException(proto)) {
            JSValue nested = JS_GetException(ctx);
            JS_FreeValue(ctx, nested);
            return fail(Status::limit, "failed to read an object prototype");
        }
        const bool proto_ok =
            JS_IsNull(proto) || JS_IsStrictEqual(ctx, proto, state->env.object_proto);
        JS_FreeValue(ctx, proto);
        if (!proto_ok) {
            return fail(Status::limit, "object with a non-standard prototype cannot cross the sandbox boundary");
        }
        return serialize_plain_object(v, depth);
    }

    bool serialize_value_root(JSValueConst v) {
        path.reserve(static_cast<size_t>(depth_cap) + 2);
        return serialize_value(v, 0);
    }
};

bool JsSerializer::serialize_value(JSValueConst v, uint32_t depth) {
    if (failed) {
        return false;
    }
    if (!charge_node()) {
        return false;
    }
    if (JS_IsNull(v)) {
        return append_view("null");
    }
    if (JS_IsBool(v)) {
        return append_view((JS_ToBool(ctx, v) != 0) ? "true" : "false");
    }
    if (JS_IsNumber(v)) {
        return serialize_number(v);
    }
    if (JS_IsString(v)) {
        kimix::string bytes;
        if (!read_js_string(v, bytes)) {
            return false;
        }
        return append_json_string(bytes);
    }
    if (JS_IsUndefined(v)) {
        return fail(Status::limit, "undefined cannot cross the sandbox boundary");
    }
    if (JS_IsFunction(ctx, v)) {
        return fail(Status::limit, "function cannot cross the sandbox boundary");
    }
    if (JS_IsSymbol(v)) {
        return fail(Status::limit, "symbol cannot cross the sandbox boundary");
    }
    if (JS_IsBigInt(v)) {
        return fail(Status::limit, "BigInt cannot cross the sandbox boundary");
    }
    if (!JS_IsObject(v)) {
        return fail(Status::limit, "value cannot cross the sandbox boundary");
    }
    return serialize_object(v, depth);
}

/* ---- host -> JS strict JSON builder ----------------------------------- */

JSValue build_js_value(JSContext *ctx, yyjson_val *val) {
    switch (yyjson_get_type(val)) {
    case YYJSON_TYPE_NULL:
        return JS_NULL;
    case YYJSON_TYPE_BOOL:
        return JS_NewBool(ctx, yyjson_get_bool(val) ? true : false);
    case YYJSON_TYPE_NUM:
        if (yyjson_is_uint(val)) {
            const uint64_t u = yyjson_get_uint(val);
            if (u <= static_cast<uint64_t>(INT64_MAX)) {
                return JS_NewInt64(ctx, static_cast<int64_t>(u));
            }
            return JS_NewFloat64(ctx, static_cast<double>(u));
        }
        if (yyjson_is_sint(val)) {
            return JS_NewInt64(ctx, yyjson_get_sint(val));
        }
        return JS_NewFloat64(ctx, yyjson_get_real(val));
    case YYJSON_TYPE_STR:
        return JS_NewStringLen(ctx, yyjson_get_str(val), yyjson_get_len(val));
    case YYJSON_TYPE_ARR: {
        JSValue arr = JS_NewArray(ctx);
        if (JS_IsException(arr)) {
            return JS_EXCEPTION;
        }
        yyjson_arr_iter iter = yyjson_arr_iter_with(val);
        yyjson_val *child = nullptr;
        uint32_t idx = 0;
        while ((child = yyjson_arr_iter_next(&iter)) != nullptr) {
            JSValue jchild = build_js_value(ctx, child);
            if (JS_IsException(jchild)) {
                JS_FreeValue(ctx, arr);
                return JS_EXCEPTION;
            }
            if (JS_DefinePropertyValueUint32(ctx, arr, idx, jchild, JS_PROP_C_W_E) < 0) {
                JS_FreeValue(ctx, arr);
                return JS_EXCEPTION;
            }
            ++idx;
        }
        return arr;
    }
    case YYJSON_TYPE_OBJ: {
        JSValue obj = JS_NewObject(ctx);
        if (JS_IsException(obj)) {
            return JS_EXCEPTION;
        }
        yyjson_obj_iter iter = yyjson_obj_iter_with(val);
        yyjson_val *key = nullptr;
        while ((key = yyjson_obj_iter_next(&iter)) != nullptr) {
            yyjson_val *child = yyjson_obj_iter_get_val(key);
            if (child == nullptr) {
                JS_FreeValue(ctx, obj);
                return JS_EXCEPTION;
            }
            JSAtom atom = JS_NewAtomLen(ctx, yyjson_get_str(key), yyjson_get_len(key));
            if (atom == JS_ATOM_NULL) {
                JS_FreeValue(ctx, obj);
                return JS_EXCEPTION;
            }
            JSValue jchild = build_js_value(ctx, child);
            if (JS_IsException(jchild)) {
                JS_FreeAtom(ctx, atom);
                JS_FreeValue(ctx, obj);
                return JS_EXCEPTION;
            }
            const int r = JS_DefinePropertyValue(ctx, obj, atom, jchild, JS_PROP_C_W_E);
            JS_FreeAtom(ctx, atom);
            if (r < 0) {
                JS_FreeValue(ctx, obj);
                return JS_EXCEPTION;
            }
        }
        return obj;
    }
    case YYJSON_TYPE_NONE:
    default:
        return JS_EXCEPTION;
    }
}

} // namespace src_qjs_qjs_value
using namespace src_qjs_qjs_value;

bool is_valid_utf8(kimix::string_view text, size_t *bad_offset) noexcept {
    return valid_utf8_impl(text, bad_offset);
}

bool validate_strict_json(kimix::string_view text, const JsonCaps &caps,
                          kimix::string *detail) noexcept {
    yyjson_doc *raw = nullptr;
    JsonWalk walk;
    if (!open_and_validate(text, caps, detail, &raw, &walk)) {
        return false;
    }
    JsonDocPtr owner(raw, &yyjson_doc_free);
    return true;
}

bool canonicalize_json(kimix::string_view text, const JsonCaps &caps, kimix::string &out,
                       kimix::string *detail) noexcept {
    out.clear();
    if (detail != nullptr) {
        detail->clear();
    }
    yyjson_doc *raw = nullptr;
    JsonWalk walk;
    if (!open_and_validate(text, caps, detail, &raw, &walk)) {
        return false;
    }
    JsonDocPtr doc(raw, &yyjson_doc_free);
    yyjson_mut_doc *mdoc = yyjson_mut_doc_new(&kQjsYyAlc);
    if (mdoc == nullptr) {
        set_detail(detail, "could not allocate the canonical JSON document");
        return false;
    }
    JsonMutDocPtr mowner(mdoc, &yyjson_mut_doc_free);
    yyjson_mut_val *root = clone_json_val(mdoc, yyjson_doc_get_root(raw));
    if (root == nullptr) {
        set_detail(detail, "could not build the canonical JSON document");
        return false;
    }
    yyjson_mut_doc_set_root(mdoc, root);
    return write_canonical_bounded(mdoc, caps.max_bytes, out, detail);
}

bool value_to_canonical_json(const Value &value, kimix::string &out,
                             kimix::string *detail) noexcept {
    out.clear();
    if (detail != nullptr) {
        detail->clear();
    }
    switch (value.kind) {
    case Value::Kind::null:
        out.assign("null");
        return true;
    case Value::Kind::boolean:
        out.assign(value.b ? "true" : "false");
        return true;
    case Value::Kind::number: {
        if (!std::isfinite(value.d)) {
            set_detail(detail, "a non-finite number cannot become JSON");
            return false;
        }
        double d = (value.d == 0.0) ? 0.0 : value.d;
        return format_json_number(d, out, detail);
    }
    case Value::Kind::string: {
        if (!valid_utf8_impl(value.s, nullptr)) {
            set_detail(detail, "the string is not valid UTF-8");
            return false;
        }
        out.push_back('"');
        for (size_t i = 0; i < value.s.size(); ++i) {
            const unsigned char c = static_cast<unsigned char>(value.s[i]);
            switch (c) {
            case '"': out.append("\\\""); break;
            case '\\': out.append("\\\\"); break;
            case '\b': out.append("\\b"); break;
            case '\f': out.append("\\f"); break;
            case '\n': out.append("\\n"); break;
            case '\r': out.append("\\r"); break;
            case '\t': out.append("\\t"); break;
            default:
                if (c < 0x20u) {
                    char esc[8];
                    const int n = std::snprintf(esc, sizeof(esc), "\\u%04x", static_cast<unsigned>(c));
                    if (n > 0) {
                        out.append(esc, static_cast<size_t>(n));
                    }
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
            }
        }
        out.push_back('"');
        return true;
    }
    case Value::Kind::json: {
        JsonCaps caps;
        const size_t len = value.s.size();
        caps.max_bytes = (len < 64) ? (len * 2 + 256) : (len * 2);
        caps.max_string = (len < 64) ? (len + 256) : len;
        caps.max_depth = kQjsJsonDepthLimit;
        caps.max_nodes = 1000000;
        return canonicalize_json(value.s, caps, out, detail);
    }
    }
    set_detail(detail, "unknown value kind");
    return false;
}

bool estimate_json_build_bytes(kimix::string_view json, const JsonCaps &caps, size_t *out_bytes,
                               kimix::string *detail) noexcept {
    yyjson_doc *raw = nullptr;
    JsonWalk walk;
    if (!open_and_validate(json, caps, detail, &raw, &walk)) {
        return false;
    }
    JsonDocPtr owner(raw, &yyjson_doc_free);
    if (out_bytes != nullptr) {
        *out_bytes = walk.build_bytes;
    }
    return true;
}

bool js_value_to_boundary(JSContext *ctx, JSValueConst value, RunState &state, Value &out) {
    out.clear();
    if (JS_IsNull(value)) {
        out.kind = Value::Kind::null;
        return true;
    }
    if (JS_IsBool(value)) {
        out.kind = Value::Kind::boolean;
        out.b = (JS_ToBool(ctx, value) != 0);
        return true;
    }
    if (JS_IsNumber(value)) {
        double d = 0.0;
        if (JS_ToFloat64(ctx, &d, value) < 0) {
            JSValue nested = JS_GetException(ctx);
            JS_FreeValue(ctx, nested);
            sticky_set(state.sticky, Status::limit, "failed to read a number result");
            return false;
        }
        if (!std::isfinite(d)) {
            sticky_set(state.sticky, Status::limit, "non-finite number cannot cross the sandbox boundary");
            return false;
        }
        out.kind = Value::Kind::number;
        out.d = (d == 0.0) ? 0.0 : d;
        return true;
    }
    if (JS_IsString(value)) {
        size_t len = 0;
        const char *text = JS_ToCStringLen(ctx, &len, value);
        if (text == nullptr) {
            JSValue nested = JS_GetException(ctx);
            JS_FreeValue(ctx, nested);
            if (state.alloc != nullptr && state.alloc->oom_sticky) {
                sticky_set(state.sticky, Status::memory, "out of memory while reading a string result");
            } else {
                sticky_set(state.sticky, Status::limit, "failed to read a string result");
            }
            return false;
        }
        const kimix::string_view view(text, len);
        bool ok = true;
        if (len > state.limits->max_string_bytes) {
            char buf[160];
            std::snprintf(buf, sizeof(buf), "a string of %zu bytes exceeds the %zu-byte string limit", len,
                          state.limits->max_string_bytes);
            sticky_set(state.sticky, Status::limit, buf);
            ok = false;
        } else if (len > state.limits->max_result_bytes) {
            char buf[160];
            std::snprintf(buf, sizeof(buf), "result of %zu bytes exceeds the %zu-byte result limit", len,
                          state.limits->max_result_bytes);
            sticky_set(state.sticky, Status::limit, buf);
            ok = false;
        } else if (!valid_utf8_impl(view, nullptr)) {
            sticky_set(state.sticky, Status::limit, "a string is not valid UTF-8 (lone surrogate)");
            ok = false;
        }
        if (ok) {
            out.kind = Value::Kind::string;
            out.s.assign(text, len);
        }
        JS_FreeCString(ctx, text);
        return ok;
    }
    if (JS_IsUndefined(value)) {
        sticky_set(state.sticky, Status::limit, "undefined cannot cross the sandbox boundary");
        return false;
    }
    if (JS_IsFunction(ctx, value)) {
        sticky_set(state.sticky, Status::limit, "function cannot cross the sandbox boundary");
        return false;
    }
    if (JS_IsSymbol(value)) {
        sticky_set(state.sticky, Status::limit, "symbol cannot cross the sandbox boundary");
        return false;
    }
    if (JS_IsBigInt(value)) {
        sticky_set(state.sticky, Status::limit, "BigInt cannot cross the sandbox boundary");
        return false;
    }
    if (!JS_IsObject(value)) {
        sticky_set(state.sticky, Status::limit, "value cannot cross the sandbox boundary");
        return false;
    }

    JsSerializer serializer;
    serializer.ctx = ctx;
    serializer.state = &state;
    serializer.caps = json_caps_from_limits(*state.limits);
    serializer.depth_cap =
        (serializer.caps.max_depth > kQjsJsonDepthLimit) ? kQjsJsonDepthLimit : serializer.caps.max_depth;
    serializer.out.clear();
    if (!serializer.serialize_value_root(value) || serializer.failed) {
        if (!state.sticky.is_set()) {
            sticky_set(state.sticky, Status::limit, "result cannot cross the sandbox boundary");
        }
        out.clear();
        return false;
    }
    out.kind = Value::Kind::json;
    out.s.assign(serializer.out.data(), serializer.out.size());
    return true;
}

bool js_value_to_json_capped(JSContext *ctx, JSValueConst value, RunState &state, const JsonCaps &caps,
                             const char *scope, const char *byte_limit_detail, kimix::string &out) {
    out.clear();
    JsSerializer serializer;
    serializer.ctx = ctx;
    serializer.state = &state;
    serializer.caps = caps;
    serializer.depth_cap = (caps.max_depth > kQjsJsonDepthLimit) ? kQjsJsonDepthLimit : caps.max_depth;
    serializer.scope = (scope != nullptr) ? scope : "result";
    serializer.byte_limit_detail = byte_limit_detail;
    if (!serializer.serialize_value_root(value) || serializer.failed) {
        if (!state.sticky.is_set()) {
            sticky_set(state.sticky, Status::limit, "value cannot cross the sandbox boundary");
        }
        out.clear();
        return false;
    }
    out.assign(serializer.out.data(), serializer.out.size());
    return true;
}

bool json_to_js_value(JSContext *ctx, kimix::string_view json, const JsonCaps &caps, RunState &state,
                      JSValue *out) {
    if (out != nullptr) {
        *out = JS_UNDEFINED;
    }
    yyjson_doc *raw = nullptr;
    JsonWalk walk;
    kimix::string detail;
    if (!open_and_validate(json, caps, &detail, &raw, &walk)) {
        sticky_set(state.sticky, Status::limit,
                   detail.empty() ? kimix::string_view("invalid JSON text") : kimix::string_view(detail));
        return false;
    }
    JsonDocPtr owner(raw, &yyjson_doc_free);
    const size_t need = walk.build_bytes + 4096;
    if (state.alloc != nullptr) {
        const size_t limit = state.alloc->limit;
        const size_t live = state.alloc->live;
        if (need > limit || live > limit || need > limit - live) {
            char buf[192];
            std::snprintf(buf, sizeof(buf),
                          "the JSON value needs about %zu bytes of JS memory (used %zu of %zu)", need, live,
                          limit);
            sticky_set(state.sticky, Status::memory, buf);
            return false;
        }
    }
    JSValue built = build_js_value(ctx, yyjson_doc_get_root(raw));
    if (JS_IsException(built)) {
        JSValue nested = JS_GetException(ctx);
        JS_FreeValue(ctx, nested);
        if (state.alloc != nullptr && state.alloc->oom_sticky) {
            sticky_set(state.sticky, Status::memory, "out of memory while building a JSON value");
        } else if (!state.sticky.is_set()) {
            sticky_set(state.sticky, Status::internal, "failed to build the JSON value");
        }
        return false;
    }
    if (state.alloc != nullptr && state.alloc->oom_sticky) {
        JS_FreeValue(ctx, built);
        sticky_set(state.sticky, Status::memory, "out of memory while building a JSON value");
        return false;
    }
    if (out != nullptr) {
        *out = built;
    } else {
        JS_FreeValue(ctx, built);
    }
    return true;
}

} // namespace kimix::qjs::detail
