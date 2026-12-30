/*
 * qjs_host.cpp -- the host tool surface of the QuickJS sandbox (see qjs_host.h).
 *
 * The installed `tools.*` tree is built once per run from the bound ToolSpecs
 * sorted by name.  Every namespace object is a null-prototype object frozen
 * with JS_FreezeObject; every leaf is a C function carrying its tool index as
 * JS_NewCFunctionData2 magic + data[0].  The root `tools` global property is
 * enumerable, non-writable and non-configurable.
 *
 * The leaf trampoline performs the whole call contract in one place:
 *   1. sticky violation already latched -> uncatchable InternalError;
 *   2. max_host_calls / max_in_flight_host_calls budgets -> sticky LIMIT;
 *   3. argument contract: zero args = "{}", one plain object argument marshalled
 *      to canonical JSON under max_host_arg_bytes; extra positional arguments
 *      or a non-plain-object argument reject the Promise with a catchable
 *      ToolError("INVALID_ARGS", ...); an illegal boundary value inside the
 *      object latches sticky LIMIT;
 *   4. create the Promise capability, record it in `pending` under a fresh
 *      monotonically increasing id, count the call and submit the HostCall.
 *
 * host_apply_reply runs on the QuickJS thread only: it removes the pending
 * entry by id (unknown/late/duplicate ids are ignored), builds the JS value
 * from strict JSON or a sanitized ToolError, and calls resolve/reject.  All
 * JSValues owned by the bridge are released by host_release before
 * JS_FreeContext.
 */
#include <qjs/qjs_host.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <core/clock.h>

#include <qjs/qjs_error.h>
#include <qjs/qjs_value_js.h>

