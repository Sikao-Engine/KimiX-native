/*
 * ffi_qjs.cpp -- implementation of the QuickJS sandbox C ABI (api/ffi_qjs.h).
 *
 * One job: own ONE kimix::qjs::Sandbox per handle plus the bound C callback
 * slots, and copy every variable-length answer into caller storage so no
 * library pointer is ever handed out and never has to be returned (the
 * one-heap rule of api/ffi_common.h).
 *
 * IMPORTANT: this surface is for in-process TRUSTED embedding only.  It is
 * NOT an isolation boundary for untrusted PTC code (see the header comment of
 * ffi_qjs.h and src/qjs/README.md).
 *
 * v1 tool callbacks are synchronous: the dispatcher below invokes the bound C
 * callback from HostDispatcher::submit() (on the sandbox's thread, inside the
 * JS call) and queues its HostReply; HostDispatcher::wait() then hands that
 * reply to the sandbox's Promise pump, which resolves/rejects the pending JS
 * Promise.  The result scratch buffer is handle-owned and sized to
 * limits.max_host_result_bytes, reset per call so nothing is allocated per
 * call once warm.
 */
#include <api/ffi_qjs.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>

#include <core/clock.h>
#include <core/memory.h>      /* kimix::IOperatorNewBase */
#include <core/stl/memory.h>  /* kimix::unique_ptr */
#include <core/stl/string.h>
#include <core/stl/vector.h>

#include <qjs/qjs_sandbox.h>
#include <qjs/qjs_status.h>
#include <qjs/qjs_ts.h>
#include <qjs/qjs_tscheck.h>

/* The published layouts are part of the ABI (ffi_common.h: a POD struct field
 * added = a new KIMIX_API_ABI_VERSION), so a drift is a build error here
 * rather than a silently mis-parsed struct in a foreign binding. */
static_assert(sizeof(kimix_qjs_limits) == 112, "kimix_qjs_limits must stay 112 bytes on x64/arm64");
static_assert(sizeof(kimix_qjs_stats) == 48, "kimix_qjs_stats must stay 48 bytes on x64/arm64");
static_assert(sizeof(kimix_qjs_value) == 40, "kimix_qjs_value must stay 40 bytes on x64/arm64");
static_assert(sizeof(kimix_qjs_result) == 120, "kimix_qjs_result must stay 120 bytes on x64/arm64");

namespace src_api_ffi_qjs {

/* One bound C tool callback.  The sandbox keeps the ToolSpec by value; the
 * slot resolves HostCall::name back to the callback + user pointer. */
struct kimix_qjs_tool_slot {
    kimix::string name;
    kimix_qjs_tool_fn fn = nullptr;
    void *user = nullptr;
};

} // namespace src_api_ffi_qjs
using namespace src_api_ffi_qjs;

/* The opaque C handle.  `slots` parallels the bound ToolSpecs one-to-one;
 * `result_buf` is the synchronous callback scratch.  Deriving
 * kimix::IOperatorNewBase puts the handle on the project heap (kimix::allocate),
 * the same heap as every container it holds. */
struct kimix_qjs_sandbox : kimix::IOperatorNewBase {
    kimix::qjs::Sandbox sandbox;
    kimix::vector<kimix_qjs_tool_slot> slots;
    kimix::vector<char> result_buf;
    /* Snapshot of the most recent run / typescript_prepare (ABI 5): the
     * kimix_qjs_last_* accessors copy out of here and never re-execute. */
    kimix::qjs::Result last;
    kimix::string last_js;
    bool last_js_produced = false;
    /* Reusable checker source copy (no per-prepare allocation once warm). */
    kimix::string checker_source;
};

