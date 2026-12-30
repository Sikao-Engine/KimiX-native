// Test for Phase P5 of the QuickJS PTC runtime:
//   - src/ptc/ptc_signature.{h,cpp}    (JSON Schema subset -> TS declaration)
//   - src/ptc/ptc_tool_bridge.{h,cpp}  (Tool / ToolRegistry -> PTC JSON tools)
//   - src/ptc/ptc_session.{h,cpp}      (check -> strip -> worker pipeline)
//
// This test covers:
// - ptc_signature: JSON Schema subset mapping (string/enum literal union,
//   number/integer, boolean, null, array items, nested object, required vs
//   optional, additionalProperties false note vs open index signature,
//   anyOf/oneOf/allOf, multi-type arrays, result_schema, property-key quoting,
//   deterministic sorted nested namespaces for dotted tool names, JSDoc
//   sanitization, deep/invalid schemas degrading to JsonValue or failing in
//   strict mode, invalid/duplicate/prefix-colliding tool names rejected);
// - ptc_prompt_contract: embeds the exact declaration and every plan 4.10
//   rule (function body, top-level return, mandatory type check, erasable TS,
//   no import/export, await tools, no process/fetch/setTimeout/eval/Function,
//   big integers as decimal strings);
// - ptc_tool_bridge: read_only_only vs allow_mutating, approval exclude vs
//   reject_at_call (APPROVAL_REQUIRED without invoking the handler), duplicate
//   / invalid / prefix-colliding names rejected, schema meta-validation and
//   host-side argument validation (INVALID_ARGS before the handler runs),
//   result normalization (canonical JSON, text wrapped into { "text": ... },
//   empty result, oversized / invalid UTF-8 / over-limit JSON rejected),
//   error sanitization, registry adapter (allowlist, policy filtering,
//   classifier, dotted alias, rollback on error, Session pass-through, real
//   Tool subclasses: text / JSON / error / blocked payloads), classify_ptc_error;
// - PtcSession end-to-end against the real kimix_qjs_worker process: JS
//   Promise.all concurrency without calling the checker, TS check -> strip ->
//   worker with a fake checker (tools_declaration equality), type errors /
//   null checker / unavailable checker / suppression directives / non-erasable
//   TS all rejected with zero workers spawned and no tool calls, catchable
//   ToolError (business error + host-side INVALID_ARGS) recovery, CancelToken
//   cancelling a running JS loop and a hanging tool, format_ptc_tool_output
//   { ok, status, message, value, output, stats } JSON, warm_up / shutdown.

#include "ut/ut.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include <core/clock.h>
#include <core/platform.h>
#include <core/stl/string.h>
#include <core/stl/vector.h>

#include <ptc/ptc_session.h>
#include <ptc/ptc_signature.h>
#include <ptc/ptc_supervisor.h>
#include <ptc/ptc_tool_bridge.h>
#include <ptc/ptc_tscheck_tsc.h>

#include <qjs/qjs_protocol.h>
#include <qjs/qjs_sandbox.h>
#include <qjs/qjs_status.h>
#include <qjs/qjs_ts.h>
#include <qjs/qjs_tscheck.h>
#include <qjs/qjs_value.h>

#include "builtin_tools/tool.h"
#include "builtin_tools/tool_registry.h"

#include "yyjson.h"

using namespace boost::ut;
using namespace boost::ut::literals;

namespace tests_unit_ptc_test_ptc_bridge {

using kimix::ptc::ApprovalMode;
using kimix::ptc::PtcResult;
using kimix::ptc::PtcSession;
using kimix::ptc::generate_tools_declaration;
using kimix::ptc::format_ptc_tool_output;
using kimix::ptc::PtcSessionConfig;
using kimix::ptc::PtcToolEntry;
using kimix::ptc::PtcToolset;
using kimix::ptc::PtcToolsetConfig;
using kimix::ptc::PtcRegistryClassification;
using kimix::ptc::PtcRegistryOptions;
using kimix::ptc::ToolAccessPolicy;
using kimix::qjs::CancelToken;
using kimix::qjs::HostCall;
using kimix::qjs::HostReply;
using kimix::qjs::Language;
using kimix::qjs::Limits;
using kimix::qjs::RunMode;
using kimix::qjs::RunSpec;
using kimix::qjs::Status;
using kimix::qjs::ToolSpec;
using kimix::qjs::TsCheckRequest;
using kimix::qjs::TsCheckResult;
using kimix::qjs::TsDiagnostic;
using kimix::qjs::TsStaticChecker;
using kimix::qjs::Value;

/* ---- helpers ------------------------------------------------------------ */

bool contains(kimix::string_view hay, kimix::string_view needle) {
    return hay.find(needle) != kimix::string_view::npos;
}

kimix::string_view sv(const kimix::string &s) {
    return kimix::string_view(s.data(), s.size());
}

kimix::string kstr(std::string_view s) {
    return kimix::string(s.data(), s.size());
}

int64_t now_i64() { return static_cast<int64_t>(kimix::Clock::now_ms()); }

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

ToolSpec make_spec(std::string_view name, std::string_view params_schema = "{\"type\":\"object\"}",
                   std::string_view result_schema = "", std::string_view description = "") {
    ToolSpec s;
    s.name.assign(name.data(), name.size());
    s.params_schema.assign(params_schema.data(), params_schema.size());
    s.result_schema.assign(result_schema.data(), result_schema.size());
    s.description.assign(description.data(), description.size());
    return s;
}

PtcToolEntry make_entry(const ToolSpec &spec,
                        kimix::function<HostReply(const HostCall &, const CancelToken &)> handler,
                        bool read_only = true, bool requires_approval = false) {
    PtcToolEntry e;
    e.spec = spec;
    e.read_only = read_only;
    e.requires_approval = requires_approval;
    e.handler = std::move(handler);
    return e;
}

HostCall make_call(uint64_t id, kimix::string_view name, kimix::string_view args) {
    HostCall c;
    c.id = id;
    c.ordinal = id;
    c.name = name;
    c.args_json = args;
    return c;
}

HostReply ok_reply(const HostCall &call, kimix::string_view json) {
    HostReply r;
    r.id = call.id;
    r.ok = true;
    r.json.assign(json.data(), json.size());
    return r;
}

HostReply error_reply(const HostCall &call, kimix::string_view code,
                      kimix::string_view message) {
    HostReply r;
    r.id = call.id;
    r.ok = false;
    r.error_code.assign(code.data(), code.size());
    r.error_message.assign(message.data(), message.size());
    return r;
}

yyjson_doc *parse_test_json(kimix::string_view text) {
    return yyjson_read(text.data(), text.size(), 0);
}

/* ---- fake checker ------------------------------------------------------- */

class RecordingChecker final : public TsStaticChecker {
public:
    TsCheckResult result;
    int calls = 0;
    kimix::string seen_source;
    kimix::string seen_chunk;
    kimix::string seen_tools;
    RunMode seen_mode = RunMode::function_body;

