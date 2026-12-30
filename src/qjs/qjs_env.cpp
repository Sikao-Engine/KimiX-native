/*
 * qjs_env.cpp -- bare JS environment construction (see qjs_env.h).
 *
 * Console formatting deliberately never runs guest code: property values come
 * from JS_GetOwnProperty descriptors (accessors print "[Getter]" without being
 * invoked), cycles print "[Circular]", arrays/objects are bounded by a small
 * display depth and node budget, and every byte written is checked against
 * Limits::max_output_bytes (overflow latches sticky Status::limit).
 */
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include <qjs/qjs_env.h>
#include <qjs/qjs_value.h>

namespace kimix::qjs::detail {

namespace src_qjs_qjs_env {

/* Fixed seed for the deterministic Math.random PRNG (per-run state). */
constexpr uint64_t kQjsPrngSeed = 0x123456789ABCDEF0ull;
constexpr size_t kConsoleMaxDepth = 4;
constexpr size_t kConsoleMaxNodes = 256;

uint64_t splitmix64_next(uint64_t &state) noexcept {
    uint64_t z = (state += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

RunState *env_run_state(JSContext *ctx) noexcept {
    return static_cast<RunState *>(JS_GetContextOpaque(ctx));
}

void env_clear_pending_exception(JSContext *ctx) noexcept {
    JSValue nested = JS_GetException(ctx);
    JS_FreeValue(ctx, nested);
}

/* ---- console formatting (never invokes guest code) -------------------- */

struct ConsoleFormat {
    JSContext *ctx = nullptr;
    RunState *state = nullptr;
    size_t nodes = 0;
    bool stop = false;
    kimix::vector<const void *> path;

    bool append(kimix::string_view sv) {
        if (stop || state->sticky.is_set()) {
            stop = true;
            return false;
        }
        const size_t cap = state->limits->max_output_bytes;
        if (sv.size() > cap || state->output.size() > cap - sv.size()) {
            const size_t room = (state->output.size() < cap) ? (cap - state->output.size()) : 0;
            if (room > 0) {
                state->output.append(sv.data(), room);
            }
            sticky_set(state->sticky, Status::limit, "console output exceeds max_output_bytes");
            stop = true;
            return false;
        }
        state->output.append(sv.data(), sv.size());
        return true;
    }

    bool append_cstr(const char *text) {
        return append(kimix::string_view(text, std::strlen(text)));
    }

    /* Append JS string bytes, replacing invalid UTF-8 bytes with '?'. */
    bool append_text(const char *data, size_t len) {
        kimix::string_view view(data, len);
        if (is_valid_utf8(view, nullptr)) {
            return append(view);
        }
        for (size_t i = 0; i < len;) {
            const unsigned char b0 = static_cast<unsigned char>(data[i]);
            size_t need = 0;
            if (b0 < 0x80) {
                need = 1;
            } else if (b0 >= 0xC2 && b0 <= 0xDF) {
                need = 2;
            } else if (b0 >= 0xE0 && b0 <= 0xEF) {
                need = 3;
            } else if (b0 >= 0xF0 && b0 <= 0xF4) {
                need = 4;
            }
            bool ok = (need != 0 && i + need <= len);
            if (ok && need > 1) {
                for (size_t k = 1; k < need; ++k) {
                    if ((static_cast<unsigned char>(data[i + k]) & 0xC0u) != 0x80u) {
                        ok = false;
                        break;
                    }
                }
            }
            if (ok && !is_valid_utf8(kimix::string_view(data + i, need), nullptr)) {
                ok = false;
            }
            if (ok) {
                if (!append(kimix::string_view(data + i, need))) {
                    return false;
                }
                i += need;
            } else {
                if (!append("?")) {
                    return false;
                }
                ++i;
            }
        }
        return true;
    }

    void format_string_value(JSValueConst v) {
        size_t len = 0;
        const char *text = JS_ToCStringLen(ctx, &len, v);
        if (text == nullptr) {
            env_clear_pending_exception(ctx);
            append_cstr("?");
            return;
        }
        if (len > state->limits->max_string_bytes) {
            JS_FreeCString(ctx, text);
            sticky_set(state->sticky, Status::limit, "console string exceeds max_string_bytes");
            stop = true;
            return;
        }
        append_text(text, len);
        JS_FreeCString(ctx, text);
    }

    void format_number(JSValueConst v) {
        JSValue str = JS_ToString(ctx, v);
        if (JS_IsException(str)) {
            env_clear_pending_exception(ctx);
            append_cstr("NaN");
            return;
        }
        size_t len = 0;
        const char *text = JS_ToCStringLen(ctx, &len, str);
        if (text == nullptr) {
            env_clear_pending_exception(ctx);
            append_cstr("0");
        } else {
            append(kimix::string_view(text, len));
            JS_FreeCString(ctx, text);
        }
        JS_FreeValue(ctx, str);
    }

    void format_arg(JSValueConst v, size_t depth);

    void format_array(JSValueConst v, size_t depth) {
        if (depth >= kConsoleMaxDepth) {
            append_cstr("[...]");
            return;
        }
        const void *identity = JS_VALUE_GET_PTR(v);
        for (size_t i = 0; i < path.size(); ++i) {
            if (path[i] == identity) {
                append_cstr("[Circular]");
                return;
            }
        }
        int64_t len = 0;
        if (JS_GetLength(ctx, v, &len) < 0) {
            env_clear_pending_exception(ctx);
            append_cstr("[Array]");
            return;
        }
        if (len < 0) {
            len = 0;
        }
        const size_t remaining = (nodes < kConsoleMaxNodes) ? (kConsoleMaxNodes - nodes) : 0;
        if (static_cast<uint64_t>(len) > static_cast<uint64_t>(remaining)) {
            append_cstr("[...]");
            return;
        }
        path.push_back(identity);
        append("[");
        for (int64_t i = 0; i < len && !stop && !state->sticky.is_set(); ++i) {
            if (i > 0) {
                append(", ");
            }
            JSAtom atom = JS_NewAtomUInt32(ctx, static_cast<uint32_t>(i));
            if (atom == JS_ATOM_NULL) {
                env_clear_pending_exception(ctx);
                append_cstr("?");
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
                env_clear_pending_exception(ctx);
                append_cstr("?");
            } else if (r == 0) {
                append_cstr("undefined");
            } else if ((desc.flags & JS_PROP_GETSET) != 0) {
                append_cstr("[Getter]");
            } else {
                format_arg(desc.value, depth + 1);
            }
            JS_FreeValue(ctx, desc.value);
            JS_FreeValue(ctx, desc.getter);
            JS_FreeValue(ctx, desc.setter);
        }
        append("]");
        path.pop_back();
    }

    void format_plain_object(JSValueConst v, size_t depth) {
        if (depth >= kConsoleMaxDepth) {
            append_cstr("{...}");
            return;
        }
        const void *identity = JS_VALUE_GET_PTR(v);
        for (size_t i = 0; i < path.size(); ++i) {
            if (path[i] == identity) {
                append_cstr("[Circular]");
                return;
            }
        }
        JSPropertyEnum *tab = nullptr;
        uint32_t plen = 0;
        if (JS_GetOwnPropertyNames(ctx, &tab, &plen, v,
                                   JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY | JS_GPN_SET_ENUM) < 0) {
            env_clear_pending_exception(ctx);
            append_cstr("[Object]");
            return;
        }
        kimix::vector<kimix::string> keys;
        keys.reserve((plen < 64) ? plen : 64);
        for (uint32_t i = 0; i < plen; ++i) {
            if (!tab[i].is_enumerable) {
                continue;
            }
            size_t klen = 0;
            const char *ktext = JS_AtomToCStringLen(ctx, &klen, tab[i].atom);
            if (ktext == nullptr) {
                env_clear_pending_exception(ctx);
                continue;
            }
            if (klen > state->limits->max_string_bytes) {
                JS_FreeCString(ctx, ktext);
                sticky_set(state->sticky, Status::limit, "console object key exceeds max_string_bytes");
                stop = true;
                break;
            }
            kimix::string copy;
            copy.assign(ktext, klen);
            keys.push_back(static_cast<kimix::string &&>(copy));
            JS_FreeCString(ctx, ktext);
        }
        if (stop) {
            JS_FreePropertyEnum(ctx, tab, plen);
            return;
        }
        std::sort(keys.begin(), keys.end());
        const size_t remaining = (nodes < kConsoleMaxNodes) ? (kConsoleMaxNodes - nodes) : 0;
        if (keys.size() > remaining) {
            append_cstr("{...}");
            JS_FreePropertyEnum(ctx, tab, plen);
            return;
        }
        path.push_back(identity);
        append("{");
        for (size_t i = 0; i < keys.size() && !stop && !state->sticky.is_set(); ++i) {
            if (i > 0) {
                append(", ");
            }
            append_text(keys[i].data(), keys[i].size());
            append(": ");
            JSAtom atom = JS_NewAtomLen(ctx, keys[i].data(), keys[i].size());
            if (atom == JS_ATOM_NULL) {
                env_clear_pending_exception(ctx);
                append_cstr("?");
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
                env_clear_pending_exception(ctx);
                append_cstr("?");
            } else if (r == 0) {
                append_cstr("undefined");
            } else if ((desc.flags & JS_PROP_GETSET) != 0) {
                append_cstr("[Getter]");
            } else {
                format_arg(desc.value, depth + 1);
            }
            JS_FreeValue(ctx, desc.value);
            JS_FreeValue(ctx, desc.getter);
            JS_FreeValue(ctx, desc.setter);
        }
        append("}");
        path.pop_back();
        JS_FreePropertyEnum(ctx, tab, plen);
    }

    void format_object(JSValueConst v, size_t depth) {
        if (JS_IsProxy(v)) {
            append_cstr("[Proxy]");
            return;
        }
        if (JS_IsArray(v)) {
            format_array(v, depth);
            return;
        }
        if (JS_IsDate(v)) {
            append_cstr("[Date]");
            return;
        }
        if (JS_IsMap(v)) {
            append_cstr("[Map]");
            return;
        }
        if (JS_IsSet(v)) {
            append_cstr("[Set]");
            return;
        }
        if (JS_IsRegExp(v)) {
            append_cstr("[RegExp]");
            return;
        }
        if (JS_IsError(v)) {
            append_cstr("[Error]");
            return;
        }
        if (JS_IsPromise(v)) {
            append_cstr("[Promise]");
            return;
        }
        if (JS_IsArrayBuffer(v) || JS_GetTypedArrayType(v) >= 0 || JS_IsDataView(v)) {
            append_cstr("[ArrayBuffer]");
            return;
        }
        if (JS_IsWeakMap(v) || JS_IsWeakSet(v) || JS_IsWeakRef(v)) {
            append_cstr("[WeakCollection]");
            return;
        }
        if (JS_GetClassID(v) != state->env.object_class_id) {
            append_cstr("[Object]");
            return;
        }
        JSValue proto = JS_GetPrototype(ctx, v);
        if (JS_IsException(proto)) {
            env_clear_pending_exception(ctx);
            append_cstr("[Object]");
            return;
        }
        const bool plain =
            JS_IsNull(proto) || JS_IsStrictEqual(ctx, proto, state->env.object_proto);
        JS_FreeValue(ctx, proto);
        if (!plain) {
            append_cstr("[Object]");
            return;
        }
        format_plain_object(v, depth);
    }
};

void ConsoleFormat::format_arg(JSValueConst v, size_t depth) {
    if (stop || state->sticky.is_set()) {
        stop = true;
        return;
    }
    if (nodes >= kConsoleMaxNodes) {
        append_cstr("...");
        stop = true;
        return;
    }
    ++nodes;
    if (JS_IsUndefined(v)) {
        append_cstr("undefined");
        return;
    }
    if (JS_IsNull(v)) {
        append_cstr("null");
        return;
    }
    if (JS_IsBool(v)) {
        append_cstr((JS_ToBool(ctx, v) != 0) ? "true" : "false");
        return;
    }
    if (JS_IsNumber(v)) {
        format_number(v);
        return;
    }
    if (JS_IsString(v)) {
        format_string_value(v);
        return;
    }
    if (JS_IsFunction(ctx, v)) {
        append_cstr("[Function]");
        return;
    }
    if (JS_IsSymbol(v)) {
        append_cstr("[Symbol]");
        return;
    }
    if (JS_IsBigInt(v)) {
        append_cstr("[BigInt]");
        return;
    }
    if (JS_IsObject(v)) {
        format_object(v, depth);
        return;
    }
    append_cstr("?");
}

JSValue qjs_console_write(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    RunState *state = env_run_state(ctx);
    if (state == nullptr || state->sticky.is_set()) {
        return JS_UNDEFINED;
    }
    ConsoleFormat fmt;
    fmt.ctx = ctx;
    fmt.state = state;
    for (int i = 0; i < argc && !fmt.stop && !state->sticky.is_set(); ++i) {
        if (i > 0) {
            fmt.append(" ");
        }
        fmt.format_arg(argv[i], 0);
    }
    if (!fmt.stop && !state->sticky.is_set()) {
        fmt.append("\n");
    }
    return JS_UNDEFINED;
}

JSValue qjs_math_random(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    (void)argc;
    (void)argv;
    RunState *state = env_run_state(ctx);
    uint64_t bits = 0;
    if (state != nullptr) {
        bits = splitmix64_next(state->rng_state);
    } else {
        uint64_t local = kQjsPrngSeed;
        bits = splitmix64_next(local);
    }
    const double d = static_cast<double>(bits >> 11) * (1.0 / 9007199254740992.0);
    return JS_NewFloat64(ctx, d);
}

/* ---- environment construction helpers --------------------------------- */

bool fail_env(kimix::string &error_detail, const char *text) {
    error_detail.assign(text);
    return false;
}

/* Delete an OWN property named `name` from `obj`; succeeds when it is already
 * absent.  Returns false on an exception or a non-configurable property. */
bool delete_own_property(JSContext *ctx, JSValueConst obj, const char *name, kimix::string &error_detail) {
    JSAtom atom = JS_NewAtom(ctx, name);
    if (atom == JS_ATOM_NULL) {
        env_clear_pending_exception(ctx);
        return fail_env(error_detail, "could not intern a global property name");
    }
    int r = JS_GetOwnProperty(ctx, nullptr, obj, atom);
    if (r < 0) {
        env_clear_pending_exception(ctx);
        JS_FreeAtom(ctx, atom);
        return fail_env(error_detail, "could not inspect a global property");
    }
    if (r > 0) {
        const int deleted = JS_DeleteProperty(ctx, obj, atom, 0);
        if (deleted < 0) {
            env_clear_pending_exception(ctx);
            JS_FreeAtom(ctx, atom);
            return fail_env(error_detail, "could not delete a dangerous global");
        }
        if (deleted == 0) {
            JS_FreeAtom(ctx, atom);
            return fail_env(error_detail, "a dangerous global is not configurable");
        }
        const int check = JS_GetOwnProperty(ctx, nullptr, obj, atom);
        if (check != 0) {
            if (check < 0) {
                env_clear_pending_exception(ctx);
            }
            JS_FreeAtom(ctx, atom);
            return fail_env(error_detail, "a dangerous global is still present after deletion");
        }
    }
    JS_FreeAtom(ctx, atom);
    return true;
}

/* Compile a tiny trusted probe, take the [[Prototype]] of the produced
 * function object and delete its own `constructor` property, severing the
 * dynamic-code constructor path for generator / async function kinds. */
bool sever_probe_constructor(JSContext *ctx, const char *probe, kimix::string &error_detail) {
    JSValue fn = JS_Eval(ctx, probe, std::strlen(probe), "setup.js", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(fn)) {
        env_clear_pending_exception(ctx);
        return fail_env(error_detail, "could not run the environment setup probe");
    }
    JSValue proto = JS_GetPrototype(ctx, fn);
    JS_FreeValue(ctx, fn);
    if (JS_IsException(proto)) {
        env_clear_pending_exception(ctx);
        return fail_env(error_detail, "could not read a function prototype");
    }
    if (!JS_IsObject(proto)) {
        JS_FreeValue(ctx, proto);
        return fail_env(error_detail, "a function prototype was not an object");
    }
    const bool ok = delete_own_property(ctx, proto, "constructor", error_detail);
    JS_FreeValue(ctx, proto);
    return ok;
}

/* Defense in depth: QuickJS calls ensure_can_compile for eval() and the
 * Function/AsyncFunction/GeneratorFunction constructors (never for the C
 * JS_Eval API), so denying it makes every script-side dynamic code path throw
 * even if a constructor reference somehow survived the deletions below. */
int env_deny_dynamic_code(JSContext *ctx, const JSCompileInfo *info, void *opaque) {
    (void)info;
    (void)opaque;
    JS_ThrowTypeError(ctx, "code generation from strings is disabled in the sandbox");
    return -1;
}

const JSDynamicCodeHooks kDynamicCodeHooks = {nullptr, &env_deny_dynamic_code};

bool install_intrinsics(JSContext *ctx, kimix::string &error_detail) {
    /* QuickJS-ng v0.19.0 gates every C-level JS_Eval* call behind
     * ctx->eval_internal (JS_EvalInternal returns TypeError when it is NULL),
     * and JS_AddIntrinsicEval's whole body is just that pointer assignment.
     * We enable it so the sandbox can compile its own source, and then remove
     * every script-reachable route to dynamic code: the global `eval` and
     * `Function` are deleted below and the Function / Generator / Async /
     * AsyncGenerator function prototypes have their `constructor` properties
     * severed (install_intrinsics only sets the pointer; the `eval` binding
     * comes from BaseObjects and is deleted by build_environment). */
    JS_AddIntrinsicEval(ctx);
    if (JS_AddIntrinsicBaseObjects(ctx) < 0 || JS_AddIntrinsicDate(ctx) < 0) {
        env_clear_pending_exception(ctx);
        return fail_env(error_detail, "could not install the base intrinsics");
    }
    JS_AddIntrinsicRegExpCompiler(ctx);
    if (JS_AddIntrinsicRegExp(ctx) < 0 || JS_AddIntrinsicJSON(ctx) < 0 || JS_AddIntrinsicProxy(ctx) < 0 ||
        JS_AddIntrinsicMapSet(ctx) < 0 || JS_AddIntrinsicPromise(ctx) < 0 ||
        JS_AddIntrinsicTypedArrays(ctx) < 0) {
        env_clear_pending_exception(ctx);
        return fail_env(error_detail, "could not install the standard intrinsics");
    }
    return true;
}

bool capture_env_values(JSContext *ctx, JSValueConst global, RunState &state, kimix::string &error_detail) {
    JSValue probe_obj = JS_NewObject(ctx);
    if (JS_IsException(probe_obj)) {
        env_clear_pending_exception(ctx);
        return fail_env(error_detail, "could not allocate the plain-object probe");
    }
    state.env.object_class_id = JS_GetClassID(probe_obj);
    state.env.object_proto = JS_GetPrototype(ctx, probe_obj);
    JS_FreeValue(ctx, probe_obj);
    if (JS_IsException(state.env.object_proto) || !JS_IsObject(state.env.object_proto)) {
        env_clear_pending_exception(ctx);
        state.env.object_proto = JS_UNDEFINED;
        return fail_env(error_detail, "could not capture Object.prototype");
    }

    JSValue probe_arr = JS_NewArray(ctx);
    if (JS_IsException(probe_arr)) {
        env_clear_pending_exception(ctx);
        return fail_env(error_detail, "could not allocate the array probe");
    }
    state.env.array_class_id = JS_GetClassID(probe_arr);
    state.env.array_proto = JS_GetPrototype(ctx, probe_arr);
    JS_FreeValue(ctx, probe_arr);
    if (JS_IsException(state.env.array_proto) || !JS_IsObject(state.env.array_proto)) {
        env_clear_pending_exception(ctx);
        state.env.array_proto = JS_UNDEFINED;
        return fail_env(error_detail, "could not capture Array.prototype");
    }

    /* Capture the native Error.prototype.stack getter from the pristine
     * environment (own descriptor read, no invocation). */
    JSValue error_ctor = JS_GetPropertyStr(ctx, global, "Error");
    if (JS_IsException(error_ctor) || !JS_IsObject(error_ctor)) {
        env_clear_pending_exception(ctx);
        JS_FreeValue(ctx, error_ctor);
        return fail_env(error_detail, "the Error constructor is missing");
    }
    JSValue error_proto = JS_GetPropertyStr(ctx, error_ctor, "prototype");
    JS_FreeValue(ctx, error_ctor);
    if (JS_IsException(error_proto) || !JS_IsObject(error_proto)) {
        env_clear_pending_exception(ctx);
        JS_FreeValue(ctx, error_proto);
        return fail_env(error_detail, "Error.prototype is missing");
    }
    JSAtom stack_atom = JS_NewAtom(ctx, "stack");
    if (stack_atom != JS_ATOM_NULL) {
        JSPropertyDescriptor desc;
        desc.flags = 0;
        desc.value = JS_UNDEFINED;
        desc.getter = JS_UNDEFINED;
        desc.setter = JS_UNDEFINED;
        const int r = JS_GetOwnProperty(ctx, &desc, error_proto, stack_atom);
        if (r > 0 && (desc.flags & JS_PROP_GETSET) != 0 && JS_IsFunction(ctx, desc.getter)) {
            state.env.error_stack_getter = desc.getter; /* transfer ownership */
            desc.getter = JS_UNDEFINED;
        }
        if (r < 0) {
            env_clear_pending_exception(ctx);
        }
        JS_FreeValue(ctx, desc.value);
        JS_FreeValue(ctx, desc.getter);
        JS_FreeValue(ctx, desc.setter);
        JS_FreeAtom(ctx, stack_atom);
    }
    JS_FreeValue(ctx, error_proto);
    return true;
}

bool sever_function_constructors(JSContext *ctx, JSValueConst global, kimix::string &error_detail) {
    /* Function.prototype.constructor is deleted before the global Function is
     * removed, so every function object's `.constructor` falls through to
     * Object.prototype.constructor (which is not a code compiler). */
    JSValue fn_ctor = JS_GetPropertyStr(ctx, global, "Function");
    if (JS_IsException(fn_ctor)) {
        env_clear_pending_exception(ctx);
        return fail_env(error_detail, "could not read the Function global");
    }
    if (JS_IsObject(fn_ctor)) {
        JSValue fn_proto = JS_GetPropertyStr(ctx, fn_ctor, "prototype");
        JS_FreeValue(ctx, fn_ctor);
        if (JS_IsException(fn_proto)) {
            env_clear_pending_exception(ctx);
            return fail_env(error_detail, "could not read Function.prototype");
        }
        if (JS_IsObject(fn_proto)) {
            if (!delete_own_property(ctx, fn_proto, "constructor", error_detail)) {
                JS_FreeValue(ctx, fn_proto);
                return false;
            }
        }
        JS_FreeValue(ctx, fn_proto);
    } else {
        JS_FreeValue(ctx, fn_ctor);
    }

    if (!sever_probe_constructor(ctx, "(function*(){})", error_detail) ||
        !sever_probe_constructor(ctx, "(async function(){})", error_detail) ||
        !sever_probe_constructor(ctx, "(async function*(){})", error_detail)) {
        return false;
    }
    return true;
}

bool install_console(JSContext *ctx, JSValueConst global, kimix::string &error_detail) {
    JSValue console_obj = JS_NewObject(ctx);
    if (JS_IsException(console_obj)) {
        env_clear_pending_exception(ctx);
        return fail_env(error_detail, "could not allocate the console object");
    }
    const char *names[4] = {"log", "info", "warn", "error"};
    for (int i = 0; i < 4; ++i) {
        JSValue fn = JS_NewCFunction(ctx, qjs_console_write, names[i], 4);
        if (JS_IsException(fn)) {
            env_clear_pending_exception(ctx);
            JS_FreeValue(ctx, console_obj);
            return fail_env(error_detail, "could not allocate a console function");
        }
        if (JS_SetPropertyStr(ctx, console_obj, names[i], fn) < 0) {
            env_clear_pending_exception(ctx);
            JS_FreeValue(ctx, console_obj);
            return fail_env(error_detail, "could not define a console function");
        }
    }
    if (JS_DefinePropertyValueStr(ctx, global, "console", console_obj,
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE) < 0) {
        env_clear_pending_exception(ctx);
        return fail_env(error_detail, "could not define the console global");
    }
    return true;
}

bool install_math_random(JSContext *ctx, JSValueConst global, kimix::string &error_detail) {
    JSValue math = JS_GetPropertyStr(ctx, global, "Math");
    if (JS_IsException(math) || !JS_IsObject(math)) {
        env_clear_pending_exception(ctx);
        JS_FreeValue(ctx, math);
        return fail_env(error_detail, "the Math object is missing");
    }
    JSValue fn = JS_NewCFunction(ctx, qjs_math_random, "random", 0);
    if (JS_IsException(fn)) {
        env_clear_pending_exception(ctx);
        JS_FreeValue(ctx, math);
        return fail_env(error_detail, "could not allocate Math.random");
    }
    if (JS_SetPropertyStr(ctx, math, "random", fn) < 0) {
        env_clear_pending_exception(ctx);
        JS_FreeValue(ctx, math);
        return fail_env(error_detail, "could not replace Math.random");
    }
    JS_FreeValue(ctx, math);
    return true;
}

} // namespace src_qjs_qjs_env
using namespace src_qjs_qjs_env;

bool build_environment(JSContext *ctx, RunState &state, kimix::string &error_detail) {
    error_detail.clear();
    JS_SetDynamicCodeHooks(JS_GetRuntime(ctx), &kDynamicCodeHooks, nullptr);
    if (!install_intrinsics(ctx, error_detail)) {
        return false;
    }
    JSValue global = JS_GetGlobalObject(ctx);
    if (JS_IsException(global)) {
        env_clear_pending_exception(ctx);
        return fail_env(error_detail, "could not read the global object");
    }

    if (!capture_env_values(ctx, global, state, error_detail)) {
        JS_FreeValue(ctx, global);
        return false;
    }
    if (!sever_function_constructors(ctx, global, error_detail)) {
        JS_FreeValue(ctx, global);
        return false;
    }

    /* Delete every dangerous / non-existent global, verifying own-property
     * absence afterwards.  Absent names are no-ops. */
    static const char *const kDangerousGlobals[] = {
        "eval",
        "Function",
        "GeneratorFunction",
        "AsyncFunction",
        "AsyncGeneratorFunction",
        "queueMicrotask",
        "SharedArrayBuffer",
        "Atomics",
        "WebAssembly",
        "WeakRef",
        "FinalizationRegistry",
        "setTimeout",
        "setInterval",
        "clearTimeout",
        "clearInterval",
        "performance",
        "process",
        "fetch",
        "require",
        "Deno",
        "Bun",
        "global",
        "module",
        "exports",
        "__dirname",
        "__filename",
        "Buffer",
    };
    for (size_t i = 0; i < sizeof(kDangerousGlobals) / sizeof(kDangerousGlobals[0]); ++i) {
        if (!delete_own_property(ctx, global, kDangerousGlobals[i], error_detail)) {
            JS_FreeValue(ctx, global);
            return false;
        }
    }

    if (!install_console(ctx, global, error_detail) || !install_math_random(ctx, global, error_detail)) {
        JS_FreeValue(ctx, global);
        return false;
    }
    JS_FreeValue(ctx, global);
    return true;
}

void env_state_free(JSContext *ctx, EnvState &env) noexcept {
    JS_FreeValue(ctx, env.object_proto);
    env.object_proto = JS_UNDEFINED;
    JS_FreeValue(ctx, env.array_proto);
    env.array_proto = JS_UNDEFINED;
    JS_FreeValue(ctx, env.error_stack_getter);
    env.error_stack_getter = JS_UNDEFINED;
    env.object_class_id = 0;
    env.array_class_id = 0;
}

} // namespace kimix::qjs::detail
