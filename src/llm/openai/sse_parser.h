// sse_parser.h - Minimal Server-Sent Events (SSE) parser for OpenAI-compatible
// chat completion streams. Header-only; uses yyjson for JSON parsing.
//
// The parser turns raw HTTP body bytes into ChatChunk events. Each OpenAI SSE
// event is a `data:` JSON line terminated by a blank line; the terminal event is
// `data: [DONE]`. Fields handled here: role/content deltas, reasoning_content
// (DeepSeek/Kimi style), tool_calls deltas (accumulated by the caller),
// finish_reason, and the final usage chunk.

#pragma once

#include <cstddef>
#include <cstdint>

#include <core/kimix_core.h>

#include "yyjson.h"

#include "llm/common.h"
#include "llm/yyjson_alc.h"

namespace kimix::llm::openai {

// One tool-call delta inside a streaming chunk. The arguments field may be
// split across multiple chunks; the workflow accumulates fragments by index.
struct ToolCallDelta {
    int index = 0;
    kimix::string id;
    kimix::string type;
    kimix::string name;
    kimix::string arguments;
};

// One parsed SSE `data:` event from a /chat/completions stream.
struct ChatChunk {
    bool ok = false;               // false when the data line was not JSON
    bool done = false;             // true for the terminal [DONE] event
    bool has_content = false;      // true when delta.content was a string
    kimix::string role;            // usually "assistant" on the first chunk
    kimix::string content;         // content delta for this chunk
    kimix::string reasoning_content; // reasoning delta (thinking) for this chunk
    kimix::vector<ToolCallDelta> tool_calls; // tool-call deltas for this chunk
    kimix::string finish_reason;   // "stop", "tool_calls", "length", ...
    bool has_usage = false;
    int64_t prompt_tokens = 0;
    int64_t completion_tokens = 0;
    int64_t total_tokens = 0;
    // Optional subdivisions of the inclusive input and output counts.
    int64_t cached_tokens = -1;
    int64_t cache_creation_tokens = -1;
    int64_t reasoning_tokens = -1;
};

// Chat Completions and Moonshot share the same streamed and whole-response
// usage shapes. Some compatible servers attach usage to the first choice.
inline void parse_chat_usage(yyjson_val *root, ChatChunk &chunk, bool moonshot = false) {
    yyjson_val *usage = yyjson_obj_get(root, "usage");
    if (!yyjson_is_obj(usage)) {
        auto *first = yyjson_arr_get_first(yyjson_obj_get(root, "choices"));
        usage = yyjson_obj_get(first, "usage");
    }
    if (!yyjson_is_obj(usage)) {
        return;
    }
    chunk.has_usage = true;
    chunk.prompt_tokens = yyjson_get_int(yyjson_obj_get(usage, "prompt_tokens"));
    chunk.completion_tokens = yyjson_get_int(yyjson_obj_get(usage, "completion_tokens"));
    chunk.total_tokens = yyjson_get_int(yyjson_obj_get(usage, "total_tokens"));
    chunk.reasoning_tokens = read_reasoning_tokens(
        usage, "completion_tokens_details", chunk.completion_tokens);
    auto *details = yyjson_obj_get(usage, "prompt_tokens_details");
    auto *cached = yyjson_obj_get(details, "cached_tokens");
    auto *legacy = yyjson_obj_get(usage, "cached_tokens");
    if ((moonshot || !yyjson_is_int(cached)) && yyjson_is_int(legacy)) {
        cached = legacy;
    }
    if (!yyjson_is_int(cached)) {
        cached = yyjson_obj_get(usage, "prompt_cache_hit_tokens");
    }
    if (yyjson_is_int(cached)) {
        chunk.cached_tokens = yyjson_get_int(cached);
    }
    auto *written = yyjson_obj_get(details, "cache_write_tokens");
    if (yyjson_is_int(written)) {
        chunk.cache_creation_tokens = yyjson_get_int(written);
    }
}

// Streaming SSE parser. Feed raw bytes from the HTTP response body; complete
// events are returned immediately, partial events are buffered until finished.
class SseParser {
public:
    explicit SseParser(bool moonshot = false) : moonshot_(moonshot) {}
    kimix::vector<ChatChunk> feed(const char *data, size_t len) {
        for (size_t i = 0; i < len; ++i) {
            if (data[i] != '\r') {
                buffer_.push_back(data[i]);
            }
        }
        return drain_();
    }

    // Flush any remaining buffered text (normally a no-op for well-formed
    // streams that terminate with a blank line).
    kimix::vector<ChatChunk> finish() {
        kimix::vector<ChatChunk> out = drain_();
        if (!event_lines_.empty()) {
            out.push_back(parse_event_lines_(event_lines_));
            event_lines_.clear();
        }
        return out;
    }

private:
    kimix::string buffer_;
    kimix::vector<kimix::string> event_lines_;

