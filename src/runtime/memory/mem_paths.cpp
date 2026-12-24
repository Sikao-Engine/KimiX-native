// mem_paths.cpp — POSIX path normalization and memoized glob matching.

#include <runtime/memory/mem_paths.h>

namespace src_runtime_memory_mem_paths {
using namespace kimix::runtime::memory;

static KStr lower_ascii_f_pth_pth2(KStrView s) {
    KStr out(s.data(), s.size());
    for (size_t i = 0; i < out.size(); ++i) {
        if (out[i] >= 'A' && out[i] <= 'Z') out[i] = static_cast<char>(out[i] - 'A' + 'a');
    }
    return out;
}

static bool is_reserved_win_name_f_pth_pth2(KStrView seg) {
    KStr low = lower_ascii_f_pth_pth2(seg);
    KStr stem = low;
    size_t dot = low.find('.');
    if (dot != KStr::npos) stem = ksub(low, 0, dot);
    if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul") return true;
    if (stem.size() == 4 && (stem[0] == 'c' && stem[1] == 'o' && stem[2] == 'm') && stem[3] >= '1' && stem[3] <= '9') return true;
    if (stem.size() == 4 && (stem[0] == 'l' && stem[1] == 'p' && stem[2] == 't') && stem[3] >= '1' && stem[3] <= '9') return true;
    return false;
}

static KStr normalize_slashes_f_pth_pth2(KStrView p) {
    KStr out(p.data(), p.size());
    for (size_t i = 0; i < out.size(); ++i) if (out[i] == '\\') out[i] = '/';
    return out;
}

static KStr lstrip_dots_slashes_f_pth_pth2(KStrView p) {
    KStr s = normalize_slashes_f_pth_pth2(p);
    size_t i = 0;
    while (i < s.size() && (s[i] == '.' || s[i] == '/')) ++i;
    return ksub_all(s, i);
}

// Compile glob pattern to token sequence for deterministic DP matching.
struct GlobTok {
    enum Type { StarAny, StarNoSlash, StarPrefixDirs, QChar, Lit, Class } type;
    KStr lit;                  // for Lit or raw class body
    bool class_neg = false;
    uint32_t class_lo = 0, class_hi = 0; // unused simple range list below
    kimix::vector<std::pair<uint32_t, uint32_t>> ranges;
};

static bool parse_class_f_pth_pth2(const KStr &pat, size_t open_pos, GlobTok &tok, size_t &next_pos) {
    // Python _glob_to_regex class logic: find closing ']' honoring leading !/^ and literal ']' first.
    size_t n = pat.size();
    size_t j = open_pos + 1;
    if (j < n && (pat[j] == '!' || pat[j] == '^')) ++j;
    if (j < n && pat[j] == ']') ++j;
    while (j < n && pat[j] != ']') ++j;
    if (j >= n) {
        tok.type = GlobTok::Lit;
        tok.lit = "[";
        next_pos = open_pos + 1;
        return true;
    }
    tok.type = GlobTok::Class;
    KStr inner = ksub(pat, open_pos + 1, j - (open_pos + 1));
    tok.class_neg = false;
    size_t p = 0;
    if (!inner.empty() && (inner[0] == '!' || inner[0] == '^')) { tok.class_neg = true; p = 1; }
    while (p < inner.size()) {
        uint32_t a = 0, b = 0;
        // Parse first char (backslash escapes literal char in Python regex via replace).
        if (inner[p] == '\\' && p + 1 < inner.size()) { a = static_cast<unsigned char>(inner[p + 1]); p += 2; }
        else { U8Char u = utf8_decode_at(inner, p); a = u.cp; p += u.len ? u.len : 1; }
        if (p + 1 < inner.size() && inner[p] == '-' && inner[p + 1] != ']') {
            ++p; // skip '-'
            if (inner[p] == '\\' && p + 1 < inner.size()) { b = static_cast<unsigned char>(inner[p + 1]); p += 2; }
            else { U8Char u2 = utf8_decode_at(inner, p); b = u2.cp; p += u2.len ? u2.len : 1; }
        } else {
            b = a;
        }
        tok.ranges.emplace_back(a, b);
    }
    next_pos = j + 1;
    return true;
}

static bool class_match_f_pth_pth2(const GlobTok &tok, uint32_t cp) {
    bool hit = false;
    for (const auto &r : tok.ranges) if (cp >= r.first && cp <= r.second) { hit = true; break; }
    return tok.class_neg ? !hit : hit;
}

struct GlobCompiled {
    kimix::vector<GlobTok> toks;
    KStr pat;
    KStr str;
    kimix::map<uint64_t, int> memo; // 1=true, 0=false
};

static bool dp_match_f_pth_pth2(GlobCompiled &gc, size_t ti, size_t si) {
    uint64_t key = (static_cast<uint64_t>(ti) << 32) | static_cast<uint64_t>(si);
    auto it = gc.memo.find(key);
    if (it != gc.memo.end()) return it->second != 0;
    if (ti >= gc.toks.size()) {
        bool res = (si == gc.str.size());
        gc.memo[key] = res ? 1 : 0;
        return res;
    }
    const GlobTok &t = gc.toks[ti];
    bool res = false;
    if (t.type == GlobTok::StarAny || t.type == GlobTok::StarPrefixDirs) {
        // '**' bare matches .* (any bytes); '**/' prefix matches zero or more segments.
        if (t.type == GlobTok::StarPrefixDirs) {
            // Zero-dir option:
            if (dp_match_f_pth_pth2(gc, ti + 1, si)) res = true;
            else {
                // Consume up to next '/' inclusive and retry same token (or recurse via .* semantics):
                // Equivalent to (?:.*/)? via greedy/DP closure: step over any char, allowing '/' to finish prefix.
                size_t s2 = si;
                while (s2 < gc.str.size() && !res) {
                    size_t next_s = utf8_next(gc.str, s2);
                    if (gc.str[s2] == '/') {
                        if (dp_match_f_pth_pth2(gc, ti + 1, next_s)) { res = true; break; }
                    }
                    s2 = next_s;
                }
            }
        } else {
            // .* : try zero or consume one codepoint and stay on same token.
            if (dp_match_f_pth_pth2(gc, ti + 1, si)) res = true;
            else if (si < gc.str.size()) res = dp_match_f_pth_pth2(gc, ti, utf8_next(gc.str, si));
        }
    } else if (t.type == GlobTok::StarNoSlash) {
        if (dp_match_f_pth_pth2(gc, ti + 1, si)) res = true;
        else if (si < gc.str.size() && gc.str[si] != '/') res = dp_match_f_pth_pth2(gc, ti, utf8_next(gc.str, si));
    } else if (t.type == GlobTok::QChar) {
        if (si < gc.str.size() && gc.str[si] != '/') {
            size_t next_s = utf8_next(gc.str, si);
            res = dp_match_f_pth_pth2(gc, ti + 1, next_s);
        }
    } else if (t.type == GlobTok::Lit) {
        if (si < gc.str.size() && gc.str[si] == t.lit[0]) {
            res = dp_match_f_pth_pth2(gc, ti + 1, si + 1);
        }
    } else if (t.type == GlobTok::Class) {
        if (si < gc.str.size() && gc.str[si] != '/') {
            U8Char u = utf8_decode_at(gc.str, si);
            if (class_match_f_pth_pth2(t, u.cp)) res = dp_match_f_pth_pth2(gc, ti + 1, si + (u.len ? u.len : 1));
        }
    }
    gc.memo[key] = res ? 1 : 0;
    return res;
}

} // namespace src_runtime_memory_mem_paths

