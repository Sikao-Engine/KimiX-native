// Test for the QuickJS sandbox (src/qjs, target kimix-qjs), phases P1 + P3.
// This test covers:
// - function_body / script evaluation and syntax errors
// - canonical JSON marshalling of scalars, objects (sorted keys) and arrays
// - every rejected boundary value (undefined, BigInt, function, Symbol, NaN,
//   Infinity, cycles, Date/Map/Set/RegExp/Error/Promise/TypedArray/Proxy,
//   getters without invocation, Symbol keys, class instances, lone surrogates)
// - resource limits: source, memory, stack, output, result, string, depth,
//   nodes; JS-time, wall-time, microtask budget and cancellation
// - environment: dangerous globals deleted, tools frozen, constructors severed
// - console capture (including no stdout/stderr writes) and Math.random
//   determinism
// - strict JSON validation / canonicalization helpers (QuickJS-free header)
// - allocation accounting: memory_leaked == 0 after every run and concurrent
//   Sandbox::run returns Status::internal
// - P3 host surface: strict tool-name validation (reserved segments, duplicate
//   and prefix collisions, size caps), frozen tools.* namespace + ToolError,
//   single tool calls with canonical JSON args/results, Promise.all with truly
//   concurrent out-of-order completion, sticky max_host_calls /
//   max_in_flight_host_calls / arg-bytes / result-bytes / invalid-JSON limits,
//   catchable business ToolError vs uncatchable sticky violations, invalid
//   argument rejection (INVALID_ARGS) and illegal boundary values, JS time
//   excluding dispatcher wait, cancel while waiting + late-reply discard,
//   early settle cancelling remaining in-flight calls, and unknown / duplicate
//   HostReply ids being ignored.
#include "ut/ut.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#if defined(_WIN32)
    #include <io.h>
#else
    #include <unistd.h>
#endif

#include <core/clock.h>

#include <qjs/qjs_sandbox.h>
#include <qjs/qjs_status.h>
#include <qjs/qjs_value.h>

using namespace boost::ut;
using namespace boost::ut::literals;
using kimix::qjs::CancelToken;
using kimix::qjs::HostCall;
using kimix::qjs::HostDispatcher;
using kimix::qjs::HostReply;
using kimix::qjs::Language;
using kimix::qjs::Limits;
using kimix::qjs::Result;
using kimix::qjs::RunMode;
using kimix::qjs::RunSpec;
using kimix::qjs::Sandbox;
using kimix::qjs::Status;
using kimix::qjs::ToolSpec;
using kimix::qjs::Value;

namespace tests_unit_qjs_test_qjs_sandbox {

class NoopHostDispatcher final : public HostDispatcher {
public:
    void submit(const HostCall &) override {}
    bool wait(HostReply &, double, const kimix::qjs::CancelToken &) override { return false; }
    void cancel_in_flight() override {}
};

Result run_js(Sandbox &sb, HostDispatcher &dispatcher, kimix::string_view source,
              RunMode mode = RunMode::function_body, const char *chunk = "script.js") {
    RunSpec spec;
    spec.mode = mode;
    spec.source = source;
    spec.chunk_name = chunk;
    return sb.run(spec, dispatcher);
}

bool message_has(const Result &r, const char *needle) {
    return r.message.find(needle) != kimix::string::npos;
}

bool contains(const kimix::string &haystack, const char *needle) {
    return haystack.find(needle) != kimix::string::npos;
}

/* Cross-platform stdout/stderr capture around a call (best-effort: disabled
 * when the CRT does not expose usable descriptor numbers). */
class StdioCapture {
public:
    bool begin() {
        std::fflush(nullptr);
        _out_file = std::tmpfile();
        _err_file = std::tmpfile();
        if (_out_file == nullptr || _err_file == nullptr) {
            return false;
        }
        _out_fd = descriptor(stdout);
        _err_fd = descriptor(stderr);
        if (_out_fd < 0 || _err_fd < 0) {
            return false;
        }
        _saved_out = duplicate(_out_fd);
        _saved_err = duplicate(_err_fd);
        if (_saved_out < 0 || _saved_err < 0) {
            return false;
        }
          /* POSIX dup2 returns the new descriptor number (1 / 2) on success,
           * not 0: only a negative return is a failure. */
          if (redirect(descriptor(_out_file), _out_fd) < 0) {
              close_fd(_saved_out);
              close_fd(_saved_err);
              return false;
          }
          if (redirect(descriptor(_err_file), _err_fd) < 0) {
              restore(_saved_out, _out_fd);
              close_fd(_saved_err);
              return false;
          }
          _active = true;
          return true;
    }

    void end(kimix::string &captured_out, kimix::string &captured_err) {
        captured_out.clear();
        captured_err.clear();
        if (!_active) {
            return;
        }
        std::fflush(nullptr);
        restore(_saved_out, _out_fd);
        restore(_saved_err, _err_fd);
        _active = false;
        read_file(_out_file, captured_out);
        read_file(_err_file, captured_err);
        std::fclose(_out_file);
        std::fclose(_err_file);
        _out_file = nullptr;
        _err_file = nullptr;
    }

private:
    static int descriptor(std::FILE *f) {
#if defined(_WIN32)
        return ::_fileno(f);
#else
        return ::fileno(f);
#endif
    }
    static int duplicate(int fd) {
#if defined(_WIN32)
        return ::_dup(fd);
#else
        return ::dup(fd);
#endif
    }
    static int redirect(int from, int to) {
#if defined(_WIN32)
        return ::_dup2(from, to);
#else
        return ::dup2(from, to);
#endif
    }
    static void restore(int saved, int target) {
        redirect(saved, target);
        close_fd(saved);
    }
    static void close_fd(int fd) {
#if defined(_WIN32)
        ::_close(fd);
#else
        ::close(fd);
#endif
    }
    static void read_file(std::FILE *f, kimix::string &out) {
        if (f == nullptr) {
            return;
        }
        std::rewind(f);
        char buf[512];
        for (;;) {
            const size_t n = std::fread(buf, 1, sizeof(buf), f);
            if (n == 0) {
                break;
            }
            out.append(buf, n);
        }
    }

    std::FILE *_out_file = nullptr;
    std::FILE *_err_file = nullptr;
    int _out_fd = -1;
    int _err_fd = -1;
    int _saved_out = -1;
    int _saved_err = -1;
    bool _active = false;
};

/* ---- P3 host-surface test dispatchers ---------------------------------- */

/* Records every submit and answers synchronously from a fixed policy: either
 * ok with `default_json` for every call, or a business error. */
class MapDispatcher final : public HostDispatcher {
public:
    struct CallRecord {
        uint64_t id = 0;
        uint64_t ordinal = 0;
        kimix::string name;
        kimix::string args;
    };

    kimix::vector<CallRecord> calls;
    kimix::vector<HostReply> queue;
    size_t head = 0;
    int cancel_in_flight_calls = 0;
    int wait_calls = 0;
    bool fail_all = false;
    kimix::string default_json = "null";
    kimix::string error_code = "E_FAIL";
    kimix::string error_message = "failed";

    void submit(const HostCall &call) override {
        CallRecord record;
        record.id = call.id;
        record.ordinal = call.ordinal;
        record.name.assign(call.name.data(), call.name.size());
        record.args.assign(call.args_json.data(), call.args_json.size());
        calls.push_back(static_cast<CallRecord &&>(record));
        HostReply reply;
        reply.id = call.id;
        if (fail_all) {
            reply.ok = false;
            reply.error_code = error_code;
            reply.error_message = error_message;
        } else {
            reply.ok = true;
            reply.json = default_json;
        }
        queue.push_back(static_cast<HostReply &&>(reply));
    }

    bool wait(HostReply &out, double, const CancelToken &) override {
        ++wait_calls;
        if (head >= queue.size()) {
            return false;
        }
        out = static_cast<HostReply &&>(queue[head++]);
        if (head == queue.size()) {
            queue.clear();
            head = 0;
        }
        return true;
    }

    void cancel_in_flight() override {
        ++cancel_in_flight_calls;
        queue.clear();
        head = 0;
    }
};

/* Delayed / held replies with real threads so Promise.all really has several
 * calls in flight and completes out of order.  `wake()` re-checks the cancel
 * token immediately instead of waiting for the 20 ms poll slice. */
class AsyncDispatcher final : public HostDispatcher {
public:
    struct Plan {
        kimix::string name;
        int delay_ms = 0;
        bool reply = true; /* false = hold forever until cancelled */
        bool ok = true;
        kimix::string json = "null";
        kimix::string error_code;
        kimix::string error_message;
    };

    struct CallRecord {
        uint64_t id = 0;
        uint64_t ordinal = 0;
        kimix::string name;
        kimix::string args;
    };

    kimix::vector<Plan> plans;
    kimix::vector<CallRecord> calls;
    kimix::vector<uint64_t> reply_order;
    kimix::vector<HostReply> ready;
    kimix::vector<std::thread> threads;
    std::mutex mutex;
    std::condition_variable cv;
    int in_flight = 0;
    int peak_in_flight = 0;
    int cancel_in_flight_calls = 0;
    int wait_returned_false = 0;
    bool submitted = false;
    bool in_wait = false;

    ~AsyncDispatcher() override { join_threads(); }

    void join_threads() {
        for (auto &t : threads) {
            if (t.joinable()) {
                t.join();
            }
        }
    }

    void wake() { cv.notify_all(); }

    void plan(Plan p) { plans.push_back(static_cast<Plan &&>(p)); }

