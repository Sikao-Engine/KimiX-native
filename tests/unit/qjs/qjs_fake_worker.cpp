// Test fixture: a minimal executable that speaks the qjs worker wire protocol
// (tests/unit/qjs/test_qjs_worker.cpp).  It is NOT part of the product; it
// lets PtcSupervisor tests exercise malformed handshakes, whitelist rejection,
// crashes, protocol violations and supervisor-side kills deterministically.
//
// Behaviour selection:
//   * executable basename containing "badhandshake": writes four 0xFF bytes
//     instead of a valid ready frame, then sleeps until the supervisor kills
//     it;
//   * executable basename containing "hanghandshake": never sends ready and
//     sleeps, forcing the supervisor handshake timeout;
//   * otherwise sends a valid ready frame, reads one run message and switches
//     on run.chunk_name (the supervisor sanitizes chunk names, so the mode
//     strings below contain no ':' or path separators):
//       fake_env              report whether KIMIX_QJS_TEST_SECRET is set
//       fake_crash            exit without sending a result
//       fake_hang_run         never send a result (supervisor wall timeout)
//       fake_badframe_zero    send a zero-length frame header
//       fake_badframe_huge    send an oversized frame length header
//       fake_badjson          send a frame whose payload is not JSON
//       fake_wrong_run_id     send a result with a mismatched run_id
//       fake_dup_call         send two tool_call frames with the same call_id
//       fake_bad_tool_args    send a tool_call whose args string is not JSON
//       fake_unknown_tool     send a tool_call for an unlisted tool and echo
//                             the supervisor's tool_result outcome back
//       fake_oversized_result send a result larger than the run's limits
//       anything else         send an ok result with the string "fake-ok"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <process.h>
#else
#include <unistd.h>
#endif

#include <core/platform.h>
#include <core/stl/string.h>
#include <core/stl/vector.h>

#include <qjs/qjs_protocol.h>
#include <qjs/qjs_status.h>

