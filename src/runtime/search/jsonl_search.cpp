/*
 * jsonl_search.cpp — implementation of the JSONL search tokenizer + BM25
 * index kernels (see header). Exact port of
 * kimi-cli/src/kimi_cli/soul/jsonl_search.py.
 */

#include <runtime/search/jsonl_search.h>

#include <runtime/tools/line_hash.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace kimix {
namespace runtime {
namespace search {

namespace src_runtime_search_jsonl_search {

struct JsonlCpRange {
    uint32_t lo;
    uint32_t hi;
};

// The 9 CJK ranges of jsonl_search.py::is_cjk (lines 71-83), sorted by lo.
constexpr JsonlCpRange kJsonlCjkRanges[] = {
    {0x1100, 0x11FF},   // Hangul Jamo
    {0x3000, 0x303F},   // CJK Symbols and Punctuation
    {0x3040, 0x309F},   // Hiragana
    {0x30A0, 0x30FF},   // Katakana
    {0x3400, 0x4DBF},   // Extension A
    {0x4E00, 0x9FFF},   // CJK Unified Ideographs
    {0xAC00, 0xD7AF},   // Hangul Syllables
    {0xF900, 0xFAFF},   // CJK Compatibility Ideographs
    {0x20000, 0x2EBEF}, // Extensions B-F
};

// Decode one WTF-8 code point at `pos` (1-4 bytes, 3-byte surrogates
// accepted). Invalid byte -> U+FFFD, advance 1; never reads past the end.
void jsonl_decode_wtf8(kimix::string_view s, size_t& pos, uint32_t& cp,
                 size_t& len) noexcept {
    const unsigned char b0 = static_cast<unsigned char>(s[pos]);
    const size_t n = s.size();
    if (b0 < 0x80) {
        cp = b0;
        len = 1;
        return;
    }
    if ((b0 & 0xE0) == 0xC0 && pos + 1 < n) {
        const unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        if ((b1 & 0xC0) == 0x80) {
            cp = (static_cast<uint32_t>(b0 & 0x1F) << 6) |
                 static_cast<uint32_t>(b1 & 0x3F);
            len = 2;
            return;
        }
    } else if ((b0 & 0xF0) == 0xE0 && pos + 2 < n) {
        const unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        const unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
        if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80) {
            cp = (static_cast<uint32_t>(b0 & 0x0F) << 12) |
                 (static_cast<uint32_t>(b1 & 0x3F) << 6) |
                 static_cast<uint32_t>(b2 & 0x3F);
            len = 3;
            return;
        }
    } else if ((b0 & 0xF8) == 0xF0 && pos + 3 < n) {
        const unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        const unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
        const unsigned char b3 = static_cast<unsigned char>(s[pos + 3]);
        if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80 &&
            (b3 & 0xC0) == 0x80) {
            cp = (static_cast<uint32_t>(b0 & 0x07) << 18) |
                 (static_cast<uint32_t>(b1 & 0x3F) << 12) |
                 (static_cast<uint32_t>(b2 & 0x3F) << 6) |
                 static_cast<uint32_t>(b3 & 0x3F);
            len = 4;
            return;
        }
    }
    cp = 0xFFFD;
    len = 1;
}

// kimi-agent's reference tokenizer classifies word code points with the
// `regex` package's [\p{L}\p{N}] (regex 2026.12.10), which is a strict
// superset of Python 3.15 str.isalnum(): these 27 sorted ranges (12,823 code
// points) match regex but not str.isalnum(). Keep in sync with
// _JSONL_REGEX_WORD_RANGES in python/kimix_native/search.py.
constexpr JsonlCpRange kJsonlRegexWordExtraRanges[] = {
    {0x0558, 0x0558},   {0x058B, 0x058C},   {0x208F, 0x208F},
    {0x209D, 0x209F},   {0xA7DD, 0xA7DD},   {0xA7E2, 0xA7E2},
    {0xAB6C, 0xAB6D},   {0x107BB, 0x107BF}, {0x10ED9, 0x10EEE},
    {0x11B0A, 0x11B0A}, {0x11DF1, 0x11DF1}, {0x1246F, 0x1246F},
    {0x12475, 0x1247F}, {0x12550, 0x12686}, {0x18CD6, 0x18CDA},
    {0x18D1F, 0x18D20}, {0x18E00, 0x19191}, {0x191A0, 0x191D2},
    {0x1B123, 0x1B128}, {0x1B168, 0x1B168}, {0x1D6A6, 0x1D6A6},
    {0x1DF1F, 0x1DF24}, {0x1DF2B, 0x1DF81}, {0x1DF90, 0x1DF96},
    {0x1DFCD, 0x1DFFF}, {0x2B81E, 0x2B81E}, {0x3D000, 0x3FC3F},
};

bool jsonl_is_regex_word_cp(uint32_t cp) noexcept {
    if (kimix::runtime::tools::is_alnum_cp(cp)) {
        return true;
    }
    constexpr size_t n =
        sizeof(kJsonlRegexWordExtraRanges) / sizeof(kJsonlRegexWordExtraRanges[0]);
    if (cp < kJsonlRegexWordExtraRanges[0].lo ||
        cp > kJsonlRegexWordExtraRanges[n - 1].hi) {
        return false;
    }
    size_t lo = 0;
    size_t hi = n;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        const JsonlCpRange& r = kJsonlRegexWordExtraRanges[mid];
        if (cp < r.lo) {
            hi = mid;
        } else if (cp > r.hi) {
            lo = mid + 1;
        } else {
            return true;
        }
    }
    return false;
}

