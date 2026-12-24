// mem_diff.cpp — Deterministic Myers diff and line-span mapping.

#include <runtime/memory/mem_diff.h>
#include <runtime/memory/mem_hash.h>

namespace src_runtime_memory_mem_diff {
using namespace kimix::runtime::memory;

// Returns vector<char>: 'e' equal, 'd' delete, 'i' insert.
static kimix::vector<char> myers_ops_f_dif_dif2(const kimix::vector<KStr> &a, const kimix::vector<KStr> &b) {
    int64_t n = static_cast<int64_t>(a.size());
    int64_t m = static_cast<int64_t>(b.size());
    int64_t max_d = n + m;
    if (max_d == 0) return {};
    size_t size = static_cast<size_t>(2 * max_d + 3);
    int64_t offset = max_d + 1;
    kimix::vector<int64_t> v(size, 0);
    kimix::vector<kimix::vector<int64_t>> trace;
    trace.reserve(static_cast<size_t>(max_d + 1));

    auto backtrack = [&]() -> kimix::vector<char> {
        kimix::vector<char> ops;
        int64_t x = n, y = m;
        for (int64_t d = static_cast<int64_t>(trace.size()) - 1; d > 0; --d) {
            const auto &v_prev = trace[static_cast<size_t>(d - 1)];
            int64_t k = x - y;
            int64_t prev_k;
            if (k == -d || (k != d && v_prev[offset + k - 1] < v_prev[offset + k + 1])) prev_k = k + 1;
            else prev_k = k - 1;
            int64_t prev_x = v_prev[offset + prev_k];
            int64_t prev_y = prev_x - prev_k;
            while (x > prev_x && y > prev_y) { ops.push_back('e'); --x; --y; }
            if (x == prev_x) { ops.push_back('i'); --y; }
            else { ops.push_back('d'); --x; }
        }
        while (x > 0 && y > 0) { ops.push_back('e'); --x; --y; }
        while (x > 0) { ops.push_back('d'); --x; }
        while (y > 0) { ops.push_back('i'); --y; }
        std::reverse(ops.begin(), ops.end());
        return ops;
    };

    for (int64_t d = 0; d <= max_d; ++d) {
        for (int64_t k = -d; k <= d; k += 2) {
            int64_t x;
            if (k == -d || (k != d && v[offset + k - 1] < v[offset + k + 1])) x = v[offset + k + 1];
            else x = v[offset + k - 1] + 1;
            int64_t y = x - k;
            while (x < n && y < m && y >= 0 && a[static_cast<size_t>(x)] == b[static_cast<size_t>(y)]) {
                ++x; ++y;
            }
            v[offset + k] = x;
            if (x >= n && y >= m) {
                trace.push_back(v);
                return backtrack();
            }
        }
        trace.push_back(v);
    }
    return {};
}

static kimix::vector<KStr> slice_lines_f_dif_dif2(const kimix::vector<KStr> &lines, int64_t s, int64_t e) {
    // 1-based inclusive [s, e], assumes already validated s>=1, s<=len.
    kimix::vector<KStr> out;
    int64_t n = static_cast<int64_t>(lines.size());
    if (s < 1 || s > n || e < s) return out;
    int64_t hi = e < n ? e : n;
    out.reserve(static_cast<size_t>(hi - s + 1));
    for (int64_t i = s; i <= hi; ++i) out.push_back(lines[static_cast<size_t>(i - 1)]);
    return out;
}

static bool norm_at_f_dif_dif2(const kimix::vector<KStr> &new_lines, int64_t s, int64_t e, KStr &out_h) {
    int64_t n = static_cast<int64_t>(new_lines.size());
    if (s < 1 || e < s || s > n || e > n) return false;
    out_h = norm_hash_of_lines(slice_lines_f_dif_dif2(new_lines, s, e));
    return true;
}

} // namespace src_runtime_memory_mem_diff

using namespace src_runtime_memory_mem_diff;

