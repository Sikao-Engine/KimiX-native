/* mem_tokenize.h — Identifier, CJK bigram/trigram tokenization, and safe FTS5 queries. */

#pragma once

#include <runtime/memory/mem_common.h>

namespace kimix::runtime::memory {

kimix::vector<KStr> identifier_tokens(KStrView text);
kimix::vector<KStr> ngram_tokens(KStrView text, size_t cap = 4096);

KStr build_word_match_query(KStrView query, const kimix::vector<KStr> &keywords = {});

// Returns {match_expr, like_fallback_query} — exactly one is non-empty when query non-blank.
std::pair<KStr, KStr> build_ngram_match_query(KStrView query);

KStr like_pattern(KStrView query);

KStr body_text_for_indexing(KStrView kind, const yyjson_val *body);

} // namespace kimix::runtime::memory