    TsCheckResult check(const TsCheckRequest &req) override {
        ++calls;
        seen_source.assign(req.source.data() != nullptr ? req.source.data() : "",
                           req.source.size());
        seen_chunk.assign(req.chunk_name.data() != nullptr ? req.chunk_name.data() : "",
                          req.chunk_name.size());
        seen_tools.assign(
            req.tools_declaration.data() != nullptr ? req.tools_declaration.data() : "",
            req.tools_declaration.size());
        seen_mode = req.mode;
        return result;
    }
};

/* ---- registry tool subclasses ------------------------------------------- */

std::atomic<int> g_text_tool_calls{0};

class PtcTextTool final : public kimix::builtin_tools::Tool {
public:
    explicit PtcTextTool(kimix::builtin_tools::Session *session) : Tool(session) {}
    bool valid() const override { return true; }
    void operator()(const kimix::builtin_tools::ToolParams *, kimix::string &display_str) override {
        g_text_tool_calls.fetch_add(1);
        display_str.assign("ptc_text");
        _result.assign("plain text output");
    }
    void result_json(kimix::vector<char> &out) const override {
        out.assign(_result.data(), _result.data() + _result.size());
    }

private:
    kimix::string _result;
};

class PtcJsonTool final : public kimix::builtin_tools::Tool {
public:
    explicit PtcJsonTool(kimix::builtin_tools::Session *session) : Tool(session) {}
    bool valid() const override { return true; }
    void operator()(const kimix::builtin_tools::ToolParams *, kimix::string &display_str) override {
        display_str.assign("ptc_json");
        _result.assign("{\"status\":\"ok\",\"message\":\"done\",\"value\":42}");
    }
    void result_json(kimix::vector<char> &out) const override {
        out.assign(_result.data(), _result.data() + _result.size());
    }

private:
    kimix::string _result;
};

class PtcErrorTool final : public kimix::builtin_tools::Tool {
public:
    explicit PtcErrorTool(kimix::builtin_tools::Session *session) : Tool(session) {}
    bool valid() const override { return true; }
    void operator()(const kimix::builtin_tools::ToolParams *, kimix::string &display_str) override {
        display_str.assign("ptc_error");
        _result.assign("{\"status\":\"error\",\"message\":\"boom failed\"}");
    }
    void result_json(kimix::vector<char> &out) const override {
        out.assign(_result.data(), _result.data() + _result.size());
    }

private:
    kimix::string _result;
};

class PtcBlockedTool final : public kimix::builtin_tools::Tool {
public:
    explicit PtcBlockedTool(kimix::builtin_tools::Session *session) : Tool(session) {}
    bool valid() const override { return true; }
    void operator()(const kimix::builtin_tools::ToolParams *, kimix::string &display_str) override {
        display_str.assign("ptc_blocked");
        _result.assign("{\"status\":\"blocked\",\"brief\":\"no\",\"message\":\"blocked by policy\"}");
    }
    void result_json(kimix::vector<char> &out) const override {
        out.assign(_result.data(), _result.data() + _result.size());
    }

private:
    kimix::string _result;
};

class PtcSessionEchoTool final : public kimix::builtin_tools::Tool {
public:
    explicit PtcSessionEchoTool(kimix::builtin_tools::Session *session) : Tool(session) {}
    bool valid() const override { return true; }
    void operator()(const kimix::builtin_tools::ToolParams *, kimix::string &display_str) override {
        display_str.assign("ptc_session");
        if (session() != nullptr) {
            _result = session()->work_dir;
        } else {
            _result.assign("(no session)");
        }
    }
    void result_json(kimix::vector<char> &out) const override {
        out.assign(_result.data(), _result.data() + _result.size());
    }

private:
    kimix::string _result;
};

template <class T>
void register_ptc_test_tool(const char *name, const char *description, const char *schema) {
    kimix::builtin_tools::ToolMeta meta;
    meta.name.assign(name);
    meta.description.assign(description);
    meta.parameters_json.assign(schema);
    meta.factory = [](kimix::builtin_tools::Session *session)
        -> kimix::unique_ptr<kimix::builtin_tools::Tool> {
        return kimix::unique_ptr<kimix::builtin_tools::Tool>(new T(session));
    };
    kimix::builtin_tools::ToolRegistry::instance().register_tool(std::move(meta));
}

void register_all_ptc_test_tools() {
    const char *schema = R"({"type":"object"})";
    register_ptc_test_tool<PtcTextTool>("ptc_test_text", "Text output tool", schema);
    register_ptc_test_tool<PtcJsonTool>("ptc_test_json", "JSON output tool", schema);
    register_ptc_test_tool<PtcErrorTool>("ptc_test_error", "Error payload tool", schema);
    register_ptc_test_tool<PtcBlockedTool>("ptc_test_blocked", "Blocked payload tool", schema);
    register_ptc_test_tool<PtcSessionEchoTool>("ptc_test_session", "Session echo tool", schema);
}

void unregister_all_ptc_test_tools() {
    auto &registry = kimix::builtin_tools::ToolRegistry::instance();
    (void)registry.unregister_tool("ptc_test_text");
    (void)registry.unregister_tool("ptc_test_json");
    (void)registry.unregister_tool("ptc_test_error");
    (void)registry.unregister_tool("ptc_test_blocked");
    (void)registry.unregister_tool("ptc_test_session");
}

/* ---- session helpers ---------------------------------------------------- */

PtcSessionConfig make_session_config() {
    PtcSessionConfig cfg;
    cfg.supervisor.worker_executable = real_worker_exe();
    cfg.supervisor.max_workers = 2;
    cfg.supervisor.idle_pool_size = 0;
    cfg.supervisor.handshake_timeout_ms = 5000.0;
    cfg.supervisor.clean_env = true;
    cfg.limits.max_js_ms = 10000.0;
    cfg.limits.max_wall_ms = 10000.0;
    cfg.limits.cancel_grace_ms = 100.0;
    return cfg;
}

RunSpec make_run_spec(Language language, RunMode mode, kimix::string_view source,
                      kimix::string_view chunk_name) {
    RunSpec spec;
    spec.language = language;
    spec.mode = mode;
    spec.source = source;
    spec.chunk_name = chunk_name;
    return spec;
}

struct GateState {
    std::mutex mutex;
    std::condition_variable cv;
    int in_flight = 0;
    int max_in_flight = 0;
    std::atomic<int> calls{0};
};

kimix::function<HostReply(const HostCall &, const CancelToken &)> make_gate_handler(
    std::shared_ptr<GateState> gate, const std::string &tool_name, int value) {
    return [gate, tool_name, value](const HostCall &call, const CancelToken &cancel) -> HostReply {
        gate->calls.fetch_add(1);
        {
            std::unique_lock<std::mutex> lock(gate->mutex);
            ++gate->in_flight;
            if (gate->in_flight > gate->max_in_flight) {
                gate->max_in_flight = gate->in_flight;
            }
            gate->cv.notify_all();
            gate->cv.wait_for(lock, std::chrono::milliseconds(3000),
                              [&] { return gate->in_flight >= 2 || cancel.cancelled(); });
            --gate->in_flight;
        }
        if (cancel.cancelled()) {
            return error_reply(call, "CANCELLED", "cancelled");
        }
        const std::string json =
            "{\"name\":\"" + tool_name + "\",\"value\":" + std::to_string(value) + "}";
        return ok_reply(call, json);
    };
}


/* ---- optional node mock for the TscProcessChecker full stack ------------ */

std::string find_node_executable() {
    const char *path_env = std::getenv("PATH");
    if (path_env == nullptr) {
        return {};
    }
    const std::string all(path_env);
#ifdef _WIN32
    const char separator = ';';
    const char *names[] = {"node.exe", "node"};
#else
    const char separator = ':';
    const char *names[] = {"node"};
#endif
    size_t pos = 0;
    while (pos <= all.size()) {
        size_t end = pos;
        while (end < all.size() && all[end] != separator) {
            ++end;
        }
        std::string dir = all.substr(pos, end - pos);
        if (dir.size() >= 2 && dir.front() == '"' && dir.back() == '"') {
            dir = dir.substr(1, dir.size() - 2);
        }
        if (!dir.empty()) {
            for (const char *name : names) {
                std::error_code ec;
                const std::filesystem::path candidate = std::filesystem::path(dir) / name;
                if (std::filesystem::is_regular_file(candidate, ec) && !ec) {
                    return candidate.string();
                }
            }
        }
        if (end >= all.size()) {
            break;
        }
        pos = end + 1;
    }
    return {};
}

class PtcTestTempDir {
public:
    PtcTestTempDir() {
        std::error_code ec;
        const std::filesystem::path base = std::filesystem::temp_directory_path(ec);
        if (ec) {
            return;
        }
        const auto stamp = static_cast<unsigned long long>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        for (int attempt = 0; attempt < 64; ++attempt) {
            const std::string name = "kimix_test_ptc_bridge_" + std::to_string(stamp) + "_" +
                                     std::to_string(attempt);
            const std::filesystem::path candidate = base / name;
            ec.clear();
            if (std::filesystem::create_directory(candidate, ec)) {
                _path = candidate;
                _ok = true;
                return;
            }
        }
    }
    ~PtcTestTempDir() {
        if (_ok) {
            std::error_code ec;
            std::filesystem::remove_all(_path, ec);
        }
    }
    bool ok() const { return _ok; }
    const std::filesystem::path &path() const { return _path; }

private:
    std::filesystem::path _path;
    bool _ok = false;
};

bool write_std_text(const std::filesystem::path &path, std::string_view text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(out);
}

} // namespace tests_unit_ptc_test_ptc_bridge
using namespace tests_unit_ptc_test_ptc_bridge;