constexpr double kJsonlBM25K1 = 1.2;
constexpr double kJsonlBM25B = 0.75;

} // namespace src_runtime_search_jsonl_search
using namespace src_runtime_search_jsonl_search;

bool jsonl_is_cjk_cp(uint32_t cp) noexcept {
    size_t lo = 0;
    size_t hi = sizeof(kJsonlCjkRanges) / sizeof(kJsonlCjkRanges[0]);
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        const JsonlCpRange& r = kJsonlCjkRanges[mid];
        if (cp < r.lo) {
            hi = mid;
        } else if (cp > r.hi) {
            lo = mid + 1;
        } else {
            return true;
        }
    }
    return false;
}

void jsonl_tokenize_normalized(kimix::string_view normalized_text,
                               kimix::vector<kimix::string>& out) {
    out.clear();
    if (normalized_text.empty()) {
        return;
    }

    struct ByteSlice {
        const char* data;
        size_t len;
    };
    kimix::vector<ByteSlice> cjk;
    kimix::string word;

    auto flush_word = [&]() {
        if (word.empty()) {
            return;
        }
        out.push_back(word);
        word.clear();
    };

    auto flush_cjk = [&]() {
        if (cjk.size() >= 2) {
            for (size_t i = 0; i + 1 < cjk.size(); ++i) {
                kimix::string tok;
                tok.reserve(cjk[i].len + cjk[i + 1].len);
                tok.append(cjk[i].data, cjk[i].len);
                tok.append(cjk[i + 1].data, cjk[i + 1].len);
                out.push_back(std::move(tok));
            }
        }
        cjk.clear();
    };

    size_t pos = 0;
    while (pos < normalized_text.size()) {
        uint32_t cp = 0;
        size_t len = 1;
        jsonl_decode_wtf8(normalized_text, pos, cp, len);
        const char* ptr = normalized_text.data() + pos;
        if (jsonl_is_cjk_cp(cp)) {
            flush_word();
            cjk.push_back({ptr, len});
        } else if (jsonl_is_regex_word_cp(cp) || cp == '_') {
            flush_cjk();
            word.append(ptr, len);
        } else {
            flush_word();
            flush_cjk();
        }
        pos += len;
    }
    flush_word();
    flush_cjk();
}

bool JsonlSearchIndex::add_document(
    int64_t turn_id, kimix::span<const kimix::string_view> tokens) noexcept {
    if (_doc_lengths.find(turn_id) != _doc_lengths.end()) {
        return false;
    }
    for (kimix::string_view tok : tokens) {
        auto it = _postings.find(tok);
        if (it == _postings.end()) {
            it = _postings
                     .emplace(kimix::string(tok.data(), tok.size()),
                              PostingMap{})
                     .first;
        }
        PostingMap& posting = it->second;
        auto pit = posting.find(turn_id);
        if (pit == posting.end()) {
            posting.emplace(turn_id, 1u);
        } else {
            pit->second += 1u;
        }
    }
    const int64_t doc_length = static_cast<int64_t>(tokens.size());
    _doc_lengths.emplace(turn_id, doc_length);
    _total_length += doc_length;
    return true;
}

int64_t JsonlSearchIndex::doc_length(int64_t turn_id) const noexcept {
    auto it = _doc_lengths.find(turn_id);
    return it == _doc_lengths.end() ? 0 : it->second;
}

bool JsonlSearchIndex::has_document(int64_t turn_id) const noexcept {
    return _doc_lengths.find(turn_id) != _doc_lengths.end();
}

void JsonlSearchIndex::reset() noexcept {
    _postings.clear();
    _doc_lengths.clear();
    _total_length = 0;
}