namespace src_api_ffi_qjs {

/* Prefixed aliases (NOT plain Value/Limits/Status): src/api is compiled in
 * unity batches next to ffi_lua.cpp, whose helper namespace imports its own
 * Value/Limits/copy_out names -- identical unqualified names would be
 * ambiguous in the merged translation unit. */
using FfiQjsCancelToken = kimix::qjs::CancelToken;
using FfiQjsHostCall = kimix::qjs::HostCall;
using FfiQjsHostReply = kimix::qjs::HostReply;
using FfiQjsLimits = kimix::qjs::Limits;
using FfiQjsRunMode = kimix::qjs::RunMode;
using FfiQjsRunSpec = kimix::qjs::RunSpec;
using FfiQjsStatus = kimix::qjs::Status;
using FfiQjsValue = kimix::qjs::Value;

/* ------------------------------------------------------------------------- */
/* Limits conversion                                                         */
/* ------------------------------------------------------------------------- */

void ffi_qjs_limits_to_c(const FfiQjsLimits &limits, kimix_qjs_limits &out) {
    std::memset(&out, 0, sizeof(out));
    out.max_source_bytes = limits.max_source_bytes;
    out.max_memory_bytes = limits.max_memory_bytes;
    out.max_stack_bytes = limits.max_stack_bytes;
    out.max_output_bytes = limits.max_output_bytes;
    out.max_result_bytes = limits.max_result_bytes;
    out.max_string_bytes = limits.max_string_bytes;
    out.max_host_arg_bytes = limits.max_host_arg_bytes;
    out.max_host_result_bytes = limits.max_host_result_bytes;
    out.max_result_depth = limits.max_result_depth;
    out.max_result_nodes = limits.max_result_nodes;
    out.max_host_calls = limits.max_host_calls;
    out.max_in_flight_host_calls = limits.max_in_flight_host_calls;
    out.max_js_ms = limits.max_js_ms;
    out.max_wall_ms = limits.max_wall_ms;
    out.cancel_grace_ms = limits.cancel_grace_ms;
    out.max_microtask_jobs = limits.max_microtask_jobs;
}

FfiQjsLimits ffi_qjs_limits_from_c(const kimix_qjs_limits *in) {
    FfiQjsLimits out;
    if (in == nullptr) {
        return out;
    }
    out.max_source_bytes = in->max_source_bytes;
    out.max_memory_bytes = in->max_memory_bytes;
    out.max_stack_bytes = in->max_stack_bytes;
    out.max_output_bytes = in->max_output_bytes;
    out.max_result_bytes = in->max_result_bytes;
    out.max_string_bytes = in->max_string_bytes;
    out.max_host_arg_bytes = in->max_host_arg_bytes;
    out.max_host_result_bytes = in->max_host_result_bytes;
    out.max_result_depth = in->max_result_depth;
    out.max_result_nodes = in->max_result_nodes;
    out.max_host_calls = in->max_host_calls;
    out.max_in_flight_host_calls = in->max_in_flight_host_calls;
    out.max_js_ms = in->max_js_ms;
    out.max_wall_ms = in->max_wall_ms;
    out.cancel_grace_ms = in->cancel_grace_ms;
    out.max_microtask_jobs = in->max_microtask_jobs;
    return out;
}

/* ------------------------------------------------------------------------- */
/* Shared output helpers                                                     */
/* ------------------------------------------------------------------------- */

/* The one two-phase copy: `*out_len` always receives the required length
 * (excluding the NUL), and a NULL/too-small buffer answers
 * KIMIX_ERR_OUT_OF_RANGE without touching the payload. */
kimix_status ffi_qjs_copy_out(const kimix::string &text, char *buf, size_t cap, size_t *out_len) {
    if (out_len != nullptr) {
        *out_len = text.size();
    }
    if (buf == nullptr) {
        return KIMIX_OK; /* phase one: report the required length only */
    }
    if (cap < text.size() + 1) {
        return KIMIX_ERR_OUT_OF_RANGE; /* phase two with too little room */
    }
    if (!text.empty()) {
        std::memcpy(buf, text.data(), text.size());
    }
    buf[text.size()] = '\0';
    return KIMIX_OK;
}

void ffi_qjs_fill_stats(const kimix::qjs::Stats &stats, kimix_qjs_stats &out) {
    out.memory_peak = stats.memory_peak;
    out.memory_leaked = stats.memory_leaked;
    out.host_calls = stats.host_calls;
    out.microtasks = stats.microtasks;
    out.js_ms = stats.js_ms;
    out.wall_ms = stats.wall_ms;
}

void ffi_qjs_fill_value_kind(const FfiQjsValue &value, kimix_qjs_value &out) {
    out.kind = KIMIX_QJS_VALUE_NULL;
    out.d = 0.0;
    out.b = 0;
    out.text = nullptr;
    out.text_len = 0;
    switch (value.kind) {
    case FfiQjsValue::Kind::null: out.kind = KIMIX_QJS_VALUE_NULL; break;
    case FfiQjsValue::Kind::boolean:
        out.kind = KIMIX_QJS_VALUE_BOOL;
        out.b = value.b ? 1u : 0u;
        break;
    case FfiQjsValue::Kind::number:
        out.kind = KIMIX_QJS_VALUE_NUMBER;
        out.d = value.d;
        break;
    case FfiQjsValue::Kind::string:
        out.kind = KIMIX_QJS_VALUE_STRING;
        out.text_len = value.s.size();
        break;
    case FfiQjsValue::Kind::json:
        out.kind = KIMIX_QJS_VALUE_JSON;
        out.text_len = value.s.size();
        break;
    }
}

/* Copy a string/JSON value payload into the caller buffer.  Sets
 * res->value.text on success (pointing at value_buf) and always keeps
 * res->value.text_len as the required byte length. */
kimix_status ffi_qjs_copy_value_text(const kimix::string &text, kimix_qjs_value &value, char *value_buf,
                             size_t value_cap) {
    value.text_len = text.size();
    value.text = nullptr;
    if (value_buf == nullptr) {
        return KIMIX_OK; /* phase one */
    }
    if (value_cap < text.size() + 1) {
        return KIMIX_ERR_OUT_OF_RANGE;
    }
    if (!text.empty()) {
        std::memcpy(value_buf, text.data(), text.size());
    }
    value_buf[text.size()] = '\0';
    value.text = value_buf;
    return KIMIX_OK;
}

/* Bounded length of a NUL-terminated scratch buffer the callback filled. */
size_t ffi_qjs_bounded_cstr_len(const char *buf, size_t cap) noexcept {
    size_t n = 0;
    while (n < cap && buf[n] != '\0') {
        ++n;
    }
    return n;
}

/* ------------------------------------------------------------------------- */
/* Synchronous C-callback dispatcher (v1 C ABI)                              */
/* ------------------------------------------------------------------------- */

class qjs_sync_dispatcher final : public kimix::qjs::HostDispatcher {
public:
    explicit qjs_sync_dispatcher(kimix_qjs_sandbox *sb) : _sb(sb) {}

