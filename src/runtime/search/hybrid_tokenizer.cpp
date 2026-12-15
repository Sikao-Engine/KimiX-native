/*
 * hybrid_tokenizer.cpp — implementation of the hybrid word/CJK tokenizer and
 * Porter stemmer (see header). Exact port of kimix/retrieval.py.
 */

#include <runtime/search/hybrid_tokenizer.h>

#include <runtime/tools/line_hash.h>

#include <cstdint>

namespace kimix {
namespace runtime {
namespace search {

namespace src_runtime_search_hybrid_tokenizer {

struct HybridCpRange {
    uint32_t lo;
    uint32_t hi;
};

// The 16 CJK/Hangul/Kana ranges of retrieval.py::is_cjk_char (lines 64-86),
// sorted by lo for binary search.
constexpr HybridCpRange kHybridCjkRanges[] = {
    {0x1100, 0x11FF},   // Hangul Jamo
    {0x3040, 0x309F},   // Hiragana
    {0x30A0, 0x30FF},   // Katakana
    {0x31C0, 0x31EF},   // CJK Strokes
    {0x3200, 0x32FF},   // Enclosed CJK Letters and Months
    {0x3400, 0x4DBF},   // Extension A
    {0x4E00, 0x9FFF},   // CJK Unified Ideographs
    {0xA960, 0xA97F},   // Hangul Jamo Extended-A
    {0xAC00, 0xD7AF},   // Hangul Syllables
    {0xD7B0, 0xD7FF},   // Hangul Jamo Extended-B
    {0xF900, 0xFAFF},   // CJK Compatibility Ideographs
    {0x20000, 0x2EBEF}, // Extensions B-F
    {0x2EBF0, 0x2EE5F}, // Extension I
    {0x2F800, 0x2FA1F}, // CJK Compatibility Ideographs Supplement
    {0x30000, 0x3134F}, // Extension G
    {0x31350, 0x323AF}, // Extension H
};

// Decode one WTF-8 code point at `pos`. Accepts 1-4 byte sequences including
// 3-byte lone surrogates (surrogatepass). An invalid lead/continuation byte
// decodes as U+FFFD (a separator: neither alnum nor CJK) and advances 1 byte;
// never reads past the end.
void hybrid_decode_wtf8(kimix::string_view s, size_t& pos, uint32_t& cp,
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

// ---------------------------------------------------------------------------
// Porter stemmer helpers (literal port of retrieval.py 2152-2358)
// ---------------------------------------------------------------------------

inline bool hybrid_is_vowel_char(char c) noexcept {
    return c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u';
}

// _is_vowel(ch, prev): ch in "aeiou" or (ch == "y" and prev != "" and
// prev not in "aeiou"). `has_prev` distinguishes the start of the word from
// a literal U+0000 byte (Python sees prev == "\x00" there, not "").
inline bool hybrid_is_vowel_with_prev(char ch, bool has_prev, char prev) noexcept {
    if (hybrid_is_vowel_char(ch)) {
        return true;
    }
    return ch == 'y' && has_prev && !hybrid_is_vowel_char(prev);
}

bool hybrid_ends_with(kimix::string_view s, kimix::string_view suffix) noexcept {
    if (suffix.size() > s.size()) {
        return false;
    }
    const size_t off = s.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        if (s[off + i] != suffix[i]) {
            return false;
        }
    }
    return true;
}

int32_t hybrid_measure(kimix::string_view stem) noexcept {
    if (stem.empty()) {
        return 0;
    }
    char prev_kind = hybrid_is_vowel_with_prev(stem[0], false, 0) ? 'V' : 'C';
    int32_t m = 0;
    for (size_t i = 1; i < stem.size(); ++i) {
        const char kind =
            hybrid_is_vowel_with_prev(stem[i], true, stem[i - 1]) ? 'V' : 'C';
        if (prev_kind == 'V' && kind == 'C') {
            ++m;
        }
        prev_kind = kind;
    }
    return m;
}

bool hybrid_has_vowel(kimix::string_view stem) noexcept {
    for (size_t i = 0; i < stem.size(); ++i) {
        const bool has_prev = i > 0;
        const char prev = has_prev ? stem[i - 1] : static_cast<char>(0);
        if (hybrid_is_vowel_with_prev(stem[i], has_prev, prev)) {
            return true;
        }
    }
    return false;
}

bool hybrid_ends_cvc(kimix::string_view word) noexcept {
    if (word.size() < 3) {
        return false;
    }
    const char a = word[word.size() - 3];
    const char b = word[word.size() - 2];
    const char c = word[word.size() - 1];
    if (c == 'w' || c == 'x' || c == 'y') {
        return false;
    }
    return !hybrid_is_vowel_char(a) && hybrid_is_vowel_char(b) && !hybrid_is_vowel_char(c);
}

struct HybridSuffixPair {
    kimix::string_view suffix;
    kimix::string_view repl;
};

// _PORTER_STEP2 sorted by -len(suffix) (stable order as in the reference).
constexpr HybridSuffixPair kHybridPorterStep2[] = {
    {"ational", "ate"}, {"ization", "ize"}, {"iveness", "ive"},
    {"fulness", "ful"}, {"ousness", "ous"}, {"tional", "tion"},
    {"biliti", "ble"},  {"entli", "ent"},   {"ousli", "ous"},
    {"ation", "ate"},   {"alism", "al"},    {"aliti", "al"},
    {"iviti", "ive"},   {"enci", "ence"},   {"anci", "ance"},
    {"izer", "ize"},    {"abli", "able"},   {"alli", "al"},
    {"ator", "ate"},    {"eli", "e"},
};

// _PORTER_STEP3 sorted by -len(suffix).
constexpr HybridSuffixPair kHybridPorterStep3[] = {
    {"icate", "ic"}, {"ative", ""}, {"alize", "al"}, {"iciti", "ic"},
    {"ical", "ic"},  {"ness", ""},  {"ful", ""},
};

// _PORTER_STEP4 sorted by -len(suffix).
constexpr kimix::string_view kHybridPorterStep4[] = {
    "ement", "ance", "ence", "able", "ible", "ment", "ant",
    "ent",   "ion",  "ism",  "ate",  "iti",  "ous",  "ive",
    "ize",   "al",   "er",   "ic",   "ou",
};

inline kimix::string_view hybrid_as_view(const kimix::string& s) noexcept {
    return kimix::string_view(s.data(), s.size());
}

inline void hybrid_replace_suffix(kimix::string& word, kimix::string_view suffix,
                           kimix::string_view repl) {
    word.resize(word.size() - suffix.size());
    word.append(repl.data(), repl.size());
}

} // namespace src_runtime_search_hybrid_tokenizer
using namespace src_runtime_search_hybrid_tokenizer;

bool is_cjk_cp(uint32_t cp) noexcept {
    size_t lo = 0;
    size_t hi = sizeof(kHybridCjkRanges) / sizeof(kHybridCjkRanges[0]);
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        const HybridCpRange& r = kHybridCjkRanges[mid];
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

void porter_stem_ascii(kimix::string_view word_in, kimix::string& out) {
    kimix::string word;
    word.resize(word_in.size());
    for (size_t i = 0; i < word_in.size(); ++i) {
        char c = word_in[i];
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
        word[i] = c;
    }
    if (word.size() <= 2) {
        out = std::move(word);
        return;
    }

    // Step 1a
    if (hybrid_ends_with(hybrid_as_view(word), "sses")) {
        hybrid_replace_suffix(word, "sses", "ss");
    } else if (hybrid_ends_with(hybrid_as_view(word), "ies")) {
        hybrid_replace_suffix(word, "ies", "i");
    } else if (hybrid_ends_with(hybrid_as_view(word), "ss")) {
        // pass
    } else if (hybrid_ends_with(hybrid_as_view(word), "s")) {
        word.pop_back();
    }

    // Step 1b
    bool step1b_done = false;
    if (hybrid_ends_with(hybrid_as_view(word), "eed")) {
        const size_t stem_len = word.size() - 3;
        const kimix::string_view stem(word.data(), stem_len);
        if (hybrid_measure(stem) > 0) {
            word.resize(stem_len);
            word.append("ee", 2);
        }
    } else if (hybrid_ends_with(hybrid_as_view(word), "ed")) {
        const size_t stem_len = word.size() - 2;
        const kimix::string_view stem(word.data(), stem_len);
        if (hybrid_has_vowel(stem)) {
            word.resize(stem_len);
            step1b_done = true;
        }
    } else if (hybrid_ends_with(hybrid_as_view(word), "ing")) {
        const size_t stem_len = word.size() - 3;
        const kimix::string_view stem(word.data(), stem_len);
        if (hybrid_has_vowel(stem)) {
            word.resize(stem_len);
            step1b_done = true;
        }
    }

    if (step1b_done) {
        if (hybrid_ends_with(hybrid_as_view(word), "at") ||
            hybrid_ends_with(hybrid_as_view(word), "bl") ||
            hybrid_ends_with(hybrid_as_view(word), "iz")) {
            word.append("e", 1);
        } else if (word.size() >= 2 &&
                   !hybrid_is_vowel_char(word[word.size() - 1]) &&
                   word[word.size() - 1] == word[word.size() - 2] &&
                   word[word.size() - 1] != 'l' &&
                   word[word.size() - 1] != 's' &&
                   word[word.size() - 1] != 'z') {
            word.pop_back();
        } else if (hybrid_measure(hybrid_as_view(word)) == 1 && hybrid_ends_cvc(hybrid_as_view(word))) {
            word.append("e", 1);
        }
    }

    // Step 1c
    if (hybrid_ends_with(hybrid_as_view(word), "y")) {
        const size_t stem_len = word.size() - 1;
        const kimix::string_view stem(word.data(), stem_len);
        if (hybrid_has_vowel(stem)) {
            word.resize(stem_len);
            word.append("i", 1);
        }
    }

    // Step 2 (longest suffix first)
    for (const HybridSuffixPair& p : kHybridPorterStep2) {
        if (hybrid_ends_with(hybrid_as_view(word), p.suffix)) {
            const size_t stem_len = word.size() - p.suffix.size();
            const kimix::string_view stem(word.data(), stem_len);
            if (hybrid_measure(stem) > 0) {
                word.resize(stem_len);
                word.append(p.repl.data(), p.repl.size());
            }
            break;
        }
    }

    // Step 3 (longest suffix first)
    for (const HybridSuffixPair& p : kHybridPorterStep3) {
        if (hybrid_ends_with(hybrid_as_view(word), p.suffix)) {
            const size_t stem_len = word.size() - p.suffix.size();
            const kimix::string_view stem(word.data(), stem_len);
            if (hybrid_measure(stem) > 0) {
                word.resize(stem_len);
                word.append(p.repl.data(), p.repl.size());
            }
            break;
        }
    }

    // Step 4 (longest suffix first)
    for (kimix::string_view suffix : kHybridPorterStep4) {
        if (hybrid_ends_with(hybrid_as_view(word), suffix)) {
            if (suffix == "ion") {
                if (word.size() > 3 &&
                    (word[word.size() - 4] == 's' ||
                     word[word.size() - 4] == 't')) {
                    const size_t stem_len = word.size() - 3;
                    const kimix::string_view stem(word.data(), stem_len);
                    if (hybrid_measure(stem) > 1) {
                        word.resize(stem_len);
                    }
                }
                break;
            }
            const size_t stem_len = word.size() - suffix.size();
            const kimix::string_view stem(word.data(), stem_len);
            if (hybrid_measure(stem) > 1) {
                word.resize(stem_len);
            }
            break;
        }
    }

    // Step 5a
    if (hybrid_ends_with(hybrid_as_view(word), "e")) {
        const size_t stem_len = word.size() - 1;
        const kimix::string_view stem(word.data(), stem_len);
        if (hybrid_measure(stem) > 1) {
            word.resize(stem_len);
        } else if (hybrid_measure(stem) == 1 && !hybrid_ends_cvc(stem)) {
            word.resize(stem_len);
        }
    }

    // Step 5b
    if (hybrid_measure(hybrid_as_view(word)) > 1 && word.size() >= 2 &&
        word[word.size() - 1] == word[word.size() - 2] &&
        word[word.size() - 1] == 'l') {
        word.pop_back();
    }

    out = std::move(word);
}

void hybrid_tokenize_normalized(kimix::string_view text, bool stem,
                                kimix::vector<kimix::string>& out) {
    out.clear();
    if (text.empty()) {
        return;
    }

    struct ByteSlice {
        const char* data;
        size_t len;
    };
    kimix::vector<ByteSlice> cjk;
    kimix::string latin;

    auto flush_cjk = [&]() {
        if (cjk.empty()) {
            return;
        }
        if (cjk.size() == 1) {
            out.emplace_back(cjk[0].data, cjk[0].len);
        } else {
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

    auto flush_latin = [&]() {
        if (latin.empty()) {
            return;
        }
        bool ascii_alpha = true;
        for (char c : latin) {
            const bool is_letter =
                (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
            if (!is_letter) {
                ascii_alpha = false;
                break;
            }
        }
        if (stem && ascii_alpha && latin.size() > 2) {
            kimix::string stemmed;
            porter_stem_ascii(kimix::string_view(latin.data(), latin.size()),
                              stemmed);
            out.push_back(std::move(stemmed));
        } else {
            out.push_back(latin);
        }
        latin.clear();
    };

    size_t pos = 0;
    while (pos < text.size()) {
        uint32_t cp = 0;
        size_t len = 1;
        hybrid_decode_wtf8(text, pos, cp, len);
        const char* ptr = text.data() + pos;
        if (is_cjk_cp(cp)) {
            flush_latin();
            cjk.push_back({ptr, len});
        } else if (tools::is_alnum_cp(cp)) {
            flush_cjk();
            latin.append(ptr, len);
        } else {
            flush_cjk();
            flush_latin();
        }
        pos += len;
    }
    flush_cjk();
    flush_latin();
}

} // namespace search
} // namespace runtime
} // namespace kimix