void JsonlSearchIndex::search(
    kimix::span<const kimix::string_view> unique_tokens, int64_t top_k,
    bool allow_or_fallback, double min_match_ratio,
    kimix::vector<JsonlSearchHit>& out) const noexcept {
    out.clear();
    if (unique_tokens.empty() || top_k <= 0) {
        return;
    }

    // Step 1: exact AND intersection first for high precision.
    kimix::vector<int64_t> candidates;
    bool first = true;
    bool all_tokens_present = true;
    for (kimix::string_view token : unique_tokens) {
        auto it = _postings.find(token);
        if (it == _postings.end() || it->second.empty()) {
            all_tokens_present = false;
            candidates.clear();
            break;
        }
        const PostingMap& posting = it->second;
        if (first) {
            candidates.reserve(posting.size());
            for (const auto& kv : posting) {
                candidates.push_back(kv.first);
            }
            first = false;
        } else {
            size_t write = 0;
            for (int64_t tid : candidates) {
                if (posting.find(tid) != posting.end()) {
                    candidates[write++] = tid;
                }
            }
            candidates.resize(write);
        }
        if (candidates.empty()) {
            break;
        }
    }

    bool used_or_fallback = false;
    kimix::unordered_map<int64_t, int32_t> matched_counts;
    if (candidates.empty()) {
        // Step 2: fractional-OR fallback when strict AND finds no documents.
        if (!allow_or_fallback || unique_tokens.size() <= 1) {
            return;
        }
        const double raw =
            static_cast<double>(unique_tokens.size()) * min_match_ratio;
        int32_t min_required = static_cast<int32_t>(std::ceil(raw));
        if (min_required < 1) {
            min_required = 1;
        }
        for (kimix::string_view token : unique_tokens) {
            auto it = _postings.find(token);
            if (it == _postings.end() || it->second.empty()) {
                continue;
            }
            for (const auto& kv : it->second) {
                auto mit = matched_counts.find(kv.first);
                if (mit == matched_counts.end()) {
                    matched_counts.emplace(kv.first, 1);
                } else {
                    mit->second += 1;
                }
            }
        }
        for (const auto& kv : matched_counts) {
            if (kv.second >= min_required) {
                candidates.push_back(kv.first);
            }
        }
        if (candidates.empty()) {
            return;
        }
        used_or_fallback = true;
    } else if (!all_tokens_present) {
        return;
    }

    const int64_t document_count = static_cast<int64_t>(_doc_lengths.size());
    const double average_length =
        document_count != 0
            ? static_cast<double>(_total_length) /
                  static_cast<double>(document_count)
            : 0.0;
    const int32_t n_query_tokens = static_cast<int32_t>(unique_tokens.size());

    kimix::vector<JsonlSearchHit> hits;
    hits.reserve(candidates.size());
    for (int64_t turn_id : candidates) {
        double score = 0.0;
        for (kimix::string_view token : unique_tokens) {
            auto it = _postings.find(token);
            if (it == _postings.end() || it->second.empty()) {
                continue;
            }
            const PostingMap& posting = it->second;
            auto pit = posting.find(turn_id);
            const uint32_t frequency =
                pit == posting.end() ? 0u : pit->second;
            if (frequency == 0) {
                continue;
            }
            const int64_t document_frequency =
                static_cast<int64_t>(posting.size());
            const double inverse_document_frequency = std::log(
                1.0 +
                (static_cast<double>(document_count - document_frequency) +
                 0.5) /
                    (static_cast<double>(document_frequency) + 0.5));
            auto lit = _doc_lengths.find(turn_id);
            const int64_t length = lit == _doc_lengths.end() ? 0 : lit->second;
            const double length_ratio =
                average_length != 0.0
                    ? static_cast<double>(length) / average_length
                    : 0.0;
            const double denominator =
                static_cast<double>(frequency) +
                kJsonlBM25K1 * (1.0 - kJsonlBM25B + kJsonlBM25B * length_ratio);
            if (denominator != 0.0) {
                score += inverse_document_frequency *
                         static_cast<double>(frequency) * (kJsonlBM25K1 + 1.0) /
                         denominator;
            }
        }
        if (used_or_fallback && n_query_tokens > 0) {
            auto mit = matched_counts.find(turn_id);
            const int32_t count = mit == matched_counts.end() ? 1 : mit->second;
            const double coverage =
                static_cast<double>(count) /
                static_cast<double>(n_query_tokens);
            score *= coverage;
        }
        hits.push_back({turn_id, score});
    }

    std::sort(hits.begin(), hits.end(),
              [](const JsonlSearchHit& a, const JsonlSearchHit& b) noexcept {
                  if (a.score != b.score) {
                      return a.score > b.score;
                  }
                  return a.turn_id < b.turn_id;
              });
    if (static_cast<int64_t>(hits.size()) > top_k) {
        hits.resize(static_cast<size_t>(top_k));
    }
    out = std::move(hits);
}

} // namespace search
} // namespace runtime
} // namespace kimix
