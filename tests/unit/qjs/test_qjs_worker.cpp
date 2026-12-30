// Test for Phase P4 of the QuickJS PTC runtime:
//   - src/qjs/qjs_protocol.{h,cpp}   (wire frames + strict message codec)
//   - src/qjs/qjs_worker_main.cpp    (kimix_qjs_worker executable)
//   - src/builtin_tools/process_runner.* framed_child API (reproc wrapper)
//   - src/ptc/ptc_supervisor.{h,cpp} (bounded worker supervisor)
//
// This test covers:
// - protocol round-trips for all 7 message kinds, exact IEEE-754 double
//   round-trip, big-endian frame format and size caps;
// - strict decode rejection: zero/empty frames, oversized frames, invalid
//   UTF-8, invalid JSON, duplicate keys (top-level and nested), unknown keys,
//   missing fields, wrong types, unknown message types, bad protocol version,
//   invalid run mode / oversized source / out-of-range limits / non-finite
//   numbers / invalid and colliding tool names, invalid embedded JSON args
//   and results;
// - direct kimix_qjs_worker protocol: ready handshake (pid matches), shutdown,
//   function_body and script runs, one-run-then-exit, tool_call/tool_result
//   round-trip over real pipes, catchable ToolError, no TypeScript path;
// - framed_child: spawn errors (no path leak), read_exact timeout/cancel,
//   bounded stderr diagnostic buffer, clean environment;
// - PtcSupervisor: TypeScript rejected with zero workers spawned, normal
//   function_body/script runs, console output capture, no host path leak,
//   Promise.all concurrent out-of-order tool calls, catchable business
//   ToolError, unknown-tool whitelist rejection without handler invocation,
//   clean_env, malformed handshake / handshake timeout / bad executable /
//   worker crash / malformed frames / wrong run id / duplicate call id /
//   invalid args / oversized result all -> Status::worker, wall timeout kills
//   a hung worker, CancelToken cancels a JS loop and a hanging tool, grace
//   expiry kills an unresponsive worker, max_workers busy rejection, one
//   worker per run, warm pool claim + replenishment, memory bomb containment,
//   stderr never leaking into Result::output / Result::message.
#include "ut/ut.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include <core/clock.h>
#include <core/platform.h>
#include <core/stl/filesystem.h>
#include <core/stl/string.h>
#include <core/stl/vector.h>

#include <ptc/ptc_supervisor.h>
#include <qjs/qjs_protocol.h>
#include <qjs/qjs_sandbox.h>
#include <qjs/qjs_status.h>

#include "builtin_tools/process_runner.h"

using namespace boost::ut;
using namespace boost::ut::literals;

namespace tests_unit_qjs_test_qjs_worker {

using namespace kimix::qjs;
using namespace kimix::ptc;
using kimix::builtin_tools::proc::framed_child;
using kimix::builtin_tools::proc::framed_child_options;

int64_t now_i64() { return static_cast<int64_t>(kimix::Clock::now_ms()); }

bool contains_text(kimix::string_view hay, kimix::string_view needle) {
    return hay.find(needle) != kimix::string_view::npos;
}

kimix::string sibling_exe(kimix::string_view name) {
    const kimix::string exe = kimix::current_executable_path();
    const size_t pos = exe.find_last_of("\\/");
    kimix::string out = (pos == kimix::string::npos) ? kimix::string() : exe.substr(0, pos + 1);
    out.append(name.data(), name.size());
#ifdef KIMIX_PLATFORM_WINDOWS
    out.append(".exe");
#endif
    return out;
}

kimix::string real_worker_exe() { return sibling_exe("kimix_qjs_worker"); }

kimix::string fake_worker_exe() { return sibling_exe("kimix_qjs_fake_worker"); }

bool file_exists(const kimix::string &path) {
    kimix::filesystem::path fs_path;
    if (!kimix::path_from_narrow(kimix::string_view(path.data(), path.size()), fs_path)) {
        return false;
    }
    std::error_code ec;
    return !ec && kimix::filesystem::is_regular_file(kimix::filesystem::status(fs_path, ec));
}

bool remove_file_path(const kimix::string &path) {
    kimix::filesystem::path fs_path;
    if (!kimix::path_from_narrow(kimix::string_view(path.data(), path.size()), fs_path)) {
        return false;
    }
    std::error_code ec;
    kimix::filesystem::remove(fs_path, ec);
    return !ec;
}

struct variant_file {
    kimix::string path;
    ~variant_file() {
        if (!path.empty()) {
            (void)remove_file_path(path);
        }
    }
};

bool create_variant_link(const kimix::string &src, const char *tag, kimix::string &out_path) {
    out_path.clear();
    std::error_code ec;
    const kimix::filesystem::path tmp = kimix::filesystem::temp_directory_path(ec);
    if (ec) {
        return false;
    }
    static std::atomic<uint64_t> seq{0};
    char name[160];
    std::snprintf(name, sizeof(name), "kimix_fake_%s_%llu%s", tag,
                  static_cast<unsigned long long>(seq.fetch_add(1)),
#ifdef KIMIX_PLATFORM_WINDOWS
                  ".exe"
#else
                  ""
#endif
    );
    kimix::filesystem::path src_path;
    if (!kimix::path_from_narrow(kimix::string_view(src.data(), src.size()), src_path)) {
        return false;
    }
    const kimix::filesystem::path dst = tmp / name;
    std::error_code link_ec;
    kimix::filesystem::create_hard_link(src_path, dst, link_ec);
    if (link_ec) {
        std::error_code copy_ec;
        kimix::filesystem::copy_file(src_path, dst,
                                     kimix::filesystem::copy_options::overwrite_existing, copy_ec);
        if (copy_ec) {
            return false;
        }
    }
    out_path = kimix::to_string(dst);
    return !out_path.empty();
}

bool set_env_value(const char *name, const char *value) {
#ifdef KIMIX_PLATFORM_WINDOWS
    return ::_putenv_s(name, value) == 0;
#else
    return ::setenv(name, value, 1) == 0;
#endif
}

bool proto_roundtrip(const ProtocolMessage &in, ProtocolMessage &out) {
    kimix::string json;
    if (!encode_message(in, json)) {
        return false;
    }
    return decode_message(kimix::string_view(json.data(), json.size()), out);
}

bool decode_fails(kimix::string_view json) {
    ProtocolMessage out;
    kimix::string detail;
    return !decode_message(json, out, &detail) && !detail.empty();
}

kimix::string valid_limits_json() {
    return kimix::string(
        "\"limits\":{\"max_source_bytes\":131072,\"max_memory_bytes\":67108864,"
        "\"max_stack_bytes\":2097152,\"max_output_bytes\":32768,\"max_result_bytes\":262144,"
        "\"max_string_bytes\":1048576,\"max_result_depth\":32,\"max_result_nodes\":100000,"
        "\"max_host_calls\":256,\"max_host_arg_bytes\":65536,"
        "\"max_host_result_bytes\":1048576,\"max_in_flight_host_calls\":8,"
        "\"max_js_ms\":3000.0,\"max_wall_ms\":20000.0,\"cancel_grace_ms\":200.0,"
        "\"max_microtask_jobs\":100000}");
}

kimix::string make_run_json(const char *mode, const char *source, const char *chunk_name,
                            const kimix::string &limits_json, const char *tools_json) {
    kimix::string out("{\"type\":\"run\",\"protocol\":1,\"run_id\":1,\"mode\":\"");
    out.append(mode);
    out.append("\",\"source\":\"");
    out.append(source);
    out.append("\",\"chunk_name\":\"");
    out.append(chunk_name);
    out.append("\",");
    out.append(limits_json.data(), limits_json.size());
    out.append(",\"tools\":");
    out.append(tools_json);
    out.push_back('}');
    return out;
}

void make_header(uint32_t len, std::byte out[4]) {
    out[0] = static_cast<std::byte>((len >> 24) & 0xFFu);
    out[1] = static_cast<std::byte>((len >> 16) & 0xFFu);
    out[2] = static_cast<std::byte>((len >> 8) & 0xFFu);
    out[3] = static_cast<std::byte>(len & 0xFFu);
}

RunSpec make_spec(kimix::string_view source, RunMode mode = RunMode::function_body,
                  kimix::string_view chunk = "script.js") {
    RunSpec spec;
    spec.language = Language::javascript;
    spec.mode = mode;
    spec.source = source;
    spec.chunk_name = chunk;
    return spec;
}

ToolSpec make_tool(const char *name) {
    ToolSpec spec;
    spec.name.assign(name);
    spec.params_schema.assign("{\"type\":\"object\"}");
    spec.result_schema.assign("");
    spec.description.assign("test tool");
    return spec;
}

ToolHandler null_handler() {
    return [](const HostCall &call, const CancelToken &) -> HostReply {
        HostReply reply;
        reply.id = call.id;
        reply.ok = true;
        reply.json.assign("null");
        return reply;
    };
}

SupervisorConfig base_config() {
    SupervisorConfig cfg;
    cfg.worker_executable = real_worker_exe();
    cfg.max_workers = 2;
    cfg.idle_pool_size = 0;
    cfg.handshake_timeout_ms = 5000.0;
    cfg.clean_env = true;
    return cfg;
}

bool write_frame_to_child(framed_child &child, const ProtocolMessage &msg,
                          int64_t timeout_ms = 5000) {
    kimix::string json;
    kimix::vector<std::byte> frame;
    if (!encode_message(msg, json) || !encode_frame(json, kHardMaxFrameBytes, frame)) {
        return false;
    }
    return child.write_all(frame.data(), frame.size(), timeout_ms);
}

bool read_frame_from_child(framed_child &child, kimix::string &out_json, int64_t deadline_ms) {
    out_json.clear();
    std::byte header[4];
    bool eof = false;
    bool cancelled = false;
    bool timeout = false;
    if (!child.read_exact(header, 4, deadline_ms, nullptr, eof, cancelled, timeout)) {
        return false;
    }
    size_t len = 0;
    if (!decode_frame_length(header, kHardMaxFrameBytes, len)) {
        return false;
    }
    out_json.resize(len);
    if (!child.read_exact(out_json.data(), len, deadline_ms, nullptr, eof, cancelled, timeout)) {
        out_json.clear();
        return false;
    }
    return true;
}

bool spawn_real_worker(kimix::unique_ptr<framed_child> &child) {
    framed_child_options opts;
    opts.argv.push_back(real_worker_exe());
    opts.clean_env = true;
    kimix::string err;
    return framed_child::spawn(opts, child, err);
}

bool spawn_fake_worker(kimix::unique_ptr<framed_child> &child) {
    framed_child_options opts;
    opts.argv.push_back(fake_worker_exe());
    opts.clean_env = true;
    kimix::string err;
    return framed_child::spawn(opts, child, err);
}

bool read_ready(kimix::unique_ptr<framed_child> &child, uint64_t &out_pid) {
    kimix::string json;
    if (!read_frame_from_child(*child, json, now_i64() + 5000)) {
        return false;
    }
    ProtocolMessage msg;
    kimix::string detail;
    if (!decode_message(kimix::string_view(json.data(), json.size()), msg, &detail)) {
        return false;
    }
    if (msg.kind != MessageKind::ready || msg.protocol != kProtocolVersion || msg.pid == 0) {
        return false;
    }
    out_pid = msg.pid;
    return true;
}

} // namespace tests_unit_qjs_test_qjs_worker
using namespace tests_unit_qjs_test_qjs_worker;