    kimix::vector<ChatChunk> drain_() {
        kimix::vector<ChatChunk> out;
        for (;;) {
            size_t pos = buffer_.find('\n');
            if (pos == kimix::string::npos) {
                break;
            }
            kimix::string line = buffer_.substr(0, pos);
            buffer_.erase(0, pos + 1);
            if (line.empty()) {
                if (!event_lines_.empty()) {
                    out.push_back(parse_event_lines_(event_lines_));
                    event_lines_.clear();
                }
            } else {
                event_lines_.push_back(std::move(line));
            }
        }
        return out;
    }

    ChatChunk parse_event_lines_(const kimix::vector<kimix::string> &lines) const {
        ChatChunk chunk;
        kimix::string data;
        for (const auto &line : lines) {
            if (line.rfind("data:", 0) == 0) {
                kimix::string payload = line.substr(5);
                if (!payload.empty() && payload.front() == ' ') {
                    payload.erase(0, 1);
                }
                if (!data.empty()) {
                    data += '\n';
                }
                data += payload;
            }
            // Other SSE fields (event:, id:, retry:) are ignored.
        }
        if (data == "[DONE]") {
            chunk.ok = true;
            chunk.done = true;
            return chunk;
        }
        parse_chunk_json_(data, chunk);
        return chunk;
    }

    bool moonshot_;

    void parse_chunk_json_(const kimix::string &data, ChatChunk &chunk) const {
        yyjson_doc *doc = yyjson_read_opts((char *)data.data(), data.size(), 0, &kYYJsonAlcMi, nullptr);
        if (!doc) {
            return; // chunk.ok stays false
        }
        yyjson_val *root = yyjson_doc_get_root(doc);
        if (!yyjson_is_obj(root)) {
            yyjson_doc_free(doc);
            return;
        }
        yyjson_val *choices = yyjson_obj_get(root, "choices");
        if (yyjson_is_arr(choices)) {
            yyjson_val *choice = yyjson_arr_get_first(choices);
            if (yyjson_is_obj(choice)) {
                yyjson_val *delta = yyjson_obj_get(choice, "delta");
                if (yyjson_is_obj(delta)) {
                    yyjson_val *v = yyjson_obj_get(delta, "role");
                    if (yyjson_is_str(v)) {
                        chunk.role.assign(yyjson_get_str(v), yyjson_get_len(v));
                    }
                    v = yyjson_obj_get(delta, "content");
                    if (yyjson_is_str(v)) {
                        chunk.content.assign(yyjson_get_str(v), yyjson_get_len(v));
                        chunk.has_content = true;
                    }
                    v = yyjson_obj_get(delta, "reasoning_content");
                    if (!yyjson_is_str(v)) {
                        v = yyjson_obj_get(delta, "reasoning");
                    }
                    if (yyjson_is_str(v)) {
                        chunk.reasoning_content.assign(yyjson_get_str(v), yyjson_get_len(v));
                    }
                    yyjson_val *tool_calls = yyjson_obj_get(delta, "tool_calls");
                    if (yyjson_is_arr(tool_calls)) {
                        yyjson_val *tc = nullptr;
                        size_t idx = 0;
                        size_t max = 0;
                        yyjson_arr_foreach(tool_calls, idx, max, tc) {
                            if (!yyjson_is_obj(tc)) {
                                continue;
                            }
                            ToolCallDelta tcd;
                            v = yyjson_obj_get(tc, "index");
                            if (yyjson_is_int(v)) {
                                tcd.index = (int)yyjson_get_int(v);
                            }
                            v = yyjson_obj_get(tc, "id");
                            if (yyjson_is_str(v)) {
                                tcd.id.assign(yyjson_get_str(v), yyjson_get_len(v));
                            }
                            v = yyjson_obj_get(tc, "type");
                            if (yyjson_is_str(v)) {
                                tcd.type.assign(yyjson_get_str(v), yyjson_get_len(v));
                            }
                            yyjson_val *fn = yyjson_obj_get(tc, "function");
                            if (yyjson_is_obj(fn)) {
                                v = yyjson_obj_get(fn, "name");
                                if (yyjson_is_str(v)) {
                                    tcd.name.assign(yyjson_get_str(v), yyjson_get_len(v));
                                }
                                v = yyjson_obj_get(fn, "arguments");
                                if (yyjson_is_str(v)) {
                                    tcd.arguments.assign(yyjson_get_str(v), yyjson_get_len(v));
                                }
                            }
                            chunk.tool_calls.push_back(std::move(tcd));
                        }
                    }
                }
                yyjson_val *finish = yyjson_obj_get(choice, "finish_reason");
                if (yyjson_is_str(finish)) {
                    chunk.finish_reason.assign(yyjson_get_str(finish), yyjson_get_len(finish));
                }
            }
        }
        parse_chat_usage(root, chunk, moonshot_);
        chunk.ok = true;
        yyjson_doc_free(doc);
    }
};

} // namespace kimix::llm::openai
