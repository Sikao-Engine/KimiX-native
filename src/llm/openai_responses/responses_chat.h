// responses_chat.h - OpenAI Responses API streaming workflow.
// Mirrors kosong's openai_responses provider: build the request (model, input
// items, tools, reasoning config), POST it with the kimix::net client (llm/http_client.h) over Mbed TLS
// (kimix-mbedtls), parse the SSE stream, and accumulate text / reasoning /
// function calls / usage.

#pragma once

#include <cstdint>

#include <core/kimix_core.h>

#include "llm/common.h"
#include "llm/openai_responses/stream_parser.h"

namespace kimix::llm {
class AbortCheck; // llm/llm.h - streaming abort hook
}

namespace kimix::llm::openai_responses {

// A function tool offered to the model (Responses API tool schema).
struct Tool {
    kimix::string name;
    kimix::string description;
    kimix::string parameters_json; // JSON object string, e.g. {"type":"object",...}
};

// A function_call item produced by the model.
struct FunctionCall {
    kimix::string call_id;
    kimix::string name;
    kimix::string arguments; // JSON string
};

// One item of the Responses API `input` array.
struct InputItem {
    kimix::string type;      // message | reasoning | function_call | function_call_output
    kimix::string role;      // system | user | assistant (message only)
    kimix::string content;   // message text / reasoning text / function_call_output output
    kimix::string item_id;   // reasoning item id (must match the streamed id)
    kimix::string call_id;   // function_call / function_call_output
    kimix::string name;      // function_call name
    kimix::string arguments; // function_call arguments JSON string
    // E1/E2 (kept LAST so positional aggregate initializers stay valid): when
    // non-empty, `message` items serialize `content` as a block array
    // (input_text / input_image / input_file) and function_call_output items
    // serialize `output` as one (openai_responses.py
    // _content_parts_to_input_items / _message_content_to_function_output_items).
    kimix::vector<kimix::llm::ContentPart> parts;
};

// Accumulated result of one streamed Responses request.
struct ChatResult {
    bool ok = false;
    kimix::string error;
    kimix::string text;
    kimix::string reasoning;
    kimix::string reasoning_item_id;
    kimix::vector<FunctionCall> tool_calls;
    int64_t input_tokens = 0;
    int64_t output_tokens = 0;
    int64_t cached_tokens = 0;
    int64_t total_tokens = 0;
    // Structured error classification (set only when ok == false); the LLM
    // adapter maps it onto the unified kimix::llm::ChatErrorKind.
    TransportErrorKind error_kind = TransportErrorKind::none;
    int32_t error_status = 0;       // HTTP status for kind == http, else 0
    double retry_after_seconds = 0; // Retry-After hint (429), 0 == absent
    bool has_usage = false;
    int64_t cache_creation_tokens = 0;
    int64_t reasoning_tokens = -1;
};

// Called for every SSE event while streaming.
using EventCallback = kimix::function<void(const StreamEvent &)>;

// Stream one OpenAI Responses request. Each parsed SSE event is delivered to
// on_event (may be null); accumulated text/reasoning/tool_calls/usage are
// returned in the ChatResult.
ChatResult responses_completion_stream(const Config &cfg,
                                         const kimix::vector<InputItem> &input,
                                         const kimix::vector<Tool> &tools,
                                         const EventCallback &on_event,
                                         const AbortCheck *abort = nullptr);

// Build the JSON request body (exposed for tests and debugging). When
// `out_error` is given it receives the reason for a failed build (e.g. yyjson's
// "invalid utf-8 encoding in string"), so the caller never reports only
// "failed to build request body".
kimix::string build_responses_body(const Config &cfg,
                                   const kimix::vector<InputItem> &input,
                                   const kimix::vector<Tool> &tools,
                                   kimix::string *out_error = nullptr);

} // namespace kimix::llm::openai_responses
