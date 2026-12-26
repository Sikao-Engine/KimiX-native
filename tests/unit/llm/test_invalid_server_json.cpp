// Test for invalid-JSON handling when the remote server returns garbage.
//
// Regression context: a glitching backend can answer a *successful* (200)
// request with a body that is not valid JSON — truncated mid-object, plain
// prose, an HTML error page, or SSE events that never parse. The SSE parsers
// already skip individual malformed events; the danger is a response where
// NOTHING parses: the providers used to report result.ok = true with empty
// content, and the soul then treated the turn as a successful empty reply.
//
// Contract under test:
//   - a malformed data line amid healthy SSE events is skipped, the response
//     still completes normally (parser tolerance);
//   - a 200 body from which no usable event ever parses yields
//     result.ok == false (never a silent empty success), and the request is
//     retried before giving up;
// - LLM::chat additionally guards against stub/3rd-party providers handing
//   back an ok-but-empty result.
//
// It also pins the *empty content block* corner case that the Python soul fixes
// with kimi_cli/soul/stream_filter.py: some OpenAI-compatible backends (e.g.
// scnet/Qwen in thinking mode) interleave empty ``reasoning_content`` / text /
// tool-call-argument deltas between real deltas. kosong needed a stream filter
// there because its single-``pending_part`` merge chain force-flushes on an
// empty part, truncating or dropping tool-call arguments (arguments arriving as
// "{" and then cut off). This port's accumulator is index-keyed and appends
// fragments, so an empty delta must stay a no-op --
// ``empty_deltas_do_not_truncate_tool_arguments`` proves the arguments survive.

#include "ut/ut.hpp"

#include "one_shot_server.h"

#include "llm/llm.h"
#include "llm/openai/sse_parser.h"

using namespace boost::ut;
using namespace boost::ut::literals;
using namespace kimix::llm;

namespace tests_unit_llm_test_invalid_server_json {

// One-shot loopback server on an ephemeral localhost port; every request is
// answered with the given status/body/content-type (GET and POST alike).
struct OneShotServer {
    kimix::test::one_shot_server svr;

    OneShotServer(int status, const std::string &body, const char *content_type)
        : svr([=](const std::string &) {
              return kimix::test::one_shot_server::respond(status, content_type, body);
          }) {}

    kimix::string url() const { return kimix::string(svr.url().c_str()); }

    // The server accepts on its own background thread; the test body just
    // runs (the destructor stops and joins it).
    template <typename F>
    void run(F &&body) {
        body();
    }
};

Config make_cfg(const kimix::string &type, const kimix::string &url) {
    Config cfg;
    cfg.type = type;
    cfg.model = "m";
    cfg.url = url;
    cfg.api_key = "k";
    return cfg;
}

} // namespace tests_unit_llm_test_invalid_server_json
using namespace tests_unit_llm_test_invalid_server_json;

