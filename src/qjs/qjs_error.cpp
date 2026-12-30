/*
 * qjs_error.cpp -- unified message formatting, sticky violations and bounded
 * exception extraction (see qjs_error.h).
 *
 * None of the extraction paths here call a guest-modifiable toString or a
 * guest getter: strings are read with JS_ToCStringLen (a no-op conversion when
 * the value already is a JS string), Error fields are read through
 * JS_GetOwnProperty descriptors without invoking accessors, and the stack is
 * obtained through the captured native Error.prototype.stack getter.  Every
 * copy is bounded (kMaxDetailBytes / kMaxStackFrames).
 */
#include <cstdio>
#include <cstring>

#include <qjs/qjs_error.h>

namespace kimix::qjs::detail {

namespace src_qjs_qjs_error {

bool is_digit(char c) noexcept {
    return c >= '0' && c <= '9';
}

/* Decode one strict UTF-8 scalar value starting at data[i].  Returns the
 * sequence length (1..4) when valid, 0 when invalid/overlong/surrogate/out of
 * range or when it would not fit in [i, len). */
size_t utf8_sequence_len(const char *data, size_t len, size_t i) noexcept {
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

/* Append `len` bytes of `data` to `out`, replacing invalid UTF-8 bytes with
 * '?' and stopping at `cap` bytes total in `out`. */
void append_sanitized(kimix::string &out, const char *data, size_t len, size_t cap) {
    size_t i = 0;
    while (i < len && out.size() < cap) {
        const size_t n = utf8_sequence_len(data, len, i);
        if (n == 0) {
            out.push_back('?');
            ++i;
            continue;
        }
        size_t take = n;
        if (out.size() + take > cap) {
            take = cap - out.size();
        }
        out.append(data + i, take);
        i += n;
        if (take < n) {
            break;
        }
    }
}

/* Read a JS string value's bytes into `out` with sanitization, optionally
 * bounded.  `out` is cleared first.  Returns false when the value is not a
 * string or the read failed (a pending exception is cleared). */
bool read_js_string(JSContext *ctx, JSValueConst value, kimix::string &out, size_t byte_cap,
                    bool sanitize) {
    out.clear();
    if (!JS_IsString(value)) {
        return false;
    }
    size_t len = 0;
    const char *text = JS_ToCStringLen(ctx, &len, value);
    if (text == nullptr) {
        JSValue nested = JS_GetException(ctx);
        JS_FreeValue(ctx, nested);
        return false;
    }
    if (sanitize) {
        append_sanitized(out, text, len, byte_cap);
    } else {
        const size_t n = (len < byte_cap) ? len : byte_cap;
        out.assign(text, n);
    }
    JS_FreeCString(ctx, text);
    return true;
}

/* Look up an OWN property named `name` on `obj` without invoking an accessor.
 * Fills `value` with a duplicated JSValue on a data hit; `accessor` reports a
 * getter/setter descriptor. */
bool read_own_property(JSContext *ctx, JSValueConst obj, const char *name, JSValue *value,
                       bool *accessor) {
    if (value != nullptr) {
        *value = JS_UNDEFINED;
    }
    if (accessor != nullptr) {
        *accessor = false;
    }
    JSAtom atom = JS_NewAtom(ctx, name);
    if (atom == JS_ATOM_NULL) {
        JSValue nested = JS_GetException(ctx);
        JS_FreeValue(ctx, nested);
        return false;
    }
    JSPropertyDescriptor desc;
    desc.flags = 0;
    desc.value = JS_UNDEFINED;
    desc.getter = JS_UNDEFINED;
    desc.setter = JS_UNDEFINED;
    const int r = JS_GetOwnProperty(ctx, &desc, obj, atom);
    JS_FreeAtom(ctx, atom);
    if (r < 0) {
        JSValue nested = JS_GetException(ctx);
        JS_FreeValue(ctx, nested);
        return false;
    }
    if (r == 0) {
        return false;
    }
    const bool is_accessor = (desc.flags & JS_PROP_GETSET) != 0;
    bool hit = false;
    if (!is_accessor) {
        if (value != nullptr) {
            *value = desc.value; /* transfer ownership */
            desc.value = JS_UNDEFINED;
        }
        hit = true;
    }
    if (accessor != nullptr) {
        *accessor = is_accessor;
    }
    JS_FreeValue(ctx, desc.value);
    JS_FreeValue(ctx, desc.getter);
    JS_FreeValue(ctx, desc.setter);
    return hit;
}

/* Find a string own data property `name` on the prototype chain of `error_obj`
 * (stopping at proxies, never invoking traps). */
bool walk_proto_string(JSContext *ctx, JSValueConst error_obj, const char *name, kimix::string &out) {
    JSValue cur = JS_DupValue(ctx, error_obj);
    bool found = false;
    for (int depth = 0; depth < 8 && !found; ++depth) {
        if (!JS_IsObject(cur) || JS_IsProxy(cur)) {
            break;
        }
        JSValue value = JS_UNDEFINED;
        if (read_own_property(ctx, cur, name, &value, nullptr)) {
            if (JS_IsString(value)) {
                found = read_js_string(ctx, value, out, kMaxMessageBytes, true);
            }
            JS_FreeValue(ctx, value);
            if (found) {
                break;
            }
        }
        JSValue proto = JS_GetPrototype(ctx, cur);
        JS_FreeValue(ctx, cur);
        cur = JS_UNDEFINED;
        if (JS_IsException(proto)) {
            JSValue nested = JS_GetException(ctx);
            JS_FreeValue(ctx, nested);
            break;
        }
        if (!JS_IsObject(proto)) {
            JS_FreeValue(ctx, proto);
            break;
        }
        cur = proto;
    }
    JS_FreeValue(ctx, cur);
    return found;
}

/* Parse the 1-based line number out of a QuickJS backtrace string: the first
 * frame line like "    at f (script.js:2:5)" or "    at script.js:2:5". */
uint32_t parse_line_from_stack(kimix::string_view stack) noexcept {
    size_t pos = 0;
    while (pos < stack.size()) {
        size_t end = pos;
        while (end < stack.size() && stack[end] != '\n') {
            ++end;
        }
        /* find "at " within this line */
        size_t at = kimix::string_view::npos;
        for (size_t i = pos; i + 2 < end; ++i) {
            if (stack[i] == 'a' && stack[i + 1] == 't' && stack[i + 2] == ' ') {
                at = i + 3;
                break;
            }
        }
        if (at != kimix::string_view::npos) {
            for (size_t i = at; i + 3 < end; ++i) {
                if (stack[i] != ':' || !is_digit(stack[i + 1])) {
                    continue;
                }
                size_t j = i + 1;
                uint64_t value = 0;
                while (j < end && is_digit(stack[j])) {
                    if (value <= 100000000ull) {
                        value = value * 10 + static_cast<uint64_t>(stack[j] - '0');
                    }
                    ++j;
                }
                if (j + 1 < end && stack[j] == ':' && is_digit(stack[j + 1])) {
                    return (value > 0 && value <= 0x7FFFFFFFull) ? static_cast<uint32_t>(value) : 0;
                }
            }
        }
        pos = (end < stack.size()) ? (end + 1) : end;
    }
    return 0;
}

/* Append the first kMaxStackFrames lines of `stack` to `detail`, bounded by
 * both kMaxStackBytes and kMaxDetailBytes. */
void append_bounded_stack(kimix::string &detail, const kimix::string &stack) {
    if (stack.empty() || detail.size() >= kMaxDetailBytes) {
        return;
    }
    size_t stack_written = 0;
    uint32_t frames = 0;
    size_t pos = 0;
    bool truncated = false;
    while (pos < stack.size()) {
        size_t end = pos;
        while (end < stack.size() && stack[end] != '\n') {
            ++end;
        }
        if (end > pos) {
            if (frames >= kMaxStackFrames) {
                truncated = true;
                break;
            }
            if (detail.size() + 2 > kMaxDetailBytes || stack_written >= kMaxStackBytes) {
                truncated = true;
                break;
            }
            detail.push_back('\n');
            const size_t room_detail = kMaxDetailBytes - detail.size();
            const size_t room_stack = kMaxStackBytes - stack_written;
            const size_t room = (room_detail < room_stack) ? room_detail : room_stack;
            const size_t before = detail.size();
            const size_t len = end - pos;
            append_sanitized(detail, stack.data() + pos, len, before + room);
            const size_t wrote = detail.size() - before;
            stack_written += wrote;
            if (wrote < len) {
                truncated = true;
                break;
            }
            ++frames;
        }
        pos = (end < stack.size()) ? (end + 1) : end;
    }
    if (truncated && detail.size() + 24 <= kMaxDetailBytes) {
        detail.append("\n    ...(truncated)");
    }
}

} // namespace src_qjs_qjs_error
using namespace src_qjs_qjs_error;

ViolationKind violation_kind_for(Status status) noexcept {
    switch (status) {
    case Status::cancelled: return ViolationKind::cancelled;
    case Status::timeout: return ViolationKind::timeout;
    case Status::memory: return ViolationKind::memory;
    case Status::limit: return ViolationKind::limit;
    case Status::internal: return ViolationKind::internal;
    default: return ViolationKind::none;
    }
}

void sticky_set(StickyState &state, Status status, kimix::string_view detail, uint32_t line) {
    if (state.set || status == Status::ok) {
        return;
    }
    state.set = true;
    state.status = status;
    state.kind = violation_kind_for(status);
    state.detail.assign(detail.data(), detail.size());
    state.line = (line == 0) ? 1 : line;
}

void sticky_set_if_unset(StickyState &state, Status status, kimix::string_view detail, uint32_t line) {
    sticky_set(state, status, detail, line);
}

kimix::string sanitize_chunk_name(kimix::string_view chunk_name) {
    kimix::string_view view = chunk_name;
    /* Drop anything up to the last path separator or colon so an absolute host
     * path never reaches a message or a stack frame. */
    size_t start = 0;
    for (size_t i = 0; i < view.size(); ++i) {
        const char c = view[i];
        if (c == '/' || c == '\\' || c == ':') {
            start = i + 1;
        }
    }
    view = view.substr(start);
    kimix::string out;
    const size_t cap = 80;
    for (size_t i = 0; i < view.size() && out.size() < cap; ++i) {
        unsigned char c = static_cast<unsigned char>(view[i]);
        if (c < 0x20 || c == 0x7F) {
            c = '_';
        }
        out.push_back(static_cast<char>(c));
    }
    if (out.empty()) {
        out.assign("script.js");
    }
    return out;
}

kimix::string compose_message(kimix::string_view chunk, uint32_t line, Status status,
                              kimix::string_view detail) {
    const kimix::string_view prefix = prefix_for(status);
    char head[64];
    const uint32_t line_no = (line == 0) ? 1 : line;
    const int n = std::snprintf(head, sizeof(head), ":%u: ", static_cast<unsigned>(line_no));
    kimix::string out;
    out.reserve(chunk.size() + static_cast<size_t>(n > 0 ? n : 0) + prefix.size() + detail.size());
    out.append(chunk.data(), chunk.size());
    if (n > 0) {
        out.append(head, static_cast<size_t>(n));
    }
    out.append(prefix.data(), prefix.size());
    out.append(detail.data(), detail.size());
    return out;
}

void read_js_exception(JSContext *ctx, JSValueConst exc, JSValueConst error_stack_getter,
                       JsExceptionInfo &out) {
    out.detail.clear();
    out.line = 0;

    /* Primitive string: copy directly (no conversion, no guest code). */
    if (JS_IsString(exc)) {
        read_js_string(ctx, exc, out.detail, kMaxDetailBytes, true);
        return;
    }

    if (!JS_IsError(exc)) {
        /* Never call toString on arbitrary objects/functions/symbols. */
        if (JS_IsUndefined(exc)) {
            out.detail.assign("uncaught exception: undefined");
        } else if (JS_IsNull(exc)) {
            out.detail.assign("uncaught exception: null");
        } else if (JS_IsBool(exc)) {
            out.detail.assign("uncaught exception: boolean");
        } else if (JS_IsNumber(exc)) {
            out.detail.assign("uncaught exception: number");
        } else if (JS_IsSymbol(exc)) {
            out.detail.assign("uncaught exception: symbol");
        } else if (JS_IsBigInt(exc)) {
            out.detail.assign("uncaught exception: bigint");
        } else if (JS_IsFunction(ctx, exc)) {
            out.detail.assign("uncaught exception: function");
        } else {
            out.detail.assign("uncaught exception: object");
        }
        return;
    }

    kimix::string name;
    bool have_name = false;
    {
        JSValue value = JS_UNDEFINED;
        if (read_own_property(ctx, exc, "name", &value, nullptr)) {
            if (JS_IsString(value)) {
                have_name = read_js_string(ctx, value, name, kMaxMessageBytes, true);
            }
            JS_FreeValue(ctx, value);
        }
    }
    if (!have_name) {
        have_name = walk_proto_string(ctx, exc, "name", name);
    }
    if (!have_name || name.empty()) {
        name.assign("Error");
    }

    kimix::string message;
    {
        JSValue value = JS_UNDEFINED;
        if (read_own_property(ctx, exc, "message", &value, nullptr)) {
            if (JS_IsString(value)) {
                read_js_string(ctx, value, message, kMaxMessageBytes, true);
            }
            JS_FreeValue(ctx, value);
        }
    }

    /* Compose "<name>: <message>" bounded to kMaxMessageBytes. */
    kimix::string head;
    append_sanitized(head, name.data(), name.size(), kMaxMessageBytes);
    if (!message.empty()) {
        if (head.size() + 2 < kMaxMessageBytes) {
            head.append(": ");
            const size_t room = kMaxMessageBytes - head.size();
            append_sanitized(head, message.data(), message.size(), head.size() + room);
        }
    }
    out.detail = static_cast<kimix::string &&>(head);

    /* Stack: own data property first; otherwise the captured native getter. */
    kimix::string stack;
    bool have_stack = false;
    {
        JSValue value = JS_UNDEFINED;
        if (read_own_property(ctx, exc, "stack", &value, nullptr)) {
            if (JS_IsString(value)) {
                have_stack = read_js_string(ctx, value, stack, kMaxDetailBytes, true);
            }
            JS_FreeValue(ctx, value);
        }
    }
    if (!have_stack && JS_IsFunction(ctx, error_stack_getter)) {
        JSValue stack_val = JS_Call(ctx, error_stack_getter, exc, 0, nullptr);
        if (JS_IsException(stack_val)) {
            JSValue nested = JS_GetException(ctx);
            JS_FreeValue(ctx, nested);
        } else {
            if (JS_IsString(stack_val)) {
                have_stack = read_js_string(ctx, stack_val, stack, kMaxDetailBytes, true);
            }
            JS_FreeValue(ctx, stack_val);
        }
    }
    if (have_stack && !stack.empty()) {
        out.line = parse_line_from_stack(stack);
        append_bounded_stack(out.detail, stack);
    }
}

bool js_exception_is_oom(JSContext *ctx, JSValueConst exc) {
    if (!JS_IsError(exc)) {
        return false;
    }
    JSValue value = JS_UNDEFINED;
    bool is_oom = false;
    if (read_own_property(ctx, exc, "message", &value, nullptr)) {
        if (JS_IsString(value)) {
            size_t len = 0;
            const char *text = JS_ToCStringLen(ctx, &len, value);
            if (text != nullptr) {
                is_oom = (len == 13 && std::memcmp(text, "out of memory", 13) == 0);
                JS_FreeCString(ctx, text);
            }
        }
        JS_FreeValue(ctx, value);
    }
    if (JS_HasException(ctx)) {
        JSValue nested = JS_GetException(ctx);
        JS_FreeValue(ctx, nested);
    }
    return is_oom;
}

} // namespace kimix::qjs::detail
