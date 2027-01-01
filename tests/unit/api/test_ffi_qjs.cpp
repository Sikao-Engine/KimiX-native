/*
 * test_ffi_qjs.cpp -- exercises the QuickJS sandbox C ABI (api/ffi_qjs.h).
 *
 * The suite calls the library through the PUBLIC C headers only (no kimix-core
 * and no kimix-qjs C++ type is referenced anywhere), which is exactly what a
 * foreign binding does.
 *
 * It proves:
 * - the ABI generation (5) and the four published layouts (kimix_qjs_limits
 *   112, kimix_qjs_stats 48, kimix_qjs_value 40, kimix_qjs_result 120 bytes)
 *   with compile-time static_asserts AND runtime expects;
 * - the handle is project-heap memory (kimix::allocate), not CRT memory:
 *   kimix_mem_usable_size(handle) > 0;
 * - null-pointer / invalid-mode argument checks and the create/destroy
 *   lifecycle;
 * - kimix_qjs_run executes JavaScript only (function_body and script), captures
 *   the canonical JSON / scalar value, console output, failure message and
 *   stats, and reports memory_leaked == 0; raw TypeScript is refused by run
 *   with KIMIX_QJS_SYNTAX;
 * - the two-phase caller-owned buffer protocol (NULL -> length,
 *   KIMIX_ERR_OUT_OF_RANGE -> still reports required lengths, proper buffer ->
 *   NUL-terminated copy) and the ABI-5 last_* snapshot accessors, which copy
 *   message/output/value text/prepared JS out of the handle WITHOUT re-running
 *   the script or checker (proven with callback counters);
 * - kimix_qjs_tool_bind installs a synchronous C callback whose canonical JSON
 *   arguments arrive intact and whose result JSON resolves the guest Promise;
 *   a non-zero return rejects with a catchable ToolError (e.name/e.code/
 *   e.message, instanceof ToolError/Error), while uncaught it surfaces as
 *   KIMIX_QJS_RUNTIME;
 * - sticky sandbox limits (max_host_calls, invalid/oversized host result) are
 *   KIMIX_QJS_LIMIT and cannot be swallowed by the script's try/catch;
 * - kimix_qjs_typescript_prepare requires a checker callback (NULL ->
 *   KIMIX_QJS_TYPECHECK, no JS), runs the suppression precheck first
 *   (// @ts-ignore -> KIMIX_QJS_TYPECHECK without calling the checker), maps a
 *   failing checker (non-zero + diagnostics) to KIMIX_QJS_TYPECHECK with no JS,
 *   and on a passing check erases the erasable TypeScript subset into the
 *   caller buffer, which then runs cleanly through kimix_qjs_run;
 * - kimix_qjs_sandbox_destroy tolerates NULL and releases a used handle.
 *
 * Registered in tests/xmake.lua behind has_config("kimix_enable_api"), like
 * every other unit/api suite: with the option off src/api is not part of the
 * configuration at all.
 */
#include "ut/ut.hpp"

#include <api/ffi_common.h>
#include <api/ffi_mem.h> /* kimix_mem_usable_size: the one-heap proof below */
#include <api/ffi_qjs.h>

#include <cstdio>
#include <cstring>

using boost::ut::expect;
using boost::ut::operator""_test;

namespace tests_unit_api_test_ffi_qjs {

/* Every published layout is part of the ABI (ffi_common.h), so a drift must be a
 * build error in a consumer too -- not just in the library's own .cpp. */
static_assert(sizeof(kimix_qjs_limits) == 112, "kimix_qjs_limits must stay 112 bytes on x64/arm64");
static_assert(sizeof(kimix_qjs_stats) == 48, "kimix_qjs_stats must stay 48 bytes on x64/arm64");
static_assert(sizeof(kimix_qjs_value) == 40, "kimix_qjs_value must stay 40 bytes on x64/arm64");
static_assert(sizeof(kimix_qjs_result) == 120, "kimix_qjs_result must stay 120 bytes on x64/arm64");

void copy_text(char *dst, size_t cap, const char *src, size_t len) {
    if (cap == 0) {
        return;
    }
    const size_t n = (len < cap - 1) ? len : cap - 1;
    if (n > 0 && src != nullptr) {
        std::memcpy(dst, src, n);
    }
    dst[n] = '\0';
}

/* ------------------------------------------------------------------ host state
 * Plain data a C callback writes and the test reads. */

struct host_state {
    int calls = 0;
    char last_name[256] = {0};
    char last_args[512] = {0};
    size_t last_args_len = 0;
    const void *last_user = nullptr;
    int fail = 0;
    const char *reply_json = "{\"ok\":true}";
    const char *error_code = "E_FAIL";
    const char *error_message = "something failed";
    int claim_oversize = 0; /* return 0 but claim result_cap + 1 bytes */
};

int32_t tool_cb(const char *name, const char *args_json, size_t args_len, char *result_buf,
                size_t result_cap, size_t *out_result_len, char *err_code_buf, size_t err_code_cap,
                char *err_msg_buf, size_t err_msg_cap, void *user) {
    host_state *st = static_cast<host_state *>(user);
    ++st->calls;
    st->last_user = user;
    copy_text(st->last_name, sizeof(st->last_name), name, std::strlen(name));
    st->last_args_len = args_len;
    copy_text(st->last_args, sizeof(st->last_args), args_json, args_len);
    if (st->fail != 0) {
        copy_text(err_code_buf, err_code_cap, st->error_code, std::strlen(st->error_code));
        copy_text(err_msg_buf, err_msg_cap, st->error_message, std::strlen(st->error_message));
        return 1;
    }
    if (st->claim_oversize != 0) {
        /* Claim more bytes than the result buffer holds (a misbehaving host):
         * the sandbox must turn this into a sticky max_host_result_bytes. */
        *out_result_len = result_cap + 1;
        return 0;
    }
    const size_t n = std::strlen(st->reply_json);
    if (n > result_cap) {
        return 1; /* does not fit: business error */
    }
    if (n > 0) {
        std::memcpy(result_buf, st->reply_json, n);
    }
    *out_result_len = n;
    return 0;
}

struct tscheck_state {
    int calls = 0;
    char last_source[512] = {0};
    char last_chunk[128] = {0};
    int32_t last_mode = -1;
    const void *last_user = nullptr;
    int32_t result = 0; /* 0 = pass, non-zero = fail */
    const char *diag = "TS2322: Type 'string' is not assignable to type 'number'.";
};

int32_t ts_checker_cb(const char *source, size_t source_len, const char *chunk_name, int32_t mode,
                      char *diag_buf, size_t diag_cap, size_t *out_diag_len, void *user) {
    tscheck_state *st = static_cast<tscheck_state *>(user);
    ++st->calls;
    st->last_user = user;
    copy_text(st->last_source, sizeof(st->last_source), source, source_len);
    copy_text(st->last_chunk, sizeof(st->last_chunk), chunk_name,
              (chunk_name != nullptr) ? std::strlen(chunk_name) : 0);
    st->last_mode = mode;
    if (st->result != 0) {
        const size_t n = std::strlen(st->diag);
        const size_t wall = (diag_cap > 0) ? (diag_cap - 1) : 0;
        const size_t copy = (n < wall) ? n : wall;
        if (diag_cap > 0) {
            if (copy > 0) {
                std::memcpy(diag_buf, st->diag, copy);
            }
            diag_buf[copy] = '\0';
        }
        if (out_diag_len != nullptr) {
            *out_diag_len = copy;
        }
    } else if (out_diag_len != nullptr) {
        *out_diag_len = 0;
    }
    return st->result;
}

bool message_has(const char *buf, const char *needle) {
    return buf != nullptr && std::strstr(buf, needle) != nullptr;
}

} // namespace tests_unit_api_test_ffi_qjs
using namespace tests_unit_api_test_ffi_qjs;

