// Bounded, request-local detection of provider decoding loops.
#pragma once

#include "llm/llm.h"
#include <core/stl/deque.h>
#include <core/stl/string.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>

namespace kimix::agent {

// The two channels have separate histories. Inspect the provider's original
// bytes without buffering or rewriting the chunks sent to the caller.
class StreamLoopDetector {
public:
    bool seen() const noexcept { return !_tail.empty(); }

    bool feed(kimix::string_view delta) {
        for (const char ch : delta) {
            const bool space = ch == ' ' || (ch >= '\t' && ch <= '\r');
            if (sentence(ch, space)) return true;
            if (_tail.size() == 4 * max_bytes) _tail.erase(0, 2 * max_bytes);
            _tail.push_back(space ? ' ' : ch);
            const size_t n = _tail.size();
            if (_period && _tail[n - 1] == _tail[n - 1 - _period]) {
                ++_matched;
            } else {
                _period = 0;
                // Probe at fixed byte intervals, independent of SSE framing.
                if (n % anchor_bytes == 0 && n >= 2 * anchor_bytes) find_period();
            }
            if (_period && !_blocked && _matched / _period >= _threshold) return true;
        }
        return false;
    }

private:
    static constexpr size_t max_bytes = 512 * 4; // 512 UTF-8 code points
    static constexpr size_t anchor_bytes = 8;
    static constexpr size_t phrase_threshold = 1000;
    static constexpr size_t char_threshold = 500;

    static bool letter(char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    }
    static bool word(char c) { return letter(c) || (c >= '0' && c <= '9') || c == '_'; }

    // Count substantial sentences in the last 2,000 entries only. Wait for
    // whitespace after ASCII punctuation so file.py and 3.14 stay intact.
    bool sentence(char c, bool space) {
        if (!space) {
            if (_sentence.size() < max_bytes) _sentence.push_back(c);
            else _overflow = true;
            _terminator = c == '.' || c == '?' || c == '!';
        } else if (c == '\n' || _terminator) {
            if (!_overflow && std::count_if(_sentence.begin(), _sentence.end(), letter) >= 8) {
                const auto key = kimix::hash<kimix::string_view>{}(_sentence);
                _recent.push_back(key);
                if (_recent.size() > 2 * phrase_threshold) _recent.pop_front();
                if (std::count(_recent.begin(), _recent.end(), key) >=
                    static_cast<int>(phrase_threshold)) return true;
            }
            _sentence.clear();
            _overflow = _terminator = false;
        } else if (!_sentence.empty() && _sentence.back() != ' ' && !_overflow) {
            _sentence.push_back(' ');
        }
        return false;
    }

    // Find two exact copies ending at the tail, then extend that run one
    // byte at a time. An overlapping anchor also finds short UTF-8 units.
    void find_period() {
        const kimix::string_view buf = _tail;
        const size_t end = buf.size() - anchor_bytes;
        const auto anchor = buf.substr(end);
        size_t pos = end;
        for (int probe = 0; probe < 32 && pos; ++probe) {
            pos = buf.rfind(anchor, pos - 1);
            if (pos == kimix::string_view::npos) return;
            const size_t period = end - pos;
            if (period > max_bytes || 2 * period > buf.size()) return;
            size_t start = buf.size() - 2 * period;
            const auto unit = buf.substr(start, period);
            if (unit != buf.substr(start + period)) continue;
            while (start && buf[start - 1] == buf[start - 1 + period]) --start;
            _period = period;
            _matched = buf.size() - start;
            const bool single = std::count_if(unit.begin(), unit.end(), [](unsigned char b) {
                return (b & 0xc0) != 0x80;
            }) == 1;
            _threshold = single ? char_threshold : phrase_threshold;
            // Ignore indentation and periodic fragments inside identifiers.
            // Keep the decision while the original prefix ages out of the tail.
            _blocked = unit.find_first_not_of(' ') == kimix::string_view::npos ||
                       (!single && start && word(buf[start - 1]) && word(buf[start]) &&
                        unit.find(' ') == kimix::string_view::npos);
            return;
        }
    }

    kimix::string _tail, _sentence;
    kimix::deque<uint64_t> _recent;
    size_t _period = 0, _matched = 0, _threshold = 0;
    bool _blocked = false, _overflow = false, _terminator = false;
};

class StreamLoopGuard final {
public:
    explicit StreamLoopGuard(std::atomic<const char *> &channel) : _channel(channel) {}
    ~StreamLoopGuard() { _channel.store(nullptr); }

    static bool enabled(bool configured) {
        const char *value = std::getenv("KIMIX_LOOP_DETECTION_ENABLED");
        if (!value) return configured;
        const kimix::string_view raw(value);
        constexpr auto spaces = " \t\r\n\f\v";
        const size_t first = raw.find_first_not_of(spaces);
        if (first == kimix::string_view::npos) return configured;
        kimix::string flag(raw.substr(first, raw.find_last_not_of(spaces) - first + 1));
        for (auto &ch : flag) {
            if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + ('a' - 'A'));
        }
        if (flag == "1" || flag == "true" || flag == "on" || flag == "yes") return true;
        if (flag == "0" || flag == "false" || flag == "off" || flag == "no") return false;
        return configured;
    }

    bool accept(kimix::string_view reasoning, kimix::string_view text) {
        if (_channel.load()) return false;
        if (_reasoning.feed(reasoning)) _channel.store("reasoning");
        else if (_text.feed(text)) _channel.store("text");
        return !_channel.load();
    }

    void finish(kimix::llm::ChatResult &result) {
        // A buffered response can supply a channel only in the final result.
        if (result.ok) {
            accept(_reasoning.seen() ? kimix::string_view{} : result.reasoning,
                   _text.seen() ? kimix::string_view{} : result.content);
        }
        if (const char *channel = _channel.load()) {
            result.ok = false;
            result.error_kind = kimix::llm::ChatErrorKind::aborted;
            result.error_status = 0;
            result.error = kimix::string("LLM provider loop detected in ") + channel +
                           " stream. Stopped the response and discarded partial output.";
            result.content.clear();
            result.reasoning.clear();
            result.signature.clear();
            result.tool_calls.clear();
        }
    }

private:
    std::atomic<const char *> &_channel;
    StreamLoopDetector _reasoning, _text;
};

} // namespace kimix::agent