int main(int argc, char *argv[]) {
    boost::ut::detail::cfg::parse_arg_with_fallback(argc, const_cast<const char **>(argv));

    // =====================================================================
    // ptc_signature
    // =====================================================================

    "signature_maps_json_schema_subset"_test = [] {
        ToolSpec spec = make_spec(
            "demo",
            R"({"type":"object","properties":{)"
            R"("text":{"type":"string","description":"A label"},)"
            R"("mode":{"type":"string","enum":["fast","slow"]},)"
            R"("count":{"type":"integer"},)"
            R"("ratio":{"type":"number"},)"
            R"("flag":{"type":"boolean"},)"
            R"("nothing":{"type":"null"},)"
            R"("tags":{"type":"array","items":{"type":"string"}},)"
            R"("any_list":{"type":"array"},)"
            R"("choice":{"anyOf":[{"type":"string"},{"type":"number"}]},)"
            R"("exact":{"oneOf":[{"type":"boolean"},{"type":"null"}]},)"
            R"("nullable":{"type":["string","null"]},)"
            R"("both":{"allOf":[{"type":"object","properties":{"a":{"type":"string"}}},)"
            R"({"type":"object","properties":{"b":{"type":"number"}}}]},)"
            R"("nested":{"type":"object","properties":{"id":{"type":"integer"}},"required":["id"]})"
            R"(},"required":["text","mode"],"additionalProperties":false})",
            "", "Demo tool");
        kimix::vector<ToolSpec> tools;
        tools.push_back(spec);
        kimix::string decl;
        kimix::string err;
        expect(generate_tools_declaration(tools, decl, &err)) << err;
        expect(contains(decl, "declare const tools: {\n"));
        expect(contains(decl, "/** Demo tool */ readonly demo: (args: { "));
        expect(contains(decl, "/** A label */ text: string; "));
        expect(contains(decl, "mode: \"fast\" | \"slow\"; "));
        expect(contains(decl, "count?: number; "));
        expect(contains(decl, "ratio?: number; "));
        expect(contains(decl, "flag?: boolean; "));
        expect(contains(decl, "nothing?: null; "));
        expect(contains(decl, "tags?: Array<string>; "));
        expect(contains(decl, "any_list?: JsonValue[]; "));
        expect(contains(decl, "choice?: string | number; "));
        expect(contains(decl, "exact?: boolean | null; "));
        expect(contains(decl, "nullable?: string | null; "));
        expect(contains(decl, "both?: { a?: string; [key: string]: JsonValue; } & "
                              "{ b?: number; [key: string]: JsonValue; }; "));
        expect(contains(decl, "nested?: { id: number; [key: string]: JsonValue; }; "));
        expect(contains(decl, "/* additionalProperties: false */"));
        expect(contains(decl, ") => Promise<JsonValue>;"));
        /* Closed object: no index signature next to the closed note. */
        expect(!contains(decl, "[key: string]: JsonValue; /* additionalProperties: false */"));
    };

    "signature_nested_namespaces_sorted_deterministic"_test = [] {
        kimix::vector<ToolSpec> order_a;
        order_a.push_back(make_spec("weather.set"));
        order_a.push_back(make_spec("bash"));
        order_a.push_back(make_spec("weather.get"));
        kimix::vector<ToolSpec> order_b;
        order_b.push_back(make_spec("bash"));
        order_b.push_back(make_spec("weather.get"));
        order_b.push_back(make_spec("weather.set"));
        kimix::string decl_a;
        kimix::string decl_b;
        kimix::string err;
        expect(generate_tools_declaration(order_a, decl_a, &err)) << err;
        expect(generate_tools_declaration(order_b, decl_b, &err)) << err;
        const kimix::string expected =
            "declare const tools: {\n"
            "  readonly bash: (args: Record<string, JsonValue>) => Promise<JsonValue>;\n"
            "  readonly weather: {\n"
            "    readonly get: (args: Record<string, JsonValue>) => Promise<JsonValue>;\n"
            "    readonly set: (args: Record<string, JsonValue>) => Promise<JsonValue>;\n"
            "  };\n"
            "};\n";
        expect(decl_a == expected) << decl_a.c_str();
        expect(decl_b == expected);
        kimix::string empty_decl;
        expect(generate_tools_declaration(kimix::vector<ToolSpec>{}, empty_decl, &err)) << err;
        expect(empty_decl == "declare const tools: {};\n");
    };

    "signature_result_schema_and_property_quoting"_test = [] {
        ToolSpec spec = make_spec(
            "demo",
            R"({"type":"object","properties":{"foo-bar":{"type":"string"},"default":{"type":"string"},"ok_name":{"type":"integer"}},"required":["foo-bar","default"]})",
            R"({"type":"object","properties":{"value":{"type":"integer"}},"required":["value"],"additionalProperties":false})");
        kimix::vector<ToolSpec> tools;
        tools.push_back(spec);
        kimix::string decl;
        kimix::string err;
        expect(generate_tools_declaration(tools, decl, &err)) << err;
        expect(contains(decl, "(args: { \"foo-bar\": string; \"default\": string; "
                              "ok_name?: number; [key: string]: JsonValue; }) => "
                              "Promise<{ value: number; /* additionalProperties: false */ }>;"));
    };

    "signature_deep_invalid_strict_and_name_checks"_test = [] {
        kimix::ptc::SignatureOptions relaxed;
        kimix::ptc::SignatureOptions strict;
        strict.strict_schemas = true;

        /* Deeply nested schema: depth cap (16) degrades to JsonValue. */
        std::string deep = R"({"type":"string"})";
        for (int i = 0; i < 18; ++i) {
            deep = std::string(R"({"type":"array","items":)") + deep + "}";
        }
        ToolSpec deep_spec = make_spec("deep", deep);
        kimix::vector<ToolSpec> tools;
        tools.push_back(deep_spec);
        kimix::ptc::SignatureResult r = generate_tools_declaration(tools, relaxed);
        expect(r.ok) << r.error.c_str();
        expect(contains(r.declaration, "Array<"));
        expect(contains(r.declaration, "JsonValue"));
        kimix::ptc::SignatureResult rs = generate_tools_declaration(tools, strict);
        expect(!rs.ok);
        expect(contains(rs.error, "max_depth"));

        /* Invalid JSON schema -> Record<string, JsonValue> / strict failure. */
        tools.clear();
        tools.push_back(make_spec("bad_json", "not json"));
        r = generate_tools_declaration(tools, relaxed);
        expect(r.ok) << r.error.c_str();
        expect(contains(r.declaration, "(args: Record<string, JsonValue>)"));
        rs = generate_tools_declaration(tools, strict);
        expect(!rs.ok);
        expect(contains(rs.error, "not valid JSON"));

        /* Unknown type name -> JsonValue / strict failure. */
        tools.clear();
        tools.push_back(make_spec(
            "bad_type", R"({"type":"object","properties":{"x":{"type":"bogus"}}})"));
        r = generate_tools_declaration(tools, relaxed);
        expect(r.ok) << r.error.c_str();
        expect(contains(r.declaration, "x?: JsonValue;"));
        rs = generate_tools_declaration(tools, strict);
        expect(!rs.ok);
        expect(contains(rs.error, "unsupported schema type"));

        /* $ref is unsupported -> JsonValue / strict failure. */
        tools.clear();
        tools.push_back(make_spec("ref_tool", R"({"$ref":"#/$defs/x"})"));
        r = generate_tools_declaration(tools, relaxed);
        expect(r.ok) << r.error.c_str();
        expect(contains(r.declaration, "(args: JsonValue)"));
        rs = generate_tools_declaration(tools, strict);
        expect(!rs.ok);
        expect(contains(rs.error, "$ref"));

        /* Invalid tool name. */
        tools.clear();
        tools.push_back(make_spec("bad-name"));
        r = generate_tools_declaration(tools, relaxed);
        expect(!r.ok);
        expect(contains(r.error, "invalid tool name"));

        /* Duplicate and prefix-colliding names. */
        tools.clear();
        tools.push_back(make_spec("dup"));
        tools.push_back(make_spec("dup"));
        r = generate_tools_declaration(tools, relaxed);
        expect(!r.ok);
        expect(contains(r.error, "duplicate or colliding"));

        tools.clear();
        tools.push_back(make_spec("foo"));
        tools.push_back(make_spec("foo.bar"));
        r = generate_tools_declaration(tools, relaxed);
        expect(!r.ok);
        expect(contains(r.error, "duplicate or colliding"));
    };

    "signature_jsdoc_sanitization"_test = [] {
        ToolSpec spec = make_spec(
            "demo",
            R"({"type":"object","properties":{"text":{"type":"string","description":"Prop */ desc"}}})",
            "", "Safe */ comment\nsecond\tline");
        kimix::vector<ToolSpec> tools;
        tools.push_back(spec);
        kimix::string decl;
        kimix::string err;
        expect(generate_tools_declaration(tools, decl, &err)) << err;
        expect(contains(decl, "/** Safe * / comment second line */ readonly demo:"));
        expect(contains(decl, "/** Prop * / desc */ text?: string; "));
        expect(!contains(decl, "Safe */"));
        expect(!contains(decl, "comment\nsecond"));
        expect(!contains(decl, "Prop */"));
    };

    "prompt_contract_embeds_declaration_and_rules"_test = [] {
        kimix::vector<ToolSpec> tools;
        tools.push_back(make_spec("weather.get", R"({"type":"object"})"));
        kimix::string decl;
        kimix::string err;
        expect(generate_tools_declaration(tools, decl, &err)) << err;
        const kimix::string contract =
            kimix::ptc::ptc_prompt_contract(kimix::string_view(decl.data(), decl.size()));
        expect(contains(contract, sv(decl)));
        expect(contains(contract, "function body"));
        expect(contains(contract, "top-level `return`"));
        expect(contains(contract, "statically type-checked"));
        expect(contains(contract, "TYPECHECK"));
        expect(contains(contract, "erasable syntax only"));
        expect(contains(contract, "`enum`"));
        expect(contains(contract, "`namespace`"));
        expect(contains(contract, "decorators"));
        expect(contains(contract, "parameter properties"));
        expect(contains(contract, "angle-bracket"));
        expect(contains(contract, "`import`"));
        expect(contains(contract, "`export`"));
        expect(contains(contract, "`await`"));
        expect(contains(contract, "Promise.all"));
        expect(contains(contract, "`process`"));
        expect(contains(contract, "`fetch`"));
        expect(contains(contract, "`setTimeout`"));
        expect(contains(contract, "`eval`"));
        expect(contains(contract, "`Function`"));
        expect(contains(contract, "decimal strings"));
        expect(contains(contract, "ToolError"));
        const kimix::string empty_contract = kimix::ptc::ptc_prompt_contract("");
        expect(contains(empty_contract, "Rules:"));
    };

    // =====================================================================
    // ptc_tool_bridge
    // =====================================================================

    "bridge_policy_read_only_and_allow_mutating"_test = [] {
        int calls = 0;
        PtcToolEntry mutating = make_entry(
            make_spec("write_file"),
            [&calls](const HostCall &call, const CancelToken &) -> HostReply {
                ++calls;
                return ok_reply(call, "{\"ok\":true}");
            },
            /*read_only=*/false);
        kimix::string err;
        PtcToolset read_only;
        expect(!read_only.add_tool(mutating, &err));
        expect(contains(err, "read-only"));
        expect(read_only.empty());
        expect(read_only.tools_declaration() == "declare const tools: {};\n");

        PtcToolsetConfig cfg;
        cfg.access_policy = ToolAccessPolicy::allow_mutating;
        PtcToolset allow_mutating(cfg);
        expect(allow_mutating.add_tool(mutating, &err)) << err.c_str();
        expect(allow_mutating.size() == 1u);
        expect(allow_mutating.contains("write_file"));
        expect(contains(allow_mutating.tools_declaration(), "readonly write_file:"));
        const CancelToken cancel;
        const HostCall call = make_call(3, "write_file", "{}");
        const HostReply reply = allow_mutating.dispatch(call, cancel);
        expect(reply.ok);
        expect(calls == 1);
    };

    "bridge_approval_exclude_and_reject_at_call"_test = [] {
        int calls = 0;
        PtcToolEntry gated = make_entry(
            make_spec("danger"),
            [&calls](const HostCall &call, const CancelToken &) -> HostReply {
                ++calls;
                return ok_reply(call, "{\"ok\":true}");
            },
            /*read_only=*/true, /*requires_approval=*/true);
        kimix::string err;

        PtcToolset excluded;
        expect(!excluded.add_tool(gated, &err));
        expect(contains(err, "approval"));
        expect(excluded.empty());
        expect(excluded.tools_declaration() == "declare const tools: {};\n");
        const CancelToken cancel;
        const HostCall call = make_call(7, "danger", "{}");
        expect(excluded.dispatch(call, cancel).error_code == "UNKNOWN_TOOL");

        PtcToolsetConfig cfg;
        cfg.approval_mode = ApprovalMode::reject_at_call;
        PtcToolset exposed(cfg);
        expect(exposed.add_tool(gated, &err)) << err.c_str();
        expect(exposed.size() == 1u);
        expect(contains(exposed.tools_declaration(), "readonly danger:"));
        const HostReply reply = exposed.dispatch(call, cancel);
        expect(!reply.ok);
        expect(reply.id == 7u);
        expect(reply.error_code == "APPROVAL_REQUIRED");
        expect(contains(reply.error_message, "danger"));
        expect(calls == 0);
    };

    "bridge_rejects_invalid_duplicate_prefix_and_bad_schema"_test = [] {
        const CancelToken cancel;
        (void)cancel;
        kimix::string err;
        auto trivial = [](const HostCall &call, const CancelToken &) -> HostReply {
            return ok_reply(call, "{\"ok\":true}");
        };
        PtcToolset ts;
        expect(!ts.add_tool(make_entry(make_spec("bad-name"), trivial), &err));
        expect(contains(err, "invalid tool name"));
        expect(!ts.add_tool(make_entry(make_spec("__proto__.x"), trivial), &err));
        expect(contains(err, "invalid tool name"));
        expect(!ts.add_tool(make_entry(make_spec(""), trivial), &err));
        expect(contains(err, "invalid tool name"));

        PtcToolEntry no_handler;
        no_handler.spec = make_spec("no_handler");
        expect(!ts.add_tool(no_handler, &err));
        expect(contains(err, "no handler"));

        expect(!ts.add_tool(make_entry(make_spec("bad_schema", "{not json"), trivial), &err));
        expect(contains(err, "parameters schema is invalid"));
        expect(!ts.add_tool(make_entry(make_spec("bad_schema2", R"({"type":"nope"})"), trivial),
                            &err));
        expect(contains(err, "parameters schema is invalid"));

        expect(ts.add_tool(make_entry(make_spec("foo"), trivial), &err)) << err.c_str();
        expect(!ts.add_tool(make_entry(make_spec("foo"), trivial), &err));
        expect(contains(err, "duplicate"));
        expect(!ts.add_tool(make_entry(make_spec("foo.bar"), trivial), &err));
        expect(contains(err, "collides"));
        expect(!ts.add_tool(make_entry(make_spec("foo.baz"), trivial), &err));
        expect(contains(err, "collides"));
        expect(ts.size() == 1u);
    };

    "bridge_argument_schema_validation_before_handler"_test = [] {
        const char *schema =
            R"({"type":"object","properties":{)"
            R"("name":{"type":"string"},)"
            R"("count":{"type":"integer"},)"
            R"("mode":{"type":"string","enum":["a","b"]},)"
            R"("items":{"type":"array","items":{"type":"number"}},)"
            R"("nested":{"type":"object","properties":{"flag":{"type":"boolean"}},"required":["flag"]})"
            R"(},"required":["name"],"additionalProperties":false})";
        std::atomic<int> calls{0};
        PtcToolset ts;
        kimix::string err;
        expect(ts.add_tool(make_entry(
            make_spec("strict_tool", schema),
            [&calls](const HostCall &call, const CancelToken &) -> HostReply {
                calls.fetch_add(1);
                return ok_reply(call, "{\"status\":\"ok\"}");
            }))) << err.c_str();
        expect(ts.add_tool(make_entry(
            make_spec("open_tool", R"({"type":"object","properties":{"a":{"type":"string"}}})"),
            [&calls](const HostCall &call, const CancelToken &) -> HostReply {
                calls.fetch_add(1);
                return ok_reply(call, "{\"status\":\"ok\"}");
            }))) << err.c_str();

        const CancelToken cancel;
        const auto dispatch_args = [&ts, &cancel](uint64_t id, kimix::string_view name,
                                                  kimix::string_view args) -> HostReply {
            return ts.dispatch(make_call(id, name, args), cancel);
        };

        auto check_invalid = [&](kimix::string_view args, kimix::string_view expect_part) {
            const HostReply reply = dispatch_args(11, "strict_tool", args);
            expect(!reply.ok) << args;
            expect(reply.id == 11u);
            expect(reply.error_code == "INVALID_ARGS") << reply.error_code.c_str();
            expect(contains(reply.error_message, expect_part)) << reply.error_message.c_str();
            expect(calls.load() == 0);
        };
        check_invalid("{}", "args.name");
        check_invalid(R"({"name":"x","count":"two"})", "args.count");
        check_invalid(R"({"name":"x","count":1.5})", "args.count");
        check_invalid(R"({"name":"x","extra":1})", "additional property");
        check_invalid(R"({"name":"x","mode":"c"})", "enum");
        check_invalid(R"({"name":"x","items":[1,"bad"]})", "args.items[1]");
        check_invalid(R"({"name":"x","nested":{}})", "args.nested.flag");
        check_invalid("{oops", "not valid JSON");
        check_invalid("[1,2]", "JSON object");
        check_invalid("", "JSON object");
        check_invalid(R"({"name":"x","other":1})", "args.other");

        /* Valid call invokes the handler and canonicalizes the result. */
        HostReply ok = dispatch_args(12, "strict_tool",
                                     R"({"name":"x","count":2,"mode":"a","items":[1,2],"nested":{"flag":true}})");
        expect(ok.ok) << ok.error_message.c_str();
        expect(ok.id == 12u);
        expect(ok.json == "{\"status\":\"ok\"}");
        expect(calls.load() == 1);

        /* Open object accepts an undeclared property when additionalProperties is absent. */
        ok = dispatch_args(13, "open_tool", R"({"a":"x","extra":1})");
        expect(ok.ok) << ok.error_message.c_str();
        expect(calls.load() == 2);

        /* Cancelled token never reaches the handler. */
        CancelToken cancelled;
        cancelled.cancel();
        const HostReply cancelled_reply =
            ts.dispatch(make_call(14, "strict_tool", R"({"name":"x"})"), cancelled);
        expect(!cancelled_reply.ok);
        expect(cancelled_reply.error_code == "CANCELLED");
        expect(calls.load() == 2);

        /* Unknown tool is rejected without invoking anything. */
        const HostReply unknown = dispatch_args(15, "missing_tool", "{}");
        expect(!unknown.ok);
        expect(unknown.id == 15u);
        expect(unknown.error_code == "UNKNOWN_TOOL");
        expect(contains(unknown.error_message, "missing_tool"));
    };

    "bridge_result_normalization_and_error_sanitization"_test = [] {
        PtcToolsetConfig cfg;
        cfg.max_args_bytes = 128;
        cfg.max_result_bytes = 128;
        PtcToolset ts(cfg);
        kimix::string err;

        auto add = [&ts, &err](const char *name, kimix::function<HostReply(const HostCall &, const CancelToken &)> h) {
            expect(ts.add_tool(make_entry(make_spec(name), std::move(h)), &err)) << err.c_str();
        };
        add("text_tool", [](const HostCall &call, const CancelToken &) -> HostReply {
            return ok_reply(call, "plain text output");
        });
        add("empty_result", [](const HostCall &call, const CancelToken &) -> HostReply {
            return ok_reply(call, "");
        });
        add("json_tool", [](const HostCall &call, const CancelToken &) -> HostReply {
            return ok_reply(call, "{ \"b\": 2, \"a\": 1 }");
        });
        add("error_tool", [](const HostCall &call, const CancelToken &) -> HostReply {
            kimix::string message("a");
            message.push_back('\0');
            message += "b";
            HostReply r;
            r.id = 999; /* overwritten by dispatch */
            r.ok = false;
            r.error_code.assign("bad code!");
            r.error_message = message;
            return r;
        });
        add("empty_error", [](const HostCall &call, const CancelToken &) -> HostReply {
            HostReply r;
            r.id = call.id;
            r.ok = false;
            return r;
        });
        add("huge_result", [](const HostCall &call, const CancelToken &) -> HostReply {
            std::string big = "{\"data\":\"";
            big.append(200, 'x');
            big += "\"}";
            return ok_reply(call, big);
        });
        add("invalid_utf8", [](const HostCall &call, const CancelToken &) -> HostReply {
            HostReply r;
            r.id = call.id;
            r.ok = true;
            r.json.assign("\xFF\xFE", 2);
            return r;
        });
        add("deep_json", [](const HostCall &call, const CancelToken &) -> HostReply {
            std::string deep(40, '[');
            deep.append(40, ']');
            return ok_reply(call, deep);
        });

        const CancelToken cancel;
        HostReply r = ts.dispatch(make_call(5, "text_tool", "{}"), cancel);
        expect(r.ok) << r.error_message.c_str();
        expect(r.id == 5u);
        expect(r.json == "{\"text\":\"plain text output\"}");

        r = ts.dispatch(make_call(6, "empty_result", "{}"), cancel);
        expect(r.ok);
        expect(r.json == "{\"text\":\"\"}");

        r = ts.dispatch(make_call(7, "json_tool", "{}"), cancel);
        expect(r.ok);
        expect(r.json == "{\"a\":1,\"b\":2}");

        r = ts.dispatch(make_call(8, "error_tool", "{}"), cancel);
        expect(!r.ok);
        expect(r.id == 8u);
        expect(r.error_code == "BAD_CODE_");
        expect(r.error_message == "a b");

        r = ts.dispatch(make_call(9, "empty_error", "{}"), cancel);
        expect(!r.ok);
        expect(r.error_code == "TOOL_ERROR");
        expect(r.error_message == "tool call failed");

        r = ts.dispatch(make_call(10, "huge_result", "{}"), cancel);
        expect(!r.ok);
        expect(r.error_code == "INVALID_RESULT");
        expect(contains(r.error_message, "max_result_bytes"));

        r = ts.dispatch(make_call(11, "invalid_utf8", "{}"), cancel);
        expect(!r.ok);
        expect(r.error_code == "INVALID_RESULT");
        expect(contains(r.error_message, "UTF-8"));

        r = ts.dispatch(make_call(12, "deep_json", "{}"), cancel);
        expect(!r.ok);
        expect(r.error_code == "INVALID_RESULT");
        expect(contains(r.error_message, "JSON limits"));

        /* max_args_bytes is enforced before validation / handler invocation. */
        kimix::string long_args = "{\"pad\":\"";
        long_args.append(200, 'x');
        long_args += "\"}";
        r = ts.dispatch(make_call(13, "json_tool", sv(long_args)), cancel);
        expect(!r.ok);
        expect(r.error_code == "INVALID_ARGS");
        expect(contains(r.error_message, "max_args_bytes"));
    };

    "bridge_registry_adapter_allowlist_and_policy"_test = [] {
        register_all_ptc_test_tools();
        g_text_tool_calls.store(0);
        auto &registry = kimix::builtin_tools::ToolRegistry::instance();

        kimix::vector<kimix::string> all;
        all.push_back("ptc_test_text");
        all.push_back("ptc_test_json");
        all.push_back("ptc_test_error");
        all.push_back("ptc_test_blocked");

        /* Default policy (read_only_only) skips unclassified tools silently. */
        {
            PtcToolset ts;
            kimix::string err;
            expect(ts.add_from_registry(registry, all, nullptr, &err)) << err.c_str();
            expect(ts.size() == 0u);
            expect(ts.tools_declaration() == "declare const tools: {};\n");
        }

        /* allow_mutating adds every allowlisted tool, sorted by name. */
        {
            PtcToolsetConfig cfg;
            cfg.access_policy = ToolAccessPolicy::allow_mutating;
            PtcToolset ts(cfg);
            kimix::string err;
            expect(ts.add_from_registry(registry, all, nullptr, &err)) << err.c_str();
            expect(ts.size() == 4u);
            expect(ts.specs()[0].name == "ptc_test_blocked");
            expect(ts.specs()[1].name == "ptc_test_error");
            expect(ts.specs()[2].name == "ptc_test_json");
            expect(ts.specs()[3].name == "ptc_test_text");
            const kimix::string expected_decl =
                kimix::ptc::generate_tools_declaration(ts.specs()).declaration;
            expect(ts.tools_declaration() == expected_decl);
            expect(contains(ts.tools_declaration(), "ptc_test_text"));
            expect(contains(ts.tools_declaration(), "ptc_test_json"));

            const CancelToken cancel;
            HostReply r = ts.dispatch(make_call(1, "ptc_test_text", "{}"), cancel);
            expect(r.ok) << r.error_message.c_str();
            expect(r.json == "{\"text\":\"plain text output\"}");
            expect(g_text_tool_calls.load() == 1);

            r = ts.dispatch(make_call(2, "ptc_test_json", "{}"), cancel);
            expect(r.ok) << r.error_message.c_str();
            expect(r.json == "{\"message\":\"done\",\"status\":\"ok\",\"value\":42}");

            r = ts.dispatch(make_call(3, "ptc_test_error", "{}"), cancel);
            expect(!r.ok);
            expect(r.error_code == "TOOL_ERROR");
            expect(r.error_message == "boom failed");

            r = ts.dispatch(make_call(4, "ptc_test_blocked", "{}"), cancel);
            expect(!r.ok);
            expect(r.error_code == "BLOCKED");
            expect(r.error_message == "blocked by policy");
        }

        /* Allowlist filters: a tool outside the list is invisible and UNKNOWN_TOOL. */
        {
            PtcToolsetConfig cfg;
            cfg.access_policy = ToolAccessPolicy::allow_mutating;
            PtcToolset ts(cfg);
            kimix::vector<kimix::string> only_text;
            only_text.push_back("ptc_test_text");
            kimix::string err;
            expect(ts.add_from_registry(registry, only_text, nullptr, &err)) << err.c_str();
            expect(ts.size() == 1u);
            expect(ts.find_spec("ptc_test_json") == nullptr);
            expect(contains(ts.tools_declaration(), "ptc_test_text"));
            expect(!contains(ts.tools_declaration(), "ptc_test_json"));
            const CancelToken cancel;
            const HostReply r = ts.dispatch(make_call(5, "ptc_test_json", "{}"), cancel);
            expect(!r.ok);
            expect(r.error_code == "UNKNOWN_TOOL");
        }

        /* Unknown allowlist name fails closed and rolls back. */
        {
            PtcToolsetConfig cfg;
            cfg.access_policy = ToolAccessPolicy::allow_mutating;
            PtcToolset ts(cfg);
            kimix::vector<kimix::string> list;
            list.push_back("ptc_test_text");
            list.push_back("no_such_tool");
            kimix::string err;
            expect(!ts.add_from_registry(registry, list, nullptr, &err));
            expect(contains(err, "unknown tool"));
            expect(contains(err, "no_such_tool"));
            expect(ts.size() == 0u);
            expect(ts.tools_declaration() == "declare const tools: {};\n");
        }

        /* Custom classifier: mark ptc_test_text read-only; read_only_only exposes it only. */
        {
            PtcRegistryOptions options;
            options.access_policy = ToolAccessPolicy::read_only_only;
            options.approval_mode = ApprovalMode::exclude;
            options.classifier = [](const kimix::builtin_tools::ToolMeta &meta,
                                    PtcRegistryClassification &out) {
                out.name = meta.name;
                out.read_only = (meta.name == "ptc_test_text");
                out.requires_approval = false;
            };
            PtcToolset ts;
            kimix::string err;
            expect(ts.add_from_registry(registry, all, nullptr, options, &err)) << err.c_str();
            expect(ts.size() == 1u);
            expect(ts.contains("ptc_test_text"));
        }

        /* Approval exclude skips; reject_at_call exposes and rejects without invoking. */
        {
            PtcRegistryOptions options;
            options.access_policy = ToolAccessPolicy::read_only_only;
            options.approval_mode = ApprovalMode::exclude;
            options.classifier = [](const kimix::builtin_tools::ToolMeta &meta,
                                    PtcRegistryClassification &out) {
                out.name = meta.name;
                out.read_only = true;
                out.requires_approval = (meta.name == "ptc_test_text");
            };
            PtcToolset ts;
            kimix::vector<kimix::string> only_text;
            only_text.push_back("ptc_test_text");
            kimix::string err;
            expect(ts.add_from_registry(registry, only_text, nullptr, options, &err))
                << err.c_str();
            expect(ts.size() == 0u);

            options.approval_mode = ApprovalMode::reject_at_call;
            PtcToolset exposed;
            expect(exposed.add_from_registry(registry, only_text, nullptr, options, &err))
                << err.c_str();
            expect(exposed.size() == 1u);
            expect(contains(exposed.tools_declaration(), "ptc_test_text"));
            const int before = g_text_tool_calls.load();
            const CancelToken cancel;
            const HostReply r = exposed.dispatch(make_call(6, "ptc_test_text", "{}"), cancel);
            expect(!r.ok);
            expect(r.error_code == "APPROVAL_REQUIRED");
            expect(g_text_tool_calls.load() == before);
        }

        /* Session pointer is copied to the tool instance. */
        {
            PtcRegistryOptions options;
            options.access_policy = ToolAccessPolicy::allow_mutating;
            PtcToolset ts;
            kimix::builtin_tools::Session session;
            session.work_dir.assign("ptc-session-dir");
            kimix::vector<kimix::string> list;
            list.push_back("ptc_test_session");
            kimix::string err;
            expect(ts.add_from_registry(registry, list, &session, options, &err)) << err.c_str();
            expect(ts.size() == 1u);
            const CancelToken cancel;
            const HostReply r = ts.dispatch(make_call(7, "ptc_test_session", "{}"), cancel);
            expect(r.ok) << r.error_message.c_str();
            expect(r.json == "{\"text\":\"ptc-session-dir\"}") << r.json.c_str();
        }

        unregister_all_ptc_test_tools();
    };

    "bridge_registry_classifier_dotted_name_and_rollback"_test = [] {
        register_all_ptc_test_tools();
        auto &registry = kimix::builtin_tools::ToolRegistry::instance();

        PtcRegistryOptions options;
        options.access_policy = ToolAccessPolicy::allow_mutating;
        options.classifier = [](const kimix::builtin_tools::ToolMeta &meta,
                                PtcRegistryClassification &out) {
            out.name = (meta.name == "ptc_test_text") ? kimix::string("ptc.text") : meta.name;
            out.read_only = true;
            out.requires_approval = false;
        };
        PtcToolset ts;
        kimix::vector<kimix::string> list;
        list.push_back("ptc_test_text");
        kimix::string err;
        expect(ts.add_from_registry(registry, list, nullptr, options, &err)) << err.c_str();
        expect(ts.size() == 1u);
        expect(ts.specs()[0].name == "ptc.text");
        expect(contains(ts.tools_declaration(), "readonly ptc: {"));
        expect(contains(ts.tools_declaration(), "readonly text:"));
        const CancelToken cancel;
        HostReply r = ts.dispatch(make_call(1, "ptc.text", "{}"), cancel);
        expect(r.ok) << r.error_message.c_str();
        expect(r.json == "{\"text\":\"plain text output\"}");
        r = ts.dispatch(make_call(2, "ptc_test_text", "{}"), cancel);
        expect(!r.ok);
        expect(r.error_code == "UNKNOWN_TOOL");

        /* Rollback keeps the toolset unchanged when a later entry fails. */
        PtcToolset failing;
        kimix::vector<kimix::string> bad_list;
        bad_list.push_back("ptc_test_text");
        bad_list.push_back("missing_xyz");
        expect(!failing.add_from_registry(registry, bad_list, nullptr, options, &err));
        expect(contains(err, "missing_xyz"));
        expect(failing.size() == 0u);
        expect(failing.tools_declaration() == "declare const tools: {};\n");

        unregister_all_ptc_test_tools();
    };

    "bridge_classify_errors"_test = [] {
        expect(kimix::string_view(kimix::ptc::ptc_status_code(Status::ok)) == "OK");
        expect(kimix::string_view(kimix::ptc::ptc_status_code(Status::syntax)) == "SYNTAX");
        expect(kimix::string_view(kimix::ptc::ptc_status_code(Status::typecheck)) == "TYPECHECK");
        expect(kimix::string_view(kimix::ptc::ptc_status_code(Status::runtime)) == "RUNTIME");
        expect(kimix::string_view(kimix::ptc::ptc_status_code(Status::memory)) == "MEMORY");
        expect(kimix::string_view(kimix::ptc::ptc_status_code(Status::timeout)) == "TIMEOUT");
        expect(kimix::string_view(kimix::ptc::ptc_status_code(Status::cancelled)) == "CANCELLED");
        expect(kimix::string_view(kimix::ptc::ptc_status_code(Status::limit)) == "LIMIT");
        expect(kimix::string_view(kimix::ptc::ptc_status_code(Status::worker)) == "WORKER");
        expect(kimix::string_view(kimix::ptc::ptc_status_code(Status::internal)) == "INTERNAL");

        using kimix::builtin_tools::tool_status;
        expect(kimix::ptc::classify_ptc_error(Status::ok).status == tool_status::ok);
        expect(kimix::ptc::classify_ptc_error(Status::syntax).status == tool_status::invalid_input);
        expect(kimix::ptc::classify_ptc_error(Status::typecheck).status ==
               tool_status::invalid_input);
        expect(kimix::ptc::classify_ptc_error(Status::runtime).status == tool_status::invalid_input);
        expect(kimix::ptc::classify_ptc_error(Status::memory).status == tool_status::too_large);
        expect(kimix::ptc::classify_ptc_error(Status::timeout).status == tool_status::too_large);
        expect(kimix::ptc::classify_ptc_error(Status::limit).status == tool_status::too_large);
        expect(kimix::ptc::classify_ptc_error(Status::cancelled).status == tool_status::blocked);
        expect(kimix::ptc::classify_ptc_error(Status::worker).status ==
               tool_status::external_library);
        expect(kimix::ptc::classify_ptc_error(Status::internal).status ==
               tool_status::external_library);
        expect(kimix::string_view(kimix::ptc::classify_ptc_error(Status::typecheck).code) ==
               "TYPECHECK");
    };

    // =====================================================================
    // PtcSession end-to-end (real kimix_qjs_worker)
    // =====================================================================

    "session_js_promise_all_end_to_end"_test = [] {
        auto gate = std::make_shared<GateState>();
        PtcSessionConfig cfg = make_session_config();
        RecordingChecker checker;
        checker.result.ok = true;
        cfg.checker = &checker;
        PtcSession session(cfg);
        kimix::string err;
        expect(session.toolset().add_tool(make_entry(make_spec("t.one"),
                                                     make_gate_handler(gate, "one", 1)),
                                          &err))
            << err.c_str();
        expect(session.toolset().add_tool(make_entry(make_spec("t.two"),
                                                     make_gate_handler(gate, "two", 2)),
                                          &err))
            << err.c_str();

        const kimix::string source =
            "const results = await Promise.all([tools.t.one({ k: 1 }), tools.t.two({ k: 2 })]);\n"
            "return { total: results[0].value + results[1].value, "
            "names: [results[0].name, results[1].name], count: results.length };\n";
        const RunSpec spec =
            make_run_spec(Language::javascript, RunMode::function_body, sv(source), "script.js");
        const PtcResult res = session.run(spec);
        expect(res.ok()) << res.run.message.c_str();
        expect(res.status() == Status::ok);
        expect(res.run.value.kind == Value::Kind::json);
        expect(res.run.value.s ==
               "{\"count\":2,\"names\":[\"one\",\"two\"],\"total\":3}") << res.run.value.s.c_str();
        expect(res.run.stats.host_calls == 2u);
        expect(gate->calls.load() == 2);
        expect(gate->max_in_flight >= 2);
        expect(checker.calls == 0);
        expect(!res.typechecked);
        expect(res.typecheck_ms == 0.0);
        expect(res.typecheck_diagnostics == 0u);
        expect(res.strip_ms == 0.0);
        expect(session.supervisor().total_workers_spawned() == 1u);
        expect(session.supervisor().active_workers() == 0u);
    };

    "session_ts_pipeline_with_fake_checker"_test = [] {
        auto gate = std::make_shared<GateState>();
        PtcSessionConfig cfg = make_session_config();
        RecordingChecker checker;
        checker.result.ok = true;
        cfg.checker = &checker;
        PtcSession session(cfg);
        kimix::string err;
        expect(session.toolset().add_tool(make_entry(make_spec("t.one"),
                                                     make_gate_handler(gate, "one", 1)),
                                          &err))
            << err.c_str();
        expect(session.toolset().add_tool(make_entry(make_spec("t.two"),
                                                     make_gate_handler(gate, "two", 2)),
                                          &err))
            << err.c_str();

        const kimix::string source =
            "const a: number = (await tools.t.one({ k: 1 })).value;\n"
            "const b: number = (await tools.t.two({ k: 2 })).value;\n"
            "const total: number = a + b;\n"
            "return { total: total, names: [\"one\", \"two\"], count: 2 };\n";
        const RunSpec spec =
            make_run_spec(Language::typescript, RunMode::function_body, sv(source), "script.ts");
        const PtcResult res = session.run(spec);
        expect(res.ok()) << res.run.message.c_str();
        expect(res.status() == Status::ok);
        expect(res.run.value.kind == Value::Kind::json);
        expect(res.run.value.s == "{\"count\":2,\"names\":[\"one\",\"two\"],\"total\":3}")
            << res.run.value.s.c_str();
        expect(checker.calls == 1);
        expect(checker.seen_tools == session.toolset().tools_declaration());
        expect(checker.seen_chunk == "script.ts");
        expect(checker.seen_source == source);
        expect(checker.seen_mode == RunMode::function_body);
        expect(res.typechecked);
        expect(res.typecheck_ms >= 0.0);
        expect(res.typecheck_diagnostics == 0u);
        expect(res.strip_ms >= 0.0);
        expect(session.supervisor().total_workers_spawned() == 1u);
        expect(session.supervisor().active_workers() == 0u);
        /* Prompt contract embeds the exact same declaration string. */
        expect(contains(session.prompt_contract(), sv(checker.seen_tools)));
        expect(contains(session.prompt_contract(), sv(session.toolset().tools_declaration())));
    };

    "session_ts_type_error_blocks_worker"_test = [] {
        auto gate = std::make_shared<GateState>();
        PtcSessionConfig cfg = make_session_config();
        RecordingChecker checker;
        checker.result.ok = false;
        checker.result.checker_available = true;
        TsDiagnostic diag;
        diag.file.assign("script.ts");
        diag.line = 2;
        diag.column = 5;
        diag.code.assign("TS2322");
        diag.message.assign("Type 'string' is not assignable to type 'number'.");
        diag.is_error = true;
        checker.result.diagnostics.push_back(diag);
        cfg.checker = &checker;
        PtcSession session(cfg);
        kimix::string err;
        expect(session.toolset().add_tool(make_entry(make_spec("t.one"),
                                                     make_gate_handler(gate, "one", 1)),
                                          &err))
            << err.c_str();

        const kimix::string source =
            "const a: number = \"not a number\";\n"
            "await tools.t.one({ k: 1 });\n"
            "return a;\n";
        const RunSpec spec =
            make_run_spec(Language::typescript, RunMode::function_body, sv(source), "script.ts");
        PtcResult res = session.run(spec);
        expect(res.status() == Status::typecheck);
        expect(contains(res.run.message, "TYPECHECK:"));
        expect(contains(res.run.message, "script.ts:2:5"));
        expect(contains(res.run.message, "TS2322"));
        expect(contains(res.run.message, "not assignable"));
        expect(!res.typechecked);
        expect(res.typecheck_diagnostics == 1u);
        expect(checker.calls == 1);
        expect(session.supervisor().total_workers_spawned() == 0u);
        expect(gate->calls.load() == 0);

        /* Summary-only checker failure. */
        checker.result.diagnostics.clear();
        checker.result.summary.assign(
            "TYPECHECK: script.ts:1:1: TS2304: Cannot find name 'foo'.");
        res = session.run(spec);
        expect(res.status() == Status::typecheck);
        expect(res.run.message ==
               "TYPECHECK: script.ts:1:1: TS2304: Cannot find name 'foo'.");
        expect(res.typecheck_diagnostics == 0u);
        expect(checker.calls == 2);
        expect(session.supervisor().total_workers_spawned() == 0u);
        expect(gate->calls.load() == 0);

        /* Unprefixed summary is normalized with a TYPECHECK: prefix. */
        checker.result.summary.assign("plain failure");
        res = session.run(spec);
        expect(res.status() == Status::typecheck);
        expect(res.run.message == "TYPECHECK: plain failure");

        /* Timeout without diagnostics or summary. */
        checker.result.summary.clear();
        checker.result.timed_out = true;
        res = session.run(spec);
        expect(res.status() == Status::typecheck);
        expect(contains(res.run.message, "timed out"));
        expect(session.supervisor().total_workers_spawned() == 0u);
        expect(gate->calls.load() == 0);
    };

    "session_ts_null_and_unavailable_checker_fail_closed"_test = [] {
        const kimix::string source = "return { ok: true };\n";
        const RunSpec spec =
            make_run_spec(Language::typescript, RunMode::function_body, sv(source), "script.ts");

        PtcSessionConfig cfg = make_session_config();
        cfg.checker = nullptr;
        PtcSession null_session(cfg);
        PtcResult res = null_session.run(spec);
        expect(res.status() == Status::typecheck);
        expect(contains(res.run.message, "TYPECHECK: checker unavailable"));
        expect(!res.typechecked);
        expect(null_session.supervisor().total_workers_spawned() == 0u);
        expect(null_session.supervisor().active_workers() == 0u);

        RecordingChecker checker;
        checker.result.ok = false;
        checker.result.checker_available = false;
        checker.result.summary.assign("TYPECHECK: TypeScript checker (tsc) is not available");
        PtcSession session(cfg);
        session.set_checker(&checker);
        res = session.run(spec);
        expect(res.status() == Status::typecheck);
        expect(contains(res.run.message, "not available"));
        expect(checker.calls == 1);
        expect(session.supervisor().total_workers_spawned() == 0u);

        checker.result.checker_available = true;
        checker.result.summary.clear();
        checker.result.timed_out = true;
        res = session.run(spec);
        expect(res.status() == Status::typecheck);
        expect(contains(res.run.message, "timed out"));
        expect(session.supervisor().total_workers_spawned() == 0u);

        checker.result.timed_out = false;
        checker.result.cancelled = true;
        res = session.run(spec);
        expect(res.status() == Status::cancelled);
        expect(contains(res.run.message, "CANCELLED:"));
        expect(session.supervisor().total_workers_spawned() == 0u);
    };

    "session_ts_suppression_directive_precheck"_test = [] {
        PtcSessionConfig cfg = make_session_config();
        RecordingChecker checker;
        checker.result.ok = true;
        cfg.checker = &checker;
        PtcSession session(cfg);

        const kimix::string blocked =
            "// @ts-ignore\n"
            "const x: number = \"a\";\n"
            "return x;\n";
        const RunSpec spec_blocked = make_run_spec(Language::typescript, RunMode::function_body,
                                                   sv(blocked), "script.ts");
        const PtcResult res = session.run(spec_blocked);
        expect(res.status() == Status::typecheck);
        expect(contains(res.run.message, "TYPECHECK:"));
        expect(contains(res.run.message, "TS-SUPPRESS"));
        expect(contains(res.run.message, "@ts-ignore"));
        expect(checker.calls == 0);
        expect(res.typecheck_diagnostics >= 1u);
        expect(!res.typechecked);
        expect(session.supervisor().total_workers_spawned() == 0u);

        /* The same text inside a string literal is not a directive. */
        const kimix::string allowed = "const s = \"@ts-ignore\";\nreturn s;\n";
        const RunSpec spec_allowed = make_run_spec(Language::typescript, RunMode::function_body,
                                                   sv(allowed), "script.ts");
        const PtcResult ok_res = session.run(spec_allowed);
        expect(ok_res.ok()) << ok_res.run.message.c_str();
        expect(checker.calls == 1);
        expect(ok_res.run.value.kind == Value::Kind::string);
        expect(ok_res.run.value.s == "@ts-ignore");
        expect(session.supervisor().total_workers_spawned() == 1u);
    };

    "session_ts_non_erasable_rejected_by_stripper"_test = [] {
        PtcSessionConfig cfg = make_session_config();
        RecordingChecker checker;
        checker.result.ok = true;
        cfg.checker = &checker;
        PtcSession session(cfg);

        const kimix::string source = "enum Color { Red }\nreturn 1;\n";
        const RunSpec spec =
            make_run_spec(Language::typescript, RunMode::function_body, sv(source), "script.ts");
        const PtcResult res = session.run(spec);
        expect(res.status() == Status::typecheck);
        expect(contains(res.run.message, "enum"));
        expect(checker.calls == 1);
        expect(res.typechecked);
        expect(res.strip_ms >= 0.0);
        expect(session.supervisor().total_workers_spawned() == 0u);

        /* Syntax error in an otherwise checker-approved source. */
        const kimix::string bad_syntax = "const = ;\nreturn 1;\n";
        const RunSpec spec_bad = make_run_spec(Language::typescript, RunMode::function_body,
                                               sv(bad_syntax), "script.ts");
        const PtcResult bad_res = session.run(spec_bad);
        expect(bad_res.status() == Status::syntax);
        expect(contains(bad_res.run.message, "SYNTAX:"));
        expect(checker.calls == 2);
        expect(session.supervisor().total_workers_spawned() == 0u);
    };

    "session_ts_business_error_and_schema_validation_e2e"_test = [] {
        PtcSessionConfig cfg = make_session_config();
        RecordingChecker checker;
        checker.result.ok = true;
        cfg.checker = &checker;
        PtcSession session(cfg);

        auto fail_calls = std::make_shared<std::atomic<int>>(0);
        auto echo_calls = std::make_shared<std::atomic<int>>(0);
        kimix::string err;
        expect(session.toolset().add_tool(make_entry(
            make_spec("t.fail"),
            [fail_calls](const HostCall &call, const CancelToken &) -> HostReply {
                fail_calls->fetch_add(1);
                return error_reply(call, "NOT_FOUND", "missing thing");
            }))) << err.c_str();
        expect(session.toolset().add_tool(make_entry(
            make_spec("t.echo",
                      R"({"type":"object","properties":{"label":{"type":"string"}},"required":["label"],"additionalProperties":false})"),
            [echo_calls](const HostCall &call, const CancelToken &) -> HostReply {
                echo_calls->fetch_add(1);
                return ok_reply(call, "{\"status\":\"ok\"}");
            }))) << err.c_str();

        const kimix::string source =
            "let failed: string = \"\";\n"
            "try {\n"
            "  await tools.t.fail({});\n"
            "  failed = \"no\";\n"
            "} catch (e) {\n"
            "  failed = (e as { code: string }).code;\n"
            "}\n"
            "let bad: string = \"\";\n"
            "try {\n"
            "  await tools.t.echo({});\n"
            "  bad = \"no\";\n"
            "} catch (e) {\n"
            "  bad = (e as { code: string }).code;\n"
            "}\n"
            "let good: string = \"\";\n"
            "try {\n"
            "  await tools.t.echo({ label: \"x\" });\n"
            "  good = \"ok\";\n"
            "} catch (e) {\n"
            "  good = \"err\";\n"
            "}\n"
            "return { failed: failed, bad: bad, good: good, "
            "missing: typeof tools.t.not_exposed };\n";
        const RunSpec spec =
            make_run_spec(Language::typescript, RunMode::function_body, sv(source), "script.ts");
        PtcResult res = session.run(spec);
        expect(res.ok()) << res.run.message.c_str();
        expect(res.run.value.kind == Value::Kind::json);
        expect(res.run.value.s ==
               "{\"bad\":\"INVALID_ARGS\",\"failed\":\"NOT_FOUND\",\"good\":\"ok\","
               "\"missing\":\"undefined\"}")
            << res.run.value.s.c_str();
        expect(fail_calls->load() == 1);
        expect(echo_calls->load() == 1);
        expect(checker.calls == 1);
        expect(session.supervisor().total_workers_spawned() == 1u);
        expect(session.supervisor().active_workers() == 0u);

        /* JS path: ToolError details are catchable; the checker is never called. */
        const kimix::string js_source =
            "try { await tools.t.fail({}); return { caught: false }; }\n"
            "catch (e) { return { caught: true, name: e.name, code: e.code, "
            "message: e.message }; }\n";
        const RunSpec js_spec =
            make_run_spec(Language::javascript, RunMode::function_body, sv(js_source),
                          "script.js");
        res = session.run(js_spec);
        expect(res.ok()) << res.run.message.c_str();
        expect(res.run.value.s ==
               "{\"caught\":true,\"code\":\"NOT_FOUND\",\"message\":\"missing thing\","
               "\"name\":\"ToolError\"}")
            << res.run.value.s.c_str();
        expect(fail_calls->load() == 2);
        expect(checker.calls == 1);
        expect(session.supervisor().total_workers_spawned() == 2u);
    };

    "session_cancel_js_loop_and_hanging_tool"_test = [] {
        /* Part A: CancelToken stops a pure JS loop. */
        {
            PtcSessionConfig cfg = make_session_config();
            PtcSession session(cfg);
            const kimix::string source = "while (true) {}\n";
            const RunSpec spec =
                make_run_spec(Language::javascript, RunMode::function_body, sv(source),
                              "script.js");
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
            const PtcResult res = session.run(spec, limits, &token);
            canceller.join();
            expect(res.status() == Status::cancelled);
            expect(contains(res.run.message, "CANCELLED:"));
            expect(now_i64() - t0 < 4000);
            expect(session.supervisor().active_workers() == 0u);
        }

        /* Part B: CancelToken aborts a hanging host tool. */
        {
            struct HangState {
                std::mutex mutex;
                std::condition_variable cv;
                bool entered = false;
                bool observed_cancel = false;
            };
            auto state = std::make_shared<HangState>();
            PtcSessionConfig cfg = make_session_config();
            PtcSession session(cfg);
            kimix::string err;
            expect(session.toolset().add_tool(make_entry(
                make_spec("t.slow"),
                [state](const HostCall &call, const CancelToken &cancel) -> HostReply {
                    {
                        std::unique_lock<std::mutex> lock(state->mutex);
                        state->entered = true;
                        state->cv.notify_all();
                    }
                    const int64_t deadline = now_i64() + 8000;
                    while (!cancel.cancelled() && now_i64() < deadline) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    }
                    {
                        std::lock_guard<std::mutex> lock(state->mutex);
                        state->observed_cancel = cancel.cancelled();
                    }
                    return error_reply(call, "CANCELLED", "cancelled by host");
                }))) << err.c_str();
            const kimix::string source = "await tools.t.slow({ k: 1 }); return 1;\n";
            const RunSpec spec =
                make_run_spec(Language::javascript, RunMode::function_body, sv(source),
                              "script.js");
            Limits limits;
            limits.max_js_ms = 10000.0;
            limits.max_wall_ms = 10000.0;
            limits.cancel_grace_ms = 100.0;
            CancelToken token;
            std::thread canceller([state, &token] {
                {
                    std::unique_lock<std::mutex> lock(state->mutex);
                    state->cv.wait_for(lock, std::chrono::milliseconds(4000),
                                       [&] { return state->entered; });
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                token.cancel();
            });
            const int64_t t0 = now_i64();
            const PtcResult res = session.run(spec, limits, &token);
            canceller.join();
            expect(res.status() == Status::cancelled);
            expect(contains(res.run.message, "CANCELLED:"));
            expect(now_i64() - t0 < 4000);
            expect(state->observed_cancel);
            expect(session.supervisor().active_workers() == 0u);
        }
    };

    "session_format_tool_output"_test = [] {
        /* Synthetic result: value/output/stats envelope. */
        {
            PtcResult res;
            res.run.status = Status::ok;
            res.run.value.kind = Value::Kind::json;
            res.run.value.s.assign("{\"x\":1}");
            res.run.output.assign("out");
            res.run.stats.host_calls = 3;
            res.run.stats.js_ms = 0.5;
            res.run.stats.wall_ms = 1.5;
            res.typechecked = true;
            res.typecheck_ms = 2.5;
            res.typecheck_diagnostics = 1;
            res.strip_ms = 0.25;
            const kimix::string text = kimix::ptc::format_ptc_tool_output(res);
            yyjson_doc *doc = parse_test_json(sv(text));
            expect(doc != nullptr) << text.c_str();
            if (doc != nullptr) {
                yyjson_val *root = yyjson_doc_get_root(doc);
                expect(yyjson_is_obj(root));
                yyjson_val *ok_val = yyjson_obj_get(root, "ok");
                expect(yyjson_is_bool(ok_val) && yyjson_get_bool(ok_val));
                yyjson_val *status_val = yyjson_obj_get(root, "status");
                expect(yyjson_is_str(status_val));
                expect(kimix::string_view(yyjson_get_str(status_val), yyjson_get_len(status_val)) ==
                       "ok");
                yyjson_val *value_val = yyjson_obj_get(root, "value");
                expect(yyjson_is_obj(value_val));
                yyjson_val *x_val = yyjson_obj_get(value_val, "x");
                expect(yyjson_is_int(x_val) && yyjson_get_sint(x_val) == 1);
                yyjson_val *output_val = yyjson_obj_get(root, "output");
                expect(yyjson_is_str(output_val));
                expect(kimix::string_view(yyjson_get_str(output_val),
                                          yyjson_get_len(output_val)) == "out");
                yyjson_val *stats = yyjson_obj_get(root, "stats");
                expect(yyjson_is_obj(stats));
                yyjson_val *host_calls = yyjson_obj_get(stats, "host_calls");
                expect(yyjson_is_int(host_calls) && yyjson_get_sint(host_calls) == 3);
                yyjson_val *typechecked = yyjson_obj_get(stats, "typechecked");
                expect(yyjson_is_bool(typechecked) && yyjson_get_bool(typechecked));
                yyjson_val *tc_ms = yyjson_obj_get(stats, "typecheck_ms");
                expect(yyjson_is_num(tc_ms) && std::abs(yyjson_get_num(tc_ms) - 2.5) < 1e-9);
                yyjson_val *tc_diag = yyjson_obj_get(stats, "typecheck_diagnostics");
                expect(yyjson_is_int(tc_diag) && yyjson_get_sint(tc_diag) == 1);
                yyjson_val *strip_ms = yyjson_obj_get(stats, "strip_ms");
                expect(yyjson_is_num(strip_ms) && std::abs(yyjson_get_num(strip_ms) - 0.25) < 1e-9);
                yyjson_doc_free(doc);
            }
        }

        /* End-to-end: console output and JSON return value from a real worker. */
        {
            PtcSessionConfig cfg = make_session_config();
            PtcSession session(cfg);
            const kimix::string source =
                "console.log('hello output');\n"
                "return { answer: 42, ok: true };\n";
            const RunSpec spec =
                make_run_spec(Language::javascript, RunMode::function_body, sv(source),
                              "script.js");
            const PtcResult res = session.run(spec);
            expect(res.ok()) << res.run.message.c_str();
            const kimix::string text = kimix::ptc::format_ptc_tool_output(res);
            yyjson_doc *doc = parse_test_json(sv(text));
            expect(doc != nullptr) << text.c_str();
            if (doc != nullptr) {
                yyjson_val *root = yyjson_doc_get_root(doc);
                yyjson_val *value_val = yyjson_obj_get(root, "value");
                expect(yyjson_is_obj(value_val));
                yyjson_val *answer = yyjson_obj_get(value_val, "answer");
                expect(yyjson_is_int(answer) && yyjson_get_sint(answer) == 42);
                yyjson_val *output_val = yyjson_obj_get(root, "output");
                expect(yyjson_is_str(output_val));
                expect(contains(
                    kimix::string_view(yyjson_get_str(output_val), yyjson_get_len(output_val)),
                    "hello output"));
                yyjson_val *stats = yyjson_obj_get(root, "stats");
                expect(yyjson_is_obj(stats));
                yyjson_val *typechecked = yyjson_obj_get(stats, "typechecked");
                expect(yyjson_is_bool(typechecked) && !yyjson_get_bool(typechecked));
                yyjson_doc_free(doc);
            }
        }

        /* Failure envelope is still valid JSON with { value, output, stats }. */
        {
            PtcResult res;
            res.run.status = Status::typecheck;
            res.run.message.assign("TYPECHECK: script.ts:1:1: TS2322: nope");
            const kimix::string text = kimix::ptc::format_ptc_tool_output(res);
            yyjson_doc *doc = parse_test_json(sv(text));
            expect(doc != nullptr) << text.c_str();
            if (doc != nullptr) {
                yyjson_val *root = yyjson_doc_get_root(doc);
                yyjson_val *ok_val = yyjson_obj_get(root, "ok");
                expect(yyjson_is_bool(ok_val) && !yyjson_get_bool(ok_val));
                yyjson_val *status_val = yyjson_obj_get(root, "status");
                expect(kimix::string_view(yyjson_get_str(status_val), yyjson_get_len(status_val)) ==
                       "typecheck");
                yyjson_val *message_val = yyjson_obj_get(root, "message");
                expect(contains(kimix::string_view(yyjson_get_str(message_val),
                                                   yyjson_get_len(message_val)),
                                "TYPECHECK:"));
                expect(yyjson_obj_get(root, "value") != nullptr);
                expect(yyjson_obj_get(root, "output") != nullptr);
                expect(yyjson_obj_get(root, "stats") != nullptr);
                yyjson_doc_free(doc);
            }
        }
    };

    "session_warm_up_and_shutdown"_test = [] {
        PtcSessionConfig cfg = make_session_config();
        cfg.supervisor.idle_pool_size = 1;
        PtcSession session(cfg);
        kimix::string err;
        expect(session.warm_up(&err)) << err.c_str();
        expect(session.supervisor().idle_workers() == 1u);
        expect(session.supervisor().total_workers_spawned() == 1u);

        const kimix::string source = "return 7;\n";
        const RunSpec spec =
            make_run_spec(Language::javascript, RunMode::function_body, sv(source), "script.js");
        PtcResult res = session.run(spec);
        expect(res.ok()) << res.run.message.c_str();
        expect(res.run.value.kind == Value::Kind::number);
        expect(std::abs(res.run.value.d - 7.0) < 1e-9);
        expect(session.supervisor().active_workers() == 0u);

        session.shutdown();
        expect(session.supervisor().idle_workers() == 0u);
        res = session.run(spec);
        expect(res.status() == Status::worker);
        expect(contains(res.run.message, "WORKER:"));
        expect(contains(res.run.message, "shutting down"));
    };

    "session_prompt_contract_matches_declaration"_test = [] {
        PtcSessionConfig cfg = make_session_config();
        PtcSession session(cfg);
        auto trivial = [](const HostCall &call, const CancelToken &) -> HostReply {
            return ok_reply(call, "{\"ok\":true}");
        };
        kimix::string err;
        expect(session.toolset().add_tool(
            make_entry(make_spec("weather.get", R"({"type":"object"})", "", "Get weather"),
                       trivial),
            &err))
            << err.c_str();
        const kimix::string &decl = session.toolset().tools_declaration();
        expect(contains(decl, "readonly weather: {"));
        expect(contains(decl, "/** Get weather */ readonly get:"));
        expect(contains(session.prompt_contract(), sv(decl)));
        const kimix::ptc::SignatureResult regenerated =
            kimix::ptc::generate_tools_declaration(session.toolset().specs());
        expect(regenerated.ok);
        expect(regenerated.declaration == decl);
    };
    "session_ts_full_stack_with_mock_tsc"_test = [] {
        const std::string node = find_node_executable();
        if (node.empty()) {
            std::printf("skipping mock tsc full-stack test: node not found\n");
            return;
        }
        PtcTestTempDir dir;
        if (!dir.ok()) {
            std::printf("skipping mock tsc full-stack test: cannot create temp dir\n");
            return;
        }
        const std::filesystem::path script_path = dir.path() / "mock_tsc.js";
        const char *mock_script = R"JS(
const fs = require('fs');
const args = process.argv.slice(2);
const harness = args[args.length - 1];
let src = '';
try { src = fs.readFileSync(harness, 'utf8'); }
catch (e) { console.log('error TS1: cannot read harness'); process.exit(2); }
if (!src.includes('declare const tools: {')) {
  console.log('error TS1: tools declaration missing');
  process.exit(1);
}
if (!src.includes('readonly t_ping:')) {
  console.log('error TS2: tools declaration did not include the session tool');
  process.exit(1);
}
if (src.includes('MOCK_TYPE_ERROR')) {
  const lines = src.split('\n');
  let ln = 1;
  for (let i = 0; i < lines.length; i++) {
    if (lines[i].includes('MOCK_TYPE_ERROR')) { ln = i + 1; break; }
  }
  console.log(harness + '(' + ln + ',1): error TS2322: Type ' +
              "'string' is not assignable to type 'number'.");
  process.exit(1);
}
process.exit(0);
)JS";
        if (!write_std_text(script_path, mock_script)) {
            std::printf("skipping mock tsc full-stack test: cannot write fixture\n");
            return;
        }
        kimix::ptc::TscCheckerConfig tsc_cfg;
        tsc_cfg.node_executable = kstr(node);
        tsc_cfg.tsc_script = kstr(script_path.string());
        kimix::ptc::TscProcessChecker checker(tsc_cfg);

        PtcSessionConfig cfg = make_session_config();
        cfg.checker = &checker;
        PtcSession session(cfg);
        auto trivial = [](const HostCall &call, const CancelToken &) -> HostReply {
            return ok_reply(call, "{\"ok\":true}");
        };
        kimix::string err;
        expect(session.toolset().add_tool(
            make_entry(make_spec("t_ping", R"({"type":"object"})"), trivial),
            &err))
            << err.c_str();

        const kimix::string source = "const v: number = 1;\nreturn { ok: true, v: v };\n";
        const RunSpec spec =
            make_run_spec(Language::typescript, RunMode::function_body, sv(source), "script.ts");
        PtcResult res = session.run(spec);
        expect(res.ok()) << res.run.message.c_str();
        expect(res.run.value.kind == Value::Kind::json);
        expect(res.run.value.s == "{\"ok\":true,\"v\":1}") << res.run.value.s.c_str();
        expect(res.typechecked);
        expect(res.typecheck_diagnostics == 0u);
        expect(session.supervisor().total_workers_spawned() == 1u);

        /* A diagnostic from the real adapter blocks the worker. */
        const kimix::string bad_source =
            "const v: number = \"MOCK_TYPE_ERROR\";\nreturn { ok: false };\n";
        const RunSpec bad_spec = make_run_spec(Language::typescript, RunMode::function_body,
                                               sv(bad_source), "script.ts");
        res = session.run(bad_spec);
        expect(res.status() == Status::typecheck);
        expect(contains(res.run.message, "TYPECHECK:"));
        expect(contains(res.run.message, "TS2322"));
        expect(contains(res.run.message, "not assignable"));
        expect(!contains(res.run.message, "kimix_test_ptc_bridge_"));
        expect(session.supervisor().total_workers_spawned() == 1u);
    };

}