using namespace src_runtime_memory_mem_paths;

namespace kimix::runtime::memory {

Res<KStr> normalize_repo_path(KStrView path, bool allow_glob) {
    KStr p = normalize_slashes_f_pth_pth2(path);
    // Trim leading/trailing whitespace (Python .strip()).
    size_t a = 0, b = p.size();
    auto is_ws = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; };
    while (a < b && is_ws(p[a])) ++a;
    while (b > a && is_ws(p[b - 1])) --b;
    p = ksub(p, a, b - a);
    while (p.size() >= 2 && p[0] == '.' && p[1] == '/') p = ksub_all(p, 2);
    if (p.empty() || p[0] == '/') {
        return err_val<KStr>("validation_error", "Path must be repository-relative: " + p);
    }
    if (p.size() >= 2 && ((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) && p[1] == ':') {
        return err_val<KStr>("validation_error", "Path must be repository-relative (drive): " + p);
    }
    kimix::vector<KStr> clean;
    size_t start = 0;
    for (size_t i = 0; i <= p.size(); ++i) {
        if (i == p.size() || p[i] == '/') {
            KStr seg = ksub(p, start, i - start);
            start = i + 1;
            if (seg.empty() || seg == ".") continue;
            if (seg == "..") return err_val<KStr>("validation_error", "Path traversal is not allowed: " + p);
            if (!allow_glob && is_reserved_win_name_f_pth_pth2(seg)) {
                return err_val<KStr>("validation_error", "Reserved device filename not allowed: " + seg);
            }
            clean.push_back(std::move(seg));
        }
    }
    if (clean.empty()) return err_val<KStr>("validation_error", "Empty repository path");
    KStr out;
    for (size_t i = 0; i < clean.size(); ++i) {
        if (i) out.push_back('/');
        out.append(clean[i]);
    }
    return ok_val(std::move(out));
}

bool path_glob_match(KStrView pattern, KStrView path) {
    KStr pat = lstrip_dots_slashes_f_pth_pth2(pattern);
    GlobCompiled gc;
    gc.pat = pat;
    gc.str = lstrip_dots_slashes_f_pth_pth2(path);
    size_t i = 0;
    while (i < pat.size()) {
        char ch = pat[i];
        if (ch == '*') {
            if (i + 1 < pat.size() && pat[i + 1] == '*') {
                i += 2;
                if (i < pat.size() && pat[i] == '/') {
                    GlobTok t{GlobTok::StarPrefixDirs};
                    gc.toks.push_back(t);
                    ++i;
                } else {
                    GlobTok t{GlobTok::StarAny};
                    gc.toks.push_back(t);
                }
                continue;
            }
            gc.toks.push_back(GlobTok{GlobTok::StarNoSlash});
        } else if (ch == '?') {
            gc.toks.push_back(GlobTok{GlobTok::QChar});
        } else if (ch == '[') {
            GlobTok t{GlobTok::Class};
            size_t next_p = i + 1;
            parse_class_f_pth_pth2(pat, i, t, next_p);
            gc.toks.push_back(std::move(t));
            i = next_p;
            continue;
        } else {
            gc.toks.push_back(GlobTok{GlobTok::Lit, KStr(1, ch)});
        }
        ++i;
    }
    return dp_match_f_pth_pth2(gc, 0, 0);
}

} // namespace kimix::runtime::memory