namespace qjs = kimix::qjs;

int main(int argc, char *argv[]) {
    boost::ut::detail::cfg::parse_arg_with_fallback(argc, const_cast<const char **>(argv));

    // =====================================================================
    // Protocol unit tests (no processes)
    // =====================================================================

    "protocol_roundtrip_all_kinds"_test = [] {
        ProtocolMessage in;
        ProtocolMessage out;

        // ready
        in = ProtocolMessage{};
        in.kind = MessageKind::ready;
        in.pid = 4242;
        expect(proto_roundtrip(in, out));
        expect(out.kind == MessageKind::ready);
        expect(out.protocol == kProtocolVersion);
        expect(out.pid == 4242);

        // run
        in = ProtocolMessage{};
        in.kind = MessageKind::run;
        in.run_id = 7;
        in.mode = RunMode::script;
        in.source = "1 + 2";
        in.chunk_name = "abc.js";
        in.limits = Limits{};
        in.limits.max_js_ms = 123.456789012345;
        in.limits.max_wall_ms = -1.0;
        in.limits.cancel_grace_ms = 0.0;
        in.limits.max_memory_bytes = 9u * 1024u * 1024u;
        in.limits.max_result_depth = 17;
        in.limits.max_result_nodes = 12345;
        in.limits.max_host_calls = 33;
        in.limits.max_host_arg_bytes = 4096;
        in.limits.max_host_result_bytes = 8192;
        in.limits.max_in_flight_host_calls = 3;
        in.limits.max_microtask_jobs = 777;
        in.limits.max_source_bytes = 4096;
        in.limits.max_stack_bytes = 512u * 1024u;
        in.limits.max_output_bytes = 1024;
        in.limits.max_result_bytes = 2048;
        in.limits.max_string_bytes = 512;
        ToolSpec spec;
        spec.name.assign("a.b");
        spec.params_schema.assign("{\"type\":\"object\"}");
        spec.result_schema.assign("{\"type\":\"string\"}");
        spec.description.assign("desc");
        in.tools.push_back(spec);
        expect(proto_roundtrip(in, out));
        expect(out.kind == MessageKind::run);
        expect(out.run_id == 7);
        expect(out.mode == RunMode::script);
        expect(out.source == "1 + 2");
        expect(out.chunk_name == "abc.js");
        expect(out.tools.size() == 1);
        expect(out.tools.size() == 1 && out.tools[0].name == "a.b");
        expect(out.tools.size() == 1 && out.tools[0].params_schema == "{\"type\":\"object\"}");
        expect(out.tools.size() == 1 && out.tools[0].result_schema == "{\"type\":\"string\"}");
        expect(out.tools.size() == 1 && out.tools[0].description == "desc");
        expect(out.limits.max_source_bytes == 4096);
        expect(out.limits.max_memory_bytes == 9u * 1024u * 1024u);
        expect(out.limits.max_stack_bytes == 512u * 1024u);
        expect(out.limits.max_output_bytes == 1024);
        expect(out.limits.max_result_bytes == 2048);
        expect(out.limits.max_string_bytes == 512);
        expect(out.limits.max_result_depth == 17);
        expect(out.limits.max_result_nodes == 12345);
        expect(out.limits.max_host_calls == 33);
        expect(out.limits.max_host_arg_bytes == 4096);
        expect(out.limits.max_host_result_bytes == 8192);
        expect(out.limits.max_in_flight_host_calls == 3);
        expect(out.limits.max_microtask_jobs == 777);
        expect(out.limits.max_js_ms == 123.456789012345);
        expect(out.limits.max_wall_ms == -1.0);
        expect(out.limits.cancel_grace_ms == 0.0);

        // tool_call
        in = ProtocolMessage{};
        in.kind = MessageKind::tool_call;
        in.run_id = 3;
        in.call_id = 9;
        in.ordinal = 4;
        in.name = "a.b";
        in.args = "{\"x\":1}";
        expect(proto_roundtrip(in, out));
        expect(out.kind == MessageKind::tool_call);
        expect(out.run_id == 3 && out.call_id == 9 && out.ordinal == 4);
        expect(out.name == "a.b");
        expect(out.args == "{\"x\":1}");

        // tool_result (ok)
        in = ProtocolMessage{};
        in.kind = MessageKind::tool_result;
        in.run_id = 3;
        in.call_id = 9;
        in.ok = true;
        in.result = "[1,2,3]";
        expect(proto_roundtrip(in, out));
        expect(out.kind == MessageKind::tool_result);
        expect(out.run_id == 3 && out.call_id == 9 && out.ok);
        expect(out.result == "[1,2,3]");

        // tool_result (error)
        in = ProtocolMessage{};
        in.kind = MessageKind::tool_result;
        in.run_id = 3;
        in.call_id = 10;
        in.ok = false;
        in.error_code = "E_FAIL";
        in.error_message = "boom";
        expect(proto_roundtrip(in, out));
        expect(out.kind == MessageKind::tool_result);
        expect(out.call_id == 10 && !out.ok);
        expect(out.error_code == "E_FAIL");
        expect(out.error_message == "boom");

        // cancel
        in = ProtocolMessage{};
        in.kind = MessageKind::cancel;
        in.run_id = 42;
        expect(proto_roundtrip(in, out));
        expect(out.kind == MessageKind::cancel && out.run_id == 42);

        // result with exact double round-trips
        in = ProtocolMessage{};
        in.kind = MessageKind::result;
        in.run_id = 11;
        in.status = Status::ok;
        in.message = "";
        in.value.kind = Value::Kind::number;
        in.value.d = 3.141592653589793;
        in.value.b = false;
        in.output = "out";
        in.stats.memory_peak = 111;
        in.stats.memory_leaked = 0;
        in.stats.host_calls = 2;
        in.stats.microtasks = 5;
        in.stats.js_ms = 0.30000000000000004;
        in.stats.wall_ms = 12345.678901234567;
        expect(proto_roundtrip(in, out));
        expect(out.kind == MessageKind::result);
        expect(out.run_id == 11 && out.status == Status::ok);
        expect(out.value.kind == Value::Kind::number);
        const double expected_num = 3.141592653589793;
        const double expected_js = 0.30000000000000004;
        const double expected_wall = 12345.678901234567;
        expect(std::memcmp(&out.value.d, &expected_num, sizeof(double)) == 0);
        expect(std::memcmp(&out.stats.js_ms, &expected_js, sizeof(double)) == 0);
        expect(std::memcmp(&out.stats.wall_ms, &expected_wall, sizeof(double)) == 0);
        expect(out.stats.memory_peak == 111 && out.stats.host_calls == 2 &&
               out.stats.microtasks == 5 && out.stats.memory_leaked == 0);

        // result json/string/boolean kinds
        const Value::Kind kinds[] = {Value::Kind::null, Value::Kind::boolean, Value::Kind::string,
                                     Value::Kind::json};
        const char *texts[] = {"", "", "hello", "{\"a\":1}"};
        for (size_t i = 0; i < 4; ++i) {
            in = ProtocolMessage{};
            in.kind = MessageKind::result;
            in.run_id = 12;
            in.status = Status::runtime;
            in.message = "script.js:1: RUNTIME: Error: x";
            in.value.kind = kinds[i];
            in.value.b = (kinds[i] == Value::Kind::boolean);
            in.value.s = texts[i];
            if (kinds[i] == Value::Kind::json && in.value.s.empty()) {
                in.value.s = "{}";
            }
            expect(proto_roundtrip(in, out));
            expect(out.kind == MessageKind::result);
            expect(out.status == Status::runtime);
            expect(out.value.kind == kinds[i]);
            expect(out.value.s == in.value.s);
            expect(out.value.b == in.value.b);
        }

        // shutdown
        in = ProtocolMessage{};
        in.kind = MessageKind::shutdown;
        expect(proto_roundtrip(in, out));
        expect(out.kind == MessageKind::shutdown && out.protocol == kProtocolVersion);
    };

    "protocol_frame_helpers"_test = [] {
        kimix::vector<std::byte> frame;
        expect(encode_frame("{\"a\":1}", kDefaultMaxFrameBytes, frame));
        expect(frame.size() == 4 + 7);
        expect(std::to_integer<uint8_t>(frame[0]) == 0);
        expect(std::to_integer<uint8_t>(frame[1]) == 0);
        expect(std::to_integer<uint8_t>(frame[2]) == 0);
        expect(std::to_integer<uint8_t>(frame[3]) == 7);
        size_t len = 0;
        expect(decode_frame_length(frame.data(), kDefaultMaxFrameBytes, len));
        expect(len == 7);
        expect(decode_frame_length(frame.data(), 7, len));
        expect(!decode_frame_length(frame.data(), 6, len));

        // empty / invalid / oversized rejected on encode
        expect(!encode_frame("", kDefaultMaxFrameBytes, frame));
        kimix::string bad_utf8("{\"x\":\"");
        bad_utf8.push_back(static_cast<char>(0xFF));
        bad_utf8.push_back('"');
        bad_utf8.push_back('}');
        expect(!encode_frame(bad_utf8, kDefaultMaxFrameBytes, frame));
        kimix::string long_json(64, 'a');
        expect(!encode_frame(long_json, 32, frame));
        expect(encode_frame(long_json, 0, frame)); // 64 <= default 8 MiB

        // decode_frame_length zero / oversized / hard cap
        std::byte hdr[4];
        make_header(0, hdr);
        expect(!decode_frame_length(hdr, kDefaultMaxFrameBytes, len));
        make_header(700, hdr);
        expect(!decode_frame_length(hdr, 699, len));
        expect(decode_frame_length(hdr, 700, len) && len == 700);
        make_header(static_cast<uint32_t>(kHardMaxFrameBytes + 1), hdr);
        expect(!decode_frame_length(hdr, kHardMaxFrameBytes, len));
        expect(!decode_frame_length(hdr, 0, len));
        make_header(static_cast<uint32_t>(kDefaultMaxFrameBytes + 1), hdr);
        expect(!decode_frame_length(hdr, 0, len));
        make_header(static_cast<uint32_t>(kHardMaxFrameBytes), hdr);
        expect(decode_frame_length(hdr, kHardMaxFrameBytes, len));
    };

    "protocol_rejects_malformed_messages"_test = [] {
        ProtocolMessage out;

        expect(decode_fails(""));
        expect(decode_fails("   "));
        expect(decode_fails("not json"));
        expect(decode_fails("{}"));
        expect(decode_fails("[]"));
        expect(decode_fails("null"));
        expect(decode_fails("[1,2,3]"));
        expect(decode_fails("{\"type\":\"shutdown\",\"protocol\":1} trailing"));
        expect(decode_fails("{\"type\":\"shut"));
        expect(decode_fails("{\"type\":\"shutdown\",\"protocol\":1"));
        expect(decode_fails("{\"protocol\":1}"));
        expect(decode_fails("{\"type\":\"bogus\",\"protocol\":1}"));
        expect(decode_fails("{\"type\":\"shutdown\"}"));
        expect(decode_fails("{\"type\":\"shutdown\",\"protocol\":2}"));
        expect(decode_fails("{\"type\":\"shutdown\",\"protocol\":\"1\"}"));
        expect(decode_fails("{\"type\":\"shutdown\",\"protocol\":1,\"extra\":1}"));
        expect(decode_fails("{\"type\":\"shutdown\",\"protocol\":1,\"type\":\"shutdown\"}"));
        expect(decode_fails("{\"type\":\"ready\",\"protocol\":1,\"pid\":\"x\"}"));
        expect(decode_fails("{\"type\":\"ready\",\"protocol\":1,\"pid\":-1}"));
        expect(decode_fails("{\"type\":\"ready\",\"protocol\":1,\"pid\":0}"));
        expect(decode_fails("{\"type\":\"ready\",\"protocol\":1}"));
        expect(decode_fails("{\"type\":\"ready\",\"protocol\":1,\"pid\":1,\"pid\":2}"));
        expect(decode_fails(
            "{\"type\":\"ready\",\"protocol\":1,\"pid\":1,\"note\":\"\\uD800\"}"));
        // unknown key inside tool_call / missing ordinal
        expect(decode_fails(
            "{\"type\":\"tool_call\",\"protocol\":1,\"run_id\":1,\"call_id\":1,\"ordinal\":1,"
            "\"name\":\"a.b\",\"args\":\"{}\",\"junk\":true}"));
        expect(decode_fails(
            "{\"type\":\"tool_call\",\"protocol\":1,\"run_id\":1,\"call_id\":0,\"ordinal\":1,"
            "\"name\":\"a.b\",\"args\":\"{}\"}"));
        expect(decode_fails(
            "{\"type\":\"tool_call\",\"protocol\":1,\"run_id\":1,\"call_id\":1,\"ordinal\":1,"
            "\"name\":\"bad name\",\"args\":\"{}\"}"));
        expect(decode_fails(
            "{\"type\":\"tool_call\",\"protocol\":1,\"run_id\":1,\"call_id\":1,\"ordinal\":1,"
            "\"name\":\"a.b\",\"args\":\"not json\"}"));
        expect(decode_fails(
            "{\"type\":\"tool_call\",\"protocol\":1,\"run_id\":1,\"call_id\":1,\"ordinal\":1,"
            "\"name\":\"a.b\",\"args\":\"{\\\"x\\\":1,\\\"x\\\":2}\"}"));
        // tool_result
        expect(decode_fails(
            "{\"type\":\"tool_result\",\"protocol\":1,\"run_id\":1,\"call_id\":1,\"ok\":true,"
            "\"result\":\"nope\",\"error_code\":\"\",\"error_message\":\"\"}"));
        expect(decode_fails(
            "{\"type\":\"tool_result\",\"protocol\":1,\"run_id\":1,\"call_id\":1,\"ok\":false,"
            "\"result\":\"\",\"error_code\":\"\",\"error_message\":\"\"}"));
        expect(decode_fails(
            "{\"type\":\"tool_result\",\"protocol\":1,\"run_id\":1,\"call_id\":1,\"ok\":\"yes\","
            "\"result\":\"{}\",\"error_code\":\"\",\"error_message\":\"\"}"));
        // invalid UTF-8 in a frame string
        kimix::string invalid_utf8("{\"type\":\"ready\",\"protocol\":1,\"pid\":1,\"k\":\"");
        invalid_utf8.push_back(static_cast<char>(0xC0));
        invalid_utf8.push_back(static_cast<char>(0xAF));
        invalid_utf8.append("\"}");
        expect(!decode_message(kimix::string_view(invalid_utf8.data(), invalid_utf8.size()), out));
        // a lone surrogate escape decodes to invalid UTF-8 and is rejected
        expect(decode_fails(
            "{\"type\":\"tool_result\",\"protocol\":1,\"run_id\":1,\"call_id\":1,"
            "\"ok\":false,\"result\":\"\",\"error_code\":\"E\",\"error_message\":\"\\uD800\"}"));
    };

    "protocol_run_validation"_test = [] {
        const kimix::string limits = valid_limits_json();
        const kimix::string valid = make_run_json("function_body", "return 1;", "script.js",
                                                  limits, "[]");
        ProtocolMessage out;
        expect(decode_message(kimix::string_view(valid.data(), valid.size()), out));
        expect(out.kind == MessageKind::run && out.run_id == 1 &&
               out.mode == RunMode::function_body && out.source == "return 1;" &&
               out.tools.empty());

        // invalid / missing / wrong-typed mode
        expect(decode_fails(make_run_json("typescript", "return 1;", "script.js", limits, "[]")));
        expect(decode_fails(make_run_json("", "return 1;", "script.js", limits, "[]")));
        expect(decode_fails(make_run_json("FUNCTION_BODY", "return 1;", "script.js", limits,
                                          "[]")));
        kimix::string bad_mode_type("{\"type\":\"run\",\"protocol\":1,\"run_id\":1,\"mode\":1,"
                                    "\"source\":\"return 1;\",\"chunk_name\":\"script.js\",");
        bad_mode_type.append(limits.data(), limits.size());
        bad_mode_type.append(",\"tools\":[]}");
        expect(decode_fails(bad_mode_type));

        // missing required field
        kimix::string missing_chunk("{\"type\":\"run\",\"protocol\":1,\"run_id\":1,"
                                    "\"mode\":\"script\",\"source\":\"1\",");
        missing_chunk.append(limits.data(), limits.size());
        missing_chunk.append(",\"tools\":[]}");
        expect(decode_fails(missing_chunk));

        // oversized source vs limits.max_source_bytes
        kimix::string tiny_limits = limits;
        const kimix::string from("131072");
        const size_t pos = tiny_limits.find(from);
        expect(pos != kimix::string::npos);
        tiny_limits.replace(pos, from.size(), "5");
        expect(decode_fails(make_run_json("function_body", "return 1;", "script.js", tiny_limits,
                                          "[]")));

        // out-of-range / non-finite limits
        const kimix::string huge_source_limit = [&] {
            kimix::string l = limits;
            const size_t p = l.find(from);
            l.replace(p, from.size(), "999999999");
            return l;
        }();
        expect(decode_fails(make_run_json("function_body", "return 1;", "script.js",
                                          huge_source_limit, "[]")));
        const kimix::string nan_wall = [&] {
            kimix::string l = limits;
            const kimix::string pat("20000.0");
            const size_t p = l.find(pat);
            l.replace(p, pat.size(), "1e300");
            return l;
        }();
        expect(decode_fails(make_run_json("function_body", "return 1;", "script.js", nan_wall,
                                          "[]")));
        const kimix::string negative_grace = [&] {
            kimix::string l = limits;
            const kimix::string pat("200.0");
            const size_t p = l.find(pat);
            l.replace(p, pat.size(), "-5.0");
            return l;
        }();
        expect(decode_fails(make_run_json("function_body", "return 1;", "script.js",
                                          negative_grace, "[]")));
        expect(decode_fails(make_run_json("function_body", "return 1;", "script.js",
                                          "\"limits\":{\"max_js_ms\":1.0}", "[]")));
        expect(decode_fails(make_run_json("function_body", "return 1;", "script.js",
                                          "\"limits\":{\"max_js_ms\":1e400}", "[]")));

        // duplicate key inside nested limits object
        kimix::string nested_dup = valid;
        const size_t lp = nested_dup.find("\"limits\":{");
        expect(lp != kimix::string::npos);
        nested_dup.insert(lp + 10, "\"max_source_bytes\":1,");
        expect(decode_fails(nested_dup));

        // invalid tools: bad name, oversized schema, duplicate, prefix collision
        expect(decode_fails(make_run_json(
            "function_body", "return 1;", "script.js", limits,
            "[{\"name\":\"bad name\",\"params_schema\":\"\",\"result_schema\":\"\","
            "\"description\":\"\"}]")));
        expect(decode_fails(make_run_json(
            "function_body", "return 1;", "script.js", limits,
            "[{\"name\":\"__proto__.x\",\"params_schema\":\"\",\"result_schema\":\"\","
            "\"description\":\"\"}]")));
        expect(decode_fails(make_run_json(
            "function_body", "return 1;", "script.js", limits,
            "[{\"name\":\"a.b\",\"params_schema\":\"\",\"result_schema\":\"\","
            "\"description\":\"\"},{\"name\":\"a.b\",\"params_schema\":\"\","
            "\"result_schema\":\"\",\"description\":\"\"}]")));
        expect(decode_fails(make_run_json(
            "function_body", "return 1;", "script.js", limits,
            "[{\"name\":\"a\",\"params_schema\":\"\",\"result_schema\":\"\",\"description\":\"\"},"
            "{\"name\":\"a.b\",\"params_schema\":\"\",\"result_schema\":\"\","
            "\"description\":\"\"}]")));
        expect(decode_fails(make_run_json(
            "function_body", "return 1;", "script.js", limits,
            "[{\"name\":\"a.b\",\"params_schema\":\"{}\",\"result_schema\":\"\"}]")));

        // chunk_name caps
        kimix::string big_chunk(kProtocolMaxChunkNameBytes + 1, 'c');
        expect(decode_fails(make_run_json("function_body", "return 1;", big_chunk.c_str(),
                                          limits, "[]")));

        // result message with replaced status / value_kind rejected
        ProtocolMessage res_msg;
        res_msg.kind = MessageKind::result;
        res_msg.run_id = 1;
        res_msg.status = Status::ok;
        res_msg.value.kind = Value::Kind::json;
        res_msg.value.s = "{}";
        kimix::string res_json;
        expect(encode_message(res_msg, res_json));
        kimix::string bad_status = res_json;
        const size_t sp = bad_status.find("\"status\":\"ok\"");
        expect(sp != kimix::string::npos);
        bad_status.replace(sp, 13, "\"status\":\"weird\"");
        expect(decode_fails(bad_status));
        kimix::string bad_kind = res_json;
        const size_t kp = bad_kind.find("\"value_kind\":\"json\"");
        expect(kp != kimix::string::npos);
        bad_kind.replace(kp, 20, "\"value_kind\":\"weird\"");
        expect(decode_fails(bad_kind));

        // result value_num non-finite cannot be encoded
        ProtocolMessage num_msg;
        num_msg.kind = MessageKind::result;
        num_msg.run_id = 1;
        num_msg.value.kind = Value::Kind::number;
        num_msg.value.d = std::nan("");
        kimix::string ignored;
        expect(!encode_message(num_msg, ignored));
        num_msg.value.d = std::numeric_limits<double>::infinity();
        expect(!encode_message(num_msg, ignored));
        num_msg.value.d = 1.5;
        expect(encode_message(num_msg, ignored));
    };

    "protocol_encode_validation"_test = [] {
        ProtocolMessage msg;
        kimix::string json;

        // non-finite limits rejected on encode
        const double bad_doubles[] = {std::nan(""), std::numeric_limits<double>::infinity(),
                                      -std::numeric_limits<double>::infinity()};
        for (double bad : bad_doubles) {
            msg = ProtocolMessage{};
            msg.kind = MessageKind::run;
            msg.run_id = 1;
            msg.mode = RunMode::function_body;
            msg.source = "1";
            msg.chunk_name = "script.js";
            msg.limits = Limits{};
            msg.limits.max_js_ms = bad;
            expect(!encode_message(msg, json));
            msg.limits = Limits{};
            msg.limits.max_wall_ms = bad;
            expect(!encode_message(msg, json));
            msg.limits = Limits{};
            msg.limits.cancel_grace_ms = bad;
            expect(!encode_message(msg, json));
        }
        // out-of-range limits rejected on encode
        msg = ProtocolMessage{};
        msg.kind = MessageKind::run;
        msg.run_id = 1;
        msg.mode = RunMode::function_body;
        msg.source = "1";
        msg.chunk_name = "script.js";
        msg.limits = Limits{};
        msg.limits.max_memory_bytes = 9ull * 1024ull * 1024ull * 1024ull;
        expect(!encode_message(msg, json));
        msg.limits = Limits{};
        msg.limits.max_result_depth = 65;
        expect(!encode_message(msg, json));
        msg.limits = Limits{};
        msg.limits.max_in_flight_host_calls = 65;
        expect(!encode_message(msg, json));
        // source exceeds max_source_bytes
        msg.limits = Limits{};
        msg.limits.max_source_bytes = 4;
        msg.source = "return 1;";
        expect(!encode_message(msg, json));
        // invalid mode enum value
        msg.limits = Limits{};
        msg.source = "1";
        msg.mode = static_cast<RunMode>(7);
        expect(!encode_message(msg, json));
        // invalid tool names / prefix collision
        msg.mode = RunMode::function_body;
        msg.tools.clear();
        msg.tools.push_back(make_tool("bad name"));
        expect(!encode_message(msg, json));
        msg.tools.clear();
        msg.tools.push_back(make_tool("foo"));
        msg.tools.push_back(make_tool("foo.bar"));
        expect(!encode_message(msg, json));
        msg.tools.clear();
        msg.tools.push_back(make_tool("__proto__"));
        expect(!encode_message(msg, json));
        msg.tools.clear();
        msg.tools.push_back(make_tool("ok_name"));
        expect(encode_message(msg, json));
        // empty chunk_name / embedded NUL
        msg.chunk_name = "";
        expect(!encode_message(msg, json));
        msg.chunk_name.assign("a");
        msg.chunk_name.push_back('\0');
        msg.chunk_name.push_back('b');
        expect(!encode_message(msg, json));
        // ready pid 0 invalid
        msg = ProtocolMessage{};
        msg.kind = MessageKind::ready;
        msg.pid = 0;
        expect(!encode_message(msg, json));
        // tool_call invalid args / call id 0
        msg = ProtocolMessage{};
        msg.kind = MessageKind::tool_call;
        msg.run_id = 1;
        msg.call_id = 1;
        msg.name = "a.b";
        msg.args = "{}";
        expect(encode_message(msg, json));
        msg.args = "not json";
        expect(!encode_message(msg, json));
        msg.args = "{}";
        msg.call_id = 0;
        expect(!encode_message(msg, json));
        // result kind json with invalid / empty text
        msg = ProtocolMessage{};
        msg.kind = MessageKind::result;
        msg.run_id = 1;
        msg.value.kind = Value::Kind::json;
        msg.value.s = "";
        expect(!encode_message(msg, json));
        msg.value.s = "not json";
        expect(!encode_message(msg, json));
        msg.value.s = "{\"a\":1}";
        expect(encode_message(msg, json));
        // wrong protocol version
        msg.protocol = 2;
        expect(!encode_message(msg, json));
    };

    // =====================================================================
    // framed_child + real kimix_qjs_worker tests
    // =====================================================================

    "framed_child_spawn_errors"_test = [] {
        kimix::unique_ptr<framed_child> child;
        kimix::string err;

        framed_child_options empty;
        expect(!framed_child::spawn(empty, child, err));
        expect(!err.empty());
        expect(child == nullptr);

        const kimix::string missing = sibling_exe("kimix_missing_worker_zzz");
        framed_child_options opts;
        opts.argv.push_back(missing);
        opts.clean_env = true;
        expect(!framed_child::spawn(opts, child, err));
        expect(!err.empty());
        expect(child == nullptr);
        expect(!contains_text(kimix::string_view(err.data(), err.size()), "kimix_missing_worker_zzz"));
    };

    "framed_child_worker_handshake_and_shutdown"_test = [] {
        kimix::unique_ptr<framed_child> child;
        expect(spawn_real_worker(child));
        expect(child != nullptr);
        expect(child->pid() > 0);
        expect(child->is_alive());
        expect(child->stderr_snapshot().empty());

        uint64_t ready_pid = 0;
        expect(read_ready(child, ready_pid));
        expect(ready_pid == static_cast<uint64_t>(child->pid()));

        ProtocolMessage shutdown;
        shutdown.kind = MessageKind::shutdown;
        shutdown.protocol = kProtocolVersion;
        expect(write_frame_to_child(*child, shutdown));
        child->close_stdin();
        int code = -1;
        expect(child->wait_exit(3000, code));
        expect(code == 0);
        expect(!child->is_alive());
        expect(child->stderr_snapshot().empty());
    };

    "framed_child_read_exact_timeout_and_cancel"_test = [] {
        kimix::unique_ptr<framed_child> child;
        expect(spawn_real_worker(child));
        uint64_t ready_pid = 0;
        expect(read_ready(child, ready_pid));

        unsigned char byte = 0;
        bool eof = false;
        bool cancelled = false;
        bool timeout = false;

        // read_available with timeout 0 reports no data without blocking
        size_t got = 123;
        bool ioerr = true;
        expect(child->read_available(&byte, 1, 0, got, eof, ioerr));
        expect(got == 0 && !eof && !ioerr);

        const int64_t t0 = now_i64();
        expect(!child->read_exact(&byte, 1, now_i64() + 60, nullptr, eof, cancelled, timeout));
        expect(timeout && !eof && !cancelled);
        expect(now_i64() - t0 >= 40);

        std::atomic<bool> cancel_flag{true};
        const int64_t t1 = now_i64();
        expect(!child->read_exact(&byte, 1, now_i64() + 5000, &cancel_flag, eof, cancelled,
                                  timeout));
        expect(cancelled && !eof && !timeout);
        expect(now_i64() - t1 < 1000);

        // cleanup: shutdown
        ProtocolMessage shutdown;
        shutdown.kind = MessageKind::shutdown;
        shutdown.protocol = kProtocolVersion;
        expect(write_frame_to_child(*child, shutdown));
        child->close_stdin();
        int code = -1;
        expect(child->wait_exit(3000, code));
        expect(code == 0);
    };

    "worker_runs_function_body_and_script_once"_test = [] {
        // function_body returning a JSON object with console output
        {
            kimix::unique_ptr<framed_child> child;
            expect(spawn_real_worker(child));
            uint64_t pid = 0;
            expect(read_ready(child, pid));

            ProtocolMessage run;
            run.kind = MessageKind::run;
            run.protocol = kProtocolVersion;
            run.run_id = 1;
            run.mode = RunMode::function_body;
            run.source = "console.log('hi'); return { sum: 1 + 2, ok: true };";
            run.chunk_name = "script.js";
            run.limits = Limits{};
            expect(write_frame_to_child(*child, run));

            kimix::string json;
            expect(read_frame_from_child(*child, json, now_i64() + 5000));
            ProtocolMessage result;
            expect(decode_message(kimix::string_view(json.data(), json.size()), result));
            expect(result.kind == MessageKind::result);
            expect(result.run_id == 1);
            expect(result.status == Status::ok);
            expect(result.value.kind == Value::Kind::json);
            expect(result.value.s == "{\"ok\":true,\"sum\":3}");
            expect(contains_text(kimix::string_view(result.output.data(), result.output.size()),
                                 "hi"));
            expect(result.stats.memory_leaked == 0);
            int code = -1;
            expect(child->wait_exit(3000, code));
            expect(code == 0);
        }
        // script mode returning a scalar number; the worker exits after one run
        {
            kimix::unique_ptr<framed_child> child;
            expect(spawn_real_worker(child));
            uint64_t pid = 0;
            expect(read_ready(child, pid));

            ProtocolMessage run;
            run.kind = MessageKind::run;
            run.protocol = kProtocolVersion;
            run.run_id = 2;
            run.mode = RunMode::script;
            run.source = "1 + 2";
            run.chunk_name = "calc.js";
            run.limits = Limits{};
            expect(write_frame_to_child(*child, run));

            kimix::string json;
            expect(read_frame_from_child(*child, json, now_i64() + 5000));
            ProtocolMessage result;
            expect(decode_message(kimix::string_view(json.data(), json.size()), result));
            expect(result.kind == MessageKind::result && result.run_id == 2);
            expect(result.status == Status::ok);
            expect(result.value.kind == Value::Kind::number);
            expect(result.value.d == 3.0);
            // The worker exited after its single run: stdout reaches EOF and is
            // closed (no second result frame is ever produced).
            {
                unsigned char b = 0;
                bool eof = false, cancelled = false, timeout = false;
                expect(!child->read_exact(&b, 1, now_i64() + 3000, nullptr, eof, cancelled,
                                          timeout));
                expect(eof && !timeout && !cancelled);
            }
            int code = -1;
            expect(child->wait_exit(3000, code));
            expect(code == 0);
        }
    };

    "worker_rejects_bad_first_frame"_test = [] {
        // non-run first message (cancel) -> exits non-zero
        {
            kimix::unique_ptr<framed_child> child;
            expect(spawn_real_worker(child));
            uint64_t pid = 0;
            expect(read_ready(child, pid));
            ProtocolMessage cancel;
            cancel.kind = MessageKind::cancel;
            cancel.protocol = kProtocolVersion;
            cancel.run_id = 1;
            expect(write_frame_to_child(*child, cancel));
            child->close_stdin();
            int code = 0;
            expect(child->wait_exit(3000, code));
            expect(code != 0);
        }
        // zero-length frame header -> exits non-zero
        {
            kimix::unique_ptr<framed_child> child;
            expect(spawn_real_worker(child));
            uint64_t pid = 0;
            expect(read_ready(child, pid));
            const std::byte zeros[4] = {std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}};
            expect(child->write_all(zeros, 4, 2000));
            child->close_stdin();
            int code = 0;
            expect(child->wait_exit(3000, code));
            expect(code != 0);
        }
        // clean EOF after ready -> exits 0
        {
            kimix::unique_ptr<framed_child> child;
            expect(spawn_real_worker(child));
            uint64_t pid = 0;
            expect(read_ready(child, pid));
            child->close_stdin();
            int code = -1;
            expect(child->wait_exit(3000, code));
            expect(code == 0);
        }
        // truncated frame (header promises 10 bytes, only 3 arrive before EOF)
        {
            kimix::unique_ptr<framed_child> child;
            expect(spawn_real_worker(child));
            uint64_t pid = 0;
            expect(read_ready(child, pid));
            std::byte header[4];
            make_header(10, header);
            expect(child->write_all(header, 4, 2000));
            const char partial[3] = {'{', '"', 'a'};
            expect(child->write_all(partial, 3, 2000));
            child->close_stdin();
            int code = 0;
            expect(child->wait_exit(3000, code));
            expect(code != 0);
        }
    };

    "worker_tool_call_and_tool_error_via_ipc"_test = [] {
        // successful tool round-trip over real pipes
        {
            kimix::unique_ptr<framed_child> child;
            expect(spawn_real_worker(child));
            uint64_t pid = 0;
            expect(read_ready(child, pid));

            ProtocolMessage run;
            run.kind = MessageKind::run;
            run.protocol = kProtocolVersion;
            run.run_id = 5;
            run.mode = RunMode::function_body;
            run.source = "const r = await tools.echo({b: 2, a: 1}); return r;";
            run.chunk_name = "tools.js";
            run.limits = Limits{};
            run.tools.push_back(make_tool("echo"));
            expect(write_frame_to_child(*child, run));

            kimix::string json;
            expect(read_frame_from_child(*child, json, now_i64() + 5000));
            ProtocolMessage call;
            expect(decode_message(kimix::string_view(json.data(), json.size()), call, nullptr));
            expect(call.kind == MessageKind::tool_call);
            expect(call.run_id == 5);
            expect(call.call_id != 0);
            expect(call.ordinal == 1);
            expect(call.name == "echo");
            expect(call.args == "{\"a\":1,\"b\":2}");

            ProtocolMessage reply;
            reply.kind = MessageKind::tool_result;
            reply.protocol = kProtocolVersion;
            reply.run_id = 5;
            reply.call_id = call.call_id;
            reply.ok = true;
            reply.result = "{\"y\":2}";
            expect(write_frame_to_child(*child, reply));

            expect(read_frame_from_child(*child, json, now_i64() + 5000));
            ProtocolMessage result;
            expect(decode_message(kimix::string_view(json.data(), json.size()), result));
            expect(result.kind == MessageKind::result && result.status == Status::ok);
            expect(result.value.kind == Value::Kind::json);
            expect(result.value.s == "{\"y\":2}");
            expect(result.stats.host_calls == 1);
            int code = -1;
            expect(child->wait_exit(3000, code));
            expect(code == 0);
        }
        // business ToolError is catchable inside JS
        {
            kimix::unique_ptr<framed_child> child;
            expect(spawn_real_worker(child));
            uint64_t pid = 0;
            expect(read_ready(child, pid));

            ProtocolMessage run;
            run.kind = MessageKind::run;
            run.protocol = kProtocolVersion;
            run.run_id = 6;
            run.mode = RunMode::function_body;
            run.source =
                "try { await tools.fail({}); return 'no'; } catch (e) { "
                "return { code: e.code, msg: e.message, toolError: e instanceof ToolError }; }";
            run.chunk_name = "tools.js";
            run.limits = Limits{};
            run.tools.push_back(make_tool("fail"));
            expect(write_frame_to_child(*child, run));

            kimix::string json;
            expect(read_frame_from_child(*child, json, now_i64() + 5000));
            ProtocolMessage call;
            expect(decode_message(kimix::string_view(json.data(), json.size()), call));
            expect(call.kind == MessageKind::tool_call && call.name == "fail");

            ProtocolMessage reply;
            reply.kind = MessageKind::tool_result;
            reply.protocol = kProtocolVersion;
            reply.run_id = 6;
            reply.call_id = call.call_id;
            reply.ok = false;
            reply.error_code = "E_BOOM";
            reply.error_message = "boom";
            expect(write_frame_to_child(*child, reply));

            expect(read_frame_from_child(*child, json, now_i64() + 5000));
            ProtocolMessage result;
            expect(decode_message(kimix::string_view(json.data(), json.size()), result));
            expect(result.kind == MessageKind::result && result.status == Status::ok);
            expect(result.value.kind == Value::Kind::json);
            expect(result.value.s == "{\"code\":\"E_BOOM\",\"msg\":\"boom\",\"toolError\":true}");
            int code = -1;
            expect(child->wait_exit(3000, code));
            expect(code == 0);
        }
    };

    "worker_has_no_typescript_path"_test = [] {
        kimix::unique_ptr<framed_child> child;
        expect(spawn_real_worker(child));
        uint64_t pid = 0;
        expect(read_ready(child, pid));

        ProtocolMessage run;
        run.kind = MessageKind::run;
        run.protocol = kProtocolVersion;
        run.run_id = 1;
        run.mode = RunMode::function_body;
        run.source = "const x: number = 1; return x;";
        run.chunk_name = "script.js";
        run.limits = Limits{};
        expect(write_frame_to_child(*child, run));

        kimix::string json;
        expect(read_frame_from_child(*child, json, now_i64() + 5000));
        ProtocolMessage result;
        expect(decode_message(kimix::string_view(json.data(), json.size()), result));
        // The worker executes JavaScript only: a TS annotation is a syntax
        // error, never a typecheck request.
        expect(result.status == Status::syntax);
        expect(contains_text(kimix::string_view(result.message.data(), result.message.size()),
                             "SYNTAX:"));
        int code = -1;
        expect(child->wait_exit(3000, code));
        expect(code == 0);
    };

    "framed_child_stderr_drain_and_bounds"_test = [] {
        kimix::unique_ptr<framed_child> child;
        expect(spawn_fake_worker(child));
        uint64_t pid = 0;
        expect(read_ready(child, pid));

        ProtocolMessage run;
        run.kind = MessageKind::run;
        run.protocol = kProtocolVersion;
        run.run_id = 1;
        run.mode = RunMode::function_body;
        run.source = "return 1;";
        run.chunk_name = "fake_stderr_noise";
        run.limits = Limits{};
        expect(write_frame_to_child(*child, run));

        kimix::string json;
        expect(read_frame_from_child(*child, json, now_i64() + 5000));
        ProtocolMessage result;
        expect(decode_message(kimix::string_view(json.data(), json.size()), result));
        expect(result.status == Status::ok && result.value.s == "clean");
        child->close_stdin();
        int code = -1;
        expect(child->wait_exit(3000, code));
        expect(code == 0);
        unsigned char probe = 0;
        size_t got = 0;
        bool eof = false, ioerr = false;
        (void)child->read_available(&probe, 1, 30, got, eof, ioerr);
        const kimix::string snapshot = child->stderr_snapshot();
        expect(contains_text(kimix::string_view(snapshot.data(), snapshot.size()), "leak.txt"));
        expect(snapshot.size() <= 16u * 1024u);
    };

    // =====================================================================
    // PtcSupervisor tests
    // =====================================================================

    "supervisor_rejects_typescript_without_spawning"_test = [] {
        SupervisorConfig cfg = base_config();
        PtcSupervisor sup(cfg);
        RunSpec spec = make_spec("const x: number = 1;\nreturn x;", RunMode::function_body,
                                 "script.ts");
        spec.language = Language::typescript;
        const qjs::Result res = sup.run(spec, {}, Limits{}, null_handler(), nullptr);
        expect(res.status == Status::typecheck);
        expect(contains_text(kimix::string_view(res.message.data(), res.message.size()),
                             "TYPECHECK:"));
        expect(sup.total_workers_spawned() == 0);
        expect(sup.active_workers() == 0);
        expect(sup.idle_workers() == 0);
    };

    "supervisor_runs_function_body_script_and_output"_test = [] {
        SupervisorConfig cfg = base_config();
        PtcSupervisor sup(cfg);

        // function_body with console output
        {
            const qjs::Result res = sup.run(
                make_spec("console.log('captured line'); return { v: 6 * 7, s: 'ok' };"), {}, Limits{},
                null_handler(), nullptr);
            expect(res.status == Status::ok);
            expect(res.value.kind == Value::Kind::json);
            expect(res.value.s == "{\"s\":\"ok\",\"v\":42}");
            expect(contains_text(kimix::string_view(res.output.data(), res.output.size()),
                                 "captured line"));
            expect(res.stats.memory_leaked == 0);
            expect(res.stats.host_calls == 0);
        }
        // script mode scalar
        {
            const qjs::Result res =
                sup.run(make_spec("6 * 7", RunMode::script), {}, Limits{}, null_handler(), nullptr);
            expect(res.status == Status::ok);
            expect(res.value.kind == Value::Kind::number);
            expect(res.value.d == 42.0);
        }
        // errors carry the sanitized chunk name, never host path segments
        {
            const qjs::Result res = sup.run(
                make_spec("const = ;", RunMode::function_body, "C:/secret/host/only/script.js"),
                {}, Limits{}, null_handler(), nullptr);
            expect(res.status == Status::syntax);
            const kimix::string_view msg(res.message.data(), res.message.size());
            expect(contains_text(msg, "SYNTAX:"));
            expect(!contains_text(msg, "secret"));
            expect(!contains_text(msg, "only"));
            expect(contains_text(msg, "script.js"));
            expect(res.output.empty());
        }
        expect(sup.active_workers() == 0);
    };

    "supervisor_promise_all_concurrent_out_of_order"_test = [] {
        struct state {
            std::mutex m;
            std::condition_variable cv;
            bool fast_done = false;
            int in_flight = 0;
            int max_in_flight = 0;
        };
        auto st = std::make_shared<state>();
        ToolHandler handler = [st](const HostCall &call, const CancelToken &cancel) -> HostReply {
            HostReply reply;
            reply.id = call.id;
            reply.ok = true;
            {
                std::unique_lock<std::mutex> lock(st->m);
                ++st->in_flight;
                if (st->in_flight > st->max_in_flight) {
                    st->max_in_flight = st->in_flight;
                }
                if (call.name == "slow_op") {
                    st->cv.wait_for(lock, std::chrono::milliseconds(4000),
                                    [&] { return st->fast_done || cancel.cancelled(); });
                } else {
                    st->fast_done = true;
                    st->cv.notify_all();
                }
                --st->in_flight;
            }
            reply.json.assign(call.name == "slow_op" ? "{\"id\":1}" : "{\"id\":2}");
            return reply;
        };

        SupervisorConfig cfg = base_config();
        cfg.max_workers = 1;
        PtcSupervisor sup(cfg);
        kimix::vector<ToolSpec> tools;
        tools.push_back(make_tool("slow_op"));
        tools.push_back(make_tool("fast_op"));

        const qjs::Result res = sup.run(
            make_spec("const rs = await Promise.all([tools.slow_op({}), tools.fast_op({})]); "
                      "return rs;"),
            tools, Limits{}, handler, nullptr);
        expect(res.status == Status::ok);
        expect(res.value.kind == Value::Kind::json);
        expect(res.value.s == "[{\"id\":1},{\"id\":2}]");
        expect(res.stats.host_calls == 2);
        expect(st->max_in_flight >= 2);
        expect(sup.active_workers() == 0);
    };

    "supervisor_business_tool_error_catchable"_test = [] {
        auto seen_args = std::make_shared<kimix::string>();
        ToolHandler handler = [seen_args](const HostCall &call, const CancelToken &) -> HostReply {
            HostReply reply;
            reply.id = call.id;
            if (call.name == "fail") {
                reply.ok = false;
                reply.error_code.assign("E_BOOM");
                reply.error_message.assign("something failed");
                return reply;
            }
            seen_args->assign(call.args_json.data(), call.args_json.size());
            reply.ok = true;
            reply.json.assign("{\"echoed\":true}");
            return reply;
        };
        SupervisorConfig cfg = base_config();
        PtcSupervisor sup(cfg);
        kimix::vector<ToolSpec> tools;
        tools.push_back(make_tool("fail"));
        tools.push_back(make_tool("echo"));

        const qjs::Result res = sup.run(
            make_spec("try { await tools.fail({a: 1}); return 'unexpected'; } "
                      "catch (e) { const r = await tools.echo({a: 1}); "
                      "return { code: e.code, msg: e.message, isToolError: e instanceof ToolError, "
                      "echoed: r.echoed }; }"),
            tools, Limits{}, handler, nullptr);
        expect(res.status == Status::ok);
        expect(res.value.kind == Value::Kind::json);
        expect(res.value.s ==
               "{\"code\":\"E_BOOM\",\"echoed\":true,\"isToolError\":true,"
               "\"msg\":\"something failed\"}");
        expect(*seen_args == "{\"a\":1}");
        expect(res.stats.host_calls == 2);
    };

    "supervisor_whitelist_rejects_unknown_tool"_test = [] {
        SupervisorConfig cfg = base_config();
        cfg.worker_executable = fake_worker_exe();
        PtcSupervisor sup(cfg);
        auto calls = std::make_shared<std::atomic<int>>(0);
        ToolHandler handler = [calls](const HostCall &call, const CancelToken &) -> HostReply {
            calls->fetch_add(1);
            HostReply reply;
            reply.id = call.id;
            reply.ok = true;
            reply.json.assign("null");
            return reply;
        };
        const qjs::Result res = sup.run(make_spec("return 1;", RunMode::function_body,
                                                  "fake_unknown_tool"),
                                        {}, Limits{}, handler, nullptr);
        expect(res.status == Status::ok);
        expect(res.value.kind == Value::Kind::string);
        expect(res.value.s == "UNKNOWN_TOOL");
        expect(calls->load() == 0);
        expect(sup.active_workers() == 0);
    };

    "supervisor_clean_env"_test = [] {
        const char *name = "KIMIX_QJS_TEST_SECRET";
        expect(set_env_value(name, "super-secret-value"));
        {
            SupervisorConfig cfg = base_config();
            cfg.worker_executable = fake_worker_exe();
            cfg.clean_env = true;
            PtcSupervisor sup(cfg);
            const qjs::Result res = sup.run(make_spec("return 1;", RunMode::function_body,
                                                      "fake_env"),
                                            {}, Limits{}, null_handler(), nullptr);
            expect(res.status == Status::ok);
            expect(res.value.kind == Value::Kind::string);
            expect(res.value.s == "clean");
        }
        {
            SupervisorConfig cfg = base_config();
            cfg.worker_executable = fake_worker_exe();
            cfg.clean_env = false;
            PtcSupervisor sup(cfg);
            const qjs::Result res = sup.run(make_spec("return 1;", RunMode::function_body,
                                                      "fake_env"),
                                            {}, Limits{}, null_handler(), nullptr);
            expect(res.status == Status::ok);
            expect(res.value.kind == Value::Kind::string);
            expect(res.value.s == "leaked");
        }
        expect(set_env_value(name, ""));
    };

    "supervisor_fake_worker_failures_are_worker_errors"_test = [] {
        const char *modes[] = {"fake_crash",        "fake_badframe_zero",
                               "fake_badframe_huge", "fake_badjson",
                               "fake_wrong_run_id",  "fake_dup_call",
                               "fake_bad_tool_args"};
        for (const char *mode : modes) {
            SupervisorConfig cfg = base_config();
            cfg.worker_executable = fake_worker_exe();
            PtcSupervisor sup(cfg);
            kimix::vector<ToolSpec> tools;
            if (kimix::string_view(mode) == kimix::string_view("fake_bad_tool_args")) {
                tools.push_back(make_tool("fake.tool"));
            }
            auto calls = std::make_shared<std::atomic<int>>(0);
            ToolHandler handler = [calls](const HostCall &call,
                                          const CancelToken &) -> HostReply {
                calls->fetch_add(1);
                HostReply reply;
                reply.id = call.id;
                reply.ok = true;
                reply.json.assign("null");
                return reply;
            };
            const qjs::Result res = sup.run(
                make_spec("return 1;", RunMode::function_body, mode), tools, Limits{}, handler,
                nullptr);
            expect(res.status == Status::worker) << mode;
            expect(contains_text(kimix::string_view(res.message.data(), res.message.size()),
                                 "WORKER:"))
                << mode;
            expect(calls->load() == 0) << mode;
            expect(sup.active_workers() == 0) << mode;
        }
        // a result exceeding the run limits is rejected as a worker error
        {
            SupervisorConfig cfg = base_config();
            cfg.worker_executable = fake_worker_exe();
            PtcSupervisor sup(cfg);
            Limits limits;
            limits.max_result_bytes = 1024;
            const qjs::Result res = sup.run(
                make_spec("return 1;", RunMode::function_body, "fake_oversized_result"), {},
                limits, null_handler(), nullptr);
            expect(res.status == Status::worker);
            const kimix::string_view msg(res.message.data(), res.message.size());
            expect(contains_text(msg, "WORKER:"));
            expect(contains_text(msg, "exceeds the run limits"));
        }
    };

    "supervisor_bad_executable_and_handshake_failures"_test = [] {
        // missing explicit executable
        {
            SupervisorConfig cfg = base_config();
            const kimix::string missing = sibling_exe("kimix_missing_worker_zzz");
            cfg.worker_executable = missing;
            PtcSupervisor sup(cfg);
            const qjs::Result res =
                sup.run(make_spec("return 1;"), {}, Limits{}, null_handler(), nullptr);
            expect(res.status == Status::worker);
            const kimix::string_view msg(res.message.data(), res.message.size());
            expect(contains_text(msg, "WORKER:"));
            expect(!contains_text(msg, "kimix_missing_worker_zzz"));
            expect(res.output.empty());
            expect(sup.total_workers_spawned() == 0);
            expect(sup.active_workers() == 0);
        }
        // locator: explicit wins; default finds the sibling worker
        {
            const kimix::string explicit_path = PtcSupervisor::locate_worker_executable(
                kimix::string_view("rel/path/kimix_qjs_worker.exe"));
            expect(explicit_path == "rel/path/kimix_qjs_worker.exe");
            const kimix::string located = PtcSupervisor::locate_worker_executable();
            expect(!located.empty());
            expect(contains_text(kimix::string_view(located.data(), located.size()),
                                 "kimix_qjs_worker"));
            expect(file_exists(located));
        }
        // malformed handshake (fixture writes 0xFFFFFFFF instead of ready)
        {
            variant_file variant;
            if (create_variant_link(fake_worker_exe(), "badhandshake", variant.path)) {
                SupervisorConfig cfg = base_config();
                cfg.worker_executable = variant.path;
                cfg.handshake_timeout_ms = 1000.0;
                PtcSupervisor sup(cfg);
                const int64_t t0 = now_i64();
                const qjs::Result res =
                    sup.run(make_spec("return 1;"), {}, Limits{}, null_handler(), nullptr);
                expect(res.status == Status::worker);
                const kimix::string_view msg(res.message.data(), res.message.size());
                expect(contains_text(msg, "WORKER:"));
                expect(contains_text(msg, "handshake"));
                expect(!contains_text(msg, "kimix_fake_badhandshake"));
                expect(now_i64() - t0 < 3000);
                expect(sup.active_workers() == 0);
            } else {
                std::printf("skipping bad-handshake test: cannot create fixture variant\n");
            }
        }
        // handshake timeout (fixture never sends ready)
        {
            variant_file variant;
            if (create_variant_link(fake_worker_exe(), "hanghandshake", variant.path)) {
                SupervisorConfig cfg = base_config();
                cfg.worker_executable = variant.path;
                cfg.handshake_timeout_ms = 150.0;
                PtcSupervisor sup(cfg);
                const int64_t t0 = now_i64();
                const qjs::Result res =
                    sup.run(make_spec("return 1;"), {}, Limits{}, null_handler(), nullptr);
                expect(res.status == Status::worker);
                const kimix::string_view msg(res.message.data(), res.message.size());
                expect(contains_text(msg, "WORKER:"));
                expect(contains_text(msg, "handshake timed out"));
                expect(now_i64() - t0 < 4000);
                expect(sup.active_workers() == 0);
            } else {
                std::printf("skipping handshake-timeout test: cannot create fixture variant\n");
            }
        }
    };

    "supervisor_wall_timeout_kills_hung_workers"_test = [] {
        // real worker: pure JS infinite loop, wall budget trips inside the worker
        {
            SupervisorConfig cfg = base_config();
            PtcSupervisor sup(cfg);
            Limits limits;
            limits.max_js_ms = 10000.0;
            limits.max_wall_ms = 150.0;
            limits.cancel_grace_ms = 50.0;
            const int64_t t0 = now_i64();
            const qjs::Result res = sup.run(make_spec("while (true) {}"), {}, limits,
                                            null_handler(), nullptr);
            expect(res.status == Status::timeout);
            expect(contains_text(kimix::string_view(res.message.data(), res.message.size()),
                                 "TIMEOUT:"));
            expect(now_i64() - t0 < 4000);
            expect(sup.active_workers() == 0);
        }
        // fake worker that never responds: the supervisor itself kills it
        {
            SupervisorConfig cfg = base_config();
            cfg.worker_executable = fake_worker_exe();
            PtcSupervisor sup(cfg);
            Limits limits;
            limits.max_js_ms = 10000.0;
            limits.max_wall_ms = 150.0;
            const int64_t t0 = now_i64();
            const qjs::Result res =
                sup.run(make_spec("return 1;", RunMode::function_body, "fake_hang_run"), {},
                        limits, null_handler(), nullptr);
            expect(res.status == Status::timeout);
            expect(contains_text(kimix::string_view(res.message.data(), res.message.size()),
                                 "TIMEOUT:"));
            expect(now_i64() - t0 < 4000);
            expect(sup.active_workers() == 0);
        }
    };

    "supervisor_cancel_token_stops_js_loop"_test = [] {
        SupervisorConfig cfg = base_config();
        PtcSupervisor sup(cfg);
        Limits limits;
        limits.max_js_ms = 10000.0;
        limits.max_wall_ms = 10000.0;
        limits.cancel_grace_ms = 50.0;
        CancelToken token;
        std::thread canceller([&token] {
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
            token.cancel();
        });
        const int64_t t0 = now_i64();
        const qjs::Result res =
            sup.run(make_spec("while (true) {}"), {}, limits, null_handler(), &token);
        canceller.join();
        expect(res.status == Status::cancelled);
        expect(contains_text(kimix::string_view(res.message.data(), res.message.size()),
                             "CANCELLED:"));
        expect(now_i64() - t0 < 4000);
        expect(sup.active_workers() == 0);
    };

    "supervisor_cancel_grace_kills_unresponsive_worker"_test = [] {
        SupervisorConfig cfg = base_config();
        cfg.worker_executable = fake_worker_exe();
        PtcSupervisor sup(cfg);
        Limits limits;
        limits.max_js_ms = 10000.0;
        limits.max_wall_ms = 10000.0;
        limits.cancel_grace_ms = 80.0;
        CancelToken token;
        std::thread canceller([&token] {
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            token.cancel();
        });
        const int64_t t0 = now_i64();
        const qjs::Result res =
            sup.run(make_spec("return 1;", RunMode::function_body, "fake_hang_run"), {}, limits,
                    null_handler(), &token);
        canceller.join();
        expect(res.status == Status::cancelled);
        expect(contains_text(kimix::string_view(res.message.data(), res.message.size()),
                             "CANCELLED:"));
        expect(now_i64() - t0 < 4000);
        expect(sup.active_workers() == 0);
    };

    "supervisor_hanging_tool_cancel"_test = [] {
        struct hang_state {
            std::mutex m;
            std::condition_variable cv;
            bool entered = false;
            bool observed_cancel = false;
        };
        auto st = std::make_shared<hang_state>();
        ToolHandler handler = [st](const HostCall &call, const CancelToken &cancel) -> HostReply {
            {
                std::unique_lock<std::mutex> lock(st->m);
                st->entered = true;
                st->cv.notify_all();
            }
            const int64_t deadline = now_i64() + 8000;
            while (!cancel.cancelled() && now_i64() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            {
                std::lock_guard<std::mutex> lock(st->m);
                st->observed_cancel = cancel.cancelled();
            }
            HostReply reply;
            reply.id = call.id;
            reply.ok = false;
            reply.error_code.assign("CANCELLED");
            reply.error_message.assign("cancelled by host");
            return reply;
        };
        SupervisorConfig cfg = base_config();
        PtcSupervisor sup(cfg);
        Limits limits;
        limits.max_js_ms = 10000.0;
        limits.max_wall_ms = 10000.0;
        limits.cancel_grace_ms = 100.0;
        kimix::vector<ToolSpec> tools;
        tools.push_back(make_tool("hang"));
        CancelToken token;
        std::thread canceller([st, &token] {
            {
                std::unique_lock<std::mutex> lock(st->m);
                st->cv.wait_for(lock, std::chrono::milliseconds(4000),
                                [&] { return st->entered; });
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            token.cancel();
        });
        const int64_t t0 = now_i64();
        const qjs::Result res =
            sup.run(make_spec("await tools.hang({}); return 1;"), tools, limits, handler, &token);
        canceller.join();
        expect(res.status == Status::cancelled);
        expect(contains_text(kimix::string_view(res.message.data(), res.message.size()),
                             "CANCELLED:"));
        expect(st->observed_cancel);
        expect(now_i64() - t0 < 4000);
        expect(sup.active_workers() == 0);
    };

    "supervisor_concurrency_cap_returns_busy"_test = [] {
        struct block_state {
            std::mutex m;
            std::condition_variable cv;
            bool entered = false;
            bool release = false;
        };
        auto st = std::make_shared<block_state>();
        ToolHandler handler = [st](const HostCall &call, const CancelToken &cancel) -> HostReply {
            std::unique_lock<std::mutex> lock(st->m);
            st->entered = true;
            st->release = false;
            st->cv.notify_all();
            st->cv.wait_for(lock, std::chrono::milliseconds(5000),
                            [&] { return st->release || cancel.cancelled(); });
            HostReply reply;
            reply.id = call.id;
            reply.ok = true;
            reply.json.assign("{\"ok\":true}");
            return reply;
        };
        SupervisorConfig cfg = base_config();
        cfg.max_workers = 1;
        cfg.idle_pool_size = 0;
        PtcSupervisor sup(cfg);
        kimix::vector<ToolSpec> tools;
        tools.push_back(make_tool("block"));

        qjs::Result r1;
        std::thread runner([&] {
            r1 = sup.run(make_spec("const r = await tools.block({}); return r;"), tools,
                         Limits{}, handler, nullptr);
        });
        {
            std::unique_lock<std::mutex> lock(st->m);
            st->cv.wait_for(lock, std::chrono::milliseconds(5000), [&] { return st->entered; });
        }
        const int64_t t0 = now_i64();
        const qjs::Result busy =
            sup.run(make_spec("return 1;"), {}, Limits{}, null_handler(), nullptr);
        expect(busy.status == Status::worker);
        expect(contains_text(kimix::string_view(busy.message.data(), busy.message.size()),
                             "busy"));
        expect(now_i64() - t0 < 1000);
        expect(sup.active_workers() == 1);
        expect(sup.total_workers_spawned() == 1);
        {
            std::lock_guard<std::mutex> lock(st->m);
            st->release = true;
            st->cv.notify_all();
        }
        runner.join();
        expect(r1.status == Status::ok);
        expect(r1.value.kind == Value::Kind::json);
        expect(r1.value.s == "{\"ok\":true}");
        expect(sup.active_workers() == 0);
        expect(sup.total_workers_spawned() == 1);
    };

    "supervisor_one_worker_per_run_and_warm_pool"_test = [] {
        // no warm pool: every run spawns exactly one fresh worker, never reused
        {
            SupervisorConfig cfg = base_config();
            cfg.idle_pool_size = 0;
            PtcSupervisor sup(cfg);
            for (int i = 0; i < 2; ++i) {
                const qjs::Result res =
                    sup.run(make_spec("return 1;"), {}, Limits{}, null_handler(), nullptr);
                expect(res.status == Status::ok);
                expect(res.value.d == 1.0);
            }
            expect(sup.total_workers_spawned() == 2);
            expect(sup.idle_workers() == 0);
            expect(sup.active_workers() == 0);
        }
        // warm pool: claim one warm worker per run, replenish afterwards
        {
            SupervisorConfig cfg = base_config();
            cfg.max_workers = 2;
            cfg.idle_pool_size = 1;
            PtcSupervisor sup(cfg);
            expect(sup.total_workers_spawned() == 0);
            expect(sup.warm_up());
            expect(sup.idle_workers() == 1);
            expect(sup.total_workers_spawned() == 1);

            const qjs::Result res1 =
                sup.run(make_spec("return 2;"), {}, Limits{}, null_handler(), nullptr);
            expect(res1.status == Status::ok && res1.value.d == 2.0);
            // one claimed from the pool, one replacement spawned at the end
            expect(sup.total_workers_spawned() == 2);
            expect(sup.idle_workers() == 1);

            const qjs::Result res2 =
                sup.run(make_spec("return 3;"), {}, Limits{}, null_handler(), nullptr);
            expect(res2.status == Status::ok && res2.value.d == 3.0);
            expect(sup.total_workers_spawned() == 3);
            expect(sup.idle_workers() == 1);

            sup.shutdown();
            expect(sup.idle_workers() == 0);
            const qjs::Result closed =
                sup.run(make_spec("return 4;"), {}, Limits{}, null_handler(), nullptr);
            expect(closed.status == Status::worker);
            expect(contains_text(kimix::string_view(closed.message.data(), closed.message.size()),
                                 "shutting down"));
        }
        // warm_up fails cleanly with a bad executable
        {
            SupervisorConfig cfg = base_config();
            cfg.idle_pool_size = 1;
            cfg.worker_executable = sibling_exe("kimix_missing_worker_zzz");
            PtcSupervisor sup(cfg);
            kimix::string err;
            expect(!sup.warm_up(&err));
            expect(!err.empty());
            expect(sup.total_workers_spawned() == 0);
            expect(sup.idle_workers() == 0);
        }
    };

    "supervisor_memory_bomb_contained"_test = [] {
        // QuickJS memory budget inside the worker
        {
            SupervisorConfig cfg = base_config();
            PtcSupervisor sup(cfg);
            Limits limits;
            limits.max_memory_bytes = 8u * 1024u * 1024u;
            const qjs::Result res = sup.run(
                make_spec("let a = []; for (;;) a.push({x: 1, y: 'abcdefgh', z: [1,2,3,4]});"),
                {}, limits, null_handler(), nullptr);
            expect(res.status == Status::memory || res.status == Status::worker);
            expect(sup.active_workers() == 0);
            // the supervisor and main process remain healthy
            const qjs::Result after =
                sup.run(make_spec("return 7;"), {}, Limits{}, null_handler(), nullptr);
            expect(after.status == Status::ok && after.value.d == 7.0);
        }
        // OS process memory cap on top of the QuickJS limit
        {
            SupervisorConfig cfg = base_config();
            cfg.worker_memory_limit_bytes = 64ull * 1024ull * 1024ull;
            PtcSupervisor sup(cfg);
            const qjs::Result ok =
                sup.run(make_spec("return 9;"), {}, Limits{}, null_handler(), nullptr);
            expect(ok.status == Status::ok && ok.value.d == 9.0);

            cfg.worker_memory_limit_bytes = 24ull * 1024ull * 1024ull;
            PtcSupervisor sup2(cfg);
            Limits limits;
            limits.max_memory_bytes = 64u * 1024u * 1024u;
            limits.max_string_bytes = 4u * 1024u * 1024u;
            limits.max_result_bytes = 4u * 1024u * 1024u;
            const qjs::Result bomb = sup2.run(
                make_spec("let a = []; for (;;) a.push(new Array(10000).fill('abcdefgh'));"),
                {}, limits, null_handler(), nullptr);
            expect(bomb.status == Status::memory || bomb.status == Status::worker);
            expect(sup2.active_workers() == 0);
            const qjs::Result after =
                sup2.run(make_spec("return 11;"), {}, Limits{}, null_handler(), nullptr);
            expect(after.status == Status::ok && after.value.d == 11.0);
        }
    };

    "supervisor_large_frame_roundtrip"_test = [] {
        // A ~120 KiB source frame (larger than an OS pipe / socket send buffer)
        // and a ~120 KiB string result cross the pipes in many chunks
        // (write_all retries EWOULDBLOCK; the frame reader accumulates partial
        // header/body reads).
        kimix::string source("const pad = '");
        source.append(120000, 'a');
        source.append("'; return pad;");
        SupervisorConfig cfg = base_config();
        PtcSupervisor sup(cfg);
        const qjs::Result res =
            sup.run(make_spec(kimix::string_view(source.data(), source.size())), {}, Limits{},
                    null_handler(), nullptr);
        expect(res.status == Status::ok);
        expect(res.value.kind == Value::Kind::string);
        expect(res.value.s.size() == 120000);
        const bool all_a = res.value.s.find_first_not_of('a') == kimix::string::npos;
        expect(all_a);
        expect(res.stats.memory_leaked == 0);
    };

    "supervisor_stderr_never_leaks_into_result"_test = [] {
        SupervisorConfig cfg = base_config();
        cfg.worker_executable = fake_worker_exe();
        PtcSupervisor sup(cfg);
        const qjs::Result res = sup.run(
            make_spec("return 1;", RunMode::function_body, "fake_stderr_noise"), {}, Limits{},
            null_handler(), nullptr);
        expect(res.status == Status::ok);
        expect(res.value.kind == Value::Kind::string);
        expect(res.value.s == "clean");
        expect(res.output.empty());
        expect(res.message.empty());
        expect(!contains_text(kimix::string_view(res.output.data(), res.output.size()), "secret"));
        expect(
            !contains_text(kimix::string_view(res.message.data(), res.message.size()), "secret"));
    };
}
