/*
 * qjs_ts_lex.h -- INTERNAL (QuickJS-free): the shared TypeScript/JavaScript
 * token lexer used by the erasable-TypeScript stripper (qjs_ts.cpp) and the
 * TypeScript precheck scanner (qjs_tscheck.cpp).
 *
 * The lexer tokenizes a UTF-8 source buffer into significant tokens plus a
 * side table of comments.  It tracks exact 1-based line/column positions
 * (columns count Unicode code points), preserves every byte offset for the
 * whitespace-preserving eraser, and handles the JS lexical ambiguities that
 * matter for TypeScript erasure:
 *
 *   - line comments `//...`, block comments `/*...*\/`, line terminators
 *     `\n`, `\r`, `\r\n`, U+2028 and U+2029;
 *   - single/double quoted strings with escapes and line continuations;
 *   - template literals with nested `${...}` expressions (including nested
 *     objects and nested templates), emitted as template_head /
 *     template_middle / template_tail / template_no_sub tokens;
 *   - regex literals vs division `/`, decided by the previous significant
 *     token (`return /re/` is a regex, `a / b` is division);
 *   - identifiers (ASCII, non-ASCII UTF-8, `\uXXXX` / `\u{...}` escapes);
 *   - numeric literals (hex/bin/oct/BigInt/float/exponent/`_` separators);
 *   - multi-character punctuators (`===`, `>>>=`, `??=`, `?.`, `=>`, ...).
 *
 * Nothing here touches the interpreter: public src/qjs headers never include
 * the vendored engine C header nor mention an engine handle or value type.
 */
#pragma once
#ifndef KIMIX_QJS_TS_LEX_H
#define KIMIX_QJS_TS_LEX_H

#include <cstddef>
#include <cstdint>

#include <core/stl/string.h>
#include <core/stl/vector.h>

namespace kimix::qjs::detail {

enum class TsTokKind : uint8_t {
    end = 0,
    ident,
    number,
    string_lit,
    regex_lit,
    template_no_sub, /* `...`      */
    template_head,   /* `...${     */
    template_middle, /* }...${     */
    template_tail,   /* }...`      */
    punct,
};

struct TsToken {
    TsTokKind kind = TsTokKind::end;
    uint32_t begin = 0;
    uint32_t end = 0;
    uint32_t line = 1;
    uint32_t col = 1;
    uint32_t end_line = 1;
};

struct TsComment {
    uint32_t begin = 0;
    uint32_t end = 0;
    uint32_t line = 1;
    uint32_t col = 1;
    bool is_line = true;
};

struct TsLexOutput {
    kimix::vector<TsToken> tokens;
    kimix::vector<TsComment> comments;
    bool ok = true;
    uint32_t error_line = 1;
    uint32_t error_col = 1;
    kimix::string error;
};

/* Tokenize a UTF-8 source buffer.  The returned token list always ends with a
 * TsTokKind::end token; `ok` is false on a lexical error (unterminated string,
 * template, regex or block comment, or a bad unicode escape), with the error
 * position recorded.  Comments collected before an error are kept. */
[[nodiscard]] TsLexOutput lex_typescript(kimix::string_view source);

namespace src_qjs_qjs_ts_lex {

/* Strip directory components and control bytes from a chunk name so messages
 * never leak host paths; falls back to `fallback` when empty. */
inline kimix::string sanitize_ts_chunk(kimix::string_view chunk_name,
                                       kimix::string_view fallback) {
    kimix::string_view view = chunk_name;
    size_t start = 0;
    for (size_t i = 0; i < view.size(); ++i) {
        const char c = view[i];
        if (c == '/' || c == '\\' || c == ':') {
            start = i + 1;
        }
    }
    view = view.substr(start);
    kimix::string out;
    const size_t cap = 80;
    for (size_t i = 0; i < view.size() && out.size() < cap; ++i) {
        unsigned char c = static_cast<unsigned char>(view[i]);
        if (c < 0x20 || c == 0x7F) {
            c = '_';
        }
        out.push_back(static_cast<char>(c));
    }
    if (out.empty()) {
        out.assign(fallback.data(), fallback.size());
    }
    return out;
}

/* Compute the 1-based line/column of a byte offset (columns count UTF-8 code
 * points).  Offsets past the end clamp to the end. */
inline void offset_to_line_col(kimix::string_view text, size_t offset,
                               uint32_t &line, uint32_t &col) {
    line = 1;
    col = 1;
    const size_t limit = offset < text.size() ? offset : text.size();
    size_t i = 0;
    while (i < limit) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c == '\r') {
            ++i;
            if (i < limit && text[i] == '\n') {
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
        if (c == 0xE2 && i + 2 < limit &&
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
        if (i + len > limit) {
            len = limit - i;
        }
        if (len == 0) {
            len = 1;
        }
        i += len;
        ++col;
    }
}

} // namespace src_qjs_qjs_ts_lex
using namespace src_qjs_qjs_ts_lex;

} // namespace kimix::qjs::detail

#endif /* KIMIX_QJS_TS_LEX_H */
