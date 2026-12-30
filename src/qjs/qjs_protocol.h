/*
 * qjs_protocol.h -- the wire protocol of the PTC worker process (kimix-qjs).
 *
 * WHAT THIS IS (P4: WORKER PROCESS PROTOCOL)
 * -----------------------------------------
 * `kimix_qjs_worker` is a throw-away child process that executes exactly ONE
 * JavaScript run inside the bare QuickJS sandbox and exits.  The parent
 * (PtcSupervisor, src/ptc) and the worker speak framed JSON messages over the
 * worker's stdin/stdout:
 *
 *     frame := 4-byte big-endian uint32 length + UTF-8 JSON bytes
 *
 * The protocol carries pure data only.  It never contains TypeScript input
 * (only checked/erased JavaScript), never contains tool implementations and
 * never exposes an interpreter handle.  This header is QuickJS-free: it never
 * includes the vendored engine header and never mentions an interpreter
 * handle or value type.
 *
 * Message kinds (MessageKind; the JSON "type" string):
 *   ready       worker -> parent  { "type":"ready", "protocol":1, "pid":<u64> }
 *   run         parent -> worker  { "type":"run", "protocol":1, "run_id":<u64>,
 *                                   "mode":"function_body"|"script",
 *                                   "source":"<js>", "chunk_name":"<name>",
 *                                   "limits":{...}, "tools":[{...}] }
 *   tool_call   worker -> parent  { "type":"tool_call", "protocol":1,
 *                                   "run_id":<u64>, "call_id":<u64>,
 *                                   "ordinal":<u64>, "name":"<name>",
 *                                   "args":"<canonical json string>" }
 *   tool_result parent -> worker  { "type":"tool_result", "protocol":1,
 *                                   "run_id":<u64>, "call_id":<u64>,
 *                                   "ok":true|false, "result":"<json>",
 *                                   "error_code":"...", "error_message":"..." }
 *   cancel      parent -> worker  { "type":"cancel", "protocol":1, "run_id":<u64> }
 *   result      worker -> parent  { "type":"result", "protocol":1, "run_id":<u64>,
 *                                   "status":"ok", "message":"",
 *                                   "value_kind":"null", "value_bool":false,
 *                                   "value_num":0.0, "value_text":"",
 *                                   "output":"", "stats":{...} }
 *   shutdown    both directions   { "type":"shutdown", "protocol":1 }
 *
 * Strict decoding rules (decode_message):
 *   - UTF-8 must be valid; JSON is strict (yyjson YYJSON_READ_NOFLAG: no
 *     comments, no NaN/Infinity literals, no trailing commas, no trailing
 *     garbage);
 *   - duplicate object keys, unknown keys, missing required keys, wrong value
 *     types and unknown message types are rejected;
 *   - "protocol" must be exactly kProtocolVersion (1);
 *   - every field is bounded (see the kProtocolMax* constants);
 *   - every double field must be finite (IEEE-754 NaN / +-Infinity rejected);
 *   - a "run" message is validated end to end: mode, source size,
 *     Limits bounds, tool name syntax, schema/description bounds and
 *     duplicate/prefix collisions.
 *
 * Embedded JSON payloads ("args" of tool_call and "result" of a successful
 * tool_result) are JSON strings carrying JSON text, so the exact canonical
 * bytes cross the boundary untouched; they are validated as strict JSON on
 * both encode and decode.
 *
 * Allocation goes through kimix::allocate / kimix::deallocate (through a
 * yyjson_alc built on the kimix gateway), so no CRT heap is touched.
 */
#pragma once
#ifndef KIMIX_QJS_PROTOCOL_H
#define KIMIX_QJS_PROTOCOL_H

#include <cstddef>
#include <cstdint>

#include <core/stl/string.h>
#include <core/stl/vector.h>

#include <qjs/qjs_api.h>
#include <qjs/qjs_sandbox.h> /* RunMode, Limits, ToolSpec, RunSpec */
#include <qjs/qjs_status.h>  /* Status, Value, Stats, Result */