    void submit(const FfiQjsHostCall &call) override {
        FfiQjsHostReply reply;
        reply.id = call.id;
        const kimix_qjs_tool_slot *slot = find_slot(call.name);
        if (slot == nullptr || slot->fn == nullptr) {
            reply.ok = false;
            reply.error_code.assign("UNKNOWN_TOOL", 12);
            reply.error_message.assign("no C callback is bound for this tool", 35);
            push(static_cast<FfiQjsHostReply &&>(reply));
            return;
        }
        const FfiQjsLimits &limits = _sb->sandbox.limits();
        const size_t result_cap = limits.max_host_result_bytes;
        if (_sb->result_buf.size() < result_cap) {
            _sb->result_buf.resize(result_cap);
        }
        char *result_buf = (result_cap > 0) ? _sb->result_buf.data() : nullptr;

        char err_code[KIMIX_QJS_TOOL_ERR_CODE_MAX];
        char err_msg[KIMIX_QJS_TOOL_ERR_MSG_MAX];
        std::memset(err_code, 0, sizeof(err_code));
        std::memset(err_msg, 0, sizeof(err_msg));

        /* slot->name is the handle's own NUL-terminated kimix::string and
         * call.args_json is a view over the sandbox's canonical JSON string
         * (whose backing storage is NUL-terminated at args_len).  Both stay
         * alive for the whole synchronous submit() call, so the callback can
         * read them directly without per-call copies; neither pointer may be
         * retained past the callback's return. */
        const char *args_ptr = call.args_json.empty() ? "" : call.args_json.data();
        size_t out_result_len = 0;
        const int32_t rc = slot->fn(slot->name.c_str(), args_ptr, call.args_json.size(), result_buf,
                                    result_cap, &out_result_len, err_code, sizeof(err_code), err_msg,
                                    sizeof(err_msg), slot->user);
        if (rc == 0) {
            reply.ok = true;
            if (out_result_len > result_cap) {
                /* The callback claimed more bytes than its buffer holds: hand
                 * the sandbox an oversized payload so it latches the sticky
                 * max_host_result_bytes violation instead of silently
                 * accepting a truncated value. */
                reply.json.assign(result_cap + 1, ' ');
            } else if (out_result_len > 0) {
                reply.json.assign(result_buf, out_result_len);
            }
        } else {
            reply.ok = false;
            reply.error_code.assign(err_code, ffi_qjs_bounded_cstr_len(err_code, sizeof(err_code)));
            reply.error_message.assign(err_msg, ffi_qjs_bounded_cstr_len(err_msg, sizeof(err_msg)));
        }
        push(static_cast<FfiQjsHostReply &&>(reply));
    }

