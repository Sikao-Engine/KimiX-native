/*
 * qjs_tscheck.cpp -- TypeScript suppression precheck and diagnostic formatting
 * (kimix-qjs).
 *
 * The precheck reuses the shared TypeScript lexer (qjs_ts_lex.h) so comment
 * detection is exact: `"@ts-ignore"` inside a string, template literal or
 * regex literal is not a comment, and a `//` inside a template expression is
 * still recognized as a comment.  Comments are then scanned case-insensitively
 * for the three suppression directives and for triple-slash reference
 * directives.  No process is created here.
 */
#include <qjs/qjs_tscheck.h>

#include <utility>

#include <core/stl/format.h>

#include <qjs/qjs_ts_lex.h>
#include <qjs/qjs_value.h> /* detail::is_valid_utf8 */

namespace kimix::qjs {

namespace src_qjs_qjs_tscheck {

using detail::lex_typescript;
using detail::offset_to_line_col;
using detail::sanitize_ts_chunk;

constexpr size_t kMaxPrecheckDiagnostics = 32;

bool ascii_ieq_at(kimix::string_view text, size_t pos, kimix::string_view needle) {
    if (pos + needle.size() > text.size()) {
        return false;
    }
    for (size_t i = 0; i < needle.size(); ++i) {
        unsigned char a = static_cast<unsigned char>(text[pos + i]);
        unsigned char b = static_cast<unsigned char>(needle[i]);
        if (a >= 'A' && a <= 'Z') {
            a = static_cast<unsigned char>(a - 'A' + 'a');
        }
        if (b >= 'A' && b <= 'Z') {
            b = static_cast<unsigned char>(b - 'A' + 'a');
        }
        if (a != b) {
            return false;
        }
    }
    return true;
}

  bool is_directive_boundary_byte(char c) {
      const unsigned char u = static_cast<unsigned char>(c);
      const bool alnum = (u >= '0' && u <= '9') || (u >= 'A' && u <= 'Z') ||
                         (u >= 'a' && u <= 'z');
      return !(alnum || u == '_' || u == '-');
  }

  /* Last line/column after walking `text[from..to)`. */
  void walk_line_col(kimix::string_view text, size_t from, size_t to, uint32_t &line,
                   uint32_t &col) {
    size_t i = from;
    while (i < to && i < text.size()) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c == '\r') {
            ++i;
            if (i < to && i < text.size() && text[i] == '\n') {
                ++i;
            }
            ++line;
            col = 1;
            continue;
        }
        if (c == '\n') {
            ++i;
            ++line;
            col = 1;
            continue;
        }
        if (c == 0xE2 && i + 2 < to && i + 2 < text.size() &&
            static_cast<unsigned char>(text[i + 1]) == 0x80 &&
            (static_cast<unsigned char>(text[i + 2]) == 0xA8 ||
             static_cast<unsigned char>(text[i + 2]) == 0xA9)) {
            i += 3;
            ++line;
            col = 1;
            continue;
        }
        if (c < 0x80) {
            ++i;
            ++col;
            continue;
        }
        size_t len = 1;
        if ((c & 0xE0) == 0xC0) {
            len = 2;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
        }
        if (i + len > to) {
            len = to - i;
        }
        if (len == 0) {
            len = 1;
        }
        i += len;
        ++col;
    }
}

struct directive_hit {
    uint32_t line = 1;
    uint32_t col = 1;
    kimix::string code;
    kimix::string message;
};

/* Scan one comment for suppression directives and `/// <reference ...>`. */
void scan_comment(kimix::string_view source, const detail::TsComment &comment,
                  kimix::vector<directive_hit> &hits) {
    const size_t begin = comment.begin;
    const size_t end = comment.end <= source.size() ? comment.end : source.size();
    if (begin >= end) {
        return;
    }
    size_t content_begin = begin;
    if (comment.is_line) {
        content_begin = begin + 2 <= end ? begin + 2 : end;
        /* Triple-slash reference directive: `///` then optional blanks then
         * `<reference`. */
        if (content_begin < end && source[content_begin] == '/') {
            size_t p = content_begin + 1;
            while (p < end && (source[p] == ' ' || source[p] == '\t')) {
                ++p;
            }
            if (p + 10 <= end && ascii_ieq_at(source, p, "<reference")) {
                const size_t after = p + 10;
                if (after >= end || is_directive_boundary_byte(source[after]) ||
                    source[after] == '>') {
                    uint32_t line = comment.line;
                    uint32_t col = comment.col;
                    walk_line_col(source, begin, p, line, col);
                    directive_hit hit;
                    hit.line = line;
                    hit.col = col;
                    hit.code = "TS-REFERENCE";
                    hit.message = "triple-slash reference directives are not allowed";
                    hits.push_back(hit);
                }
            }
        }
    } else {
        content_begin = begin + 2 <= end ? begin + 2 : end;
    }

    /* Case-insensitive suppression directives anywhere in the comment. */
    static constexpr kimix::string_view kDirectives[] = {
        kimix::string_view("ts-ignore"),
        kimix::string_view("ts-expect-error"),
        kimix::string_view("ts-nocheck"),
    };
    size_t i = content_begin;
    while (i < end) {
        if (source[i] != '@') {
            ++i;
            continue;
        }
        const size_t name_begin = i + 1;
        bool matched = false;
        for (const kimix::string_view directive : kDirectives) {
            if (!ascii_ieq_at(source, name_begin, directive)) {
                continue;
            }
            const size_t name_end = name_begin + directive.size();
            if (name_end > end) {
                continue;
            }
            /* Fail closed: any comment containing the directive name after
             * `@` is rejected, whatever follows it. */
            uint32_t line = comment.line;
            uint32_t col = comment.col;
            walk_line_col(source, begin, i, line, col);
            directive_hit hit;
            hit.line = line;
            hit.col = col;
            hit.code = "TS-SUPPRESS";
            hit.message = kimix::string("TypeScript suppression directive '@") +
                          kimix::string(directive.data(), directive.size()) +
                          "' is not allowed";
            hits.push_back(hit);
            matched = true;
            i = name_end;
            break;
        }
        if (!matched) {
            ++i;
        }
    }
}

