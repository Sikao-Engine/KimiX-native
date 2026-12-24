// mem_hash.cpp — xxh128 hashing and canonical line normalization.

#include <runtime/memory/mem_hash.h>

#ifndef XXH_INLINE_ALL
#define XXH_INLINE_ALL
#endif
#include <xxhash.h>
#include <charconv>

namespace src_runtime_memory_mem_hash {
using namespace kimix::runtime::memory;

static const char kHexDigits[] = "0123456789abcdef";

static KStr expand_indent_lead_f_hsh_hsh2(const KStr &line, KStr &rest_out) {
    // Expand leading spaces/tabs to 4-space stops; return expanded lead and rest.
    KStr lead;
    size_t col = 0;
    size_t idx = 0;
    while (idx < line.size()) {
        char ch = line[idx];
        if (ch == ' ') {
            lead.push_back(' ');
            col += 1;
            ++idx;
        } else if (ch == '\t') {
            size_t width = 4 - (col % 4);
            lead.append(width, ' ');
            col += width;
            ++idx;
        } else {
            break;
        }
    }
    rest_out.assign(line.data() + idx, line.size() - idx);
    return lead;
}

static bool line_is_blank_f_hsh_hsh2(const KStr &lead, const KStr &rest) {
    return lead.empty() && rest.empty();
}

static KStr strip_trailing_sp_tab_f_hsh_hsh2(KStrView s) {
    size_t n = s.size();
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t')) --n;
    return KStr(s.data(), n);
}

} // namespace src_runtime_memory_mem_hash

using namespace src_runtime_memory_mem_hash;

