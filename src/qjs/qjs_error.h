/*
 * qjs_error.h -- INTERNAL: unified message formatting, the sticky violation
 * tracker and bounded extraction of an uncaught JS exception (kimix-qjs).
 *
 * Message format (one place, compose_message):
 *
 *     <chunk>:<line>: <PREFIX><detail>
 *
 * where <chunk> is the sanitized RunSpec::chunk_name (never a host absolute
 * path), <line> is the 1-based source line (1 when unknown), and <PREFIX> is
 * the status prefix of qjs_status.h (e.g. "RUNTIME: ").
 *
 * The sticky model mirrors src/script/script_sticky.cpp: the FIRST sandbox
 * violation (cancelled / timeout / memory / limit / internal) is latched in a
 * StickyState and can never be overwritten.  A script's try/catch may catch a
 * QuickJS exception, but Sandbox::run checks the sticky state after every
 * evaluation and microtask batch and overrides the result.
 *
 * read_js_exception extracts a bounded human-readable detail WITHOUT calling
 * guest-modifiable toString: primitive strings are copied directly, Error
 * objects expose their own data `name` / `message` descriptors, and the
 * QuickJS `stack` value is read through the captured native Error.prototype
 * getter (never a guest getter).  Stack output is capped to 16 frames and the
 * whole detail to kMaxDetailBytes.
 */
#pragma once
#ifndef KIMIX_QJS_ERROR_H
#define KIMIX_QJS_ERROR_H

#include <cstddef>
#include <cstdint>

#include <core/stl/string.h>

#include <qjs/qjs_engine.h>
#include <qjs/qjs_status.h>

namespace kimix::qjs::detail {

enum class ViolationKind : uint8_t {
    none = 0,
    cancelled,
    timeout,
    memory,
    limit,
    internal,
};

struct StickyState {
    Status status = Status::ok;
    ViolationKind kind = ViolationKind::none;
    kimix::string detail; /* raw detail without prefix/location */
    uint32_t line = 1;
    bool set = false;

    [[nodiscard]] bool is_set() const noexcept { return set; }
};

/* Bounds of an exception detail / stack. */
constexpr size_t kMaxDetailBytes = 2048;
constexpr size_t kMaxMessageBytes = 512;
constexpr size_t kMaxStackBytes = 1024;
constexpr uint32_t kMaxStackFrames = 16;

/* Latch the first violation; later calls are ignored. */
void sticky_set(StickyState &state, Status status, kimix::string_view detail, uint32_t line = 1);

/* Convenience: latch only when the sticky state is still empty. */
void sticky_set_if_unset(StickyState &state, Status status, kimix::string_view detail, uint32_t line = 1);

ViolationKind violation_kind_for(Status status) noexcept;

/* Sanitize RunSpec::chunk_name: drop directory components and control bytes,
 * cap the length, default to "script.js". */
kimix::string sanitize_chunk_name(kimix::string_view chunk_name);

/* Compose "<chunk>:<line>: <PREFIX><detail>" (line 1 when 0). */
kimix::string compose_message(kimix::string_view chunk, uint32_t line, Status status,
                              kimix::string_view detail);

struct JsExceptionInfo {
    kimix::string detail; /* bounded "<name>: <message>" plus capped stack lines */
    uint32_t line = 0;    /* 1-based line parsed from the stack, 0 when absent */
};

/* Read an uncaught JS exception without running guest toString / getters.
 * `error_stack_getter` is the native Error.prototype.stack getter captured at
 * environment setup (pass JS_UNDEFINED when unavailable). */
void read_js_exception(JSContext *ctx, JSValueConst exc, JSValueConst error_stack_getter,
                       JsExceptionInfo &out);

/* Best-effort OOM classification of an exception without running guest code:
 * QuickJS throws an uncatchable InternalError with the exact message
 * "out of memory" when either JS_SetMemoryLimit or its allocator denies a
 * request before it reaches our allocator callback. */
[[nodiscard]] bool js_exception_is_oom(JSContext *ctx, JSValueConst exc);

} // namespace kimix::qjs::detail

#endif /* KIMIX_QJS_ERROR_H */