namespace tests_fake_qjs_worker {

using namespace kimix::qjs;

uint64_t fake_pid() noexcept {
#ifdef _WIN32
    return static_cast<uint64_t>(::_getpid());
#else
    return static_cast<uint64_t>(::getpid());
#endif
}

char lower_ascii(char c) noexcept {
    if (c >= 'A' && c <= 'Z') {
        return static_cast<char>(c - 'A' + 'a');
    }
    return c;
}

bool contains_ci(kimix::string_view text, kimix::string_view needle) noexcept {
    if (needle.size() > text.size()) {
        return false;
    }
    for (size_t i = 0; i + needle.size() <= text.size(); ++i) {
        bool match = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            if (lower_ascii(text[i + j]) != lower_ascii(needle[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

bool write_all_stdout(const void *data, size_t len) {
    const auto *bytes = static_cast<const unsigned char *>(data);
    size_t total = 0;
    while (total < len) {
        const size_t n = std::fwrite(bytes + total, 1, len - total, stdout);
        if (n == 0) {
            return false;
        }
        total += n;
    }
    return std::fflush(stdout) == 0;
}

bool write_raw_frame(const char *json, size_t len) {
    if (len == 0 || len > 0x7FFFFFFFull) {
        return false;
    }
    const uint32_t n = static_cast<uint32_t>(len);
    unsigned char header[4];
    header[0] = static_cast<unsigned char>((n >> 24) & 0xFFu);
    header[1] = static_cast<unsigned char>((n >> 16) & 0xFFu);
    header[2] = static_cast<unsigned char>((n >> 8) & 0xFFu);
    header[3] = static_cast<unsigned char>(n & 0xFFu);
    return write_all_stdout(header, 4) && write_all_stdout(json, len);
}

bool send_message(const ProtocolMessage &msg) {
    kimix::string json;
    kimix::vector<std::byte> frame;
    if (!encode_message(msg, json)) {
        return false;
    }
    if (!encode_frame(json, kHardMaxFrameBytes, frame)) {
        return false;
    }
    return write_all_stdout(frame.data(), frame.size());
}

bool read_exact(void *buf, size_t len) {
    auto *dst = static_cast<unsigned char *>(buf);
    size_t total = 0;
    while (total < len) {
        const size_t n = std::fread(dst + total, 1, len - total, stdin);
        if (n == 0) {
            return false;
        }
        total += n;
    }
    return true;
}

// 1 = frame read, 0 = clean EOF, -1 = invalid/truncated.
int read_frame(kimix::string &out_json) {
    out_json.clear();
    std::byte header[4];
    if (!read_exact(header, 4)) {
        return 0;
    }
    size_t len = 0;
    if (!decode_frame_length(header, kHardMaxFrameBytes, len)) {
        return -1;
    }
    out_json.resize(len);
    if (!read_exact(out_json.data(), len)) {
        return -1;
    }
    return 1;
}

void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

void send_result_value(Status status, const char *message, Value::Kind kind,
                       const kimix::string &text, uint64_t run_id) {
    ProtocolMessage out;
    out.kind = MessageKind::result;
    out.protocol = kProtocolVersion;
    out.run_id = run_id;
    out.status = status;
    if (message != nullptr) {
        out.message.assign(message);
    }
    out.value.kind = kind;
    out.value.s = text;
    (void)send_message(out);
}

void send_ok_string(uint64_t run_id, const kimix::string &text) {
    send_result_value(Status::ok, "", Value::Kind::string, text, run_id);
}

int fake_main() {
#ifdef _WIN32
    (void)::_setmode(::_fileno(stdin), _O_BINARY);
    (void)::_setmode(::_fileno(stdout), _O_BINARY);
#endif
    const kimix::string exe = kimix::current_executable_path();
    const size_t slash = exe.find_last_of("\\/");
    const kimix::string_view base =
        (slash == kimix::string::npos) ? kimix::string_view(exe.data(), exe.size())
                                       : kimix::string_view(exe.data() + slash + 1,
                                                            exe.size() - slash - 1);
    if (contains_ci(base, kimix::string_view("badhandshake"))) {
        const unsigned char junk[4] = {0xFF, 0xFF, 0xFF, 0xFF};
        (void)write_all_stdout(junk, sizeof(junk));
        sleep_ms(3000);
        return 1;
    }
    if (contains_ci(base, kimix::string_view("hanghandshake"))) {
        sleep_ms(5000);
        return 1;
    }

    ProtocolMessage ready;
    ready.kind = MessageKind::ready;
    ready.protocol = kProtocolVersion;
    ready.pid = fake_pid();
    if (!send_message(ready)) {
        return 1;
    }

    kimix::string json;
    const int rr = read_frame(json);
    if (rr == 0) {
        return 0;
    }
    if (rr < 0) {
        return 2;
    }
    ProtocolMessage run;
    kimix::string detail;
    if (!decode_message(kimix::string_view(json.data(), json.size()), run, &detail) ||
        run.kind != MessageKind::run) {
        return 2;
    }
    const uint64_t run_id = run.run_id;
    const kimix::string &mode = run.chunk_name;

    if (mode == "fake_env") {
        const char *secret = std::getenv("KIMIX_QJS_TEST_SECRET");
        kimix::string value((secret != nullptr && secret[0] != '\0') ? "leaked" : "clean");
        send_ok_string(run_id, value);
        return 0;
    }
    if (mode == "fake_crash") {
        return 3;
    }
    if (mode == "fake_hang_run") {
        sleep_ms(10000);
        return 1;
    }
    if (mode == "fake_badframe_zero") {
        const unsigned char zeros[4] = {0, 0, 0, 0};
        (void)write_all_stdout(zeros, 4);
        sleep_ms(2000);
        return 1;
    }
    if (mode == "fake_badframe_huge") {
        const unsigned char huge[4] = {0x7F, 0xFF, 0xFF, 0xFF};
        (void)write_all_stdout(huge, 4);
        sleep_ms(2000);
        return 1;
    }
    if (mode == "fake_badjson") {
        (void)write_raw_frame("{not json", 9);
        sleep_ms(2000);
        return 1;
    }
    if (mode == "fake_wrong_run_id") {
        send_ok_string(run_id + 100, kimix::string("wrong-id"));
        sleep_ms(500);
        return 0;
    }
    if (mode == "fake_dup_call") {
        for (uint64_t i = 1; i <= 2; ++i) {
            ProtocolMessage call;
            call.kind = MessageKind::tool_call;
            call.protocol = kProtocolVersion;
            call.run_id = run_id;
            call.call_id = 1;
            call.ordinal = i;
            call.name.assign("fake.tool");
            call.args.assign("{}");
            (void)send_message(call);
        }
        sleep_ms(2000);
        return 1;
    }
    if (mode == "fake_bad_tool_args") {
        char buf[512];
        const kimix::string_view tool_name =
            run.tools.empty() ? kimix::string_view("fake.tool")
                              : kimix::string_view(run.tools[0].name.data(),
                                                   run.tools[0].name.size());
        const int n = std::snprintf(
            buf, sizeof(buf),
            "{\"type\":\"tool_call\",\"protocol\":1,\"run_id\":%llu,\"call_id\":1,"
            "\"ordinal\":1,\"name\":\"%.*s\",\"args\":\"not json\"}",
            static_cast<unsigned long long>(run_id), static_cast<int>(tool_name.size()),
            tool_name.data());
        if (n > 0 && static_cast<size_t>(n) < sizeof(buf)) {
            (void)write_raw_frame(buf, static_cast<size_t>(n));
        }
        sleep_ms(2000);
        return 1;
    }
    if (mode == "fake_unknown_tool") {
        ProtocolMessage call;
        call.kind = MessageKind::tool_call;
        call.protocol = kProtocolVersion;
        call.run_id = run_id;
        call.call_id = 1;
        call.ordinal = 1;
        call.name.assign("forbidden.tool");
        call.args.assign("{}");
        if (!send_message(call)) {
            return 1;
        }
        kimix::string reply_json;
        if (read_frame(reply_json) != 1) {
            send_ok_string(run_id, kimix::string("NO_REPLY"));
            return 0;
        }
        ProtocolMessage reply;
        kimix::string reply_detail;
        if (!decode_message(kimix::string_view(reply_json.data(), reply_json.size()), reply,
                            &reply_detail) ||
            reply.kind != MessageKind::tool_result) {
            send_ok_string(run_id, kimix::string("BAD_REPLY"));
            return 0;
        }
        kimix::string value = reply.ok ? kimix::string("HANDLED") : reply.error_code;
        send_ok_string(run_id, value);
        return 0;
    }
    if (mode == "fake_oversized_result") {
        kimix::string huge("\"");
        huge.append(2000, 'a');
        huge.push_back('"');
        send_result_value(Status::ok, "", Value::Kind::json, huge, run_id);
        return 0;
    }
    if (mode == "fake_stderr_noise") {
        const char noise[] = "C:/host/secret/leak.txt\n";
        (void)std::fwrite(noise, 1, sizeof(noise) - 1, stderr);
        (void)std::fflush(stderr);
        send_ok_string(run_id, kimix::string("clean"));
        return 0;
    }
    send_ok_string(run_id, kimix::string("fake-ok"));
    return 0;
}

} // namespace tests_fake_qjs_worker
using namespace tests_fake_qjs_worker;

int main() { return fake_main(); }