namespace kimix::runtime::memory {

KStr xxh128_hex(const void *data, size_t len) {
    XXH128_hash_t h = XXH3_128bits(data, len);
    XXH128_canonical_t canon;
    XXH128_canonicalFromHash(&canon, h);
    char out[32];
    for (int i = 0; i < 16; ++i) {
        unsigned char b = canon.digest[i];
        out[i * 2] = kHexDigits[(b >> 4) & 0xF];
        out[i * 2 + 1] = kHexDigits[b & 0xF];
    }
    return KStr(out, 32);
}

KStr blob_hash_bytes(const void *data, size_t len) {
    return KStr("xxh128:") + xxh128_hex(data, len);
}

kimix::vector<KStr> split_lines(KStrView text) {
    kimix::vector<KStr> parts;
    if (text.empty()) return parts;
    size_t start = 0;
    size_t i = 0;
    while (i < text.size()) {
        char c = text[i];
        if (c == '\n') {
            parts.emplace_back(text.data() + start, i - start);
            ++i;
            start = i;
        } else if (c == '\r') {
            parts.emplace_back(text.data() + start, i - start);
            if (i + 1 < text.size() && text[i + 1] == '\n') ++i;
            ++i;
            start = i;
        } else {
            ++i;
        }
    }
    // If text did not end with a line break, final segment [start, size) is a line.
    // Mirror Python re.split + pop: when text ends with newline, re.split produced a
    // trailing '' that Python popped. So append segment only if start < size OR text
    // did NOT end with newline. If text is non-empty and ends with newline, start == size.
    if (start < text.size()) {
        parts.emplace_back(text.data() + start, text.size() - start);
    } else if (text[text.size() - 1] != '\n' && text[text.size() - 1] != '\r') {
        parts.emplace_back(text.data() + start, text.size() - start);
    }
    // Edge: text = "a\n\n" -> splits ["a", ""] then pop -> ["a"]? Check Python:
    // re.split('\n', 'a\n\n') -> ['a', '', ''] -> pop -> ['a', '']. Our loop pushed 'a' then '' on second '\n',
    // start == size -> nothing appended -> ["a", ""]. Matches Python! text = "\n": loop pushed "" once,
    // start == size -> [""] -> Python re.split -> ['', ''] -> pop -> ['']. Matches!
    return parts;
}

Res<KStr> range_hash(KStrView text, int64_t start_line, int64_t end_line) {
    if (start_line < 1 || end_line < start_line) {
        return err_val<KStr>("validation_error", "Invalid line range [" + int_to_kstr(start_line) + ", " + int_to_kstr(end_line) + "]");
    }
    auto lines = split_lines(text);
    int64_t n = static_cast<int64_t>(lines.size());
    KStr joined;
    if (start_line <= n) {
        int64_t hi = end_line < n ? end_line : n;
        for (int64_t i = start_line; i <= hi; ++i) {
            if (i > start_line) joined.push_back('\n');
            joined.append(lines[static_cast<size_t>(i - 1)]);
        }
    }
    return ok_val(blob_hash(joined));
}

KStr norm_hash_of_lines(const kimix::vector<KStr> &slice) {
    kimix::vector<std::pair<KStr, KStr>> items;
    items.reserve(slice.size());
    for (const auto &raw : slice) {
        KStr cleaned = strip_trailing_sp_tab_f_hsh_hsh2(raw);
        KStr rest;
        KStr lead = expand_indent_lead_f_hsh_hsh2(cleaned, rest);
        items.emplace_back(std::move(lead), std::move(rest));
    }
    size_t s = 0, e = items.size();
    while (s < e && line_is_blank_f_hsh_hsh2(items[s].first, items[s].second)) ++s;
    while (e > s && line_is_blank_f_hsh_hsh2(items[e - 1].first, items[e - 1].second)) --e;
    if (s >= e) return blob_hash(KStrView(""));
    size_t min_indent = 0;
    bool found_ne = false;
    for (size_t i = s; i < e; ++i) {
        if (!line_is_blank_f_hsh_hsh2(items[i].first, items[i].second)) {
            if (!found_ne || items[i].first.size() < min_indent) min_indent = items[i].first.size();
            found_ne = true;
        }
    }
    KStr joined;
    for (size_t i = s; i < e; ++i) {
        if (i > s) joined.push_back('\n');
        const auto &pr = items[i];
        if (line_is_blank_f_hsh_hsh2(pr.first, pr.second)) continue;
        size_t cut = min_indent < pr.first.size() ? min_indent : pr.first.size();
        joined.append(pr.first.data() + cut, pr.first.size() - cut);
        joined.append(pr.second);
    }
    return blob_hash(joined);
}

Res<KStr> norm_hash(KStrView text, int64_t start_line, int64_t end_line) {
    if (start_line < 1 || end_line < start_line) {
        return err_val<KStr>("validation_error", "Invalid line range [" + int_to_kstr(start_line) + ", " + int_to_kstr(end_line) + "]");
    }
    auto lines = split_lines(text);
    int64_t n = static_cast<int64_t>(lines.size());
    kimix::vector<KStr> slice;
    if (start_line <= n) {
        int64_t hi = end_line < n ? end_line : n;
        slice.reserve(static_cast<size_t>(hi - start_line + 1));
        for (int64_t i = start_line; i <= hi; ++i) slice.push_back(lines[static_cast<size_t>(i - 1)]);
    }
    return ok_val(norm_hash_of_lines(slice));
}

KStr embed_source_hash(
    KStrView title,
    KStrView trigger_text,
    KStrView symptom_or_goal,
    KStrView rule_or_approach,
    const kimix::vector<KStr> &keywords,
    const kimix::vector<KStr> &anchor_paths_symbols) {
    kimix::vector<KStr> kw = keywords;
    kimix::vector<KStr> ap = anchor_paths_symbols;
    std::sort(kw.begin(), kw.end());
    std::sort(ap.begin(), ap.end());
    KStr kw_j, ap_j;
    for (size_t i = 0; i < kw.size(); ++i) { if (i) kw_j.push_back('\n'); kw_j.append(kw[i]); }
    for (size_t i = 0; i < ap.size(); ++i) { if (i) ap_j.push_back('\n'); ap_j.append(ap[i]); }
    KStr raw;
    KStrView parts[6] = {title, trigger_text, symptom_or_goal, rule_or_approach, KStrView(kw_j), KStrView(ap_j)};
    for (int i = 0; i < 6; ++i) {
        if (i) raw.push_back('\0');
        raw.append(parts[i].data(), parts[i].size());
    }
    return blob_hash(raw);
}

int64_t fts_rowid(KStrView memory_id) {
    KStr h = xxh128_hex(memory_id);
    uint64_t v = 0;
    std::from_chars(h.data(), h.data() + 16, v, 16);
    return static_cast<int64_t>(v & 0x7FFFFFFFFFFFFFFFULL);
}

} // namespace kimix::runtime::memory
