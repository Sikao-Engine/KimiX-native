/*
 * jsonl_search.h — JSONL history search kernels: tokenizer + BM25 index
 * (kimix::runtime::search).
 *
 * Native ports of the Python reference in kimi-agent
 * kimi-cli/src/kimi_cli/soul/jsonl_search.py (modified by commit afffefa79):
 *   - jsonl_is_cjk_cp           -> is_cjk (9 CJK ranges, lines 71-83)
 *   - jsonl_tokenize_normalized -> tokenize body / state machine (lines
 *                                  104-113):
 *                                    - CJK runs -> overlapping bigrams when
 *                                      run length >= 2; a 1-char run emits
 *                                      NOTHING;
 *                                    - word runs (isalnum or '_') -> emitted
 *                                      whole;
 *                                    - separator -> flush word, then cjk.
 *                                  The caller applies normalize_text()
 *                                  (unicodedata.normalize("NFKC", text).lower(),
 *                                  NFKC FIRST then lower) and passes UTF-8
 *                                  bytes ("surrogatepass" encoding / WTF-8).
 *   - JsonlSearchIndex          -> InvertedSearchIndex (lines 135-318):
 *                                  incremental postings, AND-first candidate
 *                                  intersection, fractional-OR fallback, BM25
 *                                  scoring (exact float operation order), and
 *                                  deterministic (-score, turn_id) ranking.
 *
 * CJK ranges NOTE: this predicate is the 9-range one of jsonl_search.py
 * (includes U+3000-U+303F, excludes the extended Hangul Jamo / CJK strokes /
 * enclosed letters ranges of the hybrid tokenizer). Keep it separate from
 * hybrid_tokenizer.h::is_cjk_cp.
 *
 * Unicode word characters: the Python reference tokenizes with the `regex`
 * package's [\p{L}\p{N}], which equals kimix::runtime::tools::is_alnum_cp
 * plus 27 newer-Unicode ranges matched by regex 2026.12.10 but not by Python
 * 3.15 str.isalnum() (kept in kJsonlRegexWordExtraRanges in the .cpp).
 * Lone surrogates (3-byte WTF-8) decode as code points, are neither CJK nor
 * word characters, and act as separators.
 *
 * Documented deviations: none in result semantics. Python's
 * InvertedSearchIndex wraps ranked hits back into turn dicts; the native
 * kernel returns only the ranked (turn_id, score) pairs.
 *
 * Pure C++ kernel: no Python includes; GIL released in the binding layer.
 */

#pragma once

#include <core/kimix_core.h>

namespace kimix {
namespace runtime {
namespace search {

// True when `cp` falls in one of the 9 CJK ranges of jsonl_search.py::is_cjk.
KIMIX_RUNTIME_API bool jsonl_is_cjk_cp(uint32_t cp) noexcept;

// Tokenize already-normalized text (NFKC + lower done by the caller). Emits
// word runs whole and CJK runs as overlapping bigrams (1-char runs emit
// nothing), in reference flush order. `out` is cleared first.
KIMIX_RUNTIME_API void jsonl_tokenize_normalized(
    kimix::string_view normalized_text, kimix::vector<kimix::string>& out);

// One ranked search hit: turn id + BM25 score (exact double).
struct JsonlSearchHit {
    int64_t turn_id;
    double score;
};

class KIMIX_RUNTIME_API JsonlSearchIndex {
public:
    JsonlSearchIndex() noexcept = default;
    ~JsonlSearchIndex() = default;
    JsonlSearchIndex(const JsonlSearchIndex&) = delete;
    JsonlSearchIndex& operator=(const JsonlSearchIndex&) = delete;

    // Add a document's tokens (multiplicity counted). Returns false when a
    // document with `turn_id` already exists (state unchanged) — the Python
    // Duplicate active turn ID ValueError is raised by the caller.
    bool add_document(int64_t turn_id,
                      kimix::span<const kimix::string_view> tokens) noexcept;

    // Search over `unique_tokens` (deduplicated, in order — the caller's
    // list(dict.fromkeys(tokens))). AND-first candidate intersection; when
    // empty, fractional-OR fallback (unless disabled or <= 1 token). Returns
    // hits ranked by (score desc, turn_id asc), truncated to top_k.
    // `out` is cleared first.
    void search(kimix::span<const kimix::string_view> unique_tokens,
                int64_t top_k, bool allow_or_fallback, double min_match_ratio,
                kimix::vector<JsonlSearchHit>& out) const noexcept;

    int64_t doc_count() const noexcept {
        return static_cast<int64_t>(_doc_lengths.size());
    }
    int64_t total_length() const noexcept { return _total_length; }
    // Token count of `turn_id`; 0 when the document is absent.
    int64_t doc_length(int64_t turn_id) const noexcept;
    bool has_document(int64_t turn_id) const noexcept;
    void reset() noexcept;

private:
    // Heterogeneous hash/equality: lets maps keyed by kimix::string be looked
    // up with a borrowed kimix::string_view (no temporary allocation).
    struct TransparentStringHash {
        using is_transparent = void;
        size_t operator()(kimix::string_view sv) const noexcept {
            return static_cast<size_t>(kimix::hash64(sv.data(), sv.size()));
        }
        size_t operator()(const kimix::string& s) const noexcept {
            return static_cast<size_t>(kimix::hash64(s.data(), s.size()));
        }
    };
    struct TransparentStringEq {
        using is_transparent = void;
        bool operator()(kimix::string_view a,
                        kimix::string_view b) const noexcept {
            return a == b;
        }
    };

    using PostingMap = kimix::unordered_map<int64_t, uint32_t>;
    using PostingsByTerm =
        kimix::unordered_map<kimix::string, PostingMap, TransparentStringHash,
                             TransparentStringEq>;

    PostingsByTerm _postings;
    kimix::unordered_map<int64_t, int64_t> _doc_lengths;
    int64_t _total_length = 0;
};

} // namespace search
} // namespace runtime
} // namespace kimix