    void add_plan(const char *name, int delay_ms, bool reply, const char *json) {
        Plan p;
        p.name.assign(name);
        p.delay_ms = delay_ms;
        p.reply = reply;
        p.ok = true;
        p.json.assign(json);
        plans.push_back(static_cast<Plan &&>(p));
    }

    void deliver_late(uint64_t id, const char *json) {
        std::lock_guard<std::mutex> lock(mutex);
        HostReply reply;
        reply.id = id;
        reply.ok = true;
        reply.json.assign(json);
        ready.push_back(static_cast<HostReply &&>(reply));
        cv.notify_all();
    }

    void submit(const HostCall &call) override {
        Plan chosen;
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            CallRecord record;
            record.id = call.id;
            record.ordinal = call.ordinal;
            record.name.assign(call.name.data(), call.name.size());
            record.args.assign(call.args_json.data(), call.args_json.size());
            calls.push_back(static_cast<CallRecord &&>(record));
            ++in_flight;
            if (in_flight > peak_in_flight) {
                peak_in_flight = in_flight;
            }
            submitted = true;
            for (const Plan &p : plans) {
                if (p.name.size() == call.name.size() &&
                    std::memcmp(p.name.data(), call.name.data(), call.name.size()) == 0) {
                    chosen = p;
                    found = true;
                    break;
                }
            }
            if (!found) {
                chosen = Plan{};
                chosen.json = "null";
            }
            if (!chosen.reply) {
                cv.notify_all();
                return; /* held: never replies */
            }
            if (chosen.delay_ms <= 0) {
                push_reply_locked(call.id, chosen);
                cv.notify_all();
                return;
            }
        }
        const uint64_t id = call.id;
        const int delay = chosen.delay_ms;
        threads.emplace_back([this, id, delay, chosen]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay));
            std::lock_guard<std::mutex> lock(mutex);
            push_reply_locked(id, chosen);
            cv.notify_all();
        });
    }

    bool wait(HostReply &out, double deadline_ms, const CancelToken &cancel) override {
        std::unique_lock<std::mutex> lock(mutex);
        in_wait = true;
        for (;;) {
            if (!ready.empty()) {
                out = static_cast<HostReply &&>(ready.front());
                ready.erase(ready.begin());
                reply_order.push_back(out.id);
                if (in_flight > 0) {
                    --in_flight;
                }
                in_wait = false;
                return true;
            }
            if (cancel.cancelled()) {
                ++wait_returned_false;
                in_wait = false;
                return false;
            }
            const double now = kimix::Clock::now_ms();
            if (now >= deadline_ms) {
                ++wait_returned_false;
                in_wait = false;
                return false;
            }
            const double remaining = deadline_ms - now;
            const double slice = (remaining > 20.0) ? 20.0 : remaining;
            const auto wait_ms = std::chrono::milliseconds(static_cast<int64_t>(slice > 1.0 ? slice : 1.0));
            cv.wait_for(lock, wait_ms);
        }
    }

    void cancel_in_flight() override {
        std::lock_guard<std::mutex> lock(mutex);
        ++cancel_in_flight_calls;
        ready.clear();
        in_flight = 0;
        cv.notify_all();
    }

private:
    void push_reply_locked(uint64_t id, const Plan &p) {
        HostReply reply;
        reply.id = id;
        if (p.ok) {
            reply.ok = true;
            reply.json = p.json;
        } else {
            reply.ok = false;
            reply.error_code = p.error_code;
            reply.error_message = p.error_message;
        }
        ready.push_back(static_cast<HostReply &&>(reply));
    }
};

/* Scripted replies for the unknown / duplicate / late id test: the call ids
 * are recorded on submit and the wait() calls return a fixed sequence. */
class ScriptedDispatcher final : public HostDispatcher {
public:
    kimix::vector<uint64_t> ids;
    int step = 0;

    void submit(const HostCall &call) override { ids.push_back(call.id); }

    bool wait(HostReply &out, double, const CancelToken &) override {
        out = HostReply{};
        if (step == 0) {
            ++step;
            out.id = 99999; /* unknown id */
            out.ok = true;
            out.json = "\"junk\"";
            return true;
        }
        if (step == 1 && ids.size() >= 1) {
            ++step;
            out.id = ids[0]; /* real first call */
            out.ok = true;
            out.json = "1";
            return true;
        }
        if (step == 2 && ids.size() >= 1) {
            ++step;
            out.id = ids[0]; /* duplicate of a settled call */
            out.ok = true;
            out.json = "999";
            return true;
        }
        if (step == 3 && ids.size() >= 2) {
            ++step;
            out.id = ids[1]; /* real second call */
            out.ok = true;
            out.json = "2";
            return true;
        }
        return false;
    }

    void cancel_in_flight() override {}
};

bool bind_tool_ok(Sandbox &sb, const char *name) {
    ToolSpec spec;
    spec.name.assign(name);
    return sb.bind_tool(spec);
}

} // namespace tests_unit_qjs_test_qjs_sandbox
using namespace tests_unit_qjs_test_qjs_sandbox;

