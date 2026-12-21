/*
 * security.cpp - Security kernels (redaction, env scrub, workdir, bounded append).
 *
 * Exact port of kimi-agent commit 0582e09 "Study from hermes":
 *   src/kimix/tools/security.py        (redact_sensitive_output, scrub_child_env,
 *                                       validate_workdir)
 *   src/kimix/tools/background/utils.py (bounded_append)
 *
 * redact_sensitive_output replicates the reference's 12 chained `regex`
 * substitutions with hand-rolled ASCII scanners (see security.h). The
 * scanners are exact for pure-ASCII input; callers route non-ASCII input to
 * the pure-Python mirror.
 *
 * validate_workdir replicates Python's `{char!r}` in the error message using
 * a generated table of non-printable code points (categories Cc/Cf/Cs/Co/Cn/
 * Zl/Zp and non-space Zs) from Python 3.14 (Unicode 16.0) -- the same data
 * str.isprintable() is built on, so repr parity holds for arbitrary UTF-8.
 */

#include <runtime/tools/security.h>

#include <runtime/common/utf8.h>

#include <array>
#include <cstdio>
#include <cstring>

namespace kimix {
namespace runtime {
namespace tools {

namespace src_runtime_tools_security {

// ---- ASCII character classes (bit-exact with `regex` on ASCII input) ----

inline bool sec_is_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

// ASCII \w = [A-Za-z0-9_].
inline bool sec_is_word(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

inline char sec_lower_ascii(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c;
}

inline bool sec_eq_ci(char a, char b) noexcept { return sec_lower_ascii(a) == sec_lower_ascii(b); }

// Case-(in)sensitive literal match at `pos`.
bool sec_match_lit(kimix::string_view t, size_t pos, kimix::string_view lit,
               bool ci) noexcept {
    if (pos + lit.size() > t.size()) {
        return false;
    }
    for (size_t i = 0; i < lit.size(); ++i) {
        if (ci ? !sec_eq_ci(t[pos + i], lit[i]) : t[pos + i] != lit[i]) {
            return false;
        }
    }
    return true;
}

// A non-overlapping regex match (leftmost; scan resumes after each match end).
struct RedactMatch {
    size_t start = 0; // match start
    size_t end = 0;   // match end (exclusive)
    size_t g1s = 0;   // group(1) span (URL userinfo scheme / quoted key)
    size_t g1e = 0;
    char quote = 0;   // group(2) quote char for quoted assignments
};

using Finder = bool (*)(kimix::string_view text, size_t from, RedactMatch& m);

enum class RedactStyle {
    fixed,        // "[REDACTED]"
    url_userinfo, // group(1) + "[REDACTED]" + "@" (reference _mask_userinfo)
    quoted,       // group(1) + quote + "[REDACTED]" + quote
};

// Apply a redaction to every leftmost non-overlapping match.
kimix::string sub_all(kimix::string_view text, Finder finder, RedactStyle style) {
    kimix::string out;
    out.reserve(text.size());
    size_t pos = 0;
    RedactMatch m;
    while (pos < text.size()) {
        if (finder(text, pos, m)) {
            out.append(text.data() + pos, m.start - pos);
            if (style == RedactStyle::url_userinfo) {
                out.append(text.data() + m.g1s, m.g1e - m.g1s);
                out.append("[REDACTED]");
                out.append("@");
            } else if (style == RedactStyle::quoted) {
                out.append(text.data() + m.g1s, m.g1e - m.g1s);
                out.push_back(m.quote);
                out.append("[REDACTED]");
                out.push_back(m.quote);
            } else {
                out.append("[REDACTED]");
            }
            pos = m.end;
        } else {
            out.append(text.data() + pos, text.size() - pos);
            break;
        }
    }
    return out;
}

// ---- individual redaction finders (reference pattern order preserved) ----

// (?i)(https?://)[^/\s@]+@
bool find_url_userinfo(kimix::string_view t, size_t from, RedactMatch& m) noexcept {
    for (size_t pos = from; pos < t.size(); ++pos) {
        size_t scheme_len = 0;
        if (sec_match_lit(t, pos, "http://", true)) {
            scheme_len = 7;
        } else if (sec_match_lit(t, pos, "https://", true)) {
            scheme_len = 8;
        }
        if (scheme_len == 0) {
            continue;
        }
        size_t i = pos + scheme_len;
        size_t j = i;
        while (j < t.size() && t[j] != '/' && !sec_is_space(t[j]) && t[j] != '@') {
            ++j;
        }
        if (j == i || j >= t.size() || t[j] != '@') {
            continue;
        }
        m.start = pos;
        m.end = j + 1;
        m.g1s = pos;
        m.g1e = pos + scheme_len;
        return true;
    }
    return false;
}

// eyJ[A-Za-z0-9_-]{8,}\.[A-Za-z0-9_-]{8,}\.[A-Za-z0-9_-]{6,}
inline bool is_jwt_char(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-';
}

bool find_jwt(kimix::string_view t, size_t from, RedactMatch& m) noexcept {
    for (size_t pos = from; pos < t.size(); ++pos) {
        if (!sec_match_lit(t, pos, "eyJ", false)) {
            continue;
        }
        size_t i = pos + 3;
        size_t j = i;
        while (j < t.size() && is_jwt_char(t[j])) {
            ++j;
        }
        if (j - i < 8 || j >= t.size() || t[j] != '.') {
            continue;
        }
        size_t i2 = j + 1;
        size_t j2 = i2;
        while (j2 < t.size() && is_jwt_char(t[j2])) {
            ++j2;
        }
        if (j2 - i2 < 8 || j2 >= t.size() || t[j2] != '.') {
            continue;
        }
        size_t i3 = j2 + 1;
        size_t j3 = i3;
        while (j3 < t.size() && is_jwt_char(t[j3])) {
            ++j3;
        }
        if (j3 - i3 < 6) {
            continue;
        }
        m.start = pos;
        m.end = j3;
        return true;
    }
    return false;
}

// PEM DOTALL lazy: -----BEGIN <prefix>? PRIVATE KEY----- .*? -----END <prefix>? PRIVATE KEY-----
size_t pem_prefix_len(kimix::string_view t, size_t pos) noexcept {
    if (sec_match_lit(t, pos, "RSA ", false)) {
        return 4;
    }
    if (sec_match_lit(t, pos, "EC ", false)) {
        return 3;
    }
    if (sec_match_lit(t, pos, "OPENSSH ", false)) {
        return 8;
    }
    if (sec_match_lit(t, pos, "DSA ", false)) {
        return 4;
    }
    if (sec_match_lit(t, pos, "ENCRYPTED ", false)) {
        return 10;
    }
    return 0;
}

bool find_pem(kimix::string_view t, size_t from, RedactMatch& m) noexcept {
    for (size_t pos = from; pos < t.size(); ++pos) {
        if (!sec_match_lit(t, pos, "-----BEGIN ", false)) {
            continue;
        }
        size_t p = pos + 11; // strlen("-----BEGIN ")
        p += pem_prefix_len(t, p);
        if (!sec_match_lit(t, p, "PRIVATE KEY-----", false)) {
            continue;
        }
        const size_t begin_end = p + 16; // strlen("PRIVATE KEY-----")
        // Lazy .*? -> the FIRST valid END header at/after begin_end.
        for (size_t q = begin_end; q < t.size(); ++q) {
            if (!sec_match_lit(t, q, "-----END ", false)) {
                continue;
            }
            size_t q2 = q + 9; // strlen("-----END ")
            q2 += pem_prefix_len(t, q2);
            if (sec_match_lit(t, q2, "PRIVATE KEY-----", false)) {
                m.start = pos;
                m.end = q2 + 16;
                return true;
            }
        }
        // No END after this BEGIN: no later match can start inside it.
        pos = begin_end;
    }
    return false;
}

// github_pat_[A-Za-z0-9_]{20,}
bool find_github_pat(kimix::string_view t, size_t from, RedactMatch& m) noexcept {
    for (size_t pos = from; pos < t.size(); ++pos) {
        if (!sec_match_lit(t, pos, "github_pat_", false)) {
            continue;
        }
        size_t i = pos + 11;
        size_t j = i;
        while (j < t.size() && sec_is_word(t[j])) {
            ++j;
        }
        if (j - i < 20) {
            continue;
        }
        m.start = pos;
        m.end = j;
        return true;
    }
    return false;
}

// gh[pousr]_[A-Za-z0-9]{20,}
bool find_github_token(kimix::string_view t, size_t from, RedactMatch& m) noexcept {
    for (size_t pos = from; pos + 3 < t.size(); ++pos) {
        if (t[pos] != 'g' || t[pos + 1] != 'h') {
            continue;
        }
        const char c = t[pos + 2];
        if (c != 'p' && c != 'o' && c != 'u' && c != 's' && c != 'r') {
            continue;
        }
        if (t[pos + 3] != '_') {
            continue;
        }
        size_t i = pos + 4;
        size_t j = i;
        while (j < t.size() && ((t[j] >= 'a' && t[j] <= 'z') ||
                                (t[j] >= 'A' && t[j] <= 'Z') ||
                                (t[j] >= '0' && t[j] <= '9'))) {
            ++j;
        }
        if (j - i < 20) {
            continue;
        }
        m.start = pos;
        m.end = j;
        return true;
    }
    return false;
}

// glpat-[A-Za-z0-9_-]{15,}
bool find_gitlab(kimix::string_view t, size_t from, RedactMatch& m) noexcept {
    for (size_t pos = from; pos < t.size(); ++pos) {
        if (!sec_match_lit(t, pos, "glpat-", false)) {
            continue;
        }
        size_t i = pos + 6;
        size_t j = i;
        while (j < t.size() && is_jwt_char(t[j])) {
            ++j;
        }
        if (j - i < 15) {
            continue;
        }
        m.start = pos;
        m.end = j;
        return true;
    }
    return false;
}

// AKIA[0-9A-Z]{16}
bool find_akia(kimix::string_view t, size_t from, RedactMatch& m) noexcept {
    for (size_t pos = from; pos < t.size(); ++pos) {
        if (!sec_match_lit(t, pos, "AKIA", false)) {
            continue;
        }
        size_t i = pos + 4;
        size_t j = i;
        while (j < t.size() && ((t[j] >= '0' && t[j] <= '9') ||
                                (t[j] >= 'A' && t[j] <= 'Z'))) {
            ++j;
        }
        if (j - i < 16) {
            continue;
        }
        m.start = pos;
        m.end = i + 16; // exactly 16 chars
        return true;
    }
    return false;
}

// (?i)(authorization|x-api-key|apikey|proxy-authorization)\s*[:=]\s*(?:bearer\s+)?[^\s,;]+
bool find_auth_header(kimix::string_view t, size_t from, RedactMatch& m) noexcept {
    for (size_t pos = from; pos < t.size(); ++pos) {
        size_t key_len = 0;
        if (sec_match_lit(t, pos, "authorization", true)) {
            key_len = 13;
        } else if (sec_match_lit(t, pos, "x-api-key", true)) {
            key_len = 9;
        } else if (sec_match_lit(t, pos, "apikey", true)) {
            key_len = 6;
        } else if (sec_match_lit(t, pos, "proxy-authorization", true)) {
            key_len = 19;
        }
        if (key_len == 0) {
            continue;
        }
        size_t i = pos + key_len;
        while (i < t.size() && sec_is_space(t[i])) {
            ++i;
        }
        if (i >= t.size() || (t[i] != ':' && t[i] != '=')) {
            continue;
        }
        ++i;
        while (i < t.size() && sec_is_space(t[i])) {
            ++i;
        }
        // (?:bearer\s+)? -- greedy; requires at least one whitespace after.
        if (sec_match_lit(t, i, "bearer", true)) {
            size_t k = i + 6;
            if (k < t.size() && sec_is_space(t[k])) {
                while (k < t.size() && sec_is_space(t[k])) {
                    ++k;
                }
                i = k;
            }
        }
        size_t j = i;
        while (j < t.size() && !sec_is_space(t[j]) && t[j] != ',' && t[j] != ';') {
            ++j;
        }
        if (j == i) {
            continue;
        }
        m.start = pos;
        m.end = j;
        return true;
    }
    return false;
}

// (?i)\b(password|passwd|secret|token|api[_-]?key|access[_-]?key)
//     \s*[=:]\s*(['\"]?)[^\s'\";]{6,}\2
bool find_assignment(kimix::string_view t, size_t from, RedactMatch& m) noexcept {
    for (size_t pos = from; pos < t.size(); ++pos) {
        if (pos > 0 && sec_is_word(t[pos - 1])) {
            continue; // \b before the keyword
        }
        size_t key_len = 0;
        if (sec_match_lit(t, pos, "password", true)) {
            key_len = 8;
        } else if (sec_match_lit(t, pos, "passwd", true)) {
            key_len = 6;
        } else if (sec_match_lit(t, pos, "secret", true)) {
            key_len = 6;
        } else if (sec_match_lit(t, pos, "token", true)) {
            key_len = 5;
        } else if (sec_match_lit(t, pos, "apikey", true)) {
            key_len = 6;
        } else if (sec_match_lit(t, pos, "api_key", true)) {
            key_len = 7;
        } else if (sec_match_lit(t, pos, "api-key", true)) {
            key_len = 7;
        } else if (sec_match_lit(t, pos, "accesskey", true)) {
            key_len = 9;
        } else if (sec_match_lit(t, pos, "access_key", true)) {
            key_len = 10;
        } else if (sec_match_lit(t, pos, "access-key", true)) {
            key_len = 10;
        }
        if (key_len == 0) {
            continue;
        }
        size_t i = pos + key_len;
        while (i < t.size() && sec_is_space(t[i])) {
            ++i;
        }
        if (i >= t.size() || (t[i] != ':' && t[i] != '=')) {
            continue;
        }
        ++i;
        while (i < t.size() && sec_is_space(t[i])) {
            ++i;
        }
        char quote = 0;
        if (i < t.size() && (t[i] == '\'' || t[i] == '"')) {
            quote = t[i];
            ++i;
        }
        size_t j = i;
        while (j < t.size() && !sec_is_space(t[j]) && t[j] != '\'' && t[j] != '"' &&
               t[j] != ';') {
            ++j;
        }
        if (j - i < 6) {
            continue;
        }
        // Backreference \2: the captured quote char (if any).  The value run
        // excludes quotes, so no backtracking can relocate the boundary.
        if (quote != 0) {
            if (j >= t.size() || t[j] != quote) {
                continue;
            }
            m.start = pos;
            m.end = j + 1;
        } else {
            m.start = pos;
            m.end = j;
        }
        return true;
    }
    return false;
}

// (?i)(["'](?:password|passwd|secret|token|api[_-]?key|access[_-]?key)["']\s*:\s*)
//     (["'])([^"']+)\2
bool find_quoted_assignment(kimix::string_view t, size_t from, RedactMatch& m) noexcept {
    for (size_t pos = from; pos < t.size(); ++pos) {
        const char open = t[pos];
        if (open != '\'' && open != '"') {
            continue;
        }
        const size_t kpos = pos + 1;
        size_t key_len = 0;
        if (sec_match_lit(t, kpos, "password", true)) {
            key_len = 8;
        } else if (sec_match_lit(t, kpos, "passwd", true)) {
            key_len = 6;
        } else if (sec_match_lit(t, kpos, "secret", true)) {
            key_len = 6;
        } else if (sec_match_lit(t, kpos, "token", true)) {
            key_len = 5;
        } else if (sec_match_lit(t, kpos, "apikey", true)) {
            key_len = 6;
        } else if (sec_match_lit(t, kpos, "api_key", true)) {
            key_len = 7;
        } else if (sec_match_lit(t, kpos, "api-key", true)) {
            key_len = 7;
        } else if (sec_match_lit(t, kpos, "accesskey", true)) {
            key_len = 9;
        } else if (sec_match_lit(t, kpos, "access_key", true)) {
            key_len = 10;
        } else if (sec_match_lit(t, kpos, "access-key", true)) {
            key_len = 10;
        }
        if (key_len == 0) {
            continue;
        }
        size_t i = kpos + key_len;
        if (i >= t.size() || (t[i] != '\'' && t[i] != '"')) {
            continue; // closing quote of group(1)
        }
        ++i;
        while (i < t.size() && sec_is_space(t[i])) {
            ++i;
        }
        if (i >= t.size() || t[i] != ':') {
            continue;
        }
        ++i;
        while (i < t.size() && sec_is_space(t[i])) {
            ++i;
        }
        if (i >= t.size() || (t[i] != '\'' && t[i] != '"')) {
            continue; // group(2) quote
        }
        const size_t qpos = i;
        const char quote = t[i];
        ++i;
        const size_t val_start = i;
        while (i < t.size() && t[i] != '\'' && t[i] != '"') {
            ++i;
        }
        if (i == val_start || i >= t.size() || t[i] != quote) {
            continue; // [^"']+ then backreference \2
        }
        m.start = pos;
        m.end = i + 1;
        m.g1s = pos;
        m.g1e = qpos;
        m.quote = quote;
        return true;
    }
    return false;
}

// (?<![A-Za-z0-9_-])(?:sk-(?:ant-)?[A-Za-z0-9_-]{12,}
//   |xox[baprs]-[A-Za-z0-9-]{10,}|AIza[0-9A-Za-z_-]{30,})(?![A-Za-z0-9_-])
inline bool is_api_token_char(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-';
}

bool find_bare_api_key(kimix::string_view t, size_t from, RedactMatch& m) noexcept {
    for (size_t pos = from; pos < t.size(); ++pos) {
        if (pos > 0 && is_api_token_char(t[pos - 1])) {
            continue; // negative lookbehind
        }
        size_t j = pos;
        bool ok = false;
        if (t[pos] == 's') {
            if (!sec_match_lit(t, pos, "sk-", false)) {
                continue;
            }
            const size_t i = pos + 3;
            j = i;
            while (j < t.size() && is_api_token_char(t[j])) {
                ++j;
            }
            ok = (j - i >= 12);
        } else if (t[pos] == 'x') {
            if (pos + 5 > t.size() || t[pos + 1] != 'o' || t[pos + 2] != 'x') {
                continue;
            }
            const char c = t[pos + 3];
            if ((c != 'b' && c != 'a' && c != 'p' && c != 'r' && c != 's') ||
                t[pos + 4] != '-') {
                continue;
            }
            const size_t i = pos + 5;
            j = i;
            while (j < t.size()) {
                const char ch = t[j];
                const bool tok = (ch >= 'a' && ch <= 'z') ||
                                 (ch >= 'A' && ch <= 'Z') ||
                                 (ch >= '0' && ch <= '9') || ch == '-';
                if (!tok) {
                    break;
                }
                ++j;
            }
            ok = (j - i >= 10) && !(j < t.size() && is_api_token_char(t[j]));
        } else if (t[pos] == 'A') {
            if (!sec_match_lit(t, pos, "AIza", false)) {
                continue;
            }
            const size_t i = pos + 4;
            j = i;
            while (j < t.size() && is_api_token_char(t[j])) {
                ++j;
            }
            ok = (j - i >= 30);
        }
        if (ok) {
            m.start = pos;
            m.end = j;
            return true;
        }
    }
    return false;
}

// (?i)\bbearer\s+[A-Za-z0-9._~+/=-]{20,}
bool find_bearer(kimix::string_view t, size_t from, RedactMatch& m) noexcept {
    for (size_t pos = from; pos < t.size(); ++pos) {
        if (pos > 0 && sec_is_word(t[pos - 1])) {
            continue;
        }
        if (!sec_match_lit(t, pos, "bearer", true)) {
            continue;
        }
        size_t i = pos + 6;
        if (i >= t.size() || !sec_is_space(t[i])) {
            continue;
        }
        while (i < t.size() && sec_is_space(t[i])) {
            ++i;
        }
        size_t j = i;
        while (j < t.size()) {
            const char c = t[j];
            const bool tok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                             (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                             c == '~' || c == '+' || c == '/' || c == '=' || c == '-';
            if (!tok) {
                break;
            }
            ++j;
        }
        if (j - i < 20) {
            continue;
        }
        m.start = pos;
        m.end = j;
        return true;
    }
    return false;
}

// ---- validate_workdir helpers -------------------------------------------

// Non-printable code points (Python str.isprintable() == False), generated
// from Python 3.14 (Unicode 16.0): categories Cc/Cf/Cs/Co/Cn/Zl/Zp plus
// Zs except U+0020.  Sorted [start, end] inclusive ranges.
constexpr uint32_t kNonPrintRanges[][2] = {
    0x000000, 0x00001F, 0x00007F, 0x0000A0, 0x0000AD, 0x0000AD, 0x000378, 0x000379,
    0x000380, 0x000383, 0x00038B, 0x00038B, 0x00038D, 0x00038D, 0x0003A2, 0x0003A2,
    0x000530, 0x000530, 0x000557, 0x000558, 0x00058B, 0x00058C, 0x000590, 0x000590,
    0x0005C8, 0x0005CF, 0x0005EB, 0x0005EE, 0x0005F5, 0x000605, 0x00061C, 0x00061C,
    0x0006DD, 0x0006DD, 0x00070E, 0x00070F, 0x00074B, 0x00074C, 0x0007B2, 0x0007BF,
    0x0007FB, 0x0007FC, 0x00082E, 0x00082F, 0x00083F, 0x00083F, 0x00085C, 0x00085D,
    0x00085F, 0x00085F, 0x00086B, 0x00086F, 0x00088F, 0x000896, 0x0008E2, 0x0008E2,
    0x000984, 0x000984, 0x00098D, 0x00098E, 0x000991, 0x000992, 0x0009A9, 0x0009A9,
    0x0009B1, 0x0009B1, 0x0009B3, 0x0009B5, 0x0009BA, 0x0009BB, 0x0009C5, 0x0009C6,
    0x0009C9, 0x0009CA, 0x0009CF, 0x0009D6, 0x0009D8, 0x0009DB, 0x0009DE, 0x0009DE,
    0x0009E4, 0x0009E5, 0x0009FF, 0x000A00, 0x000A04, 0x000A04, 0x000A0B, 0x000A0E,
    0x000A11, 0x000A12, 0x000A29, 0x000A29, 0x000A31, 0x000A31, 0x000A34, 0x000A34,
    0x000A37, 0x000A37, 0x000A3A, 0x000A3B, 0x000A3D, 0x000A3D, 0x000A43, 0x000A46,
    0x000A49, 0x000A4A, 0x000A4E, 0x000A50, 0x000A52, 0x000A58, 0x000A5D, 0x000A5D,
    0x000A5F, 0x000A65, 0x000A77, 0x000A80, 0x000A84, 0x000A84, 0x000A8E, 0x000A8E,
    0x000A92, 0x000A92, 0x000AA9, 0x000AA9, 0x000AB1, 0x000AB1, 0x000AB4, 0x000AB4,
    0x000ABA, 0x000ABB, 0x000AC6, 0x000AC6, 0x000ACA, 0x000ACA, 0x000ACE, 0x000ACF,
    0x000AD1, 0x000ADF, 0x000AE4, 0x000AE5, 0x000AF2, 0x000AF8, 0x000B00, 0x000B00,
    0x000B04, 0x000B04, 0x000B0D, 0x000B0E, 0x000B11, 0x000B12, 0x000B29, 0x000B29,
    0x000B31, 0x000B31, 0x000B34, 0x000B34, 0x000B3A, 0x000B3B, 0x000B45, 0x000B46,
    0x000B49, 0x000B4A, 0x000B4E, 0x000B54, 0x000B58, 0x000B5B, 0x000B5E, 0x000B5E,
    0x000B64, 0x000B65, 0x000B78, 0x000B81, 0x000B84, 0x000B84, 0x000B8B, 0x000B8D,
    0x000B91, 0x000B91, 0x000B96, 0x000B98, 0x000B9B, 0x000B9B, 0x000B9D, 0x000B9D,
    0x000BA0, 0x000BA2, 0x000BA5, 0x000BA7, 0x000BAB, 0x000BAD, 0x000BBA, 0x000BBD,
    0x000BC3, 0x000BC5, 0x000BC9, 0x000BC9, 0x000BCE, 0x000BCF, 0x000BD1, 0x000BD6,
    0x000BD8, 0x000BE5, 0x000BFB, 0x000BFF, 0x000C0D, 0x000C0D, 0x000C11, 0x000C11,
    0x000C29, 0x000C29, 0x000C3A, 0x000C3B, 0x000C45, 0x000C45, 0x000C49, 0x000C49,
    0x000C4E, 0x000C54, 0x000C57, 0x000C57, 0x000C5B, 0x000C5C, 0x000C5E, 0x000C5F,
    0x000C64, 0x000C65, 0x000C70, 0x000C76, 0x000C8D, 0x000C8D, 0x000C91, 0x000C91,
    0x000CA9, 0x000CA9, 0x000CB4, 0x000CB4, 0x000CBA, 0x000CBB, 0x000CC5, 0x000CC5,
    0x000CC9, 0x000CC9, 0x000CCE, 0x000CD4, 0x000CD7, 0x000CDC, 0x000CDF, 0x000CDF,
    0x000CE4, 0x000CE5, 0x000CF0, 0x000CF0, 0x000CF4, 0x000CFF, 0x000D0D, 0x000D0D,
    0x000D11, 0x000D11, 0x000D45, 0x000D45, 0x000D49, 0x000D49, 0x000D50, 0x000D53,
    0x000D64, 0x000D65, 0x000D80, 0x000D80, 0x000D84, 0x000D84, 0x000D97, 0x000D99,
    0x000DB2, 0x000DB2, 0x000DBC, 0x000DBC, 0x000DBE, 0x000DBF, 0x000DC7, 0x000DC9,
    0x000DCB, 0x000DCE, 0x000DD5, 0x000DD5, 0x000DD7, 0x000DD7, 0x000DE0, 0x000DE5,
    0x000DF0, 0x000DF1, 0x000DF5, 0x000E00, 0x000E3B, 0x000E3E, 0x000E5C, 0x000E80,
    0x000E83, 0x000E83, 0x000E85, 0x000E85, 0x000E8B, 0x000E8B, 0x000EA4, 0x000EA4,
    0x000EA6, 0x000EA6, 0x000EBE, 0x000EBF, 0x000EC5, 0x000EC5, 0x000EC7, 0x000EC7,
    0x000ECF, 0x000ECF, 0x000EDA, 0x000EDB, 0x000EE0, 0x000EFF, 0x000F48, 0x000F48,
    0x000F6D, 0x000F70, 0x000F98, 0x000F98, 0x000FBD, 0x000FBD, 0x000FCD, 0x000FCD,
    0x000FDB, 0x000FFF, 0x0010C6, 0x0010C6, 0x0010C8, 0x0010CC, 0x0010CE, 0x0010CF,
    0x001249, 0x001249, 0x00124E, 0x00124F, 0x001257, 0x001257, 0x001259, 0x001259,
    0x00125E, 0x00125F, 0x001289, 0x001289, 0x00128E, 0x00128F, 0x0012B1, 0x0012B1,
    0x0012B6, 0x0012B7, 0x0012BF, 0x0012BF, 0x0012C1, 0x0012C1, 0x0012C6, 0x0012C7,
    0x0012D7, 0x0012D7, 0x001311, 0x001311, 0x001316, 0x001317, 0x00135B, 0x00135C,
    0x00137D, 0x00137F, 0x00139A, 0x00139F, 0x0013F6, 0x0013F7, 0x0013FE, 0x0013FF,
    0x001680, 0x001680, 0x00169D, 0x00169F, 0x0016F9, 0x0016FF, 0x001716, 0x00171E,
    0x001737, 0x00173F, 0x001754, 0x00175F, 0x00176D, 0x00176D, 0x001771, 0x001771,
    0x001774, 0x00177F, 0x0017DE, 0x0017DF, 0x0017EA, 0x0017EF, 0x0017FA, 0x0017FF,
    0x00180E, 0x00180E, 0x00181A, 0x00181F, 0x001879, 0x00187F, 0x0018AB, 0x0018AF,
    0x0018F6, 0x0018FF, 0x00191F, 0x00191F, 0x00192C, 0x00192F, 0x00193C, 0x00193F,
    0x001941, 0x001943, 0x00196E, 0x00196F, 0x001975, 0x00197F, 0x0019AC, 0x0019AF,
    0x0019CA, 0x0019CF, 0x0019DB, 0x0019DD, 0x001A1C, 0x001A1D, 0x001A5F, 0x001A5F,
    0x001A7D, 0x001A7E, 0x001A8A, 0x001A8F, 0x001A9A, 0x001A9F, 0x001AAE, 0x001AAF,
    0x001ACF, 0x001AFF, 0x001B4D, 0x001B4D, 0x001BF4, 0x001BFB, 0x001C38, 0x001C3A,
    0x001C4A, 0x001C4C, 0x001C8B, 0x001C8F, 0x001CBB, 0x001CBC, 0x001CC8, 0x001CCF,
    0x001CFB, 0x001CFF, 0x001F16, 0x001F17, 0x001F1E, 0x001F1F, 0x001F46, 0x001F47,
    0x001F4E, 0x001F4F, 0x001F58, 0x001F58, 0x001F5A, 0x001F5A, 0x001F5C, 0x001F5C,
    0x001F5E, 0x001F5E, 0x001F7E, 0x001F7F, 0x001FB5, 0x001FB5, 0x001FC5, 0x001FC5,
    0x001FD4, 0x001FD5, 0x001FDC, 0x001FDC, 0x001FF0, 0x001FF1, 0x001FF5, 0x001FF5,
    0x001FFF, 0x00200F, 0x002028, 0x00202F, 0x00205F, 0x00206F, 0x002072, 0x002073,
    0x00208F, 0x00208F, 0x00209D, 0x00209F, 0x0020C1, 0x0020CF, 0x0020F1, 0x0020FF,
    0x00218C, 0x00218F, 0x00242A, 0x00243F, 0x00244B, 0x00245F, 0x002B74, 0x002B75,
    0x002B96, 0x002B96, 0x002CF4, 0x002CF8, 0x002D26, 0x002D26, 0x002D28, 0x002D2C,
    0x002D2E, 0x002D2F, 0x002D68, 0x002D6E, 0x002D71, 0x002D7E, 0x002D97, 0x002D9F,
    0x002DA7, 0x002DA7, 0x002DAF, 0x002DAF, 0x002DB7, 0x002DB7, 0x002DBF, 0x002DBF,
    0x002DC7, 0x002DC7, 0x002DCF, 0x002DCF, 0x002DD7, 0x002DD7, 0x002DDF, 0x002DDF,
    0x002E5E, 0x002E7F, 0x002E9A, 0x002E9A, 0x002EF4, 0x002EFF, 0x002FD6, 0x002FEF,
    0x003000, 0x003000, 0x003040, 0x003040, 0x003097, 0x003098, 0x003100, 0x003104,
    0x003130, 0x003130, 0x00318F, 0x00318F, 0x0031E6, 0x0031EE, 0x00321F, 0x00321F,
    0x00A48D, 0x00A48F, 0x00A4C7, 0x00A4CF, 0x00A62C, 0x00A63F, 0x00A6F8, 0x00A6FF,
    0x00A7CE, 0x00A7CF, 0x00A7D2, 0x00A7D2, 0x00A7D4, 0x00A7D4, 0x00A7DD, 0x00A7F1,
    0x00A82D, 0x00A82F, 0x00A83A, 0x00A83F, 0x00A878, 0x00A87F, 0x00A8C6, 0x00A8CD,
    0x00A8DA, 0x00A8DF, 0x00A954, 0x00A95E, 0x00A97D, 0x00A97F, 0x00A9CE, 0x00A9CE,
    0x00A9DA, 0x00A9DD, 0x00A9FF, 0x00A9FF, 0x00AA37, 0x00AA3F, 0x00AA4E, 0x00AA4F,
    0x00AA5A, 0x00AA5B, 0x00AAC3, 0x00AADA, 0x00AAF7, 0x00AB00, 0x00AB07, 0x00AB08,
    0x00AB0F, 0x00AB10, 0x00AB17, 0x00AB1F, 0x00AB27, 0x00AB27, 0x00AB2F, 0x00AB2F,
    0x00AB6C, 0x00AB6F, 0x00ABEE, 0x00ABEF, 0x00ABFA, 0x00ABFF, 0x00D7A4, 0x00D7AF,
    0x00D7C7, 0x00D7CA, 0x00D7FC, 0x00F8FF, 0x00FA6E, 0x00FA6F, 0x00FADA, 0x00FAFF,
    0x00FB07, 0x00FB12, 0x00FB18, 0x00FB1C, 0x00FB37, 0x00FB37, 0x00FB3D, 0x00FB3D,
    0x00FB3F, 0x00FB3F, 0x00FB42, 0x00FB42, 0x00FB45, 0x00FB45, 0x00FBC3, 0x00FBD2,
    0x00FD90, 0x00FD91, 0x00FDC8, 0x00FDCE, 0x00FDD0, 0x00FDEF, 0x00FE1A, 0x00FE1F,
    0x00FE53, 0x00FE53, 0x00FE67, 0x00FE67, 0x00FE6C, 0x00FE6F, 0x00FE75, 0x00FE75,
    0x00FEFD, 0x00FF00, 0x00FFBF, 0x00FFC1, 0x00FFC8, 0x00FFC9, 0x00FFD0, 0x00FFD1,
    0x00FFD8, 0x00FFD9, 0x00FFDD, 0x00FFDF, 0x00FFE7, 0x00FFE7, 0x00FFEF, 0x00FFFB,
    0x00FFFE, 0x00FFFF, 0x01000C, 0x01000C, 0x010027, 0x010027, 0x01003B, 0x01003B,
    0x01003E, 0x01003E, 0x01004E, 0x01004F, 0x01005E, 0x01007F, 0x0100FB, 0x0100FF,
    0x010103, 0x010106, 0x010134, 0x010136, 0x01018F, 0x01018F, 0x01019D, 0x01019F,
    0x0101A1, 0x0101CF, 0x0101FE, 0x01027F, 0x01029D, 0x01029F, 0x0102D1, 0x0102DF,
    0x0102FC, 0x0102FF, 0x010324, 0x01032C, 0x01034B, 0x01034F, 0x01037B, 0x01037F,
    0x01039E, 0x01039E, 0x0103C4, 0x0103C7, 0x0103D6, 0x0103FF, 0x01049E, 0x01049F,
    0x0104AA, 0x0104AF, 0x0104D4, 0x0104D7, 0x0104FC, 0x0104FF, 0x010528, 0x01052F,
    0x010564, 0x01056E, 0x01057B, 0x01057B, 0x01058B, 0x01058B, 0x010593, 0x010593,
    0x010596, 0x010596, 0x0105A2, 0x0105A2, 0x0105B2, 0x0105B2, 0x0105BA, 0x0105BA,
    0x0105BD, 0x0105BF, 0x0105F4, 0x0105FF, 0x010737, 0x01073F, 0x010756, 0x01075F,
    0x010768, 0x01077F, 0x010786, 0x010786, 0x0107B1, 0x0107B1, 0x0107BB, 0x0107FF,
    0x010806, 0x010807, 0x010809, 0x010809, 0x010836, 0x010836, 0x010839, 0x01083B,
    0x01083D, 0x01083E, 0x010856, 0x010856, 0x01089F, 0x0108A6, 0x0108B0, 0x0108DF,
    0x0108F3, 0x0108F3, 0x0108F6, 0x0108FA, 0x01091C, 0x01091E, 0x01093A, 0x01093E,
    0x010940, 0x01097F, 0x0109B8, 0x0109BB, 0x0109D0, 0x0109D1, 0x010A04, 0x010A04,
    0x010A07, 0x010A0B, 0x010A14, 0x010A14, 0x010A18, 0x010A18, 0x010A36, 0x010A37,
    0x010A3B, 0x010A3E, 0x010A49, 0x010A4F, 0x010A59, 0x010A5F, 0x010AA0, 0x010ABF,
    0x010AE7, 0x010AEA, 0x010AF7, 0x010AFF, 0x010B36, 0x010B38, 0x010B56, 0x010B57,
    0x010B73, 0x010B77, 0x010B92, 0x010B98, 0x010B9D, 0x010BA8, 0x010BB0, 0x010BFF,
    0x010C49, 0x010C7F, 0x010CB3, 0x010CBF, 0x010CF3, 0x010CF9, 0x010D28, 0x010D2F,
    0x010D3A, 0x010D3F, 0x010D66, 0x010D68, 0x010D86, 0x010D8D, 0x010D90, 0x010E5F,
    0x010E7F, 0x010E7F, 0x010EAA, 0x010EAA, 0x010EAE, 0x010EAF, 0x010EB2, 0x010EC1,
    0x010EC5, 0x010EFB, 0x010F28, 0x010F2F, 0x010F5A, 0x010F6F, 0x010F8A, 0x010FAF,
    0x010FCC, 0x010FDF, 0x010FF7, 0x010FFF, 0x01104E, 0x011051, 0x011076, 0x01107E,
    0x0110BD, 0x0110BD, 0x0110C3, 0x0110CF, 0x0110E9, 0x0110EF, 0x0110FA, 0x0110FF,
    0x011135, 0x011135, 0x011148, 0x01114F, 0x011177, 0x01117F, 0x0111E0, 0x0111E0,
    0x0111F5, 0x0111FF, 0x011212, 0x011212, 0x011242, 0x01127F, 0x011287, 0x011287,
    0x011289, 0x011289, 0x01128E, 0x01128E, 0x01129E, 0x01129E, 0x0112AA, 0x0112AF,
    0x0112EB, 0x0112EF, 0x0112FA, 0x0112FF, 0x011304, 0x011304, 0x01130D, 0x01130E,
    0x011311, 0x011312, 0x011329, 0x011329, 0x011331, 0x011331, 0x011334, 0x011334,
    0x01133A, 0x01133A, 0x011345, 0x011346, 0x011349, 0x01134A, 0x01134E, 0x01134F,
    0x011351, 0x011356, 0x011358, 0x01135C, 0x011364, 0x011365, 0x01136D, 0x01136F,
    0x011375, 0x01137F, 0x01138A, 0x01138A, 0x01138C, 0x01138D, 0x01138F, 0x01138F,
    0x0113B6, 0x0113B6, 0x0113C1, 0x0113C1, 0x0113C3, 0x0113C4, 0x0113C6, 0x0113C6,
    0x0113CB, 0x0113CB, 0x0113D6, 0x0113D6, 0x0113D9, 0x0113E0, 0x0113E3, 0x0113FF,
    0x01145C, 0x01145C, 0x011462, 0x01147F, 0x0114C8, 0x0114CF, 0x0114DA, 0x01157F,
    0x0115B6, 0x0115B7, 0x0115DE, 0x0115FF, 0x011645, 0x01164F, 0x01165A, 0x01165F,
    0x01166D, 0x01167F, 0x0116BA, 0x0116BF, 0x0116CA, 0x0116CF, 0x0116E4, 0x0116FF,
    0x01171B, 0x01171C, 0x01172C, 0x01172F, 0x011747, 0x0117FF, 0x01183C, 0x01189F,
    0x0118F3, 0x0118FE, 0x011907, 0x011908, 0x01190A, 0x01190B, 0x011914, 0x011914,
    0x011917, 0x011917, 0x011936, 0x011936, 0x011939, 0x01193A, 0x011947, 0x01194F,
    0x01195A, 0x01199F, 0x0119A8, 0x0119A9, 0x0119D8, 0x0119D9, 0x0119E5, 0x0119FF,
    0x011A48, 0x011A4F, 0x011AA3, 0x011AAF, 0x011AF9, 0x011AFF, 0x011B0A, 0x011BBF,
    0x011BE2, 0x011BEF, 0x011BFA, 0x011BFF, 0x011C09, 0x011C09, 0x011C37, 0x011C37,
    0x011C46, 0x011C4F, 0x011C6D, 0x011C6F, 0x011C90, 0x011C91, 0x011CA8, 0x011CA8,
    0x011CB7, 0x011CFF, 0x011D07, 0x011D07, 0x011D0A, 0x011D0A, 0x011D37, 0x011D39,
    0x011D3B, 0x011D3B, 0x011D3E, 0x011D3E, 0x011D48, 0x011D4F, 0x011D5A, 0x011D5F,
    0x011D66, 0x011D66, 0x011D69, 0x011D69, 0x011D8F, 0x011D8F, 0x011D92, 0x011D92,
    0x011D99, 0x011D9F, 0x011DAA, 0x011EDF, 0x011EF9, 0x011EFF, 0x011F11, 0x011F11,
    0x011F3B, 0x011F3D, 0x011F5B, 0x011FAF, 0x011FB1, 0x011FBF, 0x011FF2, 0x011FFE,
    0x01239A, 0x0123FF, 0x01246F, 0x01246F, 0x012475, 0x01247F, 0x012544, 0x012F8F,
    0x012FF3, 0x012FFF, 0x013430, 0x01343F, 0x013456, 0x01345F, 0x0143FB, 0x0143FF,
    0x014647, 0x0160FF, 0x01613A, 0x0167FF, 0x016A39, 0x016A3F, 0x016A5F, 0x016A5F,
    0x016A6A, 0x016A6D, 0x016ABF, 0x016ABF, 0x016ACA, 0x016ACF, 0x016AEE, 0x016AEF,
    0x016AF6, 0x016AFF, 0x016B46, 0x016B4F, 0x016B5A, 0x016B5A, 0x016B62, 0x016B62,
    0x016B78, 0x016B7C, 0x016B90, 0x016D3F, 0x016D7A, 0x016E3F, 0x016E9B, 0x016EFF,
    0x016F4B, 0x016F4E, 0x016F88, 0x016F8E, 0x016FA0, 0x016FDF, 0x016FE5, 0x016FEF,
    0x016FF2, 0x016FFF, 0x0187F8, 0x0187FF, 0x018CD6, 0x018CFE, 0x018D09, 0x01AFEF,
    0x01AFF4, 0x01AFF4, 0x01AFFC, 0x01AFFC, 0x01AFFF, 0x01AFFF, 0x01B123, 0x01B131,
    0x01B133, 0x01B14F, 0x01B153, 0x01B154, 0x01B156, 0x01B163, 0x01B168, 0x01B16F,
    0x01B2FC, 0x01BBFF, 0x01BC6B, 0x01BC6F, 0x01BC7D, 0x01BC7F, 0x01BC89, 0x01BC8F,
    0x01BC9A, 0x01BC9B, 0x01BCA0, 0x01CBFF, 0x01CCFA, 0x01CCFF, 0x01CEB4, 0x01CEFF,
    0x01CF2E, 0x01CF2F, 0x01CF47, 0x01CF4F, 0x01CFC4, 0x01CFFF, 0x01D0F6, 0x01D0FF,
    0x01D127, 0x01D128, 0x01D173, 0x01D17A, 0x01D1EB, 0x01D1FF, 0x01D246, 0x01D2BF,
    0x01D2D4, 0x01D2DF, 0x01D2F4, 0x01D2FF, 0x01D357, 0x01D35F, 0x01D379, 0x01D3FF,
    0x01D455, 0x01D455, 0x01D49D, 0x01D49D, 0x01D4A0, 0x01D4A1, 0x01D4A3, 0x01D4A4,
    0x01D4A7, 0x01D4A8, 0x01D4AD, 0x01D4AD, 0x01D4BA, 0x01D4BA, 0x01D4BC, 0x01D4BC,
    0x01D4C4, 0x01D4C4, 0x01D506, 0x01D506, 0x01D50B, 0x01D50C, 0x01D515, 0x01D515,
    0x01D51D, 0x01D51D, 0x01D53A, 0x01D53A, 0x01D53F, 0x01D53F, 0x01D545, 0x01D545,
    0x01D547, 0x01D549, 0x01D551, 0x01D551, 0x01D6A6, 0x01D6A7, 0x01D7CC, 0x01D7CD,
    0x01DA8C, 0x01DA9A, 0x01DAA0, 0x01DAA0, 0x01DAB0, 0x01DEFF, 0x01DF1F, 0x01DF24,
    0x01DF2B, 0x01DFFF, 0x01E007, 0x01E007, 0x01E019, 0x01E01A, 0x01E022, 0x01E022,
    0x01E025, 0x01E025, 0x01E02B, 0x01E02F, 0x01E06E, 0x01E08E, 0x01E090, 0x01E0FF,
    0x01E12D, 0x01E12F, 0x01E13E, 0x01E13F, 0x01E14A, 0x01E14D, 0x01E150, 0x01E28F,
    0x01E2AF, 0x01E2BF, 0x01E2FA, 0x01E2FE, 0x01E300, 0x01E4CF, 0x01E4FA, 0x01E5CF,
    0x01E5FB, 0x01E5FE, 0x01E600, 0x01E7DF, 0x01E7E7, 0x01E7E7, 0x01E7EC, 0x01E7EC,
    0x01E7EF, 0x01E7EF, 0x01E7FF, 0x01E7FF, 0x01E8C5, 0x01E8C6, 0x01E8D7, 0x01E8FF,
    0x01E94C, 0x01E94F, 0x01E95A, 0x01E95D, 0x01E960, 0x01EC70, 0x01ECB5, 0x01ED00,
    0x01ED3E, 0x01EDFF, 0x01EE04, 0x01EE04, 0x01EE20, 0x01EE20, 0x01EE23, 0x01EE23,
    0x01EE25, 0x01EE26, 0x01EE28, 0x01EE28, 0x01EE33, 0x01EE33, 0x01EE38, 0x01EE38,
    0x01EE3A, 0x01EE3A, 0x01EE3C, 0x01EE41, 0x01EE43, 0x01EE46, 0x01EE48, 0x01EE48,
    0x01EE4A, 0x01EE4A, 0x01EE4C, 0x01EE4C, 0x01EE50, 0x01EE50, 0x01EE53, 0x01EE53,
    0x01EE55, 0x01EE56, 0x01EE58, 0x01EE58, 0x01EE5A, 0x01EE5A, 0x01EE5C, 0x01EE5C,
    0x01EE5E, 0x01EE5E, 0x01EE60, 0x01EE60, 0x01EE63, 0x01EE63, 0x01EE65, 0x01EE66,
    0x01EE6B, 0x01EE6B, 0x01EE73, 0x01EE73, 0x01EE78, 0x01EE78, 0x01EE7D, 0x01EE7D,
    0x01EE7F, 0x01EE7F, 0x01EE8A, 0x01EE8A, 0x01EE9C, 0x01EEA0, 0x01EEA4, 0x01EEA4,
    0x01EEAA, 0x01EEAA, 0x01EEBC, 0x01EEEF, 0x01EEF2, 0x01EFFF, 0x01F02C, 0x01F02F,
    0x01F094, 0x01F09F, 0x01F0AF, 0x01F0B0, 0x01F0C0, 0x01F0C0, 0x01F0D0, 0x01F0D0,
    0x01F0F6, 0x01F0FF, 0x01F1AE, 0x01F1E5, 0x01F203, 0x01F20F, 0x01F23C, 0x01F23F,
    0x01F249, 0x01F24F, 0x01F252, 0x01F25F, 0x01F266, 0x01F2FF, 0x01F6D8, 0x01F6DB,
    0x01F6ED, 0x01F6EF, 0x01F6FD, 0x01F6FF, 0x01F777, 0x01F77A, 0x01F7DA, 0x01F7DF,
    0x01F7EC, 0x01F7EF, 0x01F7F1, 0x01F7FF, 0x01F80C, 0x01F80F, 0x01F848, 0x01F84F,
    0x01F85A, 0x01F85F, 0x01F888, 0x01F88F, 0x01F8AE, 0x01F8AF, 0x01F8BC, 0x01F8BF,
    0x01F8C2, 0x01F8FF, 0x01FA54, 0x01FA5F, 0x01FA6E, 0x01FA6F, 0x01FA7D, 0x01FA7F,
    0x01FA8A, 0x01FA8E, 0x01FAC7, 0x01FACD, 0x01FADD, 0x01FADE, 0x01FAEA, 0x01FAEF,
    0x01FAF9, 0x01FAFF, 0x01FB93, 0x01FB93, 0x01FBFA, 0x01FFFF, 0x02A6E0, 0x02A6FF,
    0x02B73A, 0x02B73F, 0x02B81E, 0x02B81F, 0x02CEA2, 0x02CEAF, 0x02EBE1, 0x02EBEF,
    0x02EE5E, 0x02F7FF, 0x02FA1E, 0x02FFFF, 0x03134B, 0x03134F, 0x0323B0, 0x0E00FF,
    0x0E01F0, 0x10FFFF,
};

bool is_printable_cp(uint32_t cp) noexcept {
    // Binary search over the sorted non-printable ranges.
    size_t lo = 0, hi = sizeof(kNonPrintRanges) / sizeof(kNonPrintRanges[0]);
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (cp < kNonPrintRanges[mid][0]) {
            hi = mid;
        } else if (cp > kNonPrintRanges[mid][1]) {
            lo = mid + 1;
        } else {
            return false;
        }
    }
    return true;
}

void append_utf8(kimix::string& out, uint32_t cp) {
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

// Python repr() of a single character (inside the surrounding single quotes
// the message adds): printable chars verbatim, named escapes for \n \t \r,
// \' and \\, else \xHH / \uHHHH / \UHHHHHHHH (lowercase hex).
kimix::string py_repr_char(uint32_t cp) {
    kimix::string out;
    switch (cp) {
    case '\n':
        out = "\\n";
        return out;
    case '\t':
        out = "\\t";
        return out;
    case '\r':
        out = "\\r";
        return out;
    case '\\':
        out = "\\\\";
        return out;
    case '\'':
        out = "\\'";
        return out;
    default:
        break;
    }
    if (is_printable_cp(cp)) {
        append_utf8(out, cp);
        return out;
    }
    char buf[16];
    if (cp < 0x100u) {
        std::snprintf(buf, sizeof(buf), "\\x%02x", static_cast<unsigned>(cp));
    } else if (cp < 0x10000u) {
        std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(cp));
    } else {
        std::snprintf(buf, sizeof(buf), "\\U%08x", static_cast<unsigned>(cp));
    }
    out = buf;
    return out;
}

// Byte-lookup table for the allowed workdir character set (strchr over the
// 66-char kAllowed string was ~2 ns per input byte; a constexpr table makes
// the per-byte check a single indexed load).
constexpr std::array<bool, 256> make_workdir_allowed() {
    std::array<bool, 256> a{};
    const char* s =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789 _.-\\/:~";
    for (; *s != '\0'; ++s) {
        a[static_cast<unsigned char>(*s)] = true;
    }
    return a;
}
constexpr auto kWorkdirAllowed = make_workdir_allowed();

} // namespace src_runtime_tools_security
using namespace src_runtime_tools_security;

// ---------------------------------------------------------------------------
// public kernels
// ---------------------------------------------------------------------------

kimix::string redact_sensitive_output(kimix::string_view output) {
    if (output.empty()) {
        return kimix::string();
    }
    kimix::string s = sub_all(output, find_url_userinfo, RedactStyle::url_userinfo);
    s = sub_all(s, find_jwt, RedactStyle::fixed);
    s = sub_all(s, find_pem, RedactStyle::fixed);
    s = sub_all(s, find_github_pat, RedactStyle::fixed);
    s = sub_all(s, find_github_token, RedactStyle::fixed);
    s = sub_all(s, find_gitlab, RedactStyle::fixed);
    s = sub_all(s, find_akia, RedactStyle::fixed);
    s = sub_all(s, find_auth_header, RedactStyle::fixed);
    s = sub_all(s, find_assignment, RedactStyle::fixed);
    s = sub_all(s, find_quoted_assignment, RedactStyle::quoted);
    s = sub_all(s, find_bare_api_key, RedactStyle::fixed);
    s = sub_all(s, find_bearer, RedactStyle::fixed);
    return s;
}

// Python regex `\s` on UTF-8 input (Unicode White_Space, plus ASCII).
inline bool sec_is_unicode_space(uint32_t cp) noexcept {
    if (cp < 0x80u) {
        return cp == 0x20u || (cp >= 0x09u && cp <= 0x0Du);
    }
    return cp == 0x85u || cp == 0xA0u || cp == 0x1680u ||
           (cp >= 0x2000u && cp <= 0x200Au) || cp == 0x2028u || cp == 0x2029u ||
           cp == 0x202Fu || cp == 0x205Fu || cp == 0x3000u;
}

// Mirror of security.py::_has_url_credentials: true if any `scheme://`
// occurrence has `@` in its authority (authority ends at `/`, `?`, `#`, or
// whitespace, scanning every occurrence).
bool has_url_credentials(kimix::string_view value) noexcept {
    const size_t n = value.size();
    size_t cursor = 0;
    while (cursor < n) {
        size_t marker = kimix::string_view::npos;
        for (size_t i = cursor; i + 3 <= n; ++i) {
            if (value[i] == ':' && value[i + 1] == '/' && value[i + 2] == '/') {
                marker = i;
                break;
            }
        }
        if (marker == kimix::string_view::npos) {
            return false;
        }
        const char* p = value.data() + marker + 3;
        const char* end = value.data() + n;
        while (p < end) {
            const unsigned char b = static_cast<unsigned char>(*p);
            if (b < 0x80u) {
                const char c = static_cast<char>(b);
                if (c == '@') {
                    return true;
                }
                if (c == '/' || c == '?' || c == '#' || sec_is_space(c)) {
                    break;
                }
                ++p;
            } else {
                const uint32_t cp = kimix::runtime::common::decode_cp(p, end);
                if (sec_is_unicode_space(cp)) {
                    break;
                }
            }
        }
        cursor = marker + 3;
    }
    return false;
}

void scrub_child_env(const kimix::vector<env_entry>& env, kimix::vector<env_entry>& out) {
    // security.py _SAFE_ENV_EXACT / _SAFE_AUTH_PREFIXES (kimi-agent 1.11.1).
    static const char* kSafeExact[] = {
        "PATH", "HOME", "USER", "VIRTUAL_ENV", "SSH_AUTH_SOCK", "SSH_AGENT_PID",
        "SSH_CONNECTION", "SSH_CLIENT", "SSH_TTY",
    };
    static const char* kSafeAuthPrefixes[] = {
        "GIT_AUTHOR_", "GIT_COMMITTER_",
    };
    static const char* kSecretSubstrings[] = {
        "KEY", "TOKEN", "SECRET", "PASSWORD", "PASSWD", "CREDENTIAL", "AUTH",
        "DSN", "WEBHOOK", "CREDS", "BEARER", "APIKEY",
    };
    out.clear();
    out.reserve(env.size());

    // Case-insensitive matches run directly over the raw env name instead of
    // materializing an uppercased copy per entry.  Names are ASCII (callers
    // route non-ASCII keys to the mirror), so per-byte upper-casing is
    // bit-identical to the "uppercase the whole name, then compare/find" path.
    const auto upper_of = [](char c) noexcept -> char {
        return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 32) : c;
    };
    const auto equals_ci = [&](kimix::string_view name,
                               const char* lit) noexcept -> bool {
        size_t i = 0;
        for (; lit[i] != '\0'; ++i) {
            if (i >= name.size() || upper_of(name[i]) != lit[i]) {
                return false;
            }
        }
        return i == name.size();
    };
    const auto has_prefix_ci = [&](kimix::string_view name,
                                   const char* p) noexcept -> bool {
        size_t i = 0;
        for (; p[i] != '\0'; ++i) {
            if (i >= name.size() || upper_of(name[i]) != p[i]) {
                return false;
            }
        }
        return true;
    };
    const auto contains_ci = [&](kimix::string_view name,
                                 const char* s) noexcept -> bool {
        size_t n = 0;
        while (s[n] != '\0') {
            ++n;
        }
        if (name.size() < n) {
            return false;
        }
        for (size_t i = 0; i + n <= name.size(); ++i) {
            size_t j = 0;
            for (; j < n; ++j) {
                if (upper_of(name[i + j]) != s[j]) {
                    break;
                }
            }
            if (j == n) {
                return true;
            }
        }
        return false;
    };