void add_precheck_diagnostic(TsCheckResult &out, const kimix::string &chunk,
                             uint32_t line, uint32_t col, const char *code,
                             const kimix::string &message) {
    if (out.diagnostics.size() >= kMaxPrecheckDiagnostics) {
        return;
    }
    TsDiagnostic diag;
    diag.file = chunk;
    diag.line = line == 0 ? 1 : line;
    diag.column = col == 0 ? 1 : col;
    diag.code = code;
    diag.message = message;
    diag.is_error = true;
    out.diagnostics.push_back(std::move(diag));
}

kimix::string format_one_diagnostic(const TsDiagnostic &diag, const kimix::string &default_chunk) {
    kimix::string file = diag.file.empty()
                             ? default_chunk
                             : sanitize_ts_chunk(diag.file, default_chunk);
    const uint32_t line = diag.line == 0 ? 1 : diag.line;
    const uint32_t col = diag.column == 0 ? 1 : diag.column;
    kimix::string out;
    out.reserve(32 + file.size() + diag.code.size() + diag.message.size());
    out.append("TYPECHECK: ", 11);
    out.append(file.data(), file.size());
    out.push_back(':');
    out.append(kimix::format("{}", line));
    out.push_back(':');
    out.append(kimix::format("{}", col));
    out.append(": ", 2);
    if (!diag.code.empty()) {
        out.append(diag.code.data(), diag.code.size());
        out.append(": ", 2);
    }
    out.append(diag.message.data(), diag.message.size());
    return out;
}

} // namespace src_qjs_qjs_tscheck
using namespace src_qjs_qjs_tscheck;

kimix::string format_ts_diagnostics(const TsCheckResult &res, kimix::string_view chunk_name) {
    const kimix::string default_chunk = sanitize_ts_chunk(chunk_name, "script.ts");
    if (res.diagnostics.empty()) {
        return res.summary;
    }
    kimix::string out;
    for (size_t i = 0; i < res.diagnostics.size(); ++i) {
        if (i > 0) {
            out.push_back('\n');
        }
        out.append(format_one_diagnostic(res.diagnostics[i], default_chunk));
    }
    return out;
}

bool precheck_typescript_source(kimix::string_view source, kimix::string_view chunk_name,
                                size_t max_source_bytes, TsCheckResult &out) {
    out = TsCheckResult{};
    out.checker_available = true;
    const kimix::string chunk = sanitize_ts_chunk(chunk_name, "script.ts");

    if (source.size() > max_source_bytes) {
        add_precheck_diagnostic(out, chunk, 1, 1, "TS-PRECHECK", "source exceeds max_source_bytes");
        out.ok = false;
        out.summary = format_ts_diagnostics(out, chunk);
        return false;
    }

    size_t bad_offset = 0;
    if (!detail::is_valid_utf8(source, &bad_offset)) {
        uint32_t line = 1;
        uint32_t col = 1;
        offset_to_line_col(source, bad_offset, line, col);
        add_precheck_diagnostic(out, chunk, line, col, "TS-PRECHECK",
                                "source is not valid UTF-8");
        out.ok = false;
        out.summary = format_ts_diagnostics(out, chunk);
        return false;
    }

    const detail::TsLexOutput lex = lex_typescript(source);
    kimix::vector<directive_hit> hits;
    for (const detail::TsComment &comment : lex.comments) {
        scan_comment(source, comment, hits);
        if (hits.size() >= kMaxPrecheckDiagnostics) {
            break;
        }
    }
    for (const directive_hit &hit : hits) {
        add_precheck_diagnostic(out, chunk, hit.line, hit.col, hit.code.data(), hit.message);
    }

    if (!out.diagnostics.empty()) {
        out.ok = false;
        out.summary = format_ts_diagnostics(out, chunk);
        return false;
    }
    out.ok = true;
    out.summary.clear();
    return true;
}

} // namespace kimix::qjs
