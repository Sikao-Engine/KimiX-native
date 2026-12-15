/*
 * hybrid_tokenizer.h — Hybrid word/CJK tokenizer + Porter stemmer
 * (kimix::runtime::search).
 *
 * Native port of the Python reference in kimi-agent
 * src/kimix/retrieval.py (new in commit afffefa79):
 *   - is_cjk_cp                 -> is_cjk_char (16 CJK/Hangul/Kana ranges,
 *                                  retrieval.py lines 64-86)
 *   - porter_stem_ascii         -> porter_stem + _ends_cvc + the
 *                                  _PORTER_STEP2/3/4 tables
 *                                  (retrieval.py lines 2152-2358)
 *   - hybrid_tokenize_normalized -> HybridWordCjkTokenizer.tokenize steps
 *                                  4-5 (retrieval.py lines 92-155)
 *
 * Caller responsibilities (documented policy, same as ngram_tokenizer.h):
 *   - .lower() and unicodedata.normalize("NFKC", ...) stay in Python (the
 *     runtime DLL has no Unicode case/normalization tables). The shim applies
 *     the reference order: camel-split -> .lower() -> (non-ASCII) NFKC.
 *   - The kernel receives UTF-8 bytes encoded with errors="surrogatepass"
 *     (WTF-8: 3-byte lone-surrogate sequences are decoded as code points and
 *     classified as separators, never alphanumeric and never CJK).
 *
 * CJK ranges NOTE: this predicate is the 16-range one of
 * retrieval.py::is_cjk_char. It is deliberately separate from the 9-range
 * jsonl_search predicate (jsonl_search.h) and from the other runtime CJK
 * tables: never share the tables between kernels.
 *
 * Pure C++ kernel: no Python includes; GIL released in the binding layer.
 */

#pragma once

#include <core/kimix_core.h>

namespace kimix {
namespace runtime {
namespace search {

// True when `cp` falls in one of the 16 CJK / Hangul / Kana ranges of
// retrieval.py::is_cjk_char.
KIMIX_RUNTIME_API bool is_cjk_cp(uint32_t cp) noexcept;

// Porter stemmer over an ASCII word. The kernel lowercases ASCII A-Z first
// (the reference's word.lower()); the shim routes non-ASCII words to the
// pure-Python mirror. `out` receives the stemmed word.
KIMIX_RUNTIME_API void porter_stem_ascii(kimix::string_view word,
                                        kimix::string& out);

// Hybrid word/CJK tokenizer over already-normalized text (lower + NFKC done
// by the caller; camel split done by the caller). Emits Latin/numeric word
// tokens (Porter-stemmed when `stem` is true and the word is ASCII alpha with
// length > 2) and CJK runs as unigrams (1 char) or overlapping bigrams
// (>= 2 chars), in reference flush order. `out` is cleared first.
KIMIX_RUNTIME_API void hybrid_tokenize_normalized(
    kimix::string_view normalized_text, bool stem,
    kimix::vector<kimix::string>& out);

} // namespace search
} // namespace runtime
} // namespace kimix