    bool wait(FfiQjsHostReply &out, double deadline_ms, const FfiQjsCancelToken &cancel) override {
        if (_head < _replies.size()) {
            out = static_cast<FfiQjsHostReply &&>(_replies[_head++]);
            if (_head == _replies.size()) {
                _replies.clear();
                _head = 0;
            }
            return true;
        }
        if (cancel.cancelled()) {
            return false;
        }
        if (kimix::Clock::now_ms() >= deadline_ms) {
            return false;
        }
        /* Synchronous callbacks always queue their reply inside submit(), so
         * reaching here with an empty queue means the sandbox bridge and this
         * dispatcher disagree; report failure rather than spinning. */
        return false;
    }

    void cancel_in_flight() override {
        _replies.clear();
        _head = 0;
    }

private:
    const kimix_qjs_tool_slot *find_slot(kimix::string_view name) const {
        for (const kimix_qjs_tool_slot &slot : _sb->slots) {
            if (slot.name.size() == name.size() &&
                (name.empty() || std::memcmp(slot.name.data(), name.data(), name.size()) == 0)) {
                return &slot;
            }
        }
        return nullptr;
    }

    void push(FfiQjsHostReply &&reply) { _replies.push_back(static_cast<FfiQjsHostReply &&>(reply)); }

    kimix_qjs_sandbox *_sb = nullptr;
    kimix::vector<FfiQjsHostReply> _replies;
    size_t _head = 0;
};

/* ------------------------------------------------------------------------- */
/* TypeScript preparation helpers                                            */
/* ------------------------------------------------------------------------- */

kimix::string ffi_qjs_sanitize_chunk_name(kimix::string_view chunk, const char *fallback) {
    size_t start = 0;
    for (size_t i = 0; i < chunk.size(); ++i) {
        if (chunk[i] == '/' || chunk[i] == '\\') {
            start = i + 1;
        }
    }
    kimix::string_view name = chunk.substr(start);
    if (name.empty()) {
        name = kimix::string_view(fallback, std::strlen(fallback));
    }
    kimix::string out;
    const size_t cap = 64;
    for (size_t i = 0; i < name.size() && out.size() < cap; ++i) {
        const unsigned char c = static_cast<unsigned char>(name[i]);
        if (c < 0x20u || c == 0x7Fu) {
            out.push_back('_');
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

/* "<chunk>:<line>: <PREFIX><detail>" -- the same shape the C++ compose_message
 * produces, without pulling in the engine-side internal header. */
kimix::string ffi_qjs_compose_message(const kimix::string &chunk, uint32_t line, FfiQjsStatus status,
                                  kimix::string_view detail) {
    kimix::string out;
    out.append(chunk.data(), chunk.size());
    out.push_back(':');
    char num[32];
    const int n = std::snprintf(num, sizeof(num), "%u", static_cast<unsigned>(line == 0 ? 1 : line));
    if (n > 0) {
        out.append(num, static_cast<size_t>(n));
    }
    out.append(": ", 2);
    const kimix::string_view prefix = kimix::qjs::prefix_for(status);
    out.append(prefix.data(), prefix.size());
    out.append(detail.data(), detail.size());
    return out;
}

int32_t ffi_qjs_status_to_c(FfiQjsStatus status) noexcept {
    switch (status) {
    case FfiQjsStatus::ok: return KIMIX_QJS_OK;
    case FfiQjsStatus::syntax: return KIMIX_QJS_SYNTAX;
    case FfiQjsStatus::typecheck: return KIMIX_QJS_TYPECHECK;
    case FfiQjsStatus::runtime: return KIMIX_QJS_RUNTIME;
    case FfiQjsStatus::memory: return KIMIX_QJS_MEMORY;
    case FfiQjsStatus::timeout: return KIMIX_QJS_TIMEOUT;
    case FfiQjsStatus::cancelled: return KIMIX_QJS_CANCELLED;
    case FfiQjsStatus::limit: return KIMIX_QJS_LIMIT;
    case FfiQjsStatus::worker: return KIMIX_QJS_WORKER;
    case FfiQjsStatus::internal: return KIMIX_QJS_INTERNAL;
    }
    return KIMIX_QJS_INTERNAL;
}

FfiQjsRunMode ffi_qjs_run_mode_from_c(int32_t mode) noexcept {
    return (mode == KIMIX_QJS_MODE_SCRIPT) ? FfiQjsRunMode::script : FfiQjsRunMode::function_body;
}

/* Reset the prepare snapshot: prepare clears value/output and sets the JS (or
 * leaves it empty when no JS is produced).  The message/status are filled by
 * the caller before ffi_qjs_finish_prepare publishes the snapshot. */
void ffi_qjs_begin_prepare_snapshot(kimix_qjs_sandbox *sb) {
    sb->last.status = FfiQjsStatus::typecheck;
    sb->last.message.clear();
    sb->last.value = FfiQjsValue{};
    sb->last.output.clear();
    sb->last.stats = kimix::qjs::Stats{};
    sb->last_js.clear();
    sb->last_js_produced = false;
}

/* Publish the prepare outcome: fill `res` from the handle snapshot and copy
 * message + optional erased JS out of THAT snapshot, no matter how small the
 * caller buffers are.  A too-small buffer reports KIMIX_ERR_OUT_OF_RANGE after
 * the snapshot has been updated, so kimix_qjs_last_* can copy it out without
 * re-running the checker. */
kimix_status ffi_qjs_finish_prepare(kimix_qjs_sandbox *sb, kimix_qjs_result *res, char *js_buf, size_t js_cap,
                            char *msg_buf, size_t msg_cap) {
    res->status = ffi_qjs_status_to_c(sb->last.status);
    ffi_qjs_fill_stats(sb->last.stats, res->stats);
    ffi_qjs_fill_value_kind(sb->last.value, res->value);

    kimix_status rc = KIMIX_OK;
    if (ffi_qjs_copy_out(sb->last.message, msg_buf, msg_cap, &res->message_len) != KIMIX_OK) {
        rc = KIMIX_ERR_OUT_OF_RANGE;
    }
    if (sb->last_js_produced) {
        if (ffi_qjs_copy_out(sb->last_js, js_buf, js_cap, &res->js_len) != KIMIX_OK) {
            rc = KIMIX_ERR_OUT_OF_RANGE;
        }
    } else {
        res->js_len = 0; /* no JS produced: js_buf is left untouched */
    }
    return rc;
}

} // namespace src_api_ffi_qjs
using namespace src_api_ffi_qjs;

/* ========================================================================= */
/* 3. Library / limits / status queries                                      */
/* ========================================================================= */

extern "C" {

uint32_t kimix_qjs_abi_version(void) {
    return KIMIX_API_ABI_VERSION;
}

const char *kimix_qjs_version_string(void) {
    return kimix_api_version_string();
}

kimix_status kimix_qjs_limits_default(kimix_qjs_limits *out) {
    if (out == nullptr) {
        return KIMIX_ERR_INVALID_ARG;
    }
    ffi_qjs_limits_to_c(FfiQjsLimits{}, *out);
    return KIMIX_OK;
}

const char *kimix_qjs_status_name(int32_t status) {
    return kimix::qjs::status_name(static_cast<FfiQjsStatus>(status));
}

/* ========================================================================= */
/* 4. Sandbox lifecycle                                                      */
/* ========================================================================= */

kimix_status kimix_qjs_sandbox_create(const kimix_qjs_limits *limits, kimix_qjs_sandbox **out) {
    if (out == nullptr) {
        return KIMIX_ERR_INVALID_ARG;
    }
    *out = nullptr;
    kimix::unique_ptr<kimix_qjs_sandbox> handle(new (std::nothrow) kimix_qjs_sandbox);
    if (handle == nullptr) {
        return KIMIX_ERR_OUT_OF_MEMORY;
    }
    const FfiQjsLimits parsed = ffi_qjs_limits_from_c(limits);
    handle->sandbox = kimix::qjs::Sandbox(parsed);
    *out = handle.release();
    return KIMIX_OK;
}

kimix_status kimix_qjs_sandbox_destroy(kimix_qjs_sandbox *sb) {
    delete sb; /* NULL is a no-op; operator delete is the mimalloc one */
    return KIMIX_OK;
}

kimix_status kimix_qjs_sandbox_cancel(kimix_qjs_sandbox *sb) {
    if (sb == nullptr) {
        return KIMIX_ERR_INVALID_ARG;
    }
    sb->sandbox.cancel();
    return KIMIX_OK;
}

/* ========================================================================= */
/* 5. Tool binding                                                           */
/* ========================================================================= */

kimix_status kimix_qjs_tool_bind(kimix_qjs_sandbox *sb, const char *name, size_t name_len,
                                 const char *params_schema_json, size_t params_schema_len,
                                 kimix_qjs_tool_fn fn, void *user) {
    if (sb == nullptr || name == nullptr || fn == nullptr) {
        return KIMIX_ERR_INVALID_ARG;
    }
    if (params_schema_json == nullptr && params_schema_len != 0) {
        return KIMIX_ERR_INVALID_ARG;
    }
    kimix::qjs::ToolSpec spec;
    spec.name.assign(name, name_len);
    if (params_schema_json != nullptr && params_schema_len > 0) {
        spec.params_schema.assign(params_schema_json, params_schema_len);
    }
    if (!sb->sandbox.bind_tool(spec)) {
        return KIMIX_ERR_INVALID_ARG;
    }
    kimix_qjs_tool_slot slot;
    slot.name.assign(spec.name);
    slot.fn = fn;
    slot.user = user;
    sb->slots.push_back(static_cast<kimix_qjs_tool_slot &&>(slot));
    return KIMIX_OK;
}

/* ========================================================================= */
/* 6. Running JavaScript                                                     */
/* ========================================================================= */

kimix_status kimix_qjs_run(kimix_qjs_sandbox *sb, const char *src, size_t src_len, const char *chunk_name,
                           size_t chunk_name_len, int32_t mode, kimix_qjs_result *res, char *msg_buf,
                           size_t msg_cap, char *output_buf, size_t output_cap, char *value_buf,
                           size_t value_cap) {
    if (sb == nullptr || res == nullptr) {
        return KIMIX_ERR_INVALID_ARG;
    }
    if (src == nullptr && src_len != 0) {
        return KIMIX_ERR_INVALID_ARG;
    }
    if (chunk_name == nullptr && chunk_name_len != 0) {
        return KIMIX_ERR_INVALID_ARG;
    }
    if (mode != KIMIX_QJS_MODE_FUNCTION_BODY && mode != KIMIX_QJS_MODE_SCRIPT) {
        return KIMIX_ERR_INVALID_ARG;
    }
    std::memset(res, 0, sizeof(*res));

    FfiQjsRunSpec spec;
    spec.language = kimix::qjs::Language::javascript; /* JS ONLY: no TS path here */
    spec.mode = ffi_qjs_run_mode_from_c(mode);
    if (src != nullptr) {
        spec.source = kimix::string_view(src, src_len);
    } else {
        spec.source = kimix::string_view("", 0);
    }
    if (chunk_name != nullptr && chunk_name_len > 0) {
        spec.chunk_name = kimix::string_view(chunk_name, chunk_name_len);
    }

    qjs_sync_dispatcher dispatcher(sb);
    kimix::qjs::Result result = sb->sandbox.run(spec, dispatcher);

    /* Move the run outcome into the handle snapshot (no extra copies) and
     * publish res/caller buffers from THAT snapshot. */
    sb->last = static_cast<kimix::qjs::Result &&>(result);
    sb->last_js.clear();
    sb->last_js_produced = false;

    res->status = ffi_qjs_status_to_c(sb->last.status);
    ffi_qjs_fill_stats(sb->last.stats, res->stats);
    ffi_qjs_fill_value_kind(sb->last.value, res->value);

    kimix_status rc = KIMIX_OK;
    if (ffi_qjs_copy_out(sb->last.message, msg_buf, msg_cap, &res->message_len) != KIMIX_OK) {
        rc = KIMIX_ERR_OUT_OF_RANGE;
    }
    if (ffi_qjs_copy_out(sb->last.output, output_buf, output_cap, &res->output_len) != KIMIX_OK) {
        rc = KIMIX_ERR_OUT_OF_RANGE;
    }
    if (sb->last.value.kind == FfiQjsValue::Kind::string || sb->last.value.kind == FfiQjsValue::Kind::json) {
        if (ffi_qjs_copy_value_text(sb->last.value.s, res->value, value_buf, value_cap) != KIMIX_OK) {
            rc = KIMIX_ERR_OUT_OF_RANGE;
        }
    }
    return rc;
}

/* ========================================================================= */
/* 7. TypeScript: mandatory static check + erasure                           */
/* ========================================================================= */

kimix_status kimix_qjs_typescript_prepare(kimix_qjs_sandbox *sb, const char *src, size_t src_len,
                                          const char *chunk_name, size_t chunk_name_len, int32_t mode,
                                          kimix_qjs_tscheck_fn checker, void *user, kimix_qjs_result *res,
                                          char *js_buf, size_t js_cap, char *msg_buf, size_t msg_cap) {
    if (sb == nullptr || res == nullptr) {
        return KIMIX_ERR_INVALID_ARG;
    }
    if (src == nullptr && src_len != 0) {
        return KIMIX_ERR_INVALID_ARG;
    }
    if (chunk_name == nullptr && chunk_name_len != 0) {
        return KIMIX_ERR_INVALID_ARG;
    }
    if (mode != KIMIX_QJS_MODE_FUNCTION_BODY && mode != KIMIX_QJS_MODE_SCRIPT) {
        return KIMIX_ERR_INVALID_ARG;
    }
    std::memset(res, 0, sizeof(*res));
    ffi_qjs_fill_value_kind(FfiQjsValue{}, res->value);
    ffi_qjs_begin_prepare_snapshot(sb);

    const kimix::string_view source_view = (src != nullptr) ? kimix::string_view(src, src_len)
                                                            : kimix::string_view("", 0);
    const kimix::string_view chunk_view = (chunk_name != nullptr && chunk_name_len > 0)
                                              ? kimix::string_view(chunk_name, chunk_name_len)
                                              : kimix::string_view("script.ts", 9);
    const kimix::string chunk = ffi_qjs_sanitize_chunk_name(chunk_view, "script.ts");
    const size_t max_source_bytes = sb->sandbox.limits().max_source_bytes;

    /* Step 1: size / UTF-8 / suppression-directive precheck.  A rejection here
     * never invokes the checker. */
    kimix::qjs::TsCheckResult pre;
    if (!kimix::qjs::precheck_typescript_source(source_view, kimix::string_view(chunk.data(), chunk.size()),
                                                max_source_bytes, pre)) {
        sb->last.status = FfiQjsStatus::typecheck;
        if (pre.summary.empty()) {
            sb->last.message = ffi_qjs_compose_message(chunk, 1, FfiQjsStatus::typecheck,
                                                       "TypeScript precheck rejected the source");
        } else {
            sb->last.message = static_cast<kimix::string &&>(pre.summary);
        }
        return ffi_qjs_finish_prepare(sb, res, js_buf, js_cap, msg_buf, msg_cap);
    }

    /* Step 2: mandatory independent static check.  A missing checker is
     * fail-closed: no JS is produced. */
    if (checker == nullptr) {
        sb->last.status = FfiQjsStatus::typecheck;
        sb->last.message = ffi_qjs_compose_message(
            chunk, 1, FfiQjsStatus::typecheck, "no TypeScript static checker was provided");
        return ffi_qjs_finish_prepare(sb, res, js_buf, js_cap, msg_buf, msg_cap);
    }
    sb->checker_source.assign(source_view.data(), source_view.size());
    char diag_buf[KIMIX_QJS_TS_DIAG_MAX];
    std::memset(diag_buf, 0, sizeof(diag_buf));
    size_t out_diag_len = 0;
    const int32_t check_rc = checker(sb->checker_source.c_str(), sb->checker_source.size(), chunk.c_str(), mode,
                                     diag_buf, sizeof(diag_buf), &out_diag_len, user);
    if (check_rc != 0) {
        sb->last.status = FfiQjsStatus::typecheck;
        size_t dlen = out_diag_len;
        if (dlen > sizeof(diag_buf) - 1) {
            dlen = sizeof(diag_buf) - 1;
        }
        size_t actual = 0;
        while (actual < dlen && diag_buf[actual] != '\0') {
            ++actual;
        }
        kimix::string detail(diag_buf, actual);
        if (detail.empty()) {
            detail.assign("TypeScript static check failed");
        }
        sb->last.message = ffi_qjs_compose_message(chunk, 1, FfiQjsStatus::typecheck,
                                                    kimix::string_view(detail.data(), detail.size()));
        return ffi_qjs_finish_prepare(sb, res, js_buf, js_cap, msg_buf, msg_cap);
    }

    /* Step 3: erase the erasable TypeScript subset into plain JavaScript. */
    kimix::qjs::TsStripOptions opts;
    opts.mode = ffi_qjs_run_mode_from_c(mode);
    opts.chunk_name = kimix::string_view(chunk.data(), chunk.size());
    opts.max_source_bytes = max_source_bytes;
    kimix::qjs::TsStripResult stripped = kimix::qjs::strip_typescript(source_view, opts);
    if (!stripped.ok) {
        sb->last.status = FfiQjsStatus::typecheck;
        if (stripped.error.status == FfiQjsStatus::syntax) {
            sb->last.status = FfiQjsStatus::syntax;
        } else if (stripped.error.status == FfiQjsStatus::limit) {
            sb->last.status = FfiQjsStatus::limit;
        } else if (stripped.error.status != FfiQjsStatus::typecheck) {
            sb->last.status = FfiQjsStatus::internal;
        }
        if (stripped.error.message.empty()) {
            sb->last.message = ffi_qjs_compose_message(chunk, 1, stripped.error.status,
                                                       "TypeScript erasure failed");
        } else {
            sb->last.message = static_cast<kimix::string &&>(stripped.error.message);
        }
        return ffi_qjs_finish_prepare(sb, res, js_buf, js_cap, msg_buf, msg_cap);
    }

    sb->last.status = FfiQjsStatus::ok;
    sb->last.message.clear();
    sb->last_js = static_cast<kimix::string &&>(stripped.js);
    sb->last_js_produced = true;
    return ffi_qjs_finish_prepare(sb, res, js_buf, js_cap, msg_buf, msg_cap);
}

/* ========================================================================= */
/* 8. Reading the last run / prepare snapshot (ABI 5, no re-run)             */
/* ========================================================================= */

kimix_status kimix_qjs_last_message(kimix_qjs_sandbox *sb, char *buf, size_t cap, size_t *out_len) {
    if (sb == nullptr) {
        return KIMIX_ERR_INVALID_ARG;
    }
    return ffi_qjs_copy_out(sb->last.message, buf, cap, out_len);
}

kimix_status kimix_qjs_last_output(kimix_qjs_sandbox *sb, char *buf, size_t cap, size_t *out_len) {
    if (sb == nullptr) {
        return KIMIX_ERR_INVALID_ARG;
    }
    return ffi_qjs_copy_out(sb->last.output, buf, cap, out_len);
}

kimix_status kimix_qjs_last_value_text(kimix_qjs_sandbox *sb, char *buf, size_t cap, size_t *out_len) {
    if (sb == nullptr) {
        return KIMIX_ERR_INVALID_ARG;
    }
    return ffi_qjs_copy_out(sb->last.value.s, buf, cap, out_len);
}

kimix_status kimix_qjs_last_js(kimix_qjs_sandbox *sb, char *buf, size_t cap, size_t *out_len) {
    if (sb == nullptr) {
        return KIMIX_ERR_INVALID_ARG;
    }
    return ffi_qjs_copy_out(sb->last_js, buf, cap, out_len);
}

KIMIX_FFI_END
