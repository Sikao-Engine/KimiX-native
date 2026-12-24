/* mem_diff.h — Deterministic Myers line diff and hunk-based line-span projection. */

#pragma once

#include <runtime/memory/mem_common.h>

namespace kimix::runtime::memory {

struct DiffHunk {
    int64_t old_start = 0;
    int64_t old_len = 0;
    int64_t new_start = 0;
    int64_t new_len = 0;
};

kimix::vector<DiffHunk> diff_hunks_from_texts(KStrView old_text, KStrView new_text);

struct SpanMapResult {
    bool has_lines = false;
    int64_t start_line = 0;
    int64_t end_line = 0;
    KStr match_state{"deleted"};
    bool has_norm_hash = false;
    KStr norm_hash;
    int64_t overlap_lines = 0;
    double overlap_ratio = 0.0;
};

// bound_norm_hash empty => no bound hash. bound_sig_hash reserved (degrades to range).
SpanMapResult map_span_lines(
    KStrView old_text,
    KStrView new_text,
    int64_t start_line,
    int64_t end_line,
    KStrView bound_norm_hash,
    KStrView bound_sig_hash,
    KStrView watch_scope = "range");

} // namespace kimix::runtime::memory