namespace kimix::qjs {

/* Protocol version written into every message and required on decode. */
constexpr uint32_t kProtocolVersion = 1;

/* Frame size limits: configurable per call (encode_frame / decode_frame_length),
 * with a hard cap no caller can raise above. */
constexpr size_t kDefaultMaxFrameBytes = 8u * 1024u * 1024u;
constexpr size_t kHardMaxFrameBytes = 16u * 1024u * 1024u;

/* Per-field hard bounds enforced by encode_message / decode_message. */
constexpr size_t kProtocolMaxSourceBytes = 1024u * 1024u;    /* 1 MiB of JS */
constexpr size_t kProtocolMaxChunkNameBytes = 256u;
constexpr size_t kProtocolMaxTools = 256u;
constexpr size_t kProtocolMaxTextBytes = 4u * 1024u * 1024u; /* 4 MiB payload text */
constexpr size_t kProtocolMaxMessageBytes = 64u * 1024u;     /* message / error_message */
constexpr size_t kProtocolMaxDetailBytes = 256u;             /* error_code, short details */

enum class MessageKind : uint8_t {
    ready = 0,
    run,
    tool_call,
    tool_result,
    cancel,
    result,
    shutdown,
};

[[nodiscard]] KIMIX_QJS_API const char *message_kind_name(MessageKind kind) noexcept;
[[nodiscard]] KIMIX_QJS_API bool message_kind_from_name(kimix::string_view name,
                                                         MessageKind &out) noexcept;

/* The tool-name rule shared with Sandbox::bind_tool(): a dotted identifier
 * path of at most kToolMaxSegments segments, each matching
 * [A-Za-z_$][A-Za-z0-9_$]* and none of the reserved prototype/thenable
 * names ("__proto__", "constructor", "prototype", "toString", "valueOf",
 * "hasOwnProperty", "then"); at most kToolNameMaxBytes bytes. */
[[nodiscard]] KIMIX_QJS_API bool is_valid_tool_name(kimix::string_view name) noexcept;

/* Limits bounds accepted on the wire (finite numbers, sane minimum /
 * maximum for every field).  A limit outside these bounds is a protocol
 * error, never silently clamped. */
[[nodiscard]] KIMIX_QJS_API bool limits_in_range(const Limits &limits) noexcept;

/* Tool list validation: per-tool name/schema/description bounds, no duplicate
 * names and no prefix collisions ("foo" vs "foo.bar"). */
[[nodiscard]] KIMIX_QJS_API bool tools_valid(const kimix::vector<ToolSpec> &tools) noexcept;

/* One wire message.  All kinds share this flat struct; only the fields that
 * belong to `kind` are meaningful (encode writes exactly the fields of the
 * kind, decode fills exactly those fields and rejects any other key). */
struct ProtocolMessage {
    MessageKind kind = MessageKind::ready;
    uint32_t protocol = kProtocolVersion;

    /* ready */
    uint64_t pid = 0;

    /* run / tool_call / tool_result / cancel / result */
    uint64_t run_id = 0;

    /* run */
    RunMode mode = RunMode::function_body;
    kimix::string source;
    kimix::string chunk_name = "script.js";
    Limits limits;
    kimix::vector<ToolSpec> tools;

    /* tool_call */
    uint64_t call_id = 0;
    uint64_t ordinal = 0;
    kimix::string name;
    kimix::string args; /* canonical JSON text */

    /* tool_result */
    bool ok = false;
    kimix::string result;        /* JSON text when ok */
    kimix::string error_code;    /* business error code when !ok */
    kimix::string error_message; /* business error message when !ok */

    /* result */
    Status status = Status::ok;
    kimix::string message;
    Value value;
    kimix::string output;
    Stats stats;
};

/* ---- frame helpers ------------------------------------------------------ */

/* Encode a complete wire frame (4-byte big-endian length + json bytes) into
 * `out` (cleared first).  Rejects empty JSON, invalid UTF-8, and frames larger
 * than the effective max (0 => kDefaultMaxFrameBytes; values above
 * kHardMaxFrameBytes are clamped to the hard cap). */
[[nodiscard]] KIMIX_QJS_API bool encode_frame(kimix::string_view json, size_t max_frame_bytes,
                                              kimix::vector<std::byte> &out);

/* Decode the 4-byte frame header.  Rejects a zero length and any length above
 * the effective max (0 => kDefaultMaxFrameBytes; clamped to kHardMaxFrameBytes). */
[[nodiscard]] KIMIX_QJS_API bool decode_frame_length(const std::byte header[4],
                                                      size_t max_frame_bytes,
                                                      size_t &out_len) noexcept;

/* Serialize one message to strict JSON (`out_json` cleared first).  Returns
 * false when the message violates the protocol rules for its kind (missing /
 * invalid fields, out-of-range limits, non-finite doubles, invalid tool names
 * or embedded JSON, wrong protocol version, ...). */
[[nodiscard]] KIMIX_QJS_API bool encode_message(const ProtocolMessage &msg,
                                                kimix::string &out_json);

/* Parse and strictly validate one JSON message.  `out` is reset first.  On
 * failure returns false and, when `err_detail` is non-null, writes a short
 * bounded ASCII reason into it (no host paths). */
[[nodiscard]] KIMIX_QJS_API bool decode_message(kimix::string_view json,
                                                ProtocolMessage &out,
                                                kimix::string *err_detail = nullptr);

} // namespace kimix::qjs

#endif /* KIMIX_QJS_PROTOCOL_H */