int main(int argc, char *argv[]) {
    boost::ut::detail::cfg::parse_arg_with_fallback(
        argc, const_cast<const char **>(argv));

    "sse_parser_skips_malformed_line_and_recovers"_test = [] {
        openai::SseParser parser;
        const std::string sse =
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Hel\"},\"finish_reason\":null}]}\n\n"
            "data: {invalid json\n\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"lo\"},\"finish_reason\":null}]}\n\n"
            "data: [DONE]\n\n";
        const auto chunks = parser.feed(sse.data(), sse.size());
        expect(eq(chunks.size(), 4u));
        expect(chunks[0].ok);
        expect(chunks[0].content == "Hel");
        expect(!chunks[1].ok); // malformed event dropped
        expect(chunks[2].ok);
        expect(chunks[2].content == "lo");
        expect(chunks[3].done);
    };

    "provider_usage_reaches_stream_and_chat_result_once"_test = [] {
        const auto verify = [](const char *provider, const char *sse) {
            OneShotServer server(200, sse, "text/event-stream");
            auto llm = create_llm(make_cfg(provider, server.url()));
            expect(llm != nullptr) << provider;
            if (!llm) return;
            int64_t streamed = -1;
            const ChatResult r = llm->chat({}, {}, [&](const Chunk &chunk) {
                if (chunk.has_usage && chunk.reasoning_tokens >= 0) streamed = chunk.reasoning_tokens;
            });
            expect(r.ok) << provider << r.error;
            expect(r.has_usage) << provider;
            expect(eq(streamed, 7)) << provider;
            expect(eq(r.reasoning_tokens, 7)) << provider;
            expect(eq(r.completion_tokens, 10)) << provider;
            expect(eq(r.prompt_tokens, 26)) << provider;
            expect(eq(r.cached_tokens, 12)) << provider;
            expect(eq(r.cache_creation_tokens, 2)) << provider;
            expect(eq(r.total_tokens, 50)) << provider;
        };
        const char *chat =
            R"(data: {"choices":[{"index":0,"delta":{"content":"Hi"},"finish_reason":"stop"}]})" "\n\n"
            R"(data: {"choices":[],"usage":{"prompt_tokens":40,"completion_tokens":10,"total_tokens":50,"prompt_tokens_details":{"cached_tokens":12,"cache_write_tokens":2},"completion_tokens_details":{"reasoning_tokens":7}}})" "\n\n"
            "data: [DONE]\n\n";
        verify("openai_legacy", chat);
        verify("kimi", chat);
        verify("openai_responses",
            R"(data: {"type":"response.output_text.delta","delta":"Hi"})" "\n\n"
            R"(data: {"type":"response.completed","response":{"usage":{"input_tokens":40,"input_tokens_details":{"cached_tokens":12,"cache_write_tokens":2},"output_tokens":10,"output_tokens_details":{"reasoning_tokens":7},"total_tokens":50}}})" "\n\n"
            R"(data: {"type":"response.completed","response":{"usage":{"input_tokens":40,"input_tokens_details":{"cached_tokens":12,"cache_write_tokens":2},"output_tokens":10,"total_tokens":50}}})" "\n\n");
        verify("anthropic",
            R"(data: {"type":"message_start","message":{"id":"m","usage":{"input_tokens":26,"cache_read_input_tokens":12,"cache_creation_input_tokens":2}}})" "\n\n"
            R"(data: {"type":"content_block_delta","delta":{"type":"text_delta","text":"Hi"}})" "\n\n"
            R"(data: {"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":10,"output_tokens_details":{"thinking_tokens":7}}})" "\n\n");
    };

    "kimi_non_stream_usage_preserves_zero_and_cache"_test = [] {
        OneShotServer server(200,
            R"({"choices":[{"index":0,"message":{"role":"assistant","content":"Hi"},"finish_reason":"stop"}],"usage":{"prompt_tokens":40,"cached_tokens":12,"completion_tokens":10,"reasoning_tokens":0,"total_tokens":50}})",
            "application/json");
        auto llm = create_llm(make_cfg("kimi", server.url()));
        expect(llm != nullptr);
        if (!llm) return;
        const ChatResult r = llm->chat({}, {});
        expect(r.ok) << r.error;
        expect(r.has_usage);
        expect(eq(r.reasoning_tokens, 0));
        expect(eq(r.prompt_tokens, 28));
        expect(eq(r.cached_tokens, 12));
    };

    "openai_garbage_200_body_is_not_ok"_test = [] {
        OneShotServer server(200, "this is not json at all", "application/json");
        server.run([&] {
            auto llm = create_llm(make_cfg("openai_legacy", server.url()));
            expect(llm != nullptr);
            if (llm) {
                const ChatResult r = llm->chat({}, {});
                expect(!r.ok) << "garbage 200 body must not be a silent success";
                expect(!r.error.empty());
            }
        });
    };

    "openai_html_error_page_200_is_not_ok"_test = [] {
        OneShotServer server(200, "<html>Bad Gateway</html>", "text/html");
        server.run([&] {
            auto llm = create_llm(make_cfg("openai_legacy", server.url()));
            expect(llm != nullptr);
            if (llm) {
                const ChatResult r = llm->chat({}, {});
                expect(!r.ok) << "HTML 200 body must not be a silent success";
            }
        });
    };

    "anthropic_garbage_200_body_is_not_ok"_test = [] {
        OneShotServer server(200, "this is not json at all", "application/json");
        server.run([&] {
            auto llm = create_llm(make_cfg("anthropic", server.url()));
            expect(llm != nullptr);
            if (llm) {
                const ChatResult r = llm->chat({}, {});
                expect(!r.ok) << "garbage 200 body must not be a silent success";
            }
        });
    };

    "openai_mixed_garbage_sse_still_recovers"_test = [] {
        const std::string sse =
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":\"Hi\"},\"finish_reason\":null}]}\n\n"
            "data: {broken\n\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":3,\"completion_tokens\":1,\"total_tokens\":4}}\n\n"
            "data: [DONE]\n\n";
        OneShotServer server(200, sse, "text/event-stream");
        server.run([&] {
            auto llm = create_llm(make_cfg("openai_legacy", server.url()));
            expect(llm != nullptr);
            if (llm) {
                const ChatResult r = llm->chat({}, {});
                expect(r.ok) << "one malformed event must not kill a healthy stream";
                expect(r.content == "Hi");
            }
        });
    };

        "empty_deltas_do_not_truncate_tool_arguments"_test = [] {
            // Corner case fixed in the Python soul
            // (kimi_cli/soul/stream_filter.py, see this file's header): backends
            // such as scnet/Qwen in thinking mode interleave present-but-empty
            // reasoning_content / content deltas between the real deltas. The
            // reference needed a stream filter because kosong's merge chain
            // force-flushes on an empty part, truncating tool-call arguments
            // (arguments arriving as "{" and then cut off) or dropping them.
            // This port's accumulator is index-keyed and concatenates fragments,
            // so an empty delta must stay a no-op.
            const std::string sse =
                "data: {\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"reasoning_content\":\"\"},\"finish_reason\":null}]}\n\n"
                "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"\",\"reasoning_content\":\"Plan\"},\"finish_reason\":null}]}\n\n"
                "data: {\"choices\":[{\"index\":0,\"delta\":{\"reasoning_content\":\"\",\"tool_calls\":[{\"index\":0,\"id\":\"call_1\",\"type\":\"function\",\"function\":{\"name\":\"get_weather\",\"arguments\":\"\"}}]},\"finish_reason\":null}]}\n\n"
                "data: {\"choices\":[{\"index\":0,\"delta\":{\"reasoning_content\":\"\",\"content\":\"\"},\"finish_reason\":null}]}\n\n"
                "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"{\\\"city\\\"\"}}]},\"finish_reason\":null}]}\n\n"
                "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"\",\"reasoning_content\":\"\"},\"finish_reason\":null}]}\n\n"
                "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\":\\\"Paris\\\"}\"}}]},\"finish_reason\":null}]}\n\n"
                "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"\",\"reasoning_content\":\"\"},\"finish_reason\":null}]}\n\n"
                "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"tool_calls\"}]}\n\n"
                "data: [DONE]\n\n";
            OneShotServer server(200, sse, "text/event-stream");
            server.run([&] {
                auto llm = create_llm(make_cfg("openai_legacy", server.url()));
                expect(llm != nullptr);
                if (llm) {
                    const ChatResult r = llm->chat({}, {});
                    expect(r.ok) << r.error;
                    // The reasoning stream is reassembled without the empty deltas.
                    expect(r.reasoning == "Plan") << r.reasoning;
                    expect(r.content.empty()) << r.content;
                    expect(eq(r.tool_calls.size(), 1u));
                    if (!r.tool_calls.empty()) {
                        expect(r.tool_calls[0].id == "call_1");
                        expect(r.tool_calls[0].name == "get_weather");
                        expect(r.tool_calls[0].arguments == "{\"city\":\"Paris\"}")
                            << r.tool_calls[0].arguments;
                    }
                }
            });
        };

        "llm_chat_guards_ok_but_empty_result"_test = [] {
            // A stub provider (or a future provider without the guard) handing
            // back ok=true with nothing in it must not reach the caller as a
            // successful empty message.
        struct EmptyProvider : ChatProvider {
            kimix::string model_name() const override { return "stub"; }
            ChatResult chat(const kimix::vector<Message> &,
                            const kimix::vector<Tool> &,
                            const ChunkCallback &, const kimix::llm::AbortCheck * /*abort*/) const override {
                ChatResult r;
                r.ok = true; // everything else empty
                return r;
            }
        };
        LLM llm(kimix::unique_ptr<ChatProvider>(new EmptyProvider()), Config{});
        const ChatResult r = llm.chat({}, {});
        expect(!r.ok) << "ok-but-empty result must be flagged as an error";
        expect(!r.error.empty());
    };
}