int main() {
    // --------------------------------------------------------------- the layouts
    "abi: version, status names and the four published layouts"_test = [] {
        expect(KIMIX_API_ABI_VERSION == 5u)
            << "ABI 5 added the QuickJS version queries and last_* snapshot accessors";
        expect(kimix_api_abi_version() == 5u);
        expect(kimix_api_abi_version() == KIMIX_API_ABI_VERSION);
        expect(kimix_qjs_abi_version() == 5u);
        expect(kimix_qjs_abi_version() == KIMIX_API_ABI_VERSION);
        expect(kimix_qjs_version_string() != nullptr);
        expect(std::strcmp(kimix_qjs_version_string(), kimix_api_version_string()) == 0);
        expect(sizeof(kimix_qjs_limits) == 112u);
        expect(sizeof(kimix_qjs_stats) == 48u);
        expect(sizeof(kimix_qjs_value) == 40u);
        expect(sizeof(kimix_qjs_result) == 120u);

        expect(std::strcmp(kimix_qjs_status_name(KIMIX_QJS_OK), "ok") == 0);
        expect(std::strcmp(kimix_qjs_status_name(KIMIX_QJS_SYNTAX), "syntax") == 0);
        expect(std::strcmp(kimix_qjs_status_name(KIMIX_QJS_TYPECHECK), "typecheck") == 0);
        expect(std::strcmp(kimix_qjs_status_name(KIMIX_QJS_RUNTIME), "runtime") == 0);
        expect(std::strcmp(kimix_qjs_status_name(KIMIX_QJS_MEMORY), "memory") == 0);
        expect(std::strcmp(kimix_qjs_status_name(KIMIX_QJS_TIMEOUT), "timeout") == 0);
        expect(std::strcmp(kimix_qjs_status_name(KIMIX_QJS_CANCELLED), "cancelled") == 0);
        expect(std::strcmp(kimix_qjs_status_name(KIMIX_QJS_LIMIT), "limit") == 0);
        expect(std::strcmp(kimix_qjs_status_name(KIMIX_QJS_WORKER), "worker") == 0);
        expect(std::strcmp(kimix_qjs_status_name(KIMIX_QJS_INTERNAL), "internal") == 0);
        expect(std::strcmp(kimix_qjs_status_name(1234), "unknown") == 0);

        expect(kimix_qjs_limits_default(nullptr) == KIMIX_ERR_INVALID_ARG);
        kimix_qjs_limits limits;
        std::memset(&limits, 0xAA, sizeof(limits));
        expect(kimix_qjs_limits_default(&limits) == KIMIX_OK);
        expect(limits.max_source_bytes == 128u * 1024u);
        expect(limits.max_memory_bytes == 64u * 1024u * 1024u);
        expect(limits.max_stack_bytes == 2u * 1024u * 1024u);
        expect(limits.max_output_bytes == 32u * 1024u);
        expect(limits.max_result_bytes == 256u * 1024u);
        expect(limits.max_string_bytes == 1024u * 1024u);
        expect(limits.max_host_arg_bytes == 64u * 1024u);
        expect(limits.max_host_result_bytes == 1024u * 1024u);
        expect(limits.max_result_depth == 32u);
        expect(limits.max_result_nodes == 100000u);
        expect(limits.max_host_calls == 256u);
        expect(limits.max_in_flight_host_calls == 8u);
        expect(limits.max_js_ms == 3000.0);
        expect(limits.max_wall_ms == 20000.0);
        expect(limits.cancel_grace_ms == 200.0);
        expect(limits.max_microtask_jobs == 100000u);
    };

    // --------------------------------------------------- argument validation
    "args: null pointers and invalid modes are refused"_test = [] {
        kimix_qjs_sandbox *sb = nullptr;
        expect(kimix_qjs_sandbox_create(nullptr, nullptr) == KIMIX_ERR_INVALID_ARG);
        expect(kimix_qjs_sandbox_create(nullptr, &sb) == KIMIX_OK);
        expect(sb != nullptr);
        expect(kimix_mem_usable_size(sb) > 0u) << "the sandbox handle must be project-heap memory";

        expect(kimix_qjs_sandbox_destroy(nullptr) == KIMIX_OK);
        expect(kimix_qjs_sandbox_cancel(nullptr) == KIMIX_ERR_INVALID_ARG);
        expect(kimix_qjs_sandbox_cancel(sb) == KIMIX_OK);

        host_state st;
        expect(kimix_qjs_tool_bind(nullptr, "a", 1, nullptr, 0, tool_cb, &st) == KIMIX_ERR_INVALID_ARG);
        expect(kimix_qjs_tool_bind(sb, nullptr, 0, nullptr, 0, tool_cb, &st) == KIMIX_ERR_INVALID_ARG);
        expect(kimix_qjs_tool_bind(sb, "a", 1, nullptr, 0, nullptr, &st) == KIMIX_ERR_INVALID_ARG);
        expect(kimix_qjs_tool_bind(sb, "", 0, nullptr, 0, tool_cb, &st) == KIMIX_ERR_INVALID_ARG);
        expect(kimix_qjs_tool_bind(sb, "1bad", 4, nullptr, 0, tool_cb, &st) == KIMIX_ERR_INVALID_ARG);
        expect(kimix_qjs_tool_bind(sb, "a.__proto__", 11, nullptr, 0, tool_cb, &st) ==
               KIMIX_ERR_INVALID_ARG);
        expect(kimix_qjs_tool_bind(sb, "a.constructor", 13, nullptr, 0, tool_cb, &st) ==
               KIMIX_ERR_INVALID_ARG);
        expect(kimix_qjs_tool_bind(sb, "a..b", 4, nullptr, 0, tool_cb, &st) == KIMIX_ERR_INVALID_ARG);
        expect(kimix_qjs_tool_bind(sb, "a", 1, nullptr, 3, tool_cb, &st) == KIMIX_ERR_INVALID_ARG);

        kimix_qjs_result res;
        char msg[256] = {0};
        expect(kimix_qjs_run(nullptr, "return 1;", 9, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY, &res, msg,
                             sizeof(msg), nullptr, 0, nullptr, 0) == KIMIX_ERR_INVALID_ARG);
        expect(kimix_qjs_run(sb, "return 1;", 9, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY, nullptr, msg,
                             sizeof(msg), nullptr, 0, nullptr, 0) == KIMIX_ERR_INVALID_ARG);
        expect(kimix_qjs_run(sb, nullptr, 3, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY, &res, msg,
                             sizeof(msg), nullptr, 0, nullptr, 0) == KIMIX_ERR_INVALID_ARG);
        expect(kimix_qjs_run(sb, "return 1;", 9, nullptr, 3, KIMIX_QJS_MODE_FUNCTION_BODY, &res, msg,
                             sizeof(msg), nullptr, 0, nullptr, 0) == KIMIX_ERR_INVALID_ARG);
        expect(kimix_qjs_run(sb, "return 1;", 9, nullptr, 0, 77, &res, msg, sizeof(msg), nullptr, 0, nullptr,
                             0) == KIMIX_ERR_INVALID_ARG);

        expect(kimix_qjs_typescript_prepare(nullptr, "return 1;", 9, nullptr, 0,
                                            KIMIX_QJS_MODE_FUNCTION_BODY, nullptr, nullptr, &res, msg,
                                            sizeof(msg), msg, sizeof(msg)) == KIMIX_ERR_INVALID_ARG);
        expect(kimix_qjs_typescript_prepare(sb, "return 1;", 9, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY,
                                            nullptr, nullptr, nullptr, msg, sizeof(msg), msg,
                                            sizeof(msg)) == KIMIX_ERR_INVALID_ARG);
        expect(kimix_qjs_typescript_prepare(sb, "return 1;", 9, nullptr, 0, 55, nullptr, nullptr, &res,
                                            msg, sizeof(msg), msg, sizeof(msg)) == KIMIX_ERR_INVALID_ARG);

        expect(kimix_qjs_sandbox_destroy(sb) == KIMIX_OK);
    };

    // --------------------------------------------------------------- run basics
    "run: function_body, script, scalars, JSON and console output"_test = [] {
        kimix_qjs_sandbox *sb = nullptr;
        expect(kimix_qjs_sandbox_create(nullptr, &sb) == KIMIX_OK);
        kimix_qjs_result res;
        char msg[512];

        {
            const char src[] = "return 1 + 1;";
            std::memset(&res, 0, sizeof(res));
            expect(kimix_qjs_run(sb, src, sizeof(src) - 1, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY, &res,
                                 msg, sizeof(msg), nullptr, 0, nullptr, 0) == KIMIX_OK);
            expect(res.status == KIMIX_QJS_OK) << msg;
            expect(res.value.kind == KIMIX_QJS_VALUE_NUMBER);
            expect(res.value.d == 2.0);
            expect(res.value.text == nullptr);
            expect(res.value.text_len == 0u);
            expect(res.message_len == 0u);
            expect(res.output_len == 0u);
            expect(res.stats.memory_leaked == 0u);
            expect(res.stats.host_calls == 0u);
            expect(res.stats.wall_ms >= 0.0);
        }
        {
            const char src[] = "1 + 2";
            std::memset(&res, 0, sizeof(res));
            expect(kimix_qjs_run(sb, src, sizeof(src) - 1, nullptr, 0, KIMIX_QJS_MODE_SCRIPT, &res, msg,
                                 sizeof(msg), nullptr, 0, nullptr, 0) == KIMIX_OK);
            expect(res.status == KIMIX_QJS_OK) << msg;
            expect(res.value.kind == KIMIX_QJS_VALUE_NUMBER);
            expect(res.value.d == 3.0);
            expect(res.stats.memory_leaked == 0u);
        }
        {
            const char src[] = "return null;";
            expect(kimix_qjs_run(sb, src, sizeof(src) - 1, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY, &res,
                                 msg, sizeof(msg), nullptr, 0, nullptr, 0) == KIMIX_OK);
            expect(res.status == KIMIX_QJS_OK) << msg;
            expect(res.value.kind == KIMIX_QJS_VALUE_NULL);
        }
        {
            const char src[] = "return true;";
            expect(kimix_qjs_run(sb, src, sizeof(src) - 1, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY, &res,
                                 msg, sizeof(msg), nullptr, 0, nullptr, 0) == KIMIX_OK);
            expect(res.status == KIMIX_QJS_OK) << msg;
            expect(res.value.kind == KIMIX_QJS_VALUE_BOOL);
            expect(res.value.b == 1u);
        }
        {
            const char src[] = "return \"hello\";";
            char value_buf[32] = {0};
            expect(kimix_qjs_run(sb, src, sizeof(src) - 1, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY, &res,
                                 msg, sizeof(msg), nullptr, 0, value_buf, sizeof(value_buf)) == KIMIX_OK);
            expect(res.status == KIMIX_QJS_OK) << msg;
            expect(res.value.kind == KIMIX_QJS_VALUE_STRING);
            expect(res.value.text == value_buf);
            expect(res.value.text_len == 5u);
            expect(std::strcmp(value_buf, "hello") == 0);
        }
        {
            /* Object -> canonical JSON (keys sorted, minified); two-phase value. */
            const char src[] = "return {b: 2, a: 1};";
            std::memset(&res, 0, sizeof(res));
            expect(kimix_qjs_run(sb, src, sizeof(src) - 1, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY, &res,
                                 msg, sizeof(msg), nullptr, 0, nullptr, 0) == KIMIX_OK);
            expect(res.status == KIMIX_QJS_OK) << msg;
            expect(res.value.kind == KIMIX_QJS_VALUE_JSON);
            expect(res.value.text == nullptr);
            expect(res.value.text_len == 13u);
            char value_buf[64];
            std::memset(value_buf, 0x5A, sizeof(value_buf));
            kimix_qjs_result res2;
            expect(kimix_qjs_run(sb, src, sizeof(src) - 1, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY, &res2,
                                 msg, sizeof(msg), nullptr, 0, value_buf, 5) == KIMIX_ERR_OUT_OF_RANGE);
            expect(res2.status == KIMIX_QJS_OK) << msg;
            expect(res2.value.kind == KIMIX_QJS_VALUE_JSON);
            expect(res2.value.text_len == 13u);
            expect(res2.value.text == nullptr);
            expect(static_cast<unsigned char>(value_buf[0]) == 0x5Au) << "a too-small buffer is untouched";
            kimix_qjs_result res3;
            expect(kimix_qjs_run(sb, src, sizeof(src) - 1, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY, &res3,
                                 msg, sizeof(msg), nullptr, 0, value_buf, sizeof(value_buf)) == KIMIX_OK);
            expect(res3.status == KIMIX_QJS_OK) << msg;
            expect(res3.value.text == value_buf);
            expect(std::strcmp(value_buf, "{\"a\":1,\"b\":2}") == 0);
        }
        {
            /* Captured console output, two-phase. */
            const char src[] = "console.log(\"hi\"); return 1;";
            std::memset(&res, 0, sizeof(res));
            expect(kimix_qjs_run(sb, src, sizeof(src) - 1, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY, &res,
                                 msg, sizeof(msg), nullptr, 0, nullptr, 0) == KIMIX_OK);
            expect(res.status == KIMIX_QJS_OK) << msg;
            expect(res.output_len == 3u);
            char out_buf[16] = {0};
            kimix_qjs_result res2;
            expect(kimix_qjs_run(sb, src, sizeof(src) - 1, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY, &res2,
                                 msg, sizeof(msg), out_buf, sizeof(out_buf), nullptr,
                                 0) == KIMIX_OK);
            expect(res2.output_len == 3u);
            expect(std::strcmp(out_buf, "hi\n") == 0);
            expect(res2.stats.memory_leaked == 0u);
        }
        expect(kimix_qjs_sandbox_destroy(sb) == KIMIX_OK);
    };

    // ------------------------------------------------------------ error paths
    "run: syntax, runtime, raw TypeScript refused, two-phase message"_test = [] {
        kimix_qjs_sandbox *sb = nullptr;
        expect(kimix_qjs_sandbox_create(nullptr, &sb) == KIMIX_OK);
        kimix_qjs_result res;
        char msg[512];

        {
            const char src[] = "return (;";
            expect(kimix_qjs_run(sb, src, sizeof(src) - 1, "bad.js", 6, KIMIX_QJS_MODE_FUNCTION_BODY, &res,
                                 nullptr, 0, nullptr, 0, nullptr, 0) == KIMIX_OK);
            expect(res.status == KIMIX_QJS_SYNTAX);
            expect(res.message_len > 0u);
            expect(kimix_qjs_run(sb, src, sizeof(src) - 1, "bad.js", 6, KIMIX_QJS_MODE_FUNCTION_BODY, &res,
                                 msg, 8, nullptr, 0, nullptr, 0) == KIMIX_ERR_OUT_OF_RANGE);
            expect(res.message_len > 0u) << "a too-small message buffer still reports the length";
            expect(kimix_qjs_run(sb, src, sizeof(src) - 1, "bad.js", 6, KIMIX_QJS_MODE_FUNCTION_BODY, &res,
                                 msg, sizeof(msg), nullptr, 0, nullptr, 0) == KIMIX_OK);
            expect(res.status == KIMIX_QJS_SYNTAX);
            expect(message_has(msg, "SYNTAX:")) << msg;
            expect(message_has(msg, "bad.js")) << msg;
            expect(res.stats.memory_leaked == 0u);
        }
        {
            const char src[] = "throw new Error(\"boom\");";
            expect(kimix_qjs_run(sb, src, sizeof(src) - 1, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY, &res,
                                 msg, sizeof(msg), nullptr, 0, nullptr, 0) == KIMIX_OK);
            expect(res.status == KIMIX_QJS_RUNTIME);
            expect(message_has(msg, "RUNTIME:")) << msg;
            expect(message_has(msg, "boom")) << msg;
            expect(res.value.kind == KIMIX_QJS_VALUE_NULL);
            expect(res.stats.memory_leaked == 0u);
        }
        {
            /* kimix_qjs_run is JS only: a TypeScript annotation is a syntax
             * error, proof raw TS cannot sneak through the run entry point. */
            const char src[] = "const x: number = 1;\nreturn x;";
            expect(kimix_qjs_run(sb, src, sizeof(src) - 1, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY, &res,
                                 msg, sizeof(msg), nullptr, 0, nullptr, 0) == KIMIX_OK);
            expect(res.status == KIMIX_QJS_SYNTAX) << "raw TypeScript must not be accepted by run";
            expect(message_has(msg, "SYNTAX:")) << msg;
            expect(res.stats.memory_leaked == 0u);
        }
        expect(kimix_qjs_sandbox_destroy(sb) == KIMIX_OK);
    };

    // -------------------------------------------------------------- tool callbacks
    "tool: canonical args, result JSON, catchable ToolError and uncaught failure"_test = [] {
        host_state st;
        kimix_qjs_sandbox *sb = nullptr;
        expect(kimix_qjs_sandbox_create(nullptr, &sb) == KIMIX_OK);
        const char schema[] = "{\"type\":\"object\"}";
        expect(kimix_qjs_tool_bind(sb, "math.add", 8, schema, sizeof(schema) - 1, &tool_cb, &st) ==
               KIMIX_OK);
        expect(kimix_qjs_tool_bind(sb, "math.add", 8, schema, sizeof(schema) - 1, &tool_cb, &st) ==
               KIMIX_ERR_INVALID_ARG)
            << "a duplicate tool binding is refused";
        expect(kimix_qjs_tool_bind(sb, "math", 4, nullptr, 0, &tool_cb, &st) == KIMIX_ERR_INVALID_ARG)
            << "a prefix collision (math vs math.add) is refused";

        kimix_qjs_result res;
        char msg[512];
        char value_buf[256];

        st.reply_json = "{\"sum\":5}";
        {
            const char src[] = "return await tools.math.add({b: 3, a: 2});";
            expect(kimix_qjs_run(sb, src, sizeof(src) - 1, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY, &res,
                                 msg, sizeof(msg), nullptr, 0, value_buf, sizeof(value_buf)) == KIMIX_OK);
            expect(res.status == KIMIX_QJS_OK) << msg;
            expect(res.value.kind == KIMIX_QJS_VALUE_JSON);
            expect(std::strcmp(value_buf, "{\"sum\":5}") == 0) << value_buf;
            expect(res.stats.host_calls == 1u);
            expect(res.stats.memory_leaked == 0u);
            expect(st.calls == 1);
            expect(st.last_user == &st);
            expect(std::strcmp(st.last_name, "math.add") == 0) << st.last_name;
            expect(std::strcmp(st.last_args, "{\"a\":2,\"b\":3}") == 0) << st.last_args;
            expect(st.last_args_len == 13u);
        }
        {
            /* Zero arguments are handed to the callback as "{}". */
            const char src[] = "return await tools.math.add();";
            st.reply_json = "42";
            expect(kimix_qjs_run(sb, src, sizeof(src) - 1, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY, &res,
                                 msg, sizeof(msg), nullptr, 0, nullptr, 0) == KIMIX_OK);
            expect(res.status == KIMIX_QJS_OK) << msg;
            expect(res.value.kind == KIMIX_QJS_VALUE_NUMBER);
            expect(res.value.d == 42.0);
            expect(std::strcmp(st.last_args, "{}") == 0) << st.last_args;
            expect(st.calls == 2);
        }
        {
            /* Business failure: catchable ToolError with code/message. */
            st.fail = 1;
            st.error_code = "NOT_FOUND";
            st.error_message = "item missing";
            const char src[] =
                "try { await tools.math.add({}); return \"no\"; } catch (e) { "
                "return e.name + \"|\" + e.code + \"|\" + e.message + \"|\" + (e instanceof ToolError) + \"|\" + (e instanceof Error); }";
            expect(kimix_qjs_run(sb, src, sizeof(src) - 1, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY, &res,
                                 msg, sizeof(msg), nullptr, 0, value_buf, sizeof(value_buf)) == KIMIX_OK);
            expect(res.status == KIMIX_QJS_OK) << msg;
            expect(res.value.kind == KIMIX_QJS_VALUE_STRING);
            expect(std::strcmp(value_buf, "ToolError|NOT_FOUND|item missing|true|true") == 0)
                << value_buf;
            expect(res.stats.host_calls == 1u);
            expect(res.stats.memory_leaked == 0u);
            st.fail = 0;
        }
        {
            /* Uncaught business failure surfaces as RUNTIME with ToolError text. */
            st.fail = 1;
            const char src[] = "await tools.math.add({});";
            expect(kimix_qjs_run(sb, src, sizeof(src) - 1, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY, &res,
                                 msg, sizeof(msg), nullptr, 0, nullptr, 0) == KIMIX_OK);
            expect(res.status == KIMIX_QJS_RUNTIME) << msg;
            expect(message_has(msg, "ToolError")) << msg;
            expect(message_has(msg, "item missing")) << msg;
            expect(res.stats.memory_leaked == 0u);
            st.fail = 0;
        }
        expect(kimix_qjs_sandbox_destroy(sb) == KIMIX_OK);
    };

    // ----------------------------------------------------------- sticky limits
    "limits: max_host_calls, invalid result JSON and oversized result are sticky"_test = [] {
        {
            kimix_qjs_limits limits;
            expect(kimix_qjs_limits_default(&limits) == KIMIX_OK);
            limits.max_host_calls = 1;
            host_state st;
            kimix_qjs_sandbox *sb = nullptr;
            expect(kimix_qjs_sandbox_create(&limits, &sb) == KIMIX_OK);
            expect(kimix_qjs_tool_bind(sb, "p", 1, nullptr, 0, &tool_cb, &st) == KIMIX_OK);
            const char src[] =
                "try { await tools.p({}); await tools.p({}); return \"survived\"; } catch (e) { return \"caught\"; }";
            kimix_qjs_result res;
            char msg[512];
            expect(kimix_qjs_run(sb, src, sizeof(src) - 1, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY, &res,
                                 msg, sizeof(msg), nullptr, 0, nullptr, 0) == KIMIX_OK);
            expect(res.status == KIMIX_QJS_LIMIT) << msg;
            expect(message_has(msg, "LIMIT:")) << msg;
            expect(message_has(msg, "max_host_calls")) << msg;
            expect(res.stats.memory_leaked == 0u);
            expect(kimix_qjs_sandbox_destroy(sb) == KIMIX_OK);
        }
        {
            host_state st;
            st.reply_json = "{bad";
            kimix_qjs_sandbox *sb = nullptr;
            expect(kimix_qjs_sandbox_create(nullptr, &sb) == KIMIX_OK);
            expect(kimix_qjs_tool_bind(sb, "p", 1, nullptr, 0, &tool_cb, &st) == KIMIX_OK);
            const char src[] = "try { await tools.p({}); return \"survived\"; } catch (e) { return \"caught\"; }";
            kimix_qjs_result res;
            char msg[512];
            expect(kimix_qjs_run(sb, src, sizeof(src) - 1, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY, &res,
                                 msg, sizeof(msg), nullptr, 0, nullptr, 0) == KIMIX_OK);
            expect(res.status == KIMIX_QJS_LIMIT) << msg;
            expect(message_has(msg, "LIMIT:")) << msg;
            expect(res.stats.memory_leaked == 0u);
            expect(kimix_qjs_sandbox_destroy(sb) == KIMIX_OK);
        }
        {
            kimix_qjs_limits limits;
            expect(kimix_qjs_limits_default(&limits) == KIMIX_OK);
            limits.max_host_result_bytes = 8;
            host_state st;
            st.claim_oversize = 1;
            kimix_qjs_sandbox *sb = nullptr;
            expect(kimix_qjs_sandbox_create(&limits, &sb) == KIMIX_OK);
            expect(kimix_qjs_tool_bind(sb, "p", 1, nullptr, 0, &tool_cb, &st) == KIMIX_OK);
            const char src[] = "try { await tools.p({}); return \"survived\"; } catch (e) { return \"caught\"; }";
            kimix_qjs_result res;
            char msg[512];
            expect(kimix_qjs_run(sb, src, sizeof(src) - 1, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY, &res,
                                 msg, sizeof(msg), nullptr, 0, nullptr, 0) == KIMIX_OK);
            expect(res.status == KIMIX_QJS_LIMIT) << msg;
            expect(message_has(msg, "max_host_result_bytes")) << msg;
            expect(res.stats.memory_leaked == 0u);
            expect(kimix_qjs_sandbox_destroy(sb) == KIMIX_OK);
        }
    };

    // ------------------------------------------------------------- TypeScript
    "typescript_prepare: checker mandatory, precheck, erasure then run"_test = [] {
        kimix_qjs_sandbox *sb = nullptr;
        expect(kimix_qjs_sandbox_create(nullptr, &sb) == KIMIX_OK);
        kimix_qjs_result res;
        char js_buf[1024];
        char msg[1024];

        const char ts_pass[] = "const x: number = 2;\nreturn x + 1;";
        {
            /* (1) NULL checker -> KIMIX_QJS_TYPECHECK and NO JS written. */
            std::memset(js_buf, 0x5A, sizeof(js_buf));
            std::memset(&res, 0, sizeof(res));
            expect(kimix_qjs_typescript_prepare(sb, ts_pass, sizeof(ts_pass) - 1, "case.ts", 7,
                                                KIMIX_QJS_MODE_FUNCTION_BODY, nullptr, nullptr, &res,
                                                js_buf, sizeof(js_buf), msg, sizeof(msg)) == KIMIX_OK);
            expect(res.status == KIMIX_QJS_TYPECHECK);
            expect(res.js_len == 0u);
            expect(static_cast<unsigned char>(js_buf[0]) == 0x5Au) << "no JS may be written without a checker";
            expect(message_has(msg, "TYPECHECK:")) << msg;
            expect(message_has(msg, "checker")) << msg;
        }
        {
            /* (2) Failing checker -> KIMIX_QJS_TYPECHECK + diagnostics, no JS. */
            tscheck_state st_fail;
            st_fail.result = 1;
            std::memset(js_buf, 0x5A, sizeof(js_buf));
            std::memset(&res, 0, sizeof(res));
            expect(kimix_qjs_typescript_prepare(sb, ts_pass, sizeof(ts_pass) - 1, "case.ts", 7,
                                                KIMIX_QJS_MODE_FUNCTION_BODY, &ts_checker_cb, &st_fail,
                                                &res, js_buf, sizeof(js_buf), msg, sizeof(msg)) == KIMIX_OK);
            expect(res.status == KIMIX_QJS_TYPECHECK);
            expect(res.js_len == 0u);
            expect(static_cast<unsigned char>(js_buf[0]) == 0x5Au) << "no JS may be written when the check fails";
            expect(message_has(msg, "TYPECHECK:")) << msg;
            expect(message_has(msg, "TS2322")) << msg;
            expect(st_fail.calls == 1);
            expect(st_fail.last_user == &st_fail);
            expect(st_fail.last_mode == KIMIX_QJS_MODE_FUNCTION_BODY);
            expect(std::strcmp(st_fail.last_chunk, "case.ts") == 0) << st_fail.last_chunk;
            expect(std::strcmp(st_fail.last_source, ts_pass) == 0) << st_fail.last_source;
        }
        {
            /* (3) Suppression directive -> precheck rejects WITHOUT calling
             * the checker, and no JS is produced. */
            const char ts_suppressed[] = "const x: number = 1; // @ts-ignore\nreturn x;";
            tscheck_state st_pass;
            st_pass.result = 0;
            std::memset(js_buf, 0x5A, sizeof(js_buf));
            std::memset(&res, 0, sizeof(res));
            expect(kimix_qjs_typescript_prepare(sb, ts_suppressed, sizeof(ts_suppressed) - 1, "case.ts", 7,
                                                KIMIX_QJS_MODE_FUNCTION_BODY, &ts_checker_cb, &st_pass,
                                                &res, js_buf, sizeof(js_buf), msg,
                                                sizeof(msg)) == KIMIX_OK);
            expect(res.status == KIMIX_QJS_TYPECHECK);
            expect(res.js_len == 0u);
            expect(static_cast<unsigned char>(js_buf[0]) == 0x5Au);
            expect(message_has(msg, "TS-SUPPRESS")) << msg;
            expect(st_pass.calls == 0) << "the precheck must reject before the checker runs";
        }
        {
            /* (4) Passing checker -> erased JS (same length, spaces), which
             * runs through kimix_qjs_run. */
            tscheck_state st_pass;
            st_pass.result = 0;
            std::memset(js_buf, 0, sizeof(js_buf));
            std::memset(&res, 0, sizeof(res));
            expect(kimix_qjs_typescript_prepare(sb, ts_pass, sizeof(ts_pass) - 1, "case.ts", 7,
                                                KIMIX_QJS_MODE_FUNCTION_BODY, &ts_checker_cb, &st_pass,
                                                &res, js_buf, sizeof(js_buf), msg, sizeof(msg)) == KIMIX_OK);
            expect(res.status == KIMIX_QJS_OK) << msg;
            expect(res.js_len == sizeof(ts_pass) - 1u) << "whitespace erasure preserves the byte length";
            expect(st_pass.calls == 1);
            expect(std::strstr(js_buf, ": number") == nullptr) << js_buf;
            expect(std::strstr(js_buf, "const x") != nullptr) << js_buf;

            kimix_qjs_result run_res;
            char run_msg[512];
            expect(kimix_qjs_run(sb, js_buf, res.js_len, "case.ts", 7, KIMIX_QJS_MODE_FUNCTION_BODY,
                                 &run_res, run_msg, sizeof(run_msg), nullptr, 0, nullptr, 0) == KIMIX_OK);
            expect(run_res.status == KIMIX_QJS_OK) << run_msg;
            expect(run_res.value.kind == KIMIX_QJS_VALUE_NUMBER);
            expect(run_res.value.d == 3.0);
            expect(run_res.stats.memory_leaked == 0u);
        }
        {
            /* (5) Two-phase js buffer: NULL learns the length, too-small ->
             * OUT_OF_RANGE with the length still filled, then the real buffer. */
            tscheck_state st_pass;
            st_pass.result = 0;
            std::memset(&res, 0, sizeof(res));
            expect(kimix_qjs_typescript_prepare(sb, ts_pass, sizeof(ts_pass) - 1, "case.ts", 7,
                                                KIMIX_QJS_MODE_FUNCTION_BODY, &ts_checker_cb, &st_pass,
                                                &res, nullptr, 0, nullptr, 0) == KIMIX_OK);
            expect(res.status == KIMIX_QJS_OK);
            const size_t need = res.js_len;
            expect(need == sizeof(ts_pass) - 1u);
            st_pass.calls = 0;
            std::memset(js_buf, 0x5A, sizeof(js_buf));
            expect(kimix_qjs_typescript_prepare(sb, ts_pass, sizeof(ts_pass) - 1, "case.ts", 7,
                                                KIMIX_QJS_MODE_FUNCTION_BODY, &ts_checker_cb, &st_pass,
                                                &res, js_buf, 4, nullptr, 0) == KIMIX_ERR_OUT_OF_RANGE);
            expect(res.status == KIMIX_QJS_OK);
            expect(res.js_len == need);
            expect(static_cast<unsigned char>(js_buf[0]) == 0x5Au);
        }
        {
            /* (6) Interface erasure end-to-end: interface + type annotation ->
             * JS -> run -> 7. */
            const char ts_iface[] = "interface P { x: number }\nconst p: P = { x: 7 };\nreturn p.x;";
            tscheck_state st_pass;
            st_pass.result = 0;
            std::memset(&res, 0, sizeof(res));
            expect(kimix_qjs_typescript_prepare(sb, ts_iface, sizeof(ts_iface) - 1, "iface.ts", 8,
                                                KIMIX_QJS_MODE_FUNCTION_BODY, &ts_checker_cb, &st_pass,
                                                &res, js_buf, sizeof(js_buf), msg, sizeof(msg)) == KIMIX_OK);
            expect(res.status == KIMIX_QJS_OK) << msg;
            expect(res.js_len > 0u);
            kimix_qjs_result run_res;
            char run_msg[512];
            expect(kimix_qjs_run(sb, js_buf, res.js_len, "iface.ts", 8, KIMIX_QJS_MODE_FUNCTION_BODY,
                                 &run_res, run_msg, sizeof(run_msg), nullptr, 0, nullptr, 0) == KIMIX_OK);
            expect(run_res.status == KIMIX_QJS_OK) << run_msg;
            expect(run_res.value.kind == KIMIX_QJS_VALUE_NUMBER);
            expect(run_res.value.d == 7.0);
            expect(run_res.stats.memory_leaked == 0u);
        }
        expect(kimix_qjs_sandbox_destroy(sb) == KIMIX_OK);
    };

    // ------------------------------------------------ ABI 5 last_* snapshot
    "abi5: last_* copies the snapshot without re-running run/prepare"_test = [] {
        size_t len = 0;
        expect(kimix_qjs_last_message(nullptr, nullptr, 0, &len) == KIMIX_ERR_INVALID_ARG);
        expect(kimix_qjs_last_output(nullptr, nullptr, 0, &len) == KIMIX_ERR_INVALID_ARG);
        expect(kimix_qjs_last_value_text(nullptr, nullptr, 0, &len) == KIMIX_ERR_INVALID_ARG);
        expect(kimix_qjs_last_js(nullptr, nullptr, 0, &len) == KIMIX_ERR_INVALID_ARG);

        kimix_qjs_sandbox *sb = nullptr;
        expect(kimix_qjs_sandbox_create(nullptr, &sb) == KIMIX_OK);

        /* A fresh handle has every snapshot field empty; out_len may be NULL. */
        expect(kimix_qjs_last_message(sb, nullptr, 0, &len) == KIMIX_OK);
        expect(len == 0u);
        expect(kimix_qjs_last_output(sb, nullptr, 0, nullptr) == KIMIX_OK);
        expect(kimix_qjs_last_value_text(sb, nullptr, 0, &len) == KIMIX_OK);
        expect(len == 0u);
        expect(kimix_qjs_last_js(sb, nullptr, 0, nullptr) == KIMIX_OK);

        host_state st;
        expect(kimix_qjs_tool_bind(sb, "p", 1, nullptr, 0, &tool_cb, &st) == KIMIX_OK);
        st.reply_json = "\"hello\"";
        kimix_qjs_result res;
        char msg[512];

        /* Phase one: NULL buffers learn every length; the run executes once. */
        const char src[] = "console.log(\"out\"); return await tools.p({a:1});";
        std::memset(&res, 0, sizeof(res));
        expect(kimix_qjs_run(sb, src, sizeof(src) - 1, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY, &res,
                             nullptr, 0, nullptr, 0, nullptr, 0) == KIMIX_OK);
        expect(res.status == KIMIX_QJS_OK) << msg;
        expect(res.message_len == 0u);
        expect(res.output_len == 4u);
        expect(res.value.kind == KIMIX_QJS_VALUE_STRING);
        expect(res.value.text_len == 5u);
        expect(res.value.text == nullptr);
        expect(st.calls == 1);

        /* last_output: phase one, too small untouched + length, real copy, NULL out_len. */
        size_t olen = 0;
        expect(kimix_qjs_last_output(sb, nullptr, 0, &olen) == KIMIX_OK);
        expect(olen == 4u);
        char small[2] = {0x5A, 0x5A};
        expect(kimix_qjs_last_output(sb, small, sizeof(small), &olen) == KIMIX_ERR_OUT_OF_RANGE);
        expect(olen == 4u);
        expect(static_cast<unsigned char>(small[0]) == 0x5Au);
        char out[8] = {0};
        expect(kimix_qjs_last_output(sb, out, sizeof(out), &olen) == KIMIX_OK);
        expect(olen == 4u);
        expect(std::strcmp(out, "out\n") == 0) << out;
        expect(kimix_qjs_last_output(sb, nullptr, 0, nullptr) == KIMIX_OK);

        /* last_value_text: same two-phase contract for a STRING/JSON value. */
        size_t vlen = 0;
        expect(kimix_qjs_last_value_text(sb, nullptr, 0, &vlen) == KIMIX_OK);
        expect(vlen == 5u);
        char val[16] = {0};
        expect(kimix_qjs_last_value_text(sb, val, 4, &vlen) == KIMIX_ERR_OUT_OF_RANGE);
        expect(vlen == 5u);
        expect(kimix_qjs_last_value_text(sb, val, sizeof(val), &vlen) == KIMIX_OK);
        expect(std::strcmp(val, "hello") == 0) << val;

        expect(kimix_qjs_last_message(sb, nullptr, 0, &len) == KIMIX_OK);
        expect(len == 0u);
        expect(kimix_qjs_last_js(sb, nullptr, 0, &len) == KIMIX_OK);
        expect(len == 0u);
        expect(st.calls == 1) << "last_* must not re-run the script/tool";

        /* A too-small buffer on RUN itself answers OUT_OF_RANGE, leaves the
         * buffer untouched, fills every length and updates the snapshot. */
        st.reply_json = "\"zz\"";
        char tiny_out[2] = {0x5A, 0x5A};
        const char src2[] = "console.log(\"again\"); return await tools.p({});";
        std::memset(&res, 0, sizeof(res));
        expect(kimix_qjs_run(sb, src2, sizeof(src2) - 1, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY, &res,
                             nullptr, 0, tiny_out, sizeof(tiny_out), nullptr, 0) == KIMIX_ERR_OUT_OF_RANGE);
        expect(res.status == KIMIX_QJS_OK) << msg;
        expect(res.output_len == 6u);
        expect(static_cast<unsigned char>(tiny_out[0]) == 0x5Au);
        expect(st.calls == 2);
        char again_small[4] = {0x5A, 0x5A, 0x5A, 0x5A};
        expect(kimix_qjs_last_output(sb, again_small, sizeof(again_small), &olen) ==
               KIMIX_ERR_OUT_OF_RANGE);
        expect(static_cast<unsigned char>(again_small[0]) == 0x5Au);
        char out2[16] = {0};
        expect(kimix_qjs_last_output(sb, out2, sizeof(out2), &olen) == KIMIX_OK);
        expect(std::strcmp(out2, "again\n") == 0) << out2;
        expect(st.calls == 2) << "the OUT_OF_RANGE snapshot is copied without re-running";

        /* A failing run's message is snapshotted; an INVALID_ARG run leaves the
         * snapshot untouched. */
        st.fail = 1;
        st.error_code = "E_FAIL";
        st.error_message = "snapshot boom";
        const char fail_src[] = "await tools.p({});";
        std::memset(&res, 0, sizeof(res));
        expect(kimix_qjs_run(sb, fail_src, sizeof(fail_src) - 1, nullptr, 0, KIMIX_QJS_MODE_FUNCTION_BODY,
                             &res, nullptr, 0, nullptr, 0, nullptr, 0) == KIMIX_OK);
        expect(res.status == KIMIX_QJS_RUNTIME) << msg;
        expect(res.message_len > 0u);
        expect(st.calls == 3);
        size_t mlen = 0;
        expect(kimix_qjs_last_message(sb, nullptr, 0, &mlen) == KIMIX_OK);
        expect(mlen == res.message_len);
        char m1[512] = {0};
        expect(kimix_qjs_last_message(sb, m1, 8, &mlen) == KIMIX_ERR_OUT_OF_RANGE);
        expect(mlen == res.message_len);
        expect(kimix_qjs_last_message(sb, m1, sizeof(m1), &mlen) == KIMIX_OK);
        expect(message_has(m1, "RUNTIME:")) << m1;
        expect(message_has(m1, "snapshot boom")) << m1;
        expect(st.calls == 3);
        std::memset(&res, 0, sizeof(res));
        expect(kimix_qjs_run(sb, fail_src, sizeof(fail_src) - 1, nullptr, 0, 1234, &res, nullptr, 0,
                             nullptr, 0, nullptr, 0) == KIMIX_ERR_INVALID_ARG);
        size_t mlen_after = 0;
        expect(kimix_qjs_last_message(sb, nullptr, 0, &mlen_after) == KIMIX_OK);
        expect(mlen_after == mlen) << "an INVALID_ARG call leaves the snapshot untouched";
        expect(st.calls == 3);
        st.fail = 0;

        /* prepare snapshot: JS two-phase + last_js without re-invoking the checker. */
        tscheck_state tst;
        const char ts_pass[] = "const x: number = 2;\nreturn x + 1;";
        std::memset(&res, 0, sizeof(res));
        expect(kimix_qjs_typescript_prepare(sb, ts_pass, sizeof(ts_pass) - 1, "case.ts", 7,
                                            KIMIX_QJS_MODE_FUNCTION_BODY, &ts_checker_cb, &tst, &res,
                                            nullptr, 0, nullptr, 0) == KIMIX_OK);
        expect(res.status == KIMIX_QJS_OK) << msg;
        expect(res.js_len == sizeof(ts_pass) - 1u);
        expect(tst.calls == 1);
        size_t jlen = 0;
        expect(kimix_qjs_last_js(sb, nullptr, 0, &jlen) == KIMIX_OK);
        expect(jlen == res.js_len);
        char js_buf[1024] = {0};
        expect(kimix_qjs_last_js(sb, js_buf, 4, &jlen) == KIMIX_ERR_OUT_OF_RANGE);
        expect(jlen == res.js_len);
        expect(kimix_qjs_last_js(sb, js_buf, sizeof(js_buf), &jlen) == KIMIX_OK);
        expect(jlen == res.js_len);
        expect(std::strlen(js_buf) == jlen);
        expect(std::strstr(js_buf, ": number") == nullptr) << js_buf;
        expect(tst.calls == 1) << "last_js must not re-invoke the checker";
        expect(kimix_qjs_last_message(sb, nullptr, 0, &len) == KIMIX_OK);
        expect(len == 0u);
        expect(kimix_qjs_last_value_text(sb, nullptr, 0, &vlen) == KIMIX_OK);
        expect(vlen == 0u);
        expect(kimix_qjs_last_output(sb, nullptr, 0, &olen) == KIMIX_OK);
        expect(olen == 0u);

        /* prepare failure clears JS and snapshots the TYPECHECK message. */
        tst.result = 1;
        tst.calls = 0;
        std::memset(&res, 0, sizeof(res));
        expect(kimix_qjs_typescript_prepare(sb, ts_pass, sizeof(ts_pass) - 1, "case.ts", 7,
                                            KIMIX_QJS_MODE_FUNCTION_BODY, &ts_checker_cb, &tst, &res,
                                            nullptr, 0, nullptr, 0) == KIMIX_OK);
        expect(res.status == KIMIX_QJS_TYPECHECK) << msg;
        expect(res.js_len == 0u);
        expect(tst.calls == 1);
        expect(kimix_qjs_last_js(sb, nullptr, 0, &jlen) == KIMIX_OK);
        expect(jlen == 0u);
        expect(kimix_qjs_last_message(sb, nullptr, 0, &mlen) == KIMIX_OK);
        expect(mlen > 0u);
        char pmsg[1024] = {0};
        expect(kimix_qjs_last_message(sb, pmsg, sizeof(pmsg), &mlen) == KIMIX_OK);
        expect(message_has(pmsg, "TYPECHECK:")) << pmsg;
        expect(tst.calls == 1);

        /* NULL checker is fail-closed and snapshots TYPECHECK with no JS. */
        tst.calls = 0;
        std::memset(&res, 0, sizeof(res));
        expect(kimix_qjs_typescript_prepare(sb, ts_pass, sizeof(ts_pass) - 1, "case.ts", 7,
                                            KIMIX_QJS_MODE_FUNCTION_BODY, nullptr, nullptr, &res, nullptr,
                                            0, nullptr, 0) == KIMIX_OK);
        expect(res.status == KIMIX_QJS_TYPECHECK) << msg;
        expect(kimix_qjs_last_js(sb, nullptr, 0, &jlen) == KIMIX_OK);
        expect(jlen == 0u);
        expect(kimix_qjs_last_message(sb, pmsg, sizeof(pmsg), &mlen) == KIMIX_OK);
        expect(message_has(pmsg, "checker")) << pmsg;
        expect(tst.calls == 0);
        tst.result = 0;

        expect(kimix_qjs_sandbox_destroy(sb) == KIMIX_OK);
    };

    "destroy: NULL is a no-op"_test = [] { expect(kimix_qjs_sandbox_destroy(nullptr) == KIMIX_OK); };
}