namespace kimix::qjs::detail {

namespace src_qjs_qjs_host {

/* ------------------------------------------------------------------ helpers */

/* Decode one strict UTF-8 scalar value starting at data[i].  Returns the
 * sequence length (1..4) or 0 when invalid. */
static size_t host_utf8_sequence_len(const char *data, size_t len, size_t i) noexcept {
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

/* Sanitize host-provided error text: invalid UTF-8 bytes become '?', C0
 * control bytes (except tab/LF/CR) become ' ', and the result is capped. */
static kimix::string sanitize_host_text(kimix::string_view input, size_t cap) {
    kimix::string out;
    const size_t reserve = (input.size() < cap) ? input.size() : cap;
    out.reserve(reserve);
    size_t i = 0;
    while (i < input.size() && out.size() < cap) {
        const unsigned char c = static_cast<unsigned char>(input[i]);
        if (c < 0x80) {
            char ch = input[i];
            if (c == 0 || (c < 0x20 && c != '\t' && c != '\n' && c != '\r')) {
                ch = ' ';
            }
            out.push_back(ch);
            ++i;
            continue;
        }
        const size_t n = host_utf8_sequence_len(input.data(), input.size(), i);
        if (n == 0) {
            out.push_back('?');
            ++i;
            continue;
        }
        if (out.size() + n > cap) {
            break;
        }
        out.append(input.data() + i, n);
        i += n;
    }
    return out;
}

static void host_clear_exception(JSContext *ctx) noexcept {
    JSValue nested = JS_GetException(ctx);
    JS_FreeValue(ctx, nested);
}

static bool host_fail(kimix::string &error_detail, const char *text) {
    error_detail.assign(text);
    return false;
}

/* Turn a JS exception into a pending one with no extra state (used only on
 * the uncatchable sticky-abort path). */
static JSValue host_throw_sticky(JSContext *ctx, const char *message) {
    return JS_ThrowInternalError(ctx, "%s", message);
}

/* Build one ToolError instance: an Error-class object whose prototype is
 * ToolError.prototype, with own `name` ("ToolError"), `code` and `message`. */
static JSValue host_make_tool_error(JSContext *ctx, const HostBridgeState &bridge,
                                    kimix::string_view code_raw, kimix::string_view message_raw) {
    const kimix::string_view code_source = code_raw.empty() ? kimix::string_view("TOOL_ERROR") : code_raw;
    const kimix::string code = sanitize_host_text(code_source, 64);
    const kimix::string message = sanitize_host_text(message_raw, kMaxMessageBytes);
    if (JS_IsUndefined(bridge.tool_error_proto) || !JS_IsObject(bridge.tool_error_proto)) {
        return JS_ThrowInternalError(ctx, "the ToolError class is not installed");
    }
    JSValue err = JS_NewError(ctx);
    if (JS_IsException(err)) {
        return JS_EXCEPTION;
    }
    if (JS_SetPrototype(ctx, err, bridge.tool_error_proto) < 0) {
        JS_FreeValue(ctx, err);
        return JS_EXCEPTION;
    }
    JSValue name_val = JS_NewString(ctx, "ToolError");
    if (JS_IsException(name_val)) {
        JS_FreeValue(ctx, err);
        return JS_EXCEPTION;
    }
    if (JS_DefinePropertyValueStr(ctx, err, "name", name_val, JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
        JS_FreeValue(ctx, err);
        return JS_EXCEPTION;
    }
    JSValue msg_val = JS_NewStringLen(ctx, message.data(), message.size());
    if (JS_IsException(msg_val)) {
        JS_FreeValue(ctx, err);
        return JS_EXCEPTION;
    }
    if (JS_DefinePropertyValueStr(ctx, err, "message", msg_val, JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
        JS_FreeValue(ctx, err);
        return JS_EXCEPTION;
    }
    JSValue code_val = JS_NewStringLen(ctx, code.data(), code.size());
    if (JS_IsException(code_val)) {
        JS_FreeValue(ctx, err);
        return JS_EXCEPTION;
    }
    if (JS_DefinePropertyValueStr(ctx, err, "code", code_val,
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE) < 0) {
        JS_FreeValue(ctx, err);
        return JS_EXCEPTION;
    }
    return err;
}

/* Create a Promise already rejected with a ToolError (business-level argument
 * contract failure: catchable by the script).  Uses JS_NewPromiseCapability so
 * no guest-tamperable Promise method is consulted. */
static JSValue host_make_rejected_promise(JSContext *ctx, const HostBridgeState &bridge,
                                          const char *code, const char *message) {
    JSValue err = host_make_tool_error(ctx, bridge, kimix::string_view(code, std::strlen(code)),
                                       kimix::string_view(message, std::strlen(message)));
    if (JS_IsException(err)) {
        return JS_EXCEPTION;
    }
    JSValue resolving[2] = {JS_UNDEFINED, JS_UNDEFINED};
    JSValue promise = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) {
        JS_FreeValue(ctx, err);
        return JS_EXCEPTION;
    }
    JSValue call_ret = JS_Call(ctx, resolving[1], JS_UNDEFINED, 1, &err);
    JS_FreeValue(ctx, resolving[0]);
    JS_FreeValue(ctx, resolving[1]);
    JS_FreeValue(ctx, err);
    if (JS_IsException(call_ret)) {
        JS_FreeValue(ctx, promise);
        return JS_EXCEPTION;
    }
    JS_FreeValue(ctx, call_ret);
    return promise;
}

/* Root tool argument contract: a plain object (own class id of JS_CLASS_OBJECT
 * with Object.prototype or null as prototype, not an array/proxy/builtin). */
static bool host_is_plain_object(JSContext *ctx, const RunState &state, JSValueConst value) {
    if (!JS_IsObject(value) || JS_IsArray(value) || JS_IsProxy(value)) {
        return false;
    }
    if (JS_GetClassID(value) != state.env.object_class_id) {
        return false;
    }
    JSValue proto = JS_GetPrototype(ctx, value);
    if (JS_IsException(proto)) {
        host_clear_exception(ctx);
        return false;
    }
    const bool ok = JS_IsNull(proto) || JS_IsStrictEqual(ctx, proto, state.env.object_proto);
    JS_FreeValue(ctx, proto);
    return ok;
}

/* ---- ToolError constructor (new ToolError(message, code)) --------------- */

static JSValue host_tool_error_ctor(JSContext *ctx, JSValueConst new_target, int argc,
                                    JSValueConst *argv) {
    JSValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
    if (JS_IsException(proto)) {
        return JS_EXCEPTION;
    }
    JSValue err = JS_NewError(ctx);
    if (JS_IsException(err)) {
        JS_FreeValue(ctx, proto);
        return JS_EXCEPTION;
    }
    if (JS_IsObject(proto) && JS_SetPrototype(ctx, err, proto) < 0) {
        JS_FreeValue(ctx, proto);
        JS_FreeValue(ctx, err);
        return JS_EXCEPTION;
    }
    JS_FreeValue(ctx, proto);
    JSValue name_val = JS_NewString(ctx, "ToolError");
    if (JS_IsException(name_val) ||
        JS_DefinePropertyValueStr(ctx, err, "name", name_val, JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
        JS_FreeValue(ctx, err);
        return JS_EXCEPTION;
    }
    if (argc > 0 && !JS_IsUndefined(argv[0])) {
        JSValue msg = JS_ToString(ctx, argv[0]);
        if (JS_IsException(msg)) {
            JS_FreeValue(ctx, err);
            return JS_EXCEPTION;
        }
        if (JS_DefinePropertyValueStr(ctx, err, "message", msg,
                                      JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
            JS_FreeValue(ctx, err);
            return JS_EXCEPTION;
        }
    }
    JSValue code = JS_UNDEFINED;
    if (argc > 1 && !JS_IsUndefined(argv[1])) {
        code = JS_ToString(ctx, argv[1]);
        if (JS_IsException(code)) {
            JS_FreeValue(ctx, err);
            return JS_EXCEPTION;
        }
    } else {
        code = JS_NewString(ctx, "TOOL_ERROR");
        if (JS_IsException(code)) {
            JS_FreeValue(ctx, err);
            return JS_EXCEPTION;
        }
    }
    if (JS_DefinePropertyValueStr(ctx, err, "code", code,
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE) < 0) {
        JS_FreeValue(ctx, err);
        return JS_EXCEPTION;
    }
    return err;
}

/* ---- the tool function trampoline --------------------------------------- */

static JSValue host_tool_trampoline(JSContext *ctx, JSValueConst this_val, int argc,
                                    JSValueConst *argv, int magic, JSValueConst *func_data) {
    (void)this_val;
    RunState *state = static_cast<RunState *>(JS_GetContextOpaque(ctx));
    if (state == nullptr || state->host == nullptr || state->limits == nullptr) {
        return host_throw_sticky(ctx, "host tool bridge is not initialized");
    }
    HostBridgeState *bridge = state->host;
    if (state->sticky.is_set()) {
        return host_throw_sticky(ctx, "sandbox violation already latched");
    }
    if (bridge->tools == nullptr || bridge->dispatcher == nullptr || magic < 0 ||
        static_cast<size_t>(magic) >= bridge->tools->size()) {
        return host_throw_sticky(ctx, "unknown tool binding");
    }
    /* Cross-check the tool index carried in func_data[0]. */
    if (func_data != nullptr) {
        int32_t data_index = -1;
        if (JS_ToInt32(ctx, &data_index, func_data[0]) < 0) {
            host_clear_exception(ctx);
            return host_throw_sticky(ctx, "tool binding index is unreadable");
        }
        if (data_index != magic) {
            return host_throw_sticky(ctx, "tool binding index mismatch");
        }
    }
    const ToolSpec &tool = (*bridge->tools)[static_cast<size_t>(magic)];
    const Limits &limits = *state->limits;

    if (limits.max_host_calls == 0 || bridge->host_calls >= limits.max_host_calls) {
        sticky_set(state->sticky, Status::limit, "max_host_calls exceeded");
        return host_throw_sticky(ctx, "max_host_calls exceeded");
    }
    if (limits.max_in_flight_host_calls == 0 ||
        bridge->pending.size() >= static_cast<size_t>(limits.max_in_flight_host_calls)) {
        sticky_set(state->sticky, Status::limit, "max_in_flight_host_calls exceeded");
        return host_throw_sticky(ctx, "max_in_flight_host_calls exceeded");
    }

    /* ---- argument contract -------------------------------------------- */
    if (argc > 1) {
        return host_make_rejected_promise(ctx, *bridge, "INVALID_ARGS",
                                          "expected at most one object argument");
    }
    kimix::string args_json;
    if (argc == 0) {
        args_json.assign("{}", 2);
    } else {
        if (!host_is_plain_object(ctx, *state, argv[0])) {
            return host_make_rejected_promise(ctx, *bridge, "INVALID_ARGS",
                                              "tool arguments must be a plain object");
        }
        const JsonCaps caps = host_arg_caps_from_limits(limits);
        if (!js_value_to_json_capped(ctx, argv[0], *state, caps, "host argument",
                                     "host argument exceeds max_host_arg_bytes", args_json)) {
            return JS_EXCEPTION; /* sticky violation already latched */
        }
    }
    if (args_json.size() > limits.max_host_arg_bytes) {
        sticky_set(state->sticky, Status::limit, "host argument exceeds max_host_arg_bytes");
        return host_throw_sticky(ctx, "host argument exceeds max_host_arg_bytes");
    }

    /* ---- promise + pending entry -------------------------------------- */
    JSValue resolving[2] = {JS_UNDEFINED, JS_UNDEFINED};
    JSValue promise = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) {
        return JS_EXCEPTION;
    }
    const uint64_t id = (bridge->next_call_id != nullptr) ? ((*bridge->next_call_id)++) : 0;
    const uint64_t ordinal = bridge->host_calls + 1;
    PendingHostCall entry;
    entry.id = id;
    entry.ordinal = ordinal;
    entry.resolve_fn = resolving[0];
    entry.reject_fn = resolving[1];
    bridge->pending[id] = static_cast<PendingHostCall &&>(entry);
    ++bridge->host_calls;

    HostCall call;
    call.id = id;
    call.ordinal = ordinal;
    call.name = kimix::string_view(tool.name.data(), tool.name.size());
    call.args_json = kimix::string_view(args_json.data(), args_json.size());
    if (state->in_js) {
        /* Host callback time is not JS time: close the slice around submit. */
        const double before = kimix::Clock::now_ms();
        run_end_js_slice(*state, before);
        bridge->dispatcher->submit(call);
        run_begin_js_slice(*state, kimix::Clock::now_ms());
    } else {
        bridge->dispatcher->submit(call);
    }
    return promise;
}

/* ---- tools tree construction ------------------------------------------- */

struct ToolTreeNode {
    kimix::string name; /* segment name (empty for the root) */
    int tool_index = -1; /* >= 0 when this node is a bound tool leaf */
    kimix::vector<ToolTreeNode> children;
};

static bool insert_tool_path(ToolTreeNode &root, const ToolSpec &spec, int tool_index) {
    const kimix::string &name = spec.name;
    ToolTreeNode *node = &root;
    size_t start = 0;
    while (start <= name.size()) {
        const size_t dot = name.find('.', start);
        const bool last = (dot == kimix::string::npos);
        const size_t end = last ? name.size() : dot;
        const size_t seg_len = end - start;
        if (seg_len == 0) {
            return false;
        }
        ToolTreeNode *child = nullptr;
        for (auto &candidate : node->children) {
            if (candidate.name.size() == seg_len &&
                std::memcmp(candidate.name.data(), name.data() + start, seg_len) == 0) {
                child = &candidate;
                break;
            }
        }
        if (child == nullptr) {
            ToolTreeNode fresh;
            fresh.name.assign(name.data() + start, seg_len);
            node->children.push_back(static_cast<ToolTreeNode &&>(fresh));
            child = &node->children.back();
        }
        if (last) {
            if (child->tool_index >= 0 || !child->children.empty()) {
                return false;
            }
            child->tool_index = tool_index;
            return true;
        }
        if (child->tool_index >= 0) {
            return false;
        }
        node = child;
        start = dot + 1;
    }
    return false;
}

static void sort_tool_tree(ToolTreeNode &node) {
    std::sort(node.children.begin(), node.children.end(),
              [](const ToolTreeNode &a, const ToolTreeNode &b) { return a.name < b.name; });
    for (auto &child : node.children) {
        sort_tool_tree(child);
    }
}

static JSValue build_tools_object(JSContext *ctx, const ToolTreeNode &node, kimix::string &error_detail,
                                  bool &ok);

static JSValue build_tool_leaf(JSContext *ctx, const ToolTreeNode &leaf, kimix::string &error_detail,
                               bool &ok) {
    JSValue data_value = JS_NewInt32(ctx, leaf.tool_index);
    if (JS_IsException(data_value)) {
        host_clear_exception(ctx);
        ok = host_fail(error_detail, "could not allocate a tool function index");
        return JS_EXCEPTION;
    }
    JSValue fn = JS_NewCFunctionData2(ctx, host_tool_trampoline, leaf.name.c_str(), 1, leaf.tool_index, 1,
                                      &data_value);
    JS_FreeValue(ctx, data_value);
    if (JS_IsException(fn)) {
        host_clear_exception(ctx);
        ok = host_fail(error_detail, "could not allocate a tool function");
        return JS_EXCEPTION;
    }
    if (JS_FreezeObject(ctx, fn) < 0) {
        host_clear_exception(ctx);
        JS_FreeValue(ctx, fn);
        ok = host_fail(error_detail, "could not freeze a tool function");
        return JS_EXCEPTION;
    }
    return fn;
}

static JSValue build_tools_object(JSContext *ctx, const ToolTreeNode &node, kimix::string &error_detail,
                                  bool &ok) {
    JSValue obj = JS_NewObjectProto(ctx, JS_NULL);
    if (JS_IsException(obj)) {
        host_clear_exception(ctx);
        ok = host_fail(error_detail, "could not allocate a tools namespace object");
        return JS_EXCEPTION;
    }
    for (const ToolTreeNode &child : node.children) {
        JSValue child_value = JS_UNDEFINED;
        if (child.tool_index >= 0) {
            child_value = build_tool_leaf(ctx, child, error_detail, ok);
        } else {
            child_value = build_tools_object(ctx, child, error_detail, ok);
        }
        if (!ok || JS_IsException(child_value)) {
            JS_FreeValue(ctx, obj);
            return JS_EXCEPTION;
        }
        /* Value + enumerable; frozen below (and in the child builder). */
        if (JS_DefinePropertyValueStr(ctx, obj, child.name.c_str(), child_value, JS_PROP_ENUMERABLE) < 0) {
            host_clear_exception(ctx);
            JS_FreeValue(ctx, obj);
            ok = host_fail(error_detail, "could not define a tools namespace property");
            return JS_EXCEPTION;
        }
    }
    if (JS_FreezeObject(ctx, obj) < 0) {
        host_clear_exception(ctx);
        JS_FreeValue(ctx, obj);
        ok = host_fail(error_detail, "could not freeze a tools namespace object");
        return JS_EXCEPTION;
    }
    return obj;
}

static bool host_install_tool_error(JSContext *ctx, HostBridgeState &bridge, kimix::string &error_detail) {
    JSValue global = JS_GetGlobalObject(ctx);
    if (JS_IsException(global)) {
        host_clear_exception(ctx);
        return host_fail(error_detail, "could not read the global object");
    }
    JSValue error_ctor = JS_GetPropertyStr(ctx, global, "Error");
    if (JS_IsException(error_ctor) || !JS_IsObject(error_ctor)) {
        host_clear_exception(ctx);
        JS_FreeValue(ctx, error_ctor);
        JS_FreeValue(ctx, global);
        return host_fail(error_detail, "the Error constructor is missing");
    }
    JSValue error_proto = JS_GetPropertyStr(ctx, error_ctor, "prototype");
    JS_FreeValue(ctx, error_ctor);
    if (JS_IsException(error_proto) || !JS_IsObject(error_proto)) {
        host_clear_exception(ctx);
        JS_FreeValue(ctx, error_proto);
        JS_FreeValue(ctx, global);
        return host_fail(error_detail, "Error.prototype is missing");
    }
    JSValue proto = JS_NewObjectProto(ctx, error_proto);
    JS_FreeValue(ctx, error_proto);
    if (JS_IsException(proto)) {
        host_clear_exception(ctx);
        JS_FreeValue(ctx, global);
        return host_fail(error_detail, "could not allocate ToolError.prototype");
    }
    JSValue name_val = JS_NewString(ctx, "ToolError");
    if (JS_IsException(name_val) ||
        JS_DefinePropertyValueStr(ctx, proto, "name", name_val,
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
        host_clear_exception(ctx);
        JS_FreeValue(ctx, proto);
        JS_FreeValue(ctx, global);
        return host_fail(error_detail, "could not define ToolError.prototype.name");
    }
    JSValue msg_val = JS_NewString(ctx, "");
    if (JS_IsException(msg_val) ||
        JS_DefinePropertyValueStr(ctx, proto, "message", msg_val,
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
        host_clear_exception(ctx);
        JS_FreeValue(ctx, proto);
        JS_FreeValue(ctx, global);
        return host_fail(error_detail, "could not define ToolError.prototype.message");
    }
    JSValue ctor = JS_NewCFunction2(ctx, host_tool_error_ctor, "ToolError", 2, JS_CFUNC_constructor, 0);
    if (JS_IsException(ctor)) {
        host_clear_exception(ctx);
        JS_FreeValue(ctx, proto);
        JS_FreeValue(ctx, global);
        return host_fail(error_detail, "could not allocate the ToolError constructor");
    }
    if (JS_SetConstructor(ctx, ctor, proto) < 0) {
        host_clear_exception(ctx);
        JS_FreeValue(ctx, ctor);
        JS_FreeValue(ctx, proto);
        JS_FreeValue(ctx, global);
        return host_fail(error_detail, "could not link ToolError.prototype");
    }
    if (JS_FreezeObject(ctx, proto) < 0 || JS_FreezeObject(ctx, ctor) < 0) {
        host_clear_exception(ctx);
        JS_FreeValue(ctx, ctor);
        JS_FreeValue(ctx, proto);
        JS_FreeValue(ctx, global);
        return host_fail(error_detail, "could not freeze the ToolError class");
    }
    bridge.tool_error_ctor = JS_DupValue(ctx, ctor);
    bridge.tool_error_proto = proto; /* ownership moves to the bridge */
    if (JS_DefinePropertyValueStr(ctx, global, "ToolError", ctor, JS_PROP_ENUMERABLE) < 0) {
        host_clear_exception(ctx);
        JS_FreeValue(ctx, global);
        return host_fail(error_detail, "could not define the ToolError global");
    }
    JS_FreeValue(ctx, global);
    return true;
}

} // namespace src_qjs_qjs_host
using namespace src_qjs_qjs_host;

/* ---- public internal entry points --------------------------------------- */

bool host_install(JSContext *ctx, RunState &state, HostBridgeState &bridge, kimix::string &error_detail) {
    error_detail.clear();
    if (!host_install_tool_error(ctx, bridge, error_detail)) {
        return false;
    }

    /* Deterministic tool order: sort indices of the bound specs by name, then
     * build the namespace tree.  The leaf's tool index is the index into
     * bridge.tools ITSELF (what the trampoline looks up), not the sorted
     * position. */
    kimix::vector<size_t> order;
    if (bridge.tools != nullptr) {
        order.reserve(bridge.tools->size());
        for (size_t i = 0; i < bridge.tools->size(); ++i) {
            order.push_back(i);
        }
        std::sort(order.begin(), order.end(), [&bridge](size_t a, size_t b) {
            return (*bridge.tools)[a].name < (*bridge.tools)[b].name;
        });
    }
    ToolTreeNode root;
    for (size_t i = 0; i < order.size(); ++i) {
        const size_t tool_index = order[i];
        if (!insert_tool_path(root, (*bridge.tools)[tool_index], static_cast<int>(tool_index))) {
            return host_fail(error_detail, "a tool path collided in the tools namespace tree");
        }
    }
    sort_tool_tree(root);

    bool ok = true;
    JSValue tools = build_tools_object(ctx, root, error_detail, ok);
    if (!ok || JS_IsException(tools)) {
        if (!JS_IsException(tools)) {
            JS_FreeValue(ctx, tools);
        }
        return false;
    }
    JSValue global = JS_GetGlobalObject(ctx);
    if (JS_IsException(global)) {
        host_clear_exception(ctx);
        JS_FreeValue(ctx, tools);
        return host_fail(error_detail, "could not read the global object");
    }
    /* Value + enumerable; JS_DefinePropertyValue* without WRITABLE /
     * CONFIGURABLE gives readonly + non-configurable. */
    if (JS_DefinePropertyValueStr(ctx, global, "tools", tools, JS_PROP_ENUMERABLE) < 0) {
        host_clear_exception(ctx);
        JS_FreeValue(ctx, global);
        return host_fail(error_detail, "could not define the tools global");
    }
    JS_FreeValue(ctx, global);
    return true;
}

bool host_apply_reply(JSContext *ctx, RunState &state, HostBridgeState &bridge, HostReply &reply) {
    if (state.sticky.is_set()) {
        return false;
    }
    auto it = bridge.pending.find(reply.id);
    if (it == bridge.pending.end()) {
        return true; /* unknown / duplicate / late reply */
    }
    PendingHostCall entry = it->second;
    bridge.pending.erase(it);
    const Limits &limits = *state.limits;

    JSValue settle_arg = JS_UNDEFINED;
    bool call_resolve = false;
    if (reply.ok) {
        if (reply.json.size() > limits.max_host_result_bytes) {
            sticky_set(state.sticky, Status::limit, "host result exceeds max_host_result_bytes");
            JS_FreeValue(ctx, entry.resolve_fn);
            JS_FreeValue(ctx, entry.reject_fn);
            return false;
        }
        const JsonCaps caps = host_result_caps_from_limits(limits);
        if (!json_to_js_value(ctx, kimix::string_view(reply.json.data(), reply.json.size()), caps, state,
                              &settle_arg)) {
            /* json_to_js_value already latched Status::limit / Status::memory. */
            JS_FreeValue(ctx, entry.resolve_fn);
            JS_FreeValue(ctx, entry.reject_fn);
            return false;
        }
        call_resolve = true;
    } else {
        settle_arg = host_make_tool_error(ctx, bridge,
                                          kimix::string_view(reply.error_code.data(), reply.error_code.size()),
                                          kimix::string_view(reply.error_message.data(), reply.error_message.size()));
        if (JS_IsException(settle_arg)) {
            JSValue exc = JS_GetException(ctx);
            if (state.alloc != nullptr && state.alloc->oom_sticky) {
                sticky_set(state.sticky, Status::memory, "out of memory while building a ToolError");
            } else if (!state.sticky.is_set()) {
                sticky_set(state.sticky, Status::internal, "failed to build a ToolError");
            }
            JS_FreeValue(ctx, exc);
            JS_FreeValue(ctx, entry.resolve_fn);
            JS_FreeValue(ctx, entry.reject_fn);
            return false;
        }
        call_resolve = false;
    }

    JSValue settle_fn = call_resolve ? entry.resolve_fn : entry.reject_fn;
    JSValue call_ret = JS_Call(ctx, settle_fn, JS_UNDEFINED, 1, &settle_arg);
    JS_FreeValue(ctx, settle_arg);
    JS_FreeValue(ctx, entry.resolve_fn);
    JS_FreeValue(ctx, entry.reject_fn);
    if (JS_IsException(call_ret)) {
        JSValue exc = JS_GetException(ctx);
        if (state.alloc != nullptr && state.alloc->oom_sticky) {
            sticky_set(state.sticky, Status::memory, "out of memory while settling a tool promise");
        } else if (!state.sticky.is_set()) {
            sticky_set(state.sticky, Status::internal, "failed to settle a host tool promise");
        }
        JS_FreeValue(ctx, exc);
        return false;
    }
    JS_FreeValue(ctx, call_ret);
    return !state.sticky.is_set();
}

void host_release(JSContext *ctx, HostBridgeState &bridge) noexcept {
    if (ctx == nullptr) {
        return;
    }
    for (auto &entry : bridge.pending) {
        JS_FreeValue(ctx, entry.second.resolve_fn);
        JS_FreeValue(ctx, entry.second.reject_fn);
        entry.second.resolve_fn = JS_UNDEFINED;
        entry.second.reject_fn = JS_UNDEFINED;
    }
    bridge.pending.clear();
    JS_FreeValue(ctx, bridge.tool_error_ctor);
    bridge.tool_error_ctor = JS_UNDEFINED;
    JS_FreeValue(ctx, bridge.tool_error_proto);
    bridge.tool_error_proto = JS_UNDEFINED;
}

} // namespace kimix::qjs::detail
