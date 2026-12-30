/*
 * qjs_status.h -- Status, the message prefixes, Value, Stats and Result of the
 * QuickJS sandbox (kimix-qjs).
 *
 * Every failure of the sandbox is one of the Status codes below plus a MESSAGE
 * that starts with the matching stable, greppable prefix ("SYNTAX: ",
 * "TYPECHECK: ", "RUNTIME: ", "MEMORY: ", "TIMEOUT: ", "CANCELLED: ",
 * "LIMIT: ", "WORKER: ", "INTERNAL: ").  Since P1 every failure message is
 * formatted as "<chunk>:<line>: <PREFIX><detail>" (qjs_error.cpp); the JS value
 * marshalling rules are implemented in qjs_value.cpp and produce canonical
 * JSON for objects/arrays while scalars stay scalar.
 *
 * Nothing here exposes engine types: the public headers of src/qjs never
 * include the vendored QuickJS C header and never mention an interpreter handle
 * or value type.
 */
#pragma once
#ifndef KIMIX_QJS_STATUS_H
#define KIMIX_QJS_STATUS_H

#include <cstddef>
#include <cstdint>

#include <core/stl/string.h>

#include <qjs/qjs_api.h>

namespace kimix::qjs {

/* The outcome of one Sandbox::run().  `ok` is the only success value. */
enum class Status : uint8_t {
    ok = 0,
    syntax,    /* the source did not compile */
    typecheck, /* TypeScript static checking rejected the source */
    runtime,   /* an ordinary JS error thrown by the script */
    memory,    /* the memory budget was exhausted */
    timeout,   /* the deadline / JS time budget was exhausted */
    cancelled, /* the host cancelled the run */
    limit,     /* source / output / result / value limit exceeded */
    worker,    /* worker process failure (supervisor layer) */
    internal,  /* host misuse or engine failure -- never script-reachable */
};

/* Message prefixes: stable, greppable constants so a gateway (or a test) can
 * classify a failure without parsing prose. */
constexpr kimix::string_view kSyntaxPrefix = "SYNTAX: ";
constexpr kimix::string_view kTypecheckPrefix = "TYPECHECK: ";
constexpr kimix::string_view kRuntimePrefix = "RUNTIME: ";
constexpr kimix::string_view kMemoryPrefix = "MEMORY: ";
constexpr kimix::string_view kTimeoutPrefix = "TIMEOUT: ";
constexpr kimix::string_view kCancelPrefix = "CANCELLED: ";
constexpr kimix::string_view kLimitPrefix = "LIMIT: ";
constexpr kimix::string_view kWorkerPrefix = "WORKER: ";
constexpr kimix::string_view kInternalPrefix = "INTERNAL: ";

/* The prefix that belongs to a Status ("" for ok). */
[[nodiscard]] KIMIX_QJS_API kimix::string_view prefix_for(Status status) noexcept;

/* The short name of a Status ("ok", "syntax", ...); never NULL. */
[[nodiscard]] KIMIX_QJS_API const char *status_name(Status status) noexcept;

/* The one value type that may cross the sandbox boundary.  A Value is a pure
 * data snapshot: no engine handle, no value type, no pointer into the
 * interpreter.  A flat tagged struct (same shape as script_value.h's Value) so
 * it can be mirrored by a fixed-layout C ABI later. */
struct Value {
    enum class Kind : uint8_t {
        null = 0,
        boolean,
        number,
        string, /* s: the raw UTF-8 bytes */
        json,   /* s: canonical JSON text (marshalling completed in later phases) */
    };

    Kind kind = Kind::null;
    bool b = false;
    double d = 0.0;
    kimix::string s; /* string or json payload */

    [[nodiscard]] static const char *kind_name(Kind k) noexcept;
    void clear() noexcept;
};

/* Per-run statistics.  `memory_peak` is the high-water mark of the budgeted
 * QuickJS allocator; `memory_leaked` is the byte count still live after the
 * context and runtime were freed (a test asserts it is 0); `microtasks` counts
 * JS_ExecutePendingJob()-executed jobs; `js_ms` is time spent inside JS_Eval /
 * JS_EvalFunction / JS_ExecutePendingJob slices; `wall_ms` is total run wall
 * time. */
struct Stats {
    size_t memory_peak = 0;
    size_t memory_leaked = 0;
    uint64_t host_calls = 0;
    uint64_t microtasks = 0;
    double js_ms = 0.0;
    double wall_ms = 0.0;

    void clear() noexcept;
};

/* Everything a run produced.  `message` is always non-empty unless status == ok. */
struct Result {
    Status status = Status::ok;
    kimix::string message;
    Value value;
    kimix::string output; /* captured console output (later phases) */
    Stats stats;

    [[nodiscard]] bool ok() const noexcept { return status == Status::ok; }
    void clear() noexcept;
};

} // namespace kimix::qjs

#endif /* KIMIX_QJS_STATUS_H */