    for (const auto& e : env) {
        // 1) exact safe names and the GIT_AUTHOR_/GIT_COMMITTER_ prefixes win
        //    even when the name also contains a secret substring.
        bool keep = false;
        for (const char* exact : kSafeExact) {
            if (equals_ci(e.name, exact)) {
                keep = true;
                break;
            }
        }
        if (!keep) {
            for (const char* p : kSafeAuthPrefixes) {
                if (has_prefix_ci(e.name, p)) {
                    keep = true;
                    break;
                }
            }
        }
        if (keep) {
            out.push_back(e);
            continue;
        }
        // 2) secret-first: any secret substring in the name drops the entry.
        bool secret = false;
        for (const char* s : kSecretSubstrings) {
            if (contains_ci(e.name, s)) {
                secret = true;
                break;
            }
        }
        if (secret) {
            continue;
        }
        // 3) URL userinfo credentials in the value drop the entry.
        if (has_url_credentials(e.value)) {
            continue;
        }
        out.push_back(e);
    }
}

kimix::optional<kimix::string> validate_workdir(kimix::string_view workdir) {
    if (workdir.empty()) {
        return kimix::nullopt;
    }
    static constexpr std::array<bool, 256> kAllowed = kWorkdirAllowed;
    const char* it = workdir.data();
    const char* end = it + workdir.size();
    while (it < end) {
        if (static_cast<unsigned char>(*it) < 0x80u) {
            const char c = *it;
            if (!kAllowed[static_cast<unsigned char>(c)]) {
                const uint32_t cp = static_cast<uint32_t>(static_cast<unsigned char>(c));
                // Python 3.14 repr() uses double quotes around a single quote
                // so that the character itself stays unescaped.
                if (cp == '\'') {
                    return kimix::string("Invalid workdir: character \"'\" is not allowed.");
                }
                return kimix::make_optional(
                    kimix::string("Invalid workdir: character '") +
                    py_repr_char(cp) + "' is not allowed.");
            }
            ++it;
        } else {
            // Any non-ASCII code point is outside the allowed set.
            const char* p = it;
            const uint32_t cp = kimix::runtime::common::decode_cp(p, end);
            return kimix::make_optional(
                kimix::string("Invalid workdir: character '") + py_repr_char(cp) +
                "' is not allowed.");
        }
    }
    return kimix::nullopt;
}

bounded_result bounded_append(kimix::string_view content, kimix::string_view text,
                              int64_t cap) {
    bounded_result res;
    kimix::string full;
    full.reserve(content.size() + text.size());
    full.append(content.data(), content.size());
    full.append(text.data(), text.size());

    // Python str lengths and slices are CHARACTER-based; count code points
    // (decode_cp treats malformed bytes as one code point each, matching the
    // surrogate-pass UTF-8 the binding layer produces).  Every UTF-8 code
    // point is at least one byte, so when the *byte* length already fits the
    // cap the character length must too: the common "chunks still under the
    // cap" case is decided here without a counting pass at all.
    if (static_cast<int64_t>(full.size()) <= cap) {
        res.content = std::move(full);
        res.truncated = false;
        return res;
    }
    // int(cap * 0.4) -- Python float multiply + truncation toward zero.
    const int64_t head_len = static_cast<int64_t>(static_cast<double>(cap) * 0.4);
    const int64_t tail_len = cap - head_len;

    const int64_t n = static_cast<int64_t>(
        kimix::runtime::common::utf8_code_point_count(full));
    if (n <= cap) {
        // Multi-byte characters: byte count exceeded the cap while the
        // character count still fits.
        res.content = std::move(full);
        res.truncated = false;
        return res;
    }

    // Python slice helpers (negative indices count from the end; clamped).
    auto slice_start = [](int64_t s, int64_t n) -> int64_t {
        if (s < 0) {
            s += n;
        }
        if (s < 0) {
            s = 0;
        }
        if (s > n) {
            s = n;
        }
        return s;
    };
    auto slice_end = [](int64_t e, int64_t n) -> int64_t {
        if (e < 0) {
            e += n;
        }
        if (e < 0) {
            e = 0;
        }
        if (e > n) {
            e = n;
        }
        return e;
    };

    // head = full[:head_len]  (character slice semantics)
    const int64_t he = slice_end(head_len, n);
    // tail = full[-tail_len:] if tail_len else ""
    const int64_t ts = slice_start(-tail_len, n);

    // Byte offset of the char_idx-th code point (0-based); full.size() when
    // char_idx >= n.  Byte offsets are only computed when the buffer holds
    // non-ASCII text: pure-ASCII input maps 1 code point per byte, so the
    // character indices ARE the byte offsets (no per-code-point walks).
    size_t head_bytes = 0;
    size_t tail_bytes = full.size();
    if (kimix::runtime::common::is_ascii(full)) {
        head_bytes = static_cast<size_t>(he);
        if (tail_len != 0) {
            tail_bytes = static_cast<size_t>(ts);
        }
    } else {
        const auto byte_offset_at_char = [&full](int64_t char_idx) -> size_t {
            const char* it = full.data();
            const char* end = it + full.size();
            int64_t idx = 0;
            while (it < end && idx < char_idx) {
                kimix::runtime::common::decode_cp(it, end);
                ++idx;
            }
            return static_cast<size_t>(it - full.data());
        };
        head_bytes = byte_offset_at_char(he);
        if (tail_len != 0) {
            tail_bytes = byte_offset_at_char(ts);
        }
    }

    const kimix::string marker = kimix::format(
        "\n[... (output truncated, keeping first {} and last {} chars)]\n",
        head_len, tail_len);
    res.content.reserve(head_bytes + marker.size() + full.size() - tail_bytes);
    res.content.append(full.data(), head_bytes);
    res.content.append(marker);
    res.content.append(full.data() + tail_bytes, full.size() - tail_bytes);
    res.truncated = true;
    return res;
}

} // namespace tools
} // namespace runtime
} // namespace kimix
