/* mem_hash.h — xxh128 content hashing, line normalization, fts rowids. Pure C++20. */

#pragma once

#include <runtime/memory/mem_common.h>

namespace kimix::runtime::memory {

KStr xxh128_hex(const void *data, size_t len);
inline KStr xxh128_hex(KStrView s) { return xxh128_hex(s.data(), s.size()); }

KStr blob_hash_bytes(const void *data, size_t len);
inline KStr blob_hash(KStrView data) { return blob_hash_bytes(data.data(), data.size()); }

kimix::vector<KStr> split_lines(KStrView text);

Res<KStr> range_hash(KStrView text, int64_t start_line, int64_t end_line);
Res<KStr> norm_hash(KStrView text, int64_t start_line, int64_t end_line);

// Compute norm hash directly over an already-extracted contiguous line slice.
KStr norm_hash_of_lines(const kimix::vector<KStr> &slice);

KStr embed_source_hash(
    KStrView title,
    KStrView trigger_text,
    KStrView symptom_or_goal,
    KStrView rule_or_approach,
    const kimix::vector<KStr> &keywords,
    const kimix::vector<KStr> &anchor_paths_symbols);

int64_t fts_rowid(KStrView memory_id);

} // namespace kimix::runtime::memory