namespace kimix::runtime::memory {

kimix::vector<DiffHunk> diff_hunks_from_texts(KStrView old_text, KStrView new_text) {
    auto a = split_lines(old_text);
    auto b = split_lines(new_text);
    int64_t n = static_cast<int64_t>(a.size());
    int64_t m = static_cast<int64_t>(b.size());
    if (a == b) return {};
    int64_t prefix = 0;
    while (prefix < n && prefix < m && a[static_cast<size_t>(prefix)] == b[static_cast<size_t>(prefix)]) ++prefix;
    int64_t suffix = 0;
    while (suffix < n - prefix && suffix < m - prefix &&
           a[static_cast<size_t>(n - 1 - suffix)] == b[static_cast<size_t>(m - 1 - suffix)]) ++suffix;

    kimix::vector<KStr> sub_a, sub_b;
    for (int64_t i = prefix; i < n - suffix; ++i) sub_a.push_back(a[static_cast<size_t>(i)]);
    for (int64_t i = prefix; i < m - suffix; ++i) sub_b.push_back(b[static_cast<size_t>(i)]);
    auto ops = myers_ops_f_dif_dif2(sub_a, sub_b);

    kimix::vector<DiffHunk> hunks;
    int64_t old_pos = prefix + 1;
    int64_t new_pos = prefix + 1;
    size_t i = 0;
    while (i < ops.size()) {
        if (ops[i] == 'e') { ++old_pos; ++new_pos; ++i; continue; }
        int64_t os = old_pos, ns = new_pos;
        int64_t d = 0, ins = 0;
        while (i < ops.size() && ops[i] != 'e') {
            if (ops[i] == 'd') { ++d; ++old_pos; }
            else { ++ins; ++new_pos; }
            ++i;
        }
        hunks.push_back(DiffHunk{os, d, ns, ins});
    }
    return hunks;
}

SpanMapResult map_span_lines(
    KStrView old_text,
    KStrView new_text,
    int64_t start_line,
    int64_t end_line,
    KStrView bound_norm_hash,
    KStrView bound_sig_hash,
    KStrView watch_scope) {
    (void)bound_sig_hash;
    SpanMapResult out;
    auto new_lines = split_lines(new_text);
    int64_t n_new = static_cast<int64_t>(new_lines.size());
    int64_t old_len = (end_line - start_line + 1) > 0 ? (end_line - start_line + 1) : 0;
    if (new_lines.empty()) {
        out.has_lines = false;
        out.match_state = "deleted";
        out.has_norm_hash = false;
        out.overlap_lines = old_len;
        out.overlap_ratio = old_len ? 1.0 : 0.0;
        return out;
    }

    auto hunks = diff_hunks_from_texts(old_text, new_text);
    int64_t overlap_lines = 0;
    for (const auto &h : hunks) {
        if (h.old_len <= 0) continue;
        int64_t lo = h.old_start > start_line ? h.old_start : start_line;
        int64_t hi_old = h.old_start + h.old_len - 1;
        int64_t hi = hi_old < end_line ? hi_old : end_line;
        if (hi >= lo) overlap_lines += (hi - lo + 1);
    }
    double overlap_ratio = old_len > 0 ? (static_cast<double>(overlap_lines) / static_cast<double>(old_len)) : 0.0;

    int64_t delta = 0;
    for (const auto &h : hunks) {
        if (h.old_start + h.old_len <= start_line) delta += (h.new_len - h.old_len);
    }
    int64_t cs = start_line + delta;
    int64_t ce = end_line + delta;
    int64_t cs_c = cs < 1 ? 1 : (cs > n_new + 1 ? n_new + 1 : cs);
    int64_t ce_c_tmp = ce < n_new ? ce : n_new;
    int64_t ce_c = ce_c_tmp < cs_c ? cs_c : ce_c_tmp;

    KStr obs_nh;
    bool has_obs = norm_at_f_dif_dif2(new_lines, cs_c, ce_c, obs_nh);
    bool watched_match = has_obs && !bound_norm_hash.empty() && obs_nh == bound_norm_hash;

    auto fill = [&](int64_t s, int64_t e, KStr st, bool has_h, KStr h) {
        SpanMapResult r;
        r.has_lines = true;
        r.start_line = s;
        r.end_line = e;
        r.match_state = std::move(st);
        r.has_norm_hash = has_h;
        r.norm_hash = std::move(h);
        r.overlap_lines = overlap_lines;
        r.overlap_ratio = overlap_ratio;
        return r;
    };

    if (overlap_lines == 0 && watched_match) {
        return fill(cs_c, ce_c, delta == 0 ? "unchanged" : "shifted", true, obs_nh);
    }

    struct PosPair { int64_t s, e; };
    kimix::vector<PosPair> found;
    if (watch_scope != "signature" && !bound_norm_hash.empty()) {
        int64_t lo_w = cs_c - 30 < 1 ? 1 : cs_c - 30;
        int64_t hi_max = cs_c > ce_c ? cs_c : ce_c;
        int64_t hi_w = (hi_max + 30) < n_new ? (hi_max + 30) : n_new;
        int64_t span_len = (end_line - start_line + 1) > 0 ? (end_line - start_line + 1) : 1;
        for (int64_t s = lo_w; s <= hi_w; ++s) {
            int64_t e = s + span_len - 1;
            if (e > n_new) break;
            KStr h;
            if (norm_at_f_dif_dif2(new_lines, s, e, h) && h == bound_norm_hash) {
                found.push_back(PosPair{s, e});
                if (found.size() > 1) break;
            }
        }
    }
    if (found.size() > 1) {
        return fill(found[0].s, found[0].e, "ambiguous", true, KStr(bound_norm_hash.data(), bound_norm_hash.size()));
    }
    if (found.size() == 1) {
        int64_t s0 = found[0].s, e0 = found[0].e;
        bool same = (s0 == start_line && e0 == end_line);
        return fill(s0, e0, same ? "unchanged" : "shifted", true, KStr(bound_norm_hash.data(), bound_norm_hash.size()));
    }
    if (watched_match) {
        return fill(cs_c, ce_c, (delta == 0 && cs_c == start_line) ? "unchanged" : "shifted", true, obs_nh);
    }
    if (cs_c > n_new) {
        SpanMapResult r = fill(cs_c, cs_c, "deleted", false, KStr());
        r.has_lines = false;
        r.overlap_lines = overlap_lines;
        r.overlap_ratio = overlap_ratio;
        return r;
    }
    KStr state = (overlap_lines > 0 && overlap_lines < old_len) ? "partial" : "modified";
    int64_t end_out = (ce_c >= cs_c) ? (ce_c < n_new ? ce_c : n_new) : cs_c;
    return fill(cs_c, end_out, state, has_obs, obs_nh);
}

} // namespace kimix::runtime::memory