int main(int argc, char *argv[]) {
    boost::ut::detail::cfg::parse_arg_with_fallback(argc, const_cast<const char **>(argv));

    /* ---- P0 smoke ------------------------------------------------------ */
    "function_body_returns_two"_test = [] {
        Sandbox sb;
        NoopHostDispatcher dispatcher;
        auto r = run_js(sb, dispatcher, "return 1 + 1;");
        expect(r.ok()) << r.message.c_str();
        expect(r.status == Status::ok) << r.message.c_str();
        expect(r.value.kind == Value::Kind::number) << Value::kind_name(r.value.kind);
        expect(std::abs(r.value.d - 2.0) < 1e-12);
        expect(r.stats.memory_leaked == 0) << "leaked bytes after success";
    };

    "script_mode_returns_three"_test = [] {
        Sandbox sb;
        NoopHostDispatcher dispatcher;
        auto r = run_js(sb, dispatcher, "1 + 2", RunMode::script);
        expect(r.ok()) << r.message.c_str();
        expect(r.value.kind == Value::Kind::number);
        expect(std::abs(r.value.d - 3.0) < 1e-12);
        expect(r.stats.memory_leaked == 0);
    };

    "syntax_error_message_format"_test = [] {
        Sandbox sb;
        NoopHostDispatcher dispatcher;
        auto r = run_js(sb, dispatcher, "return 1 +;", RunMode::function_body, "demo.js");
        expect(r.status == Status::syntax) << r.message.c_str();
        expect(message_has(r, "SYNTAX:")) << r.message.c_str();
        expect(r.message.find("demo.js:") == 0) << r.message.c_str();
        expect(!contains(r.message, "C:\\")) << r.message.c_str();
        expect(r.stats.memory_leaked == 0) << r.message.c_str();
    };

    "chunk_name_sanitized"_test = [] {
        Sandbox sb;
        NoopHostDispatcher dispatcher;
        auto r = run_js(sb, dispatcher, "return 1 +;", RunMode::function_body,
                        "C:\\secret\\dir\\user.js");
        expect(r.status == Status::syntax) << r.message.c_str();
        expect(r.message.find("user.js:") == 0) << r.message.c_str();
        expect(!contains(r.message, "secret")) << r.message.c_str();
        expect(r.stats.memory_leaked == 0);
    };

    "typescript_rejected_by_sandbox"_test = [] {
        Sandbox sb;
        NoopHostDispatcher dispatcher;
        RunSpec spec;
        spec.language = Language::typescript;
        spec.source = "return 1;";
        auto r = sb.run(spec, dispatcher);
        expect(r.status == Status::typecheck) << r.message.c_str();
        expect(message_has(r, "TYPECHECK:")) << r.message.c_str();
        expect(r.stats.memory_leaked == 0);
    };

    /* ---- scalar and JSON results -------------------------------------- */
    "scalar_results"_test = [] {
        Sandbox sb;
        NoopHostDispatcher dispatcher;
        auto r = run_js(sb, dispatcher, R"JS(return null;)JS");
        expect(r.ok() && r.value.kind == Value::Kind::null) << r.message.c_str();
        r = run_js(sb, dispatcher, R"JS(return true;)JS");
        expect(r.ok() && r.value.kind == Value::Kind::boolean && r.value.b) << r.message.c_str();
        r = run_js(sb, dispatcher, R"JS(return false;)JS");
        expect(r.ok() && r.value.kind == Value::Kind::boolean && !r.value.b) << r.message.c_str();
        r = run_js(sb, dispatcher, R"JS(return 42;)JS");
        expect(r.ok() && r.value.kind == Value::Kind::number && std::abs(r.value.d - 42.0) < 1e-12)
            << r.message.c_str();
        r = run_js(sb, dispatcher, R"JS(return 1.5;)JS");
        expect(r.ok() && std::abs(r.value.d - 1.5) < 1e-12) << r.message.c_str();
        r = run_js(sb, dispatcher, R"JS(return -0;)JS");
        expect(r.ok() && r.value.kind == Value::Kind::number && r.value.d == 0.0 && !std::signbit(r.value.d))
            << r.message.c_str();
        r = run_js(sb, dispatcher, R"JS(return "héllo 😀";)JS");
        expect(r.ok() && r.value.kind == Value::Kind::string) << r.message.c_str();
        expect(r.value.s == "héllo 😀") << r.value.s.c_str();
        expect(r.value.kind != Value::Kind::json);
        expect(r.stats.memory_leaked == 0);
    };

    "canonical_json_results"_test = [] {
        Sandbox sb;
        NoopHostDispatcher dispatcher;
        auto r = run_js(sb, dispatcher, R"JS(return {b: 1, a: [2, {z: 0, y: 1}]};)JS");
        expect(r.ok()) << r.message.c_str();
        expect(r.value.kind == Value::Kind::json);
        expect(r.value.s == R"({"a":[2,{"y":1,"z":0}],"b":1})") << r.value.s.c_str();

        r = run_js(sb, dispatcher, R"JS(return {};)JS");
        expect(r.ok() && r.value.s == "{}") << r.message.c_str();

        r = run_js(sb, dispatcher, R"JS(return [];)JS");
        expect(r.ok() && r.value.s == "[]") << r.message.c_str();

        r = run_js(sb, dispatcher, R"JS(return [1, "x", true, null, 0.1, -0];)JS");
        expect(r.ok()) << r.message.c_str();
        expect(r.value.s == R"([1,"x",true,null,0.1,0])") << r.value.s.c_str();

        r = run_js(sb, dispatcher, R"JS(return {s: "a\"b\\c\n\t\u0001", empty: null};)JS");
        expect(r.ok()) << r.message.c_str();
        expect(r.value.s == R"({"empty":null,"s":"a\"b\\c\n\t\u0001"})") << r.value.s.c_str();

        r = run_js(sb, dispatcher, R"JS(const o = Object.create(null); o.a = 1; return o;)JS");
        expect(r.ok() && r.value.kind == Value::Kind::json && r.value.s == R"({"a":1})") << r.message.c_str();
        expect(r.stats.memory_leaked == 0);
    };

    /* ---- rejected boundary values (sticky LIMIT) ----------------------- */
    "rejected_undefined_and_missing_return"_test = [] {
        Sandbox sb;
        NoopHostDispatcher dispatcher;
        auto r = run_js(sb, dispatcher, R"JS(1;)JS");
        expect(r.status == Status::limit) << r.message.c_str();
        expect(message_has(r, "LIMIT:")) << r.message.c_str();
        expect(r.value.kind == Value::Kind::null);
        expect(r.stats.memory_leaked == 0);
        r = run_js(sb, dispatcher, R"JS(return undefined;)JS");
        expect(r.status == Status::limit) << r.message.c_str();
        expect(r.stats.memory_leaked == 0);
    };

    "rejected_primitive_types"_test = [] {
        Sandbox sb;
        NoopHostDispatcher dispatcher;
        const char *cases[] = {
            R"JS(return 1n;)JS",
            R"JS(return function(){};)JS",
            R"JS(return Symbol("x");)JS",
            R"JS(return NaN;)JS",
            R"JS(return Infinity;)JS",
            R"JS(return -Infinity;)JS",
        };
        for (const char *source : cases) {
            auto r = run_js(sb, dispatcher, source);
            expect(r.status == Status::limit) << source << " -> " << r.message.c_str();
            expect(message_has(r, "LIMIT:")) << r.message.c_str();
            expect(r.stats.memory_leaked == 0) << source;
        }
    };

    "rejected_object_types"_test = [] {
        Sandbox sb;
        NoopHostDispatcher dispatcher;
        const char *cases[] = {
            R"JS(const o = {}; o.self = o; return o;)JS",
            R"JS(return new Date();)JS",
            R"JS(return new Map();)JS",
            R"JS(return new Set();)JS",
            R"JS(return /a/;)JS",
            R"JS(return new Error("x");)JS",
            R"JS(return {p: Promise.resolve(1)};)JS",
            R"JS(return new Uint8Array(2);)JS",
            R"JS(return new ArrayBuffer(4);)JS",
            R"JS(return new Proxy({}, {});)JS",
            R"JS(class C { constructor(){ this.x = 1; } } return new C();)JS",
            R"JS(class A extends Array {} return new A();)JS",
            R"JS(const a = {}; a[Symbol("s")] = 1; return a;)JS",
            R"JS(const a = [1]; Object.defineProperty(a, 0, {get(){ while (true) {} }}); return a;)JS",
            R"JS(const o = {}; Object.defineProperty(o, "x", {get(){ while (true) {} }, enumerable: true}); return o;)JS",
        };
        for (const char *source : cases) {
            auto r = run_js(sb, dispatcher, source);
            expect(r.status == Status::limit) << source << " -> " << r.message.c_str();
            expect(message_has(r, "LIMIT:")) << r.message.c_str();
            expect(r.stats.memory_leaked == 0) << source;
        }
    };

    "getter_is_not_invoked"_test = [] {
        Sandbox sb;
        NoopHostDispatcher dispatcher;
        Limits limits;
        limits.max_js_ms = 1000.0;
        Sandbox timed(limits);
        auto r = run_js(timed, dispatcher, R"JS(const o = {}; Object.defineProperty(o, "x", {get(){ while (true) {} }, enumerable: true}); return o;)JS");
        expect(r.status == Status::limit) << r.message.c_str();
        expect(r.stats.wall_ms < 500.0) << "getter must not be invoked (wall " << r.stats.wall_ms << " ms)";
        expect(r.stats.memory_leaked == 0);
    };

    "rejected_lone_surrogates"_test = [] {
        Sandbox sb;
        NoopHostDispatcher dispatcher;
        auto r = run_js(sb, dispatcher, R"JS(return "\ud800";)JS");
        expect(r.status == Status::limit) << r.message.c_str();
        expect(message_has(r, "LIMIT:")) << r.message.c_str();
        expect(r.stats.memory_leaked == 0);

        r = run_js(sb, dispatcher, R"JS(return {s: "\udc00"};)JS");
        expect(r.status == Status::limit) << r.message.c_str();
        expect(r.stats.memory_leaked == 0);

        r = run_js(sb, dispatcher, R"JS(const o = {}; o["\ud800"] = 1; return o;)JS");
        expect(r.status == Status::limit) << r.message.c_str();
        expect(r.stats.memory_leaked == 0);
    };

    /* ---- limits -------------------------------------------------------- */
    "limit_source_bytes"_test = [] {
        Limits limits;
        limits.max_source_bytes = 16;
        Sandbox sb(limits);
        NoopHostDispatcher dispatcher;
        auto r = run_js(sb, dispatcher, "return 1 + 1; /* padding */");
        expect(r.status == Status::limit) << r.message.c_str();
        expect(message_has(r, "LIMIT:")) << r.message.c_str();
        expect(r.stats.memory_leaked == 0);
    };

    "limit_memory_bytes_and_no_leak"_test = [] {
        Limits limits;
        limits.max_memory_bytes = 1024u * 1024u;
        Sandbox sb(limits);
        NoopHostDispatcher dispatcher;
        auto r = run_js(sb, dispatcher, R"JS(return new ArrayBuffer(4 * 1024 * 1024);)JS");
        expect(r.status == Status::memory) << r.message.c_str();
        expect(message_has(r, "MEMORY:")) << r.message.c_str();
        expect(r.stats.memory_leaked == 0) << "leaked bytes after OOM";
        expect(r.stats.memory_peak > 0);

        /* Caught OOM must still be a sticky MEMORY violation. */
        r = run_js(sb, dispatcher,
                   R"JS(try { new ArrayBuffer(4 * 1024 * 1024); } catch (e) {} return 1;)JS");
        expect(r.status == Status::memory) << r.message.c_str();
        expect(r.stats.memory_leaked == 0);

        /* A smaller allocation stays inside the budget. */
        r = run_js(sb, dispatcher, R"JS(return new ArrayBuffer(256 * 1024).byteLength;)JS");
        expect(r.ok() && std::abs(r.value.d - 262144.0) < 1e-6) << r.message.c_str();
        expect(r.stats.memory_leaked == 0);
    };

    "limit_stack_bytes_recursion"_test = [] {
        Limits limits;
        limits.max_stack_bytes = 256u * 1024u;
        Sandbox sb(limits);
        NoopHostDispatcher dispatcher;
        auto r = run_js(sb, dispatcher, R"JS(function f() { return f(); } return f();)JS");
        expect(r.status == Status::runtime || r.status == Status::limit) << r.message.c_str();
        expect(!r.ok());
        expect(r.stats.memory_leaked == 0) << r.message.c_str();
    };

    "limit_output_bytes_sticky"_test = [] {
        Limits limits;
        limits.max_output_bytes = 64;
        Sandbox sb(limits);
        NoopHostDispatcher dispatcher;
        auto r = run_js(sb, dispatcher, R"JS(console.log("x".repeat(1000)); return 1;)JS");
        expect(r.status == Status::limit) << r.message.c_str();
        expect(message_has(r, "LIMIT:")) << r.message.c_str();
        expect(r.output.size() <= limits.max_output_bytes);
        expect(r.stats.memory_leaked == 0);

        /* try/catch cannot swallow the sticky console limit. */
        r = run_js(sb, dispatcher, R"JS(try { console.log("x".repeat(1000)); } catch (e) {} return 1;)JS");
        expect(r.status == Status::limit) << r.message.c_str();
        expect(r.stats.memory_leaked == 0);
    };

    "limit_result_bytes"_test = [] {
        Limits limits;
        limits.max_result_bytes = 32;
        Sandbox sb(limits);
        NoopHostDispatcher dispatcher;
        auto r = run_js(sb, dispatcher, R"JS(return {a: "0123456789012345678901234567890"};)JS");
        expect(r.status == Status::limit) << r.message.c_str();
        expect(message_has(r, "LIMIT:")) << r.message.c_str();
        expect(r.stats.memory_leaked == 0);

        r = run_js(sb, dispatcher, R"JS(return "0123456789012345678901234567890123456789";)JS");
        expect(r.status == Status::limit) << r.message.c_str();
        expect(r.stats.memory_leaked == 0);
    };

    "limit_string_bytes"_test = [] {
        Limits limits;
        limits.max_string_bytes = 8;
        Sandbox sb(limits);
        NoopHostDispatcher dispatcher;
        auto r = run_js(sb, dispatcher, R"JS(return "0123456789";)JS");
        expect(r.status == Status::limit) << r.message.c_str();
        expect(message_has(r, "LIMIT:")) << r.message.c_str();
        expect(r.stats.memory_leaked == 0);

        r = run_js(sb, dispatcher, R"JS(return {a: "0123456789"};)JS");
        expect(r.status == Status::limit) << r.message.c_str();
        expect(r.stats.memory_leaked == 0);

        r = run_js(sb, dispatcher, R"JS(console.log("0123456789"); return 1;)JS");
        expect(r.status == Status::limit) << r.message.c_str();
        expect(r.stats.memory_leaked == 0);

        r = run_js(sb, dispatcher, R"JS(return "12345678";)JS");
        expect(r.ok() && r.value.s == "12345678") << r.message.c_str();
        expect(r.stats.memory_leaked == 0);
    };

    "limit_result_depth_and_hard_cap"_test = [] {
        Limits limits;
        limits.max_result_depth = 2;
        Sandbox sb(limits);
        NoopHostDispatcher dispatcher;
        auto r = run_js(sb, dispatcher, R"JS(return {a: {b: 1}};)JS");
        expect(r.ok()) << r.message.c_str();
        r = run_js(sb, dispatcher, R"JS(return {a: {b: {c: 1}}};)JS");
        expect(r.status == Status::limit) << r.message.c_str();
        expect(r.stats.memory_leaked == 0);

        Limits deep_limits;
        deep_limits.max_result_depth = 1000; /* clamped to the 64 native cap */
        Sandbox deep(deep_limits);
        r = run_js(deep, dispatcher, R"JS(let x = 1; for (let i = 0; i < 100; ++i) x = [x]; return x;)JS");
        expect(r.status == Status::limit) << r.message.c_str();
        expect(message_has(r, "LIMIT:")) << r.message.c_str();
        expect(r.stats.memory_leaked == 0);
    };

    "limit_result_nodes"_test = [] {
        Limits limits;
        limits.max_result_nodes = 5;
        Sandbox sb(limits);
        NoopHostDispatcher dispatcher;
        /* root array + 4 elements = 5 nodes (ok) */
        auto r = run_js(sb, dispatcher, R"JS(return [1, 2, 3, 4];)JS");
        expect(r.ok()) << r.message.c_str();
        /* root array + 5 elements = 6 nodes (rejected) */
        r = run_js(sb, dispatcher, R"JS(return [1, 2, 3, 4, 5];)JS");
        expect(r.status == Status::limit) << r.message.c_str();
        expect(message_has(r, "LIMIT:")) << r.message.c_str();
        expect(r.stats.memory_leaked == 0);
    };

    /* ---- timeouts, microtasks, cancellation ---------------------------- */
    "timeout_infinite_loop_sticky"_test = [] {
        Limits limits;
        limits.max_js_ms = 50.0;
        Sandbox sb(limits);
        NoopHostDispatcher dispatcher;
        auto r = run_js(sb, dispatcher, R"JS(while (true) {})JS");
        expect(r.status == Status::timeout) << r.message.c_str();
        expect(message_has(r, "TIMEOUT:")) << r.message.c_str();
        expect(r.stats.wall_ms < 5000.0) << r.stats.wall_ms;
        expect(r.stats.js_ms > 0.0);
        expect(r.stats.memory_leaked == 0) << r.message.c_str();

        /* try/catch cannot swallow the sticky timeout. */
        r = run_js(sb, dispatcher, R"JS(try { while (true) {} } catch (e) { return 1; } return 2;)JS");
        expect(r.status == Status::timeout) << r.message.c_str();
        expect(r.value.kind == Value::Kind::null);
        expect(r.stats.memory_leaked == 0);
    };

    "timeout_wall_budget"_test = [] {
        Limits limits;
        limits.max_js_ms = 10000.0;
        limits.max_wall_ms = 5.0;
        Sandbox sb(limits);
        NoopHostDispatcher dispatcher;
        auto r = run_js(sb, dispatcher, R"JS(while (true) {})JS");
        expect(r.status == Status::timeout) << r.message.c_str();
        expect(r.stats.wall_ms < 5000.0) << r.stats.wall_ms;
        expect(r.stats.memory_leaked == 0);
    };

    "microtask_job_budget"_test = [] {
        Limits limits;
        limits.max_js_ms = 3000.0;
        limits.max_microtask_jobs = 100;
        Sandbox sb(limits);
        NoopHostDispatcher dispatcher;
        auto r = run_js(sb, dispatcher, R"JS(function loop() { return Promise.resolve().then(loop); } return loop();)JS");
        expect(r.status == Status::limit || r.status == Status::timeout) << r.message.c_str();
        expect(!r.ok());
        expect(r.stats.microtasks <= limits.max_microtask_jobs) << r.stats.microtasks;
        expect(r.stats.memory_leaked == 0) << r.message.c_str();

        /* A normal Promise chain settles and counts microtasks. */
        r = run_js(sb, dispatcher, R"JS(return Promise.resolve(1).then(x => x + 1);)JS");
        expect(r.ok() && std::abs(r.value.d - 2.0) < 1e-12) << r.message.c_str();
        expect(r.stats.microtasks >= 1) << r.stats.microtasks;
        expect(r.stats.memory_leaked == 0);
    };

    "cancel_from_another_thread"_test = [] {
        Limits limits;
        limits.max_js_ms = 5000.0;
        Sandbox sb(limits);
        NoopHostDispatcher dispatcher;
        RunSpec spec;
        spec.mode = RunMode::function_body;
        spec.source = R"JS(try { while (true) {} } catch (e) { return 1; } return 2;)JS";
        Result result;
        std::thread worker([&] { result = sb.run(spec, dispatcher); });
        for (int i = 0; i < 2000 && !sb.busy(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        sb.cancel();
        worker.join();
        expect(result.status == Status::cancelled) << result.message.c_str();
        expect(message_has(result, "CANCELLED:")) << result.message.c_str();
        expect(result.stats.memory_leaked == 0) << result.message.c_str();

        /* cancel() is cleared at the start of the next run. */
        auto again = run_js(sb, dispatcher, R"JS(return 7;)JS");
        expect(again.ok() && std::abs(again.value.d - 7.0) < 1e-12) << again.message.c_str();
        expect(again.stats.memory_leaked == 0);
    };

    "concurrent_run_returns_internal"_test = [] {
        Limits limits;
        limits.max_js_ms = 5000.0;
        Sandbox sb(limits);
        NoopHostDispatcher dispatcher;
        RunSpec slow;
        slow.mode = RunMode::function_body;
        slow.source = R"JS(while (true) {})JS";
        Result slow_result;
        std::thread worker([&] { slow_result = sb.run(slow, dispatcher); });
        for (int i = 0; i < 2000 && !sb.busy(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        auto r = run_js(sb, dispatcher, R"JS(return 1;)JS");
        expect(r.status == Status::internal) << r.message.c_str();
        expect(message_has(r, "INTERNAL:")) << r.message.c_str();
        sb.cancel();
        worker.join();
        expect(slow_result.status == Status::cancelled) << slow_result.message.c_str();
        expect(slow_result.stats.memory_leaked == 0);
    };

    /* ---- environment --------------------------------------------------- */
    "environment_dangerous_globals_absent"_test = [] {
        Sandbox sb;
        NoopHostDispatcher dispatcher;
        auto r = run_js(
            sb, dispatcher,
            R"JS(const names = [
                "process", "fetch", "require", "Deno", "Bun", "eval", "Function",
                "SharedArrayBuffer", "Atomics", "WebAssembly", "WeakRef",
                "FinalizationRegistry", "setTimeout", "setInterval", "clearTimeout",
                "clearInterval", "queueMicrotask", "performance",
                "GeneratorFunction", "AsyncFunction", "AsyncGeneratorFunction"
            ]; let bad = []; for (const n of names) { if (typeof globalThis[n] !== "undefined") bad.push(n); } bad.join(",");)JS",
            RunMode::script);
        expect(r.ok()) << r.message.c_str();
        expect(r.value.kind == Value::Kind::string) << Value::kind_name(r.value.kind);
        expect(r.value.s.empty()) << r.value.s.c_str();
        expect(r.stats.memory_leaked == 0);
    };

    "eval_and_function_calls_rejected"_test = [] {
        Sandbox sb;
        NoopHostDispatcher dispatcher;
        const char *probes[] = {
            R"JS(return eval("1");)JS",
            R"JS(return new Function("return 1")();)JS",
            R"JS(return Function("return 1")();)JS",
            R"JS(return globalThis.eval("1");)JS",
        };
        for (const char *source : probes) {
            auto r = run_js(sb, dispatcher, source);
            expect(r.status == Status::runtime) << source << " -> " << r.message.c_str();
            expect(message_has(r, "RUNTIME:")) << source << " -> " << r.message.c_str();
            expect(r.stats.memory_leaked == 0) << source;
        }
    };

    "bounded_exception_detail"_test = [] {
        Sandbox sb;
        NoopHostDispatcher dispatcher;
        auto r = run_js(
            sb, dispatcher,
            R"JS(const e = new Error("x".repeat(5000));
               e.stack = Array(100).fill("    at f (script.js:1:1)").join(String.fromCharCode(10));
               throw e;)JS");
        expect(r.status == Status::runtime) << r.message.c_str();
        expect(message_has(r, "RUNTIME:")) << r.message.c_str();
        expect(message_has(r, "truncated")) << r.message.c_str();
        expect(r.message.size() <= 2100) << r.message.size();
        expect(r.stats.memory_leaked == 0) << r.message.c_str();
    };

    "limit_too_small_memory_runtime_creation"_test = [] {
        Limits limits;
        limits.max_memory_bytes = 1;
        Sandbox sb(limits);
        NoopHostDispatcher dispatcher;
        auto r = run_js(sb, dispatcher, R"JS(return 1;)JS");
        expect(r.status == Status::memory) << r.message.c_str();
        expect(message_has(r, "MEMORY:")) << r.message.c_str();
        expect(r.stats.memory_leaked == 0);
    };

    "environment_standard_builtins_present"_test = [] {
        Sandbox sb;
        NoopHostDispatcher dispatcher;
        auto r = run_js(
            sb, dispatcher,
            R"JS(const names = ["Object","Array","JSON","Math","Promise","Map","Set","RegExp","Date","Error","Symbol","BigInt","Uint8Array","ArrayBuffer"];
               let bad = []; for (const n of names) { if (typeof globalThis[n] !== "object" && typeof globalThis[n] !== "function") bad.push(n); }
               bad.join(",");)JS",
            RunMode::script);
        expect(r.ok()) << r.message.c_str();
        expect(r.value.s.empty()) << r.value.s.c_str();
        expect(r.stats.memory_leaked == 0);
    };

    "tools_frozen_and_readonly"_test = [] {
        Sandbox sb;
        NoopHostDispatcher dispatcher;
        auto r = run_js(
            sb, dispatcher,
            R"JS(let threw = false; try { tools.foo = 1; } catch (e) { threw = true; }
               const d = Object.getOwnPropertyDescriptor(globalThis, "tools");
               return threw && Object.isFrozen(tools) && d.writable === false && d.configurable === false && d.enumerable === true && !("foo" in tools);)JS");
        expect(r.ok() && r.value.kind == Value::Kind::boolean && r.value.b) << r.message.c_str();
        expect(r.stats.memory_leaked == 0);
    };

    "escape_probes_do_not_compile_code"_test = [] {
        Sandbox sb;
        NoopHostDispatcher dispatcher;
        const char *probes[] = {
            R"JS(return this.constructor.constructor("return 1")();)JS",
            R"JS(return (function(){}).constructor("return 1")();)JS",
            R"JS(return (async function(){}).constructor("return 1")();)JS",
            R"JS(return (function*(){}).constructor("return 1")();)JS",
            R"JS(return (async function*(){}).constructor("return 1")();)JS",
            R"JS(return import("fs");)JS",
        };
        for (const char *source : probes) {
            auto r = run_js(sb, dispatcher, source);
            expect(!r.ok()) << source << " -> " << r.message.c_str();
            expect(r.status == Status::runtime || r.status == Status::syntax || r.status == Status::limit)
                << source << " -> " << r.message.c_str();
            expect(r.stats.memory_leaked == 0) << source;
        }
    };

    "console_getter_and_cycle_do_not_hang"_test = [] {
        Sandbox sb;
        NoopHostDispatcher dispatcher;
        auto r = run_js(
            sb, dispatcher,
            R"JS(console.log({ get x() { while (true) {} } }); const c = {}; c.self = c; console.log(c); return 1;)JS");
        expect(r.ok()) << r.message.c_str();
        expect(contains(r.output, "[Getter]")) << r.output.c_str();
        expect(contains(r.output, "[Circular]")) << r.output.c_str();
        expect(r.stats.wall_ms < 1000.0) << r.stats.wall_ms;
        expect(r.stats.memory_leaked == 0);
    };

    "math_random_is_deterministic"_test = [] {
        Sandbox sb1;
        Sandbox sb2;
        NoopHostDispatcher dispatcher;
        const char *source =
            R"JS(let s = ""; for (let i = 0; i < 8; ++i) s += Math.random().toString(36) + ","; s;)JS";
        auto a = run_js(sb1, dispatcher, source, RunMode::script);
        auto b = run_js(sb2, dispatcher, source, RunMode::script);
        expect(a.ok() && a.value.kind == Value::Kind::string) << a.message.c_str();
        expect(b.ok() && b.value.kind == Value::Kind::string) << b.message.c_str();
        expect(!a.value.s.empty());
        expect(a.value.s == b.value.s) << a.value.s.c_str() << " vs " << b.value.s.c_str();
        expect(a.stats.memory_leaked == 0 && b.stats.memory_leaked == 0);

        auto range = run_js(sb1, dispatcher,
                            R"JS(let ok = true; for (let i = 0; i < 1000; ++i) { const v = Math.random(); if (!(v >= 0 && v < 1)) ok = false; } ok;)JS",
                            RunMode::script);
        expect(range.ok() && range.value.b) << range.message.c_str();
        expect(range.stats.memory_leaked == 0);
    };

    "console_capture_all_levels"_test = [] {
        Sandbox sb;
        NoopHostDispatcher dispatcher;
        auto r = run_js(sb, dispatcher,
                        R"JS(console.log("hello", 42, true, null); console.info("i"); console.warn("w"); console.error("e"); return 1;)JS");
        expect(r.ok()) << r.message.c_str();
        expect(r.output == "hello 42 true null\ni\nw\ne\n") << r.output.c_str();
        expect(r.stats.memory_leaked == 0);

        auto obj = run_js(sb, dispatcher, R"JS(console.log({b: 2, a: 1}, [1, "x"]); return 1;)JS");
        expect(obj.ok()) << obj.message.c_str();
        expect(obj.output == "{a: 1, b: 2} [1, x]\n") << obj.output.c_str();
        expect(obj.stats.memory_leaked == 0);
    };

    "console_does_not_write_stdout_or_stderr"_test = [] {
        Sandbox sb;
        NoopHostDispatcher dispatcher;
        StdioCapture capture;
        kimix::string captured_out;
        kimix::string captured_err;
        const bool active = capture.begin();
        auto r = run_js(sb, dispatcher,
                        R"JS(console.log("captured line"); console.error("captured err"); return 1;)JS");
        capture.end(captured_out, captured_err);
        expect(r.ok()) << r.message.c_str();
        expect(r.output == "captured line\ncaptured err\n") << r.output.c_str();
        expect(active) << "stdout/stderr redirect unavailable";
        if (active) {
            expect(captured_out.empty()) << captured_out.c_str();
            expect(captured_err.empty()) << captured_err.c_str();
        }
        expect(r.stats.memory_leaked == 0);
    };

    /* ---- strict JSON helpers (QuickJS-free qjs_value.h) ---------------- */
    "strict_json_validator"_test = [] {
        using kimix::qjs::detail::JsonCaps;
        using kimix::qjs::detail::canonicalize_json;
        using kimix::qjs::detail::is_valid_utf8;
        using kimix::qjs::detail::validate_strict_json;
        using kimix::qjs::detail::value_to_canonical_json;

        JsonCaps caps;
        kimix::string detail;
        const char *valid[] = {
            "null",
            "true",
            "123",
            "-1.5",
            R"("hi")",
            R"({"a":1,"b":[true,null,"x"]})",
            R"({"s":"\u00e9"})",
        };
        for (const char *text : valid) {
            expect(validate_strict_json(text, caps, &detail)) << text << " -> " << detail.c_str();
        }
        const char *invalid[] = {
            "",
            "{",
            R"({"a":1,})",
            "[1,2,]",
            R"({"a":1} trailing)",
            R"({"a":1,"a":2})",
            R"({"o":{"k":1,"k":2}})",
            "[NaN]",
            "[Infinity]",
            "// comment\n1",
            R"({"a":1 /*c*/})",
            R"("\ud800")",
            R"("\udc00")",
        };
        for (const char *text : invalid) {
            expect(!validate_strict_json(text, caps, &detail)) << text;
            expect(!detail.empty()) << text;
        }
        std::string bad_utf8 = "\"\xFF\"";
        expect(!validate_strict_json(kimix::string_view(bad_utf8.data(), bad_utf8.size()), caps, &detail));

        JsonCaps shallow;
        shallow.max_depth = 2;
        expect(validate_strict_json("[[1]]", shallow, &detail)) << detail.c_str();
        expect(!validate_strict_json("[[[1]]]", shallow, &detail)) << detail.c_str();

        JsonCaps hard_cap;
        hard_cap.max_depth = 1000;
        std::string deep(70, '[');
        deep += '1';
        deep.append(70, ']');
        expect(!validate_strict_json(kimix::string_view(deep.data(), deep.size()), hard_cap, &detail));

        JsonCaps node_caps;
        node_caps.max_nodes = 3;
        expect(validate_strict_json("[1,2]", node_caps, &detail)) << detail.c_str();
        expect(!validate_strict_json("[1,2,3]", node_caps, &detail)) << detail.c_str();

        JsonCaps string_caps;
        string_caps.max_string = 3;
        expect(validate_strict_json(R"("abc")", string_caps, &detail)) << detail.c_str();
        expect(!validate_strict_json(R"("abcd")", string_caps, &detail)) << detail.c_str();

        JsonCaps byte_caps;
        byte_caps.max_bytes = 5;
        expect(validate_strict_json("[1,2]", byte_caps, &detail)) << detail.c_str();
        expect(!validate_strict_json("[1,2,3]", byte_caps, &detail)) << detail.c_str();

        kimix::string out;
        expect(canonicalize_json(R"({"b":1,"a":[2,{"z":0,"y":1}]})", caps, out, &detail)) << detail.c_str();
        expect(out == R"({"a":[2,{"y":1,"z":0}],"b":1})") << out.c_str();
        expect(canonicalize_json(R"({"s":"a\"b"})", caps, out, &detail)) << detail.c_str();
        expect(out == R"({"s":"a\"b"})") << out.c_str();
        expect(!canonicalize_json(R"({"a":1,"a":2})", caps, out, &detail));
        expect(out.empty());

        expect(is_valid_utf8("abc"));
        expect(is_valid_utf8("h\xC3\xA9 \xF0\x9F\x98\x80"));
        expect(!is_valid_utf8("\xED\xA0\x80"));     /* surrogate U+D800 */
        expect(!is_valid_utf8("\xC0\x80"));         /* overlong */
        expect(!is_valid_utf8("\xE2\x82"));         /* truncated */
        expect(!is_valid_utf8("\xF4\x90\x80\x80")); /* > U+10FFFF */
        expect(!is_valid_utf8("\xC3\x28"));         /* bad continuation */

        Value v;
        v.kind = Value::Kind::null;
        expect(value_to_canonical_json(v, out, &detail) && out == "null") << detail.c_str();
        v.kind = Value::Kind::boolean;
        v.b = true;
        expect(value_to_canonical_json(v, out, &detail) && out == "true");
        v.kind = Value::Kind::number;
        v.d = 1.5;
        expect(value_to_canonical_json(v, out, &detail) && out == "1.5") << out.c_str();
        v.d = -0.0;
        expect(value_to_canonical_json(v, out, &detail) && out == "0") << out.c_str();
        v.d = INFINITY;
        expect(!value_to_canonical_json(v, out, &detail));
        v.kind = Value::Kind::string;
        v.s = "a\"b";
        expect(value_to_canonical_json(v, out, &detail) && out == R"("a\"b")") << out.c_str();
    };

    "public_header_compiles_without_quickjs"_test = [] {
        Sandbox sb;
        NoopHostDispatcher dispatcher;
        expect(sb.limits().max_source_bytes > 0);
        expect(!sb.busy());
        auto r = run_js(sb, dispatcher, "1", RunMode::script);
        expect(r.ok()) << r.message.c_str();
        expect(r.stats.memory_leaked == 0);
    };

    /* ---- P3: host tools, Promise bridge and the event pump ------------- */

    "host_tool_single_call_and_result_kinds"_test = [] {
        Sandbox sb;
        expect(bind_tool_ok(sb, "weather.get"));
        MapDispatcher d;
        d.default_json = R"({"temp":21,"city":"Paris"})";
        auto r = run_js(sb, d, R"JS(const r = await tools.weather.get({ city: "Paris" }); return r;)JS");
        expect(r.ok()) << r.message.c_str();
        expect(r.value.kind == Value::Kind::json);
        expect(r.value.s == R"({"city":"Paris","temp":21})") << r.value.s.c_str();
        expect(r.stats.host_calls == 1u);
        expect(r.stats.memory_leaked == 0) << r.message.c_str();
        expect(d.calls.size() == 1u);
        expect(d.calls[0].name == "weather.get");
        expect(d.calls[0].args == R"({"city":"Paris"})") << d.calls[0].args.c_str();
        expect(d.calls[0].ordinal == 1u);
        expect(d.calls[0].id >= 1u);

        /* Zero arguments -> "{}"; scalar result JSON -> number. */
        d.default_json = "42";
        auto r2 = run_js(sb, d, R"JS(return await tools.weather.get();)JS");
        expect(r2.ok()) << r2.message.c_str();
        expect(r2.value.kind == Value::Kind::number && std::abs(r2.value.d - 42.0) < 1e-12);
        expect(d.calls.size() == 2u);
        expect(d.calls[1].args == "{}") << d.calls[1].args.c_str();
        expect(d.calls[1].ordinal == 1u) << "the ordinal restarts at 1 for each run";
        expect(d.calls[1].id > d.calls[0].id) << "HostCall ids are monotonic across runs";
        expect(r2.stats.memory_leaked == 0);

        /* String result JSON. */
        d.default_json = R"("hello")";
        auto r3 = run_js(sb, d, R"JS(return await tools.weather.get({});)JS");
        expect(r3.ok()) << r3.message.c_str();
        expect(r3.value.kind == Value::Kind::string);
        expect(r3.value.s == "hello") << r3.value.s.c_str();
        expect(r3.stats.memory_leaked == 0);

        /* Business failure: catchable ToolError with name/code/message. */
        d.fail_all = true;
        d.error_code = "NOT_FOUND";
        d.error_message = "item missing";
        auto r4 = run_js(
            sb, d,
            R"JS(try { await tools.weather.get({}); return "no"; } catch (e) { return [e.name, e.code, e.message, e instanceof ToolError, e instanceof Error].join("|"); })JS");
        expect(r4.ok()) << r4.message.c_str();
        expect(r4.value.kind == Value::Kind::string);
        expect(r4.value.s == "ToolError|NOT_FOUND|item missing|true|true") << r4.value.s.c_str();
        expect(r4.stats.host_calls == 1u);
        expect(r4.stats.memory_leaked == 0) << r4.message.c_str();

        /* Empty error code defaults to TOOL_ERROR; empty message stays "". */
        d.error_code.clear();
        d.error_message.clear();
        auto r5 = run_js(
            sb, d,
            R"JS(try { await tools.weather.get({}); return "no"; } catch (e) { return e.name + "|" + e.code + "|" + (e.message === "") + "|" + (e instanceof ToolError); })JS");
        expect(r5.ok()) << r5.message.c_str();
        expect(r5.value.kind == Value::Kind::string);
        expect(r5.value.s == "ToolError|TOOL_ERROR|true|true") << r5.value.s.c_str();
        expect(r5.stats.memory_leaked == 0);

        /* Uncaught business failure is a normal RUNTIME rejection. */
        d.error_code = "BOOM";
        d.error_message = "bad thing";
        auto r6 = run_js(sb, d, R"JS(await tools.weather.get({}); return 1;)JS");
        expect(r6.status == Status::runtime) << r6.message.c_str();
        expect(message_has(r6, "RUNTIME:")) << r6.message.c_str();
        expect(message_has(r6, "ToolError")) << r6.message.c_str();
        expect(message_has(r6, "bad thing")) << r6.message.c_str();
        expect(r6.stats.memory_leaked == 0);
    };

    "host_toolerror_class_shape"_test = [] {
        Sandbox sb;
        NoopHostDispatcher dispatcher;
        auto r = run_js(sb, dispatcher, R"JS(
            const e = new ToolError("bad", "E_BAD");
            return [e instanceof ToolError, e instanceof Error, e.name, e.code, e.message,
                    ToolError.prototype instanceof Error, Object.isFrozen(ToolError),
                    Object.isFrozen(ToolError.prototype), typeof ToolError].join("|");
        )JS");
        expect(r.ok()) << r.message.c_str();
        expect(r.value.kind == Value::Kind::string);
        expect(r.value.s == "true|true|ToolError|E_BAD|bad|true|true|true|function") << r.value.s.c_str();
        expect(r.stats.memory_leaked == 0);
    };

    "host_promise_all_out_of_order"_test = [] {
        Sandbox sb;
        expect(bind_tool_ok(sb, "slow"));
        expect(bind_tool_ok(sb, "fast"));
        AsyncDispatcher d;
        d.add_plan("slow", 60, true, R"({"who":"slow"})");
        d.add_plan("fast", 10, true, R"({"who":"fast"})");
        auto r = run_js(
            sb, d,
            R"JS(const [a, b] = await Promise.all([tools.slow({}), tools.fast({})]); return a.who + "," + b.who;)JS");
        expect(r.ok()) << r.message.c_str();
        expect(r.value.kind == Value::Kind::string);
        expect(r.value.s == "slow,fast") << r.value.s.c_str();
        expect(r.stats.host_calls == 2u);
        expect(r.stats.memory_leaked == 0) << r.message.c_str();
        expect(d.calls.size() == 2u);
        expect(d.calls[0].name == "slow");
        expect(d.calls[1].name == "fast");
        expect(d.calls[1].ordinal == 2u);
        expect(d.peak_in_flight >= 2) << "tools must be truly concurrent in flight";
        expect(d.reply_order.size() == 2u);
        expect(d.reply_order[0] == d.calls[1].id) << "fast (10 ms) must complete before slow (60 ms)";
        expect(d.reply_order[1] == d.calls[0].id);
        expect(r.stats.wall_ms >= 40.0) << r.stats.wall_ms;
        d.join_threads();
    };

    "host_max_in_flight_sticky"_test = [] {
        Limits limits;
        limits.max_in_flight_host_calls = 1;
        Sandbox sb(limits);
        expect(bind_tool_ok(sb, "a"));
        expect(bind_tool_ok(sb, "b"));
        MapDispatcher d;
        auto r = run_js(
            sb, d,
            R"JS(try { await Promise.all([tools.a({}), tools.b({})]); return "survived"; } catch (e) { return "caught"; })JS");
        expect(r.status == Status::limit) << r.message.c_str();
        expect(message_has(r, "LIMIT:")) << r.message.c_str();
        expect(message_has(r, "max_in_flight_host_calls")) << r.message.c_str();
        expect(d.calls.size() == 1u) << "the second concurrent call must be rejected before submit";
        expect(r.stats.memory_leaked == 0) << r.message.c_str();
    };

    "host_max_host_calls_sticky"_test = [] {
        Limits limits;
        limits.max_host_calls = 2;
        Sandbox sb(limits);
        expect(bind_tool_ok(sb, "ping"));
        MapDispatcher d;
        d.default_json = "1";
        auto r = run_js(
            sb, d,
            R"JS(try { for (let i = 0; i < 5; ++i) { await tools.ping({}); } return "survived"; } catch (e) { return "caught"; })JS");
        expect(r.status == Status::limit) << r.message.c_str();
        expect(message_has(r, "LIMIT:")) << r.message.c_str();
        expect(message_has(r, "max_host_calls")) << r.message.c_str();
        expect(d.calls.size() == 2u);
        expect(r.stats.host_calls == 2u);
        expect(r.stats.memory_leaked == 0) << r.message.c_str();

        Limits zero;
        zero.max_host_calls = 0;
        Sandbox sb0(zero);
        expect(bind_tool_ok(sb0, "ping"));
        MapDispatcher d0;
        auto r0 = run_js(sb0, d0,
                         R"JS(try { await tools.ping({}); return "survived"; } catch (e) { return "caught"; })JS");
        expect(r0.status == Status::limit) << r0.message.c_str();
        expect(message_has(r0, "max_host_calls")) << r0.message.c_str();
        expect(d0.calls.empty());
        expect(r0.stats.host_calls == 0u);
        expect(r0.stats.memory_leaked == 0);
    };

    "host_argument_and_result_byte_limits"_test = [] {
        {
            Limits limits;
            limits.max_host_arg_bytes = 16;
            Sandbox sb(limits);
            expect(bind_tool_ok(sb, "echo"));
            MapDispatcher d;
            auto r = run_js(
                sb, d,
                R"JS(try { await tools.echo({ text: "0123456789abcdef" }); return "survived"; } catch (e) { return "caught"; })JS");
            expect(r.status == Status::limit) << r.message.c_str();
            expect(message_has(r, "LIMIT:")) << r.message.c_str();
            expect(message_has(r, "max_host_arg_bytes")) << r.message.c_str();
            expect(d.calls.empty());
            expect(r.stats.memory_leaked == 0) << r.message.c_str();
        }
        {
            Limits limits;
            limits.max_host_result_bytes = 8;
            Sandbox sb(limits);
            expect(bind_tool_ok(sb, "echo"));
            MapDispatcher d;
            d.default_json = R"({"value":123456789})";
            auto r = run_js(
                sb, d,
                R"JS(try { await tools.echo({}); return "survived"; } catch (e) { return "caught"; })JS");
            expect(r.status == Status::limit) << r.message.c_str();
            expect(message_has(r, "LIMIT:")) << r.message.c_str();
            expect(message_has(r, "max_host_result_bytes")) << r.message.c_str();
            expect(r.stats.memory_leaked == 0) << r.message.c_str();
        }
    };

    "host_invalid_reply_json_sticky_limit"_test = [] {
        Sandbox sb;
        expect(bind_tool_ok(sb, "f"));
        MapDispatcher d;
        const char *bad[] = {"{bad", R"({"a":1,"a":2})", R"({"a":NaN})", "1 2", ""};
        for (const char *json : bad) {
            d.default_json = json;
            auto r = run_js(
                sb, d,
                R"JS(try { await tools.f({}); return "survived"; } catch (e) { return "caught"; })JS");
            expect(r.status == Status::limit) << json << " -> " << r.message.c_str();
            expect(message_has(r, "LIMIT:")) << json << " -> " << r.message.c_str();
            expect(r.stats.memory_leaked == 0) << json << " -> " << r.message.c_str();
        }
    };

    "host_js_time_excludes_dispatcher_wait"_test = [] {
        Limits limits;
        limits.max_js_ms = 200.0;
        limits.max_wall_ms = 2000.0;
        Sandbox sb(limits);
        expect(bind_tool_ok(sb, "slow"));
        AsyncDispatcher d;
        d.add_plan("slow", 350, true, "42");
        auto r = run_js(sb, d, R"JS(const v = await tools.slow({}); return v;)JS");
        expect(r.ok()) << r.message.c_str();
        expect(r.value.kind == Value::Kind::number && std::abs(r.value.d - 42.0) < 1e-12);
        expect(r.stats.js_ms < 200.0) << "waiting on a tool must not consume max_js_ms: " << r.stats.js_ms;
        expect(r.stats.wall_ms >= 300.0) << r.stats.wall_ms;
        expect(r.stats.wall_ms < 1500.0) << r.stats.wall_ms;
        expect(r.stats.memory_leaked == 0) << r.message.c_str();
        d.join_threads();
    };

    "host_cancel_while_waiting_late_reply_discarded"_test = [] {
        Limits limits;
        limits.max_js_ms = 5000.0;
        limits.max_wall_ms = 10000.0;
        Sandbox sb(limits);
        expect(bind_tool_ok(sb, "hold"));
        expect(bind_tool_ok(sb, "quick"));
        AsyncDispatcher d;
        d.add_plan("hold", 0, false, "null");
        d.add_plan("quick", 0, true, "7");
        RunSpec spec;
        spec.mode = RunMode::function_body;
        spec.source = R"JS(const v = await tools.hold({}); return v;)JS";
        Result result;
        std::thread worker([&] { result = sb.run(spec, d); });
        for (int i = 0; i < 2000 && !sb.busy(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        for (int i = 0; i < 2000; ++i) {
            bool waiting = false;
            {
                std::lock_guard<std::mutex> lock(d.mutex);
                waiting = d.in_wait;
            }
            if (waiting) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        sb.cancel();
        d.wake();
        worker.join();
        expect(result.status == Status::cancelled) << result.message.c_str();
        expect(message_has(result, "CANCELLED:")) << result.message.c_str();
        expect(d.cancel_in_flight_calls == 1);
        expect(d.wait_returned_false >= 1);
        expect(result.stats.memory_leaked == 0) << result.message.c_str();
        expect(d.calls.size() == 1u);
        const uint64_t old_id = d.calls[0].id;

        /* A late reply for the cancelled call lands in the dispatcher queue
         * after the run (and its QuickJS context) are gone; the next run must
         * ignore it (its own call id is different because ids are monotonic). */
        d.deliver_late(old_id, "999");
        auto again = run_js(sb, d, R"JS(const v = await tools.quick({}); return v;)JS");
        expect(again.ok()) << again.message.c_str();
        expect(again.value.kind == Value::Kind::number && std::abs(again.value.d - 7.0) < 1e-12);
        expect(again.stats.memory_leaked == 0) << again.message.c_str();
        expect(d.calls.size() == 2u);
        expect(d.calls[1].id > old_id) << "HostCall ids must be monotonic across runs";
    };

    "host_early_settle_cancels_remaining_in_flight"_test = [] {
        Sandbox sb;
        expect(bind_tool_ok(sb, "fast"));
        expect(bind_tool_ok(sb, "slow"));
        AsyncDispatcher d;
        d.add_plan("fast", 0, true, R"("fast")");
        d.add_plan("slow", 0, false, "null");
        auto r = run_js(sb, d,
                        R"JS(const v = await Promise.race([tools.fast({}), tools.slow({})]); return v;)JS");
        expect(r.ok()) << r.message.c_str();
        expect(r.value.kind == Value::Kind::string);
        expect(r.value.s == "fast") << r.value.s.c_str();
        expect(r.stats.host_calls == 2u);
        expect(d.peak_in_flight == 2);
        expect(d.cancel_in_flight_calls == 1) << "teardown must cancel remaining in-flight calls";
        expect(d.reply_order.size() == 1u);
        expect(d.reply_order[0] == d.calls[0].id);
        expect(r.stats.memory_leaked == 0) << r.message.c_str();

        d.deliver_late(d.calls[1].id, "123");
        auto after = run_js(sb, d, R"JS(return 1 + 1;)JS");
        expect(after.ok() && std::abs(after.value.d - 2.0) < 1e-12) << after.message.c_str();
        expect(after.stats.memory_leaked == 0);
    };

    "host_unknown_duplicate_and_late_reply_ids_ignored"_test = [] {
        Sandbox sb;
        expect(bind_tool_ok(sb, "f"));
        ScriptedDispatcher d;
        auto r = run_js(sb, d, R"JS(const a = await tools.f({}); const b = await tools.f({}); return [a, b];)JS");
        expect(r.ok()) << r.message.c_str();
        expect(r.value.kind == Value::Kind::json);
        expect(r.value.s == "[1,2]") << r.value.s.c_str();
        expect(r.stats.host_calls == 2u);
        expect(d.ids.size() == 2u);
        expect(d.step == 4);
        expect(r.stats.memory_leaked == 0) << r.message.c_str();
    };

    "host_promise_pending_without_host_calls"_test = [] {
        Sandbox sb;
        NoopHostDispatcher nd;
        auto r = run_js(sb, nd, R"JS(await new Promise(() => {}); return 1;)JS");
        expect(r.status == Status::runtime) << r.message.c_str();
        expect(message_has(r, "promise remained pending with no in-flight host calls")) << r.message.c_str();
        expect(r.stats.memory_leaked == 0) << r.message.c_str();
    };

    "host_tool_name_validation"_test = [] {
        Sandbox sb;
        const char *invalid[] = {
            "", ".", "a.", ".a", "a..b", "1abc", "a-b", "a b", "__proto__", "a.__proto__",
            "constructor", "a.constructor", "prototype", "a.prototype", "toString", "a.toString",
            "valueOf", "a.valueOf", "hasOwnProperty", "a.hasOwnProperty", "then", "a.then",
            "a.b.c.d.e.f.g.h.i",
        };
        for (const char *name : invalid) {
            expect(!bind_tool_ok(sb, name)) << "must reject tool name: " << name;
        }
        std::string too_long(129, 'a');
        expect(!bind_tool_ok(sb, too_long.c_str())) << "must reject a 129-byte tool name";
        std::string max_len(128, 'b');
        expect(bind_tool_ok(sb, max_len.c_str())) << "a 128-byte valid name is accepted";
        expect(bind_tool_ok(sb, "a.b")) << "valid dotted name";
        expect(!bind_tool_ok(sb, "a.b")) << "duplicate rejected";
        expect(!bind_tool_ok(sb, "a")) << "prefix collision (a vs a.b) rejected";
        expect(bind_tool_ok(sb, "ab")) << "ab is not a prefix collision of a.b";
        expect(bind_tool_ok(sb, "$_a1.b2"));
        expect(bind_tool_ok(sb, "c.d.e.f.g.h.i.j")) << "8 segments accepted";

        Sandbox sb2;
        expect(bind_tool_ok(sb2, "foo.bar"));
        expect(!bind_tool_ok(sb2, "foo")) << "prefix collision (foo vs foo.bar) rejected";
        expect(bind_tool_ok(sb2, "foobar"));

        Sandbox sb3;
        ToolSpec big_schema;
        big_schema.name = "big.schema";
        big_schema.params_schema.assign(kimix::qjs::kToolSchemaMaxBytes + 1, ' ');
        expect(!sb3.bind_tool(big_schema));
        ToolSpec big_desc;
        big_desc.name = "big.desc";
        big_desc.description.assign(kimix::qjs::kToolDescriptionMaxBytes + 1, ' ');
        expect(!sb3.bind_tool(big_desc));
        ToolSpec ok_schema;
        ok_schema.name = "ok.schema";
        ok_schema.params_schema.assign(kimix::qjs::kToolSchemaMaxBytes, ' ');
        ok_schema.description.assign(kimix::qjs::kToolDescriptionMaxBytes, ' ');
        expect(sb3.bind_tool(ok_schema));

        /* A rejected bind must not poison the bound set. */
        Sandbox sb4;
        expect(!bind_tool_ok(sb4, "a.__proto__"));
        expect(bind_tool_ok(sb4, "good.tool"));
        NoopHostDispatcher nd;
        auto r = run_js(sb4, nd,
                        R"JS(return typeof tools.good.tool === "function" && typeof tools.call === "undefined" && tools.a === undefined;)JS");
        expect(r.ok() && r.value.kind == Value::Kind::boolean && r.value.b) << r.message.c_str();
        expect(r.stats.memory_leaked == 0);
    };

    "host_tools_frozen_and_no_dynamic_call"_test = [] {
        Sandbox sb;
        expect(bind_tool_ok(sb, "z.last"));
        expect(bind_tool_ok(sb, "math.add"));
        MapDispatcher d;
        d.default_json = "1";
        auto r = run_js(sb, d, R"JS(
            let threw1 = false, threw2 = false;
            try { tools.foo = 1; } catch (e) { threw1 = true; }
            try { tools.math.add = 1; } catch (e) { threw2 = true; }
            const rootDesc = Object.getOwnPropertyDescriptor(globalThis, "tools");
            return [
                threw1, threw2,
                Object.isFrozen(tools), Object.isFrozen(tools.math), Object.isFrozen(tools.math.add),
                typeof tools.call === "undefined",
                Object.keys(tools).join(","), Object.keys(tools.math).join(","),
                rootDesc.writable === false, rootDesc.configurable === false, rootDesc.enumerable === true,
                Object.getPrototypeOf(tools) === null,
                typeof ToolError === "function",
                ToolError.prototype instanceof Error,
                Object.isFrozen(ToolError),
            ].join("|");
        )JS");
        expect(r.ok()) << r.message.c_str();
        expect(r.value.kind == Value::Kind::string);
        expect(r.value.s == "true|true|true|true|true|true|math,z|add|true|true|true|true|true|true|true")
            << r.value.s.c_str();
        expect(r.stats.memory_leaked == 0);

        /* Zero bound tools: `tools` is still a frozen empty object. */
        Sandbox empty_sb;
        NoopHostDispatcher nd;
        auto e = run_js(
            empty_sb, nd,
            R"JS(return Object.isFrozen(tools) && Object.keys(tools).length === 0 && typeof tools.call === "undefined" && typeof ToolError === "function" && new ToolError("m", "c").code === "c";)JS");
        expect(e.ok() && e.value.kind == Value::Kind::boolean && e.value.b) << e.message.c_str();
        expect(e.stats.memory_leaked == 0);

        /* Script mode is non-strict: writes to the frozen tree are ignored. */
        auto s = run_js(sb, d,
                        R"JS(tools.foo = 1; tools.math.add = 2; typeof tools.foo + "|" + typeof tools.math.add;)JS",
                        RunMode::script);
        expect(s.ok()) << s.message.c_str();
        expect(s.value.kind == Value::Kind::string);
        expect(s.value.s == "undefined|function") << s.value.s.c_str();
        expect(s.stats.memory_leaked == 0);
    };

    "host_argument_contract_invalid_args_rejected"_test = [] {
        Sandbox sb;
        expect(bind_tool_ok(sb, "echo"));
        MapDispatcher d;
        d.default_json = "1";
        auto r = run_js(sb, d, R"JS(
            const out = [];
            try { await tools.echo({}, {}); out.push("none"); }
            catch (e) { out.push(e.name + ":" + e.code + ":" + e.message + ":" + (e instanceof ToolError)); }
            try { await tools.echo(1); } catch (e) { out.push(e.code); }
            try { await tools.echo(null); } catch (e) { out.push(e.code); }
            try { await tools.echo([1]); } catch (e) { out.push(e.code); }
            try { await tools.echo(new Date()); } catch (e) { out.push(e.code); }
            return out.join("|");
        )JS");
        expect(r.ok()) << r.message.c_str();
        expect(r.value.kind == Value::Kind::string);
        expect(r.value.s ==
               "ToolError:INVALID_ARGS:expected at most one object argument:true|INVALID_ARGS|INVALID_ARGS|INVALID_ARGS|INVALID_ARGS")
            << r.value.s.c_str();
        expect(r.stats.host_calls == 0u);
        expect(d.calls.empty()) << "no host call may be submitted for invalid arguments";
        expect(r.stats.memory_leaked == 0) << r.message.c_str();

        /* Zero arguments and Object.create(null) are valid plain-object args. */
        auto ok0 = run_js(sb, d, R"JS(await tools.echo(); const r = await tools.echo(Object.create(null)); return r;)JS");
        expect(ok0.ok()) << ok0.message.c_str();
        expect(ok0.stats.host_calls == 2u);
        expect(d.calls.size() == 2u);
        expect(d.calls[0].args == "{}");
        expect(d.calls[1].args == "{}");
        expect(ok0.stats.memory_leaked == 0);
    };

    "host_argument_illegal_values_sticky_limit"_test = [] {
        Sandbox sb;
        expect(bind_tool_ok(sb, "echo"));
        MapDispatcher d;
        d.default_json = "1";
        const char *sources[] = {
            R"JS(try { await tools.echo({ x: undefined }); return "survived"; } catch (e) { return "caught"; })JS",
            R"JS(try { await tools.echo({ get x() { return 1; } }); return "survived"; } catch (e) { return "caught"; })JS",
            R"JS(const c = {}; c.self = c; try { await tools.echo(c); return "survived"; } catch (e) { return "caught"; })JS",
            R"JS(try { await tools.echo({ d: new Date() }); return "survived"; } catch (e) { return "caught"; })JS",
            R"JS(try { await tools.echo({ f: function () {} }); return "survived"; } catch (e) { return "caught"; })JS",
            R"JS(try { await tools.echo({ n: NaN }); return "survived"; } catch (e) { return "caught"; })JS",
            R"JS(try { await tools.echo({ s: Symbol("x") }); return "survived"; } catch (e) { return "caught"; })JS",
            R"JS(try { await tools.echo({ [Symbol("k")]: 1 }); return "survived"; } catch (e) { return "caught"; })JS",
            R"JS(try { await tools.echo({ m: new Map() }); return "survived"; } catch (e) { return "caught"; })JS",
        };
        for (const char *source : sources) {
            auto r = run_js(sb, d, source);
            expect(r.status == Status::limit) << source << " -> " << r.message.c_str();
            expect(message_has(r, "LIMIT:")) << source << " -> " << r.message.c_str();
            expect(r.stats.memory_leaked == 0) << source << " -> " << r.message.c_str();
        }
        expect(d.calls.empty()) << "no host call may be submitted for an illegal argument value";
    };

    "host_repeated_runs_ids_monotonic_and_leak_free"_test = [] {
        Sandbox sb;
        expect(bind_tool_ok(sb, "p"));
        MapDispatcher d;
        d.default_json = "1";
        for (int i = 0; i < 5; ++i) {
            auto r = run_js(sb, d, R"JS(const v = await tools.p({}); return v;)JS");
            expect(r.ok() && std::abs(r.value.d - 1.0) < 1e-12) << r.message.c_str();
            expect(r.stats.memory_leaked == 0) << r.message.c_str();
            expect(r.stats.host_calls == 1u);
        }
        expect(d.calls.size() == 5u);
        for (size_t i = 1; i < d.calls.size(); ++i) {
            expect(d.calls[i].id > d.calls[i - 1].id) << "HostCall ids must increase across runs";
        }
        for (size_t i = 0; i < d.calls.size(); ++i) {
            expect(d.calls[i].ordinal == 1u) << "the ordinal restarts at 1 each run";
        }
    };
}
