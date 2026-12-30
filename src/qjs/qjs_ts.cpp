/*
 * qjs_ts.cpp -- erasable TypeScript lexer, recursive-descent validator and
 * whitespace-preserving eraser (kimix-qjs).
 *
 * Pipeline:
 *   1. size cap + strict UTF-8 validation (qjs_value.h is_valid_utf8);
 *   2. a single lex pass over the whole source produces the significant token
 *      stream and a side table of comments (qjs_ts_lex.h);
 *   3. a recursive-descent parser walks the erasable TypeScript/JavaScript
 *      grammar subset, rejecting non-erasable TypeScript constructs with
 *      Status::typecheck and recording byte ranges to erase (including
 *      whole-statement erasures, which leave a `;` placeholder so removing an
 *      `interface`/`type`/`declare` statement can never merge the previous and
 *      next statements through ASI);
 *   4. the output is a copy of the source with every erased non-newline byte
 *      replaced by an ASCII space; every `\r`/`\n` is preserved verbatim, so
 *      the output byte length equals the input and line numbers match 1:1.
 *
 * Speculation (arrow-function vs parenthesised-expression, generic call vs
 * less-than comparison) snapshots the parser position and the erase log; a
 * failed speculation restores both, so nothing is ever half-erased.
 *
 * No QuickJS header or type is used here: this module is QuickJS-free.
 */
#include <qjs/qjs_ts.h>

#include <utility>

#include <core/stl/format.h>

#include <qjs/qjs_ts_lex.h>
#include <qjs/qjs_value.h> /* detail::is_valid_utf8 */

namespace kimix::qjs {

namespace src_qjs_qjs_ts {

using detail::TsComment;
using detail::TsLexOutput;
using detail::TsTokKind;
using detail::TsToken;

constexpr size_t kNoMatch = static_cast<size_t>(-1);

bool is_ascii_ident_start(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == '$';
}

bool is_ascii_ident_part(char c) {
    return is_ascii_ident_start(c) || (c >= '0' && c <= '9');
}

bool is_ascii_digit(char c) {
    return c >= '0' && c <= '9';
}

int hex_value(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

bool is_hex_digit(char c) {
    return hex_value(c) >= 0;
}

bool keyword_allows_regex(kimix::string_view word) {
    return word == "return" || word == "throw" || word == "case" || word == "delete" ||
           word == "void" || word == "typeof" || word == "in" || word == "instanceof" ||
           word == "of" || word == "await" || word == "yield" || word == "new" ||
           word == "else" || word == "do";
}

bool punct_allows_regex(kimix::string_view punct) {
    if (punct == ")" || punct == "]" || punct == "}" || punct == "++" || punct == "--" ||
        punct == "." || punct == "?.") {
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/* Lexer                                                                     */
/* ------------------------------------------------------------------------- */

class ts_lexer {
public:
    explicit ts_lexer(kimix::string_view source) : _src(source) {}

    TsLexOutput run() {
        _out.tokens.reserve(_src.size() / 4 + 16);
        while (!_error) {
            skip_trivia();
            if (_error || _i >= _src.size()) {
                break;
            }
            scan_token();
        }
        TsToken end_tok;
        end_tok.kind = TsTokKind::end;
        end_tok.begin = end_tok.end = static_cast<uint32_t>(_src.size());
        end_tok.line = _line;
        end_tok.col = _col;
        end_tok.end_line = _line;
        _out.tokens.push_back(end_tok);
        if (_error) {
            _out.ok = false;
            _out.error_line = _err_line;
            _out.error_col = _err_col;
            _out.error = _err_msg;
        }
        return std::move(_out);
    }

private:
    kimix::string_view _src;
    TsLexOutput _out;
    size_t _i = 0;
    uint32_t _line = 1;
    uint32_t _col = 1;
    uint32_t _tok_begin = 0;
    uint32_t _tok_line = 1;
    uint32_t _tok_col = 1;
    bool _error = false;
    uint32_t _err_line = 1;
    uint32_t _err_col = 1;
    kimix::string _err_msg;
    kimix::vector<int> _tpl_depth;
    bool _regex_allowed = true;

    bool eof() const { return _i >= _src.size(); }

    char peek(size_t k) const { return _i + k < _src.size() ? _src[_i + k] : '\0'; }

    void fail(const char *msg) {
        if (_error) {
            return;
        }
        _error = true;
        _err_line = _line;
        _err_col = _col;
        _err_msg = msg;
    }

    bool line_term_at(size_t pos, size_t &len) const {
        len = 0;
        if (pos >= _src.size()) {
            return false;
        }
        const unsigned char c = static_cast<unsigned char>(_src[pos]);
        if (c == '\n') {
            len = 1;
            return true;
        }
        if (c == '\r') {
            len = (pos + 1 < _src.size() && _src[pos + 1] == '\n') ? 2 : 1;
            return true;
        }
        if (c == 0xE2 && pos + 2 < _src.size() &&
            static_cast<unsigned char>(_src[pos + 1]) == 0x80 &&
            (static_cast<unsigned char>(_src[pos + 2]) == 0xA8 ||
             static_cast<unsigned char>(_src[pos + 2]) == 0xA9)) {
            len = 3;
            return true;
        }
        return false;
    }

    /* Advance one code point, tracking 1-based line / code-point column. */
    void bump_cp() {
        if (_i >= _src.size()) {
            return;
        }
        size_t lt_len = 0;
        if (line_term_at(_i, lt_len)) {
            _i += lt_len;
            ++_line;
            _col = 1;
            return;
        }
        const unsigned char c = static_cast<unsigned char>(_src[_i]);
        if (c < 0x80) {
            ++_i;
            ++_col;
            return;
        }
        size_t len = 1;
        if ((c & 0xE0) == 0xC0) {
            len = 2;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
        }
        if (_i + len > _src.size()) {
            len = _src.size() - _i;
        }
        _i += len;
        ++_col;
    }

    void push_token(TsTokKind kind, uint32_t begin, uint32_t line, uint32_t col) {
        TsToken t;
        t.kind = kind;
        t.begin = begin;
        t.end = static_cast<uint32_t>(_i);
        t.line = line;
        t.col = col;
        t.end_line = _line;
        _out.tokens.push_back(t);
    }

    void skip_trivia() {
        for (;;) {
            if (eof()) {
                return;
            }
            const unsigned char c = static_cast<unsigned char>(_src[_i]);
            if (c == ' ' || c == '\t' || c == '\v' || c == '\f') {
                ++_i;
                ++_col;
                continue;
            }
            /* UTF-8 BOM */
            if (c == 0xEF && _i + 2 < _src.size() &&
                static_cast<unsigned char>(_src[_i + 1]) == 0xBB &&
                static_cast<unsigned char>(_src[_i + 2]) == 0xBF) {
                _i += 3;
                ++_col;
                continue;
            }
            /* NBSP */
            if (c == 0xC2 && _i + 1 < _src.size() &&
                static_cast<unsigned char>(_src[_i + 1]) == 0xA0) {
                _i += 2;
                ++_col;
                continue;
            }
            size_t lt_len = 0;
            if (line_term_at(_i, lt_len)) {
                _i += lt_len;
                ++_line;
                _col = 1;
                continue;
            }
            if (c == '/' && peek(1) == '/') {
                TsComment comment;
                comment.begin = static_cast<uint32_t>(_i);
                comment.line = _line;
                comment.col = _col;
                comment.is_line = true;
                _i += 2;
                _col += 2;
                while (!eof()) {
                    size_t l = 0;
                    if (line_term_at(_i, l)) {
                        break;
                    }
                    bump_cp();
                }
                comment.end = static_cast<uint32_t>(_i);
                _out.comments.push_back(comment);
                continue;
            }
            if (c == '/' && peek(1) == '*') {
                TsComment comment;
                comment.begin = static_cast<uint32_t>(_i);
                comment.line = _line;
                comment.col = _col;
                comment.is_line = false;
                _i += 2;
                _col += 2;
                bool closed = false;
                while (!eof()) {
                    if (_src[_i] == '*' && peek(1) == '/') {
                        _i += 2;
                        _col += 2;
                        closed = true;
                        break;
                    }
                    bump_cp();
                }
                if (!closed) {
                    fail("unterminated block comment");
                    return;
                }
                comment.end = static_cast<uint32_t>(_i);
                _out.comments.push_back(comment);
                continue;
            }
            return;
        }
    }

    bool consume_unicode_escape() {
        /* at '\\' with next 'u' */
        _i += 2;
        _col += 2;
        if (_i < _src.size() && _src[_i] == '{') {
            ++_i;
            ++_col;
            size_t digits = 0;
            while (_i < _src.size() && is_hex_digit(_src[_i])) {
                ++_i;
                ++_col;
                ++digits;
            }
            if (digits == 0 || _i >= _src.size() || _src[_i] != '}') {
                fail("invalid unicode escape in identifier");
                return false;
            }
            ++_i;
            ++_col;
            return true;
        }
        for (int k = 0; k < 4; ++k) {
            if (_i >= _src.size() || !is_hex_digit(_src[_i])) {
                fail("invalid unicode escape in identifier");
                return false;
            }
            ++_i;
            ++_col;
        }
        return true;
    }

    void scan_ident() {
        const size_t start = _i;
        const uint32_t start_line = _line;
        const uint32_t start_col = _col;
        if (_src[_i] == '#') {
            ++_i;
            ++_col;
        }
        while (_i < _src.size()) {
            const char c = _src[_i];
            if (is_ascii_ident_part(c)) {
                ++_i;
                ++_col;
                continue;
            }
            if (c == '\\' && peek(1) == 'u') {
                if (!consume_unicode_escape()) {
                    return;
                }
                continue;
            }
            if (static_cast<unsigned char>(c) >= 0x80) {
                bump_cp();
                continue;
            }
            break;
        }
        kimix::string_view text(_src.data() + start, _i - start);
        if (text.size() == 1 && text[0] == '#') {
            fail("invalid private identifier");
            return;
        }
        push_token(TsTokKind::ident, static_cast<uint32_t>(start), start_line, start_col);
        _regex_allowed = keyword_allows_regex(text);
    }

    void scan_number() {
        const size_t start = _i;
        const uint32_t start_line = _line;
        const uint32_t start_col = _col;
        const char c = _src[_i];
        if (c == '0' && (peek(1) == 'x' || peek(1) == 'X')) {
            _i += 2;
            _col += 2;
            while (!eof() && (is_hex_digit(_src[_i]) || _src[_i] == '_')) {
                ++_i;
                ++_col;
            }
            if (!eof() && _src[_i] == 'n') {
                ++_i;
                ++_col;
            }
        } else if (c == '0' && (peek(1) == 'b' || peek(1) == 'B')) {
            _i += 2;
            _col += 2;
            while (!eof() && (_src[_i] == '0' || _src[_i] == '1' || _src[_i] == '_')) {
                ++_i;
                ++_col;
            }
            if (!eof() && _src[_i] == 'n') {
                ++_i;
                ++_col;
            }
        } else if (c == '0' && (peek(1) == 'o' || peek(1) == 'O')) {
            _i += 2;
            _col += 2;
            while (!eof() && ((_src[_i] >= '0' && _src[_i] <= '7') || _src[_i] == '_')) {
                ++_i;
                ++_col;
            }
            if (!eof() && _src[_i] == 'n') {
                ++_i;
                ++_col;
            }
        } else {
            bool has_dot = false;
            bool has_exp = false;
            if (c == '.') {
                has_dot = true;
                ++_i;
                ++_col;
            }
            while (!eof() && (is_ascii_digit(_src[_i]) || _src[_i] == '_')) {
                ++_i;
                ++_col;
            }
            if (!eof() && _src[_i] == '.') {
                has_dot = true;
                ++_i;
                ++_col;
                while (!eof() && (is_ascii_digit(_src[_i]) || _src[_i] == '_')) {
                    ++_i;
                    ++_col;
                }
            }
            if (!eof() && (_src[_i] == 'e' || _src[_i] == 'E')) {
                has_exp = true;
                ++_i;
                ++_col;
                if (!eof() && (_src[_i] == '+' || _src[_i] == '-')) {
                    ++_i;
                    ++_col;
                }
                while (!eof() && (is_ascii_digit(_src[_i]) || _src[_i] == '_')) {
                    ++_i;
                    ++_col;
                }
            }
            if (!has_dot && !has_exp && !eof() && _src[_i] == 'n') {
                ++_i;
                ++_col;
            }
        }
        push_token(TsTokKind::number, static_cast<uint32_t>(start), start_line, start_col);
        _regex_allowed = false;
    }

    void scan_string() {
        const size_t start = _i;
        const uint32_t start_line = _line;
        const uint32_t start_col = _col;
        const char quote = _src[_i];
        ++_i;
        ++_col;
        while (_i < _src.size()) {
            size_t lt_len = 0;
            if (line_term_at(_i, lt_len)) {
                fail("unterminated string literal");
                return;
            }
            const char c = _src[_i];
            if (c == '\\') {
                ++_i;
                ++_col;
                if (_i >= _src.size()) {
                    break;
                }
                bump_cp();
                continue;
            }
            if (c == quote) {
                ++_i;
                ++_col;
                push_token(TsTokKind::string_lit, static_cast<uint32_t>(start), start_line,
                           start_col);
                _regex_allowed = false;
                return;
            }
            bump_cp();
        }
        fail("unterminated string literal");
    }

    void scan_template_chunk(bool head) {
        for (;;) {
            if (_i >= _src.size()) {
                fail("unterminated template literal");
                return;
            }
            const char c = _src[_i];
            if (c == '\\') {
                ++_i;
                ++_col;
                if (_i >= _src.size()) {
                    fail("unterminated template literal");
                    return;
                }
                bump_cp();
                continue;
            }
            if (c == '`') {
                ++_i;
                ++_col;
                push_token(head ? TsTokKind::template_no_sub : TsTokKind::template_tail, _tok_begin,
                           _tok_line, _tok_col);
                _regex_allowed = false;
                return;
            }
            if (c == '$' && peek(1) == '{') {
                ++_i;
                ++_col;
                ++_i;
                ++_col;
                _tpl_depth.push_back(0);
                push_token(head ? TsTokKind::template_head : TsTokKind::template_middle, _tok_begin,
                           _tok_line, _tok_col);
                _regex_allowed = true;
                return;
            }
            bump_cp();
        }
    }

    void scan_template_start() {
        _tok_begin = static_cast<uint32_t>(_i);
        _tok_line = _line;
        _tok_col = _col;
        ++_i;
        ++_col;
        scan_template_chunk(true);
    }

    void scan_regex() {
        const size_t start = _i;
        const uint32_t start_line = _line;
        const uint32_t start_col = _col;
        ++_i;
        ++_col;
        bool in_class = false;
        for (;;) {
            if (_i >= _src.size()) {
                fail("unterminated regex literal");
                return;
            }
            size_t lt_len = 0;
            if (line_term_at(_i, lt_len)) {
                fail("unterminated regex literal");
                return;
            }
            const char c = _src[_i];
            if (c == '\\') {
                ++_i;
                ++_col;
                if (_i >= _src.size()) {
                    fail("unterminated regex literal");
                    return;
                }
                size_t l2 = 0;
                if (line_term_at(_i, l2)) {
                    fail("unterminated regex literal");
                    return;
                }
                bump_cp();
                continue;
            }
            if (c == '[') {
                in_class = true;
                ++_i;
                ++_col;
                continue;
            }
            if (c == ']') {
                in_class = false;
                ++_i;
                ++_col;
                continue;
            }
            if (c == '/' && !in_class) {
                ++_i;
                ++_col;
                break;
            }
            bump_cp();
        }
        while (!eof()) {
            const unsigned char u = static_cast<unsigned char>(_src[_i]);
            if (is_ascii_ident_part(static_cast<char>(u)) || u >= 0x80) {
                bump_cp();
            } else {
                break;
            }
        }
        push_token(TsTokKind::regex_lit, static_cast<uint32_t>(start), start_line, start_col);
        _regex_allowed = false;
    }

    void scan_punct() {
        static const char *const kPuncts[] = {
            ">>>=", "===", "!==", ">>>", "...", "**=", "<<=", ">>=", "&&=", "||=", "??=",
            "=>",   "==",  "!=",  "<=",  ">=",  "<<",  ">>",  "++",  "--",  "+=",  "-=",
            "*=",   "/=",  "%=",  "&=",  "|=",  "^=",  "&&",  "||",  "??",  "**",  "?.",
            "(",    ")",   "[",   "]",   "{",   "}",   ";",   ",",   "<",   ">",   "+",
            "-",    "*",   "/",   "%",   "&",   "|",   "^",   "!",   "~",   "?",   ":",
            "=",    ".",   "@",   "#",
        };
        const size_t start = _i;
        const uint32_t start_line = _line;
        const uint32_t start_col = _col;
        for (const char *lit : kPuncts) {
            const size_t len = std::char_traits<char>::length(lit);
            if (_i + len > _src.size()) {
                continue;
            }
            bool match = true;
            for (size_t k = 0; k < len; ++k) {
                if (_src[_i + k] != lit[k]) {
                    match = false;
                    break;
                }
            }
            if (!match) {
                continue;
            }
            if (len == 2 && lit[0] == '?' && lit[1] == '.' && is_ascii_digit(peek(2))) {
                /* `a?.3:0` is ternary `a ? .3 : 0`, not optional chaining. */
                continue;
            }
            _i += len;
            _col += static_cast<uint32_t>(len);
            push_token(TsTokKind::punct, static_cast<uint32_t>(start), start_line, start_col);
            _regex_allowed = punct_allows_regex(kimix::string_view(lit, len));
            return;
        }
        fail("unexpected character");
    }

    void scan_token() {
        _tok_begin = static_cast<uint32_t>(_i);
        _tok_line = _line;
        _tok_col = _col;
        const unsigned char c = static_cast<unsigned char>(_src[_i]);
        if (is_ascii_ident_start(static_cast<char>(c)) || c >= 0x80 ||
            (c == '\\' && peek(1) == 'u')) {
            scan_ident();
            return;
        }
        if (c == '#' && (is_ascii_ident_start(peek(1)) || peek(1) == '\\' ||
                         static_cast<unsigned char>(peek(1)) >= 0x80)) {
            scan_ident();
            return;
        }
        if (is_ascii_digit(static_cast<char>(c)) ||
            (c == '.' && is_ascii_digit(peek(1)))) {
            scan_number();
            return;
        }
        if (c == '\'' || c == '"') {
            scan_string();
            return;
        }
        if (c == '`') {
            scan_template_start();
            return;
        }
        if (c == '}') {
            if (!_tpl_depth.empty() && _tpl_depth.back() == 0) {
                _tpl_depth.pop_back();
                _tok_begin = static_cast<uint32_t>(_i);
                _tok_line = _line;
                _tok_col = _col;
                ++_i;
                ++_col;
                scan_template_chunk(false);
                return;
            }
            if (!_tpl_depth.empty()) {
                _tpl_depth.back()--;
            }
            scan_punct();
            return;
        }
        if (c == '{') {
            if (!_tpl_depth.empty()) {
                _tpl_depth.back()++;
            }
            scan_punct();
            return;
        }
        if (c == '/' && _regex_allowed) {
            /* `</` (JSX closing tag) is not a regex literal: emit `<` then
             * `/` so the parser reports the JSX construct as a type error
             * instead of a lexer error. */
            const bool after_lt = !_out.tokens.empty() &&
                                  _out.tokens.back().kind == TsTokKind::punct &&
                                  _out.tokens.back().end == _tok_begin &&
                                  _out.tokens.back().end == _out.tokens.back().begin + 1 &&
                                  _src[_out.tokens.back().begin] == '<';
            if (!after_lt) {
                scan_regex();
                return;
            }
            scan_punct();
            return;
        }
        scan_punct();
    }
};

TsLexOutput lex_all(kimix::string_view source) {
    ts_lexer lexer(source);
    return lexer.run();
}

/* ------------------------------------------------------------------------- */
/* Parser / eraser                                                           */
/* ------------------------------------------------------------------------- */

struct erase_op {
    uint32_t begin = 0;
    uint32_t end = 0;
    bool semicolon = false;
};

class ts_parser {
public:
    ts_parser(kimix::string_view source, const kimix::vector<TsToken> &tokens, RunMode mode)
        : _src(source), _toks(tokens), _mode(mode) {
        compute_matches();
    }

    bool parse_program() {
        _ctx_await = (_mode == RunMode::function_body);
        while (_ok && cur_kind() != TsTokKind::end) {
            parse_statement();
        }
        return _ok;
    }

    const kimix::vector<erase_op> &erases() const { return _erases; }
    Status error_status() const { return _err_status; }
    uint32_t error_line() const { return _err_line; }
    uint32_t error_column() const { return _err_col; }
    const kimix::string &error_message() const { return _err_msg; }

private:
    /* ---- token helpers -------------------------------------------------- */

    const TsToken &cur_tok() const { return _toks[_pos]; }
    TsTokKind cur_kind() const { return _toks[_pos].kind; }

    kimix::string_view raw_of(const TsToken &t) const {
        if (t.kind == TsTokKind::end || t.end <= t.begin) {
            return {};
        }
        return kimix::string_view(_src.data() + t.begin, t.end - t.begin);
    }

    kimix::string_view cur_raw() const {
        const TsToken &t = _toks[_pos];
        if (t.kind == TsTokKind::end) {
            return {};
        }
        const uint32_t b = t.begin + static_cast<uint32_t>(_gt);
        if (b >= t.end) {
            return {};
        }
        return kimix::string_view(_src.data() + b, t.end - b);
    }

    const TsToken &peek_tok(size_t k) const {
        size_t idx = _pos + k;
        if (idx >= _toks.size()) {
            idx = _toks.size() - 1;
        }
        return _toks[idx];
    }

    bool peek_is_punct(size_t k, kimix::string_view s) const {
        const TsToken &t = peek_tok(k);
        return t.kind == TsTokKind::punct && raw_of(t) == s;
    }

    bool peek_is_word(size_t k, kimix::string_view s) const {
        const TsToken &t = peek_tok(k);
        return t.kind == TsTokKind::ident && raw_of(t) == s;
    }

    bool peek_kind_is(size_t k, TsTokKind kind) const { return peek_tok(k).kind == kind; }

    bool peek_line_same(size_t k) const {
        if (k == 0) {
            return true;
        }
        const TsToken &t = peek_tok(k);
        if (t.kind == TsTokKind::end) {
            return false;
        }
        const TsToken &prev = peek_tok(k - 1);
        return t.line == prev.end_line;
    }

    bool cur_is_punct(kimix::string_view s) const {
        return cur_kind() == TsTokKind::punct && cur_raw() == s;
    }

    bool cur_is_word(kimix::string_view s) const {
        return cur_kind() == TsTokKind::ident && cur_raw() == s;
    }

    uint32_t cur_begin() const { return _toks[_pos].begin + static_cast<uint32_t>(_gt); }
    uint32_t cur_end() const { return _toks[_pos].end; }
    uint32_t cur_line() const { return _toks[_pos].line; }
    uint32_t cur_col() const { return _toks[_pos].col + static_cast<uint32_t>(_gt); }

    bool is_line_break_before_cur() const {
        if (_pos == 0 || _gt > 0) {
            return false;
        }
        return _toks[_pos].line > _toks[_pos - 1].end_line;
    }

    void advance() {
        if (!_ok) {
            return;
        }
        const TsToken &t = _toks[_pos];
        if (t.kind == TsTokKind::end) {
            return;
        }
        _last_end = t.end;
        _last_end_line = t.end_line;
        ++_pos;
        _gt = 0;
    }

    bool starts_with_gt() const {
        const kimix::string_view txt = cur_raw();
        return !txt.empty() && txt[0] == '>';
    }

    bool consume_gt() {
        if (!_ok) {
            return false;
        }
        const kimix::string_view txt = cur_raw();
        if (txt.empty() || txt[0] != '>') {
            return false;
        }
        const TsToken &t = _toks[_pos];
        _last_end = t.begin + static_cast<uint32_t>(_gt) + 1;
        _last_end_line = t.line;
        if (txt.size() == 1) {
            ++_pos;
            _gt = 0;
        } else {
            ++_gt;
        }
        return true;
    }

    /* ---- errors / erase log / speculation ------------------------------ */

    void fail_at(Status status, uint32_t line, uint32_t col, const char *msg) {
        if (!_ok) {
            return;
        }
        _ok = false;
        _err_status = status;
        _err_line = line == 0 ? 1 : line;
        _err_col = col == 0 ? 1 : col;
        _err_msg = msg;
    }

    void syntax_error(const char *msg) { fail_at(Status::syntax, cur_line(), cur_col(), msg); }
    void type_error(const char *msg) { fail_at(Status::typecheck, cur_line(), cur_col(), msg); }

    void erase_range(uint32_t begin, uint32_t end) {
        if (!_ok || end <= begin) {
            return;
        }
        erase_op op;
        op.begin = begin;
        op.end = end;
        op.semicolon = false;
        _erases.push_back(op);
    }

    void erase_token_here() { erase_range(cur_begin(), cur_end()); }

    void erase_whole_statement(uint32_t begin, uint32_t end) {
        if (!_ok || end <= begin) {
            return;
        }
        erase_op op;
        op.begin = begin;
        op.end = end;
        op.semicolon = true;
        _erases.push_back(op);
    }

    struct snap {
        size_t pos = 0;
        int gt = 0;
        uint32_t last_end = 0;
        uint32_t last_end_line = 1;
        size_t erases = 0;
    };

    snap save() const {
        snap s;
        s.pos = _pos;
        s.gt = _gt;
        s.last_end = _last_end;
        s.last_end_line = _last_end_line;
        s.erases = _erases.size();
        return s;
    }

    void restore(const snap &s) {
        _pos = s.pos;
        _gt = s.gt;
        _last_end = s.last_end;
        _last_end_line = s.last_end_line;
        _erases.resize(s.erases);
        _ok = true;
        _err_status = Status::syntax;
        _err_line = 1;
        _err_col = 1;
        _err_msg.clear();
    }

    static constexpr int kMaxParseDepth = 256;

    bool enter_depth() {
        if (!_ok) {
            return false;
        }
        if (_depth >= kMaxParseDepth) {
            fail_at(Status::limit, cur_line(), cur_col(), "nesting depth limit exceeded");
            return false;
        }
        ++_depth;
        return true;
    }

    void leave_depth() {
        if (_depth > 0) {
            --_depth;
        }
    }

    /* ---- bracket matching table ---------------------------------------- */

    void compute_matches() {
        _match.assign(_toks.size(), kNoMatch);
        kimix::vector<size_t> stack;
        for (size_t idx = 0; idx < _toks.size(); ++idx) {
            const TsToken &t = _toks[idx];
            if (t.kind != TsTokKind::punct) {
                continue;
            }
            const kimix::string_view txt = raw_of(t);
            if (txt == "(" || txt == "[" || txt == "{") {
                stack.push_back(idx);
            } else if (txt == ")" || txt == "]" || txt == "}") {
                if (!stack.empty()) {
                    const size_t open = stack.back();
                    stack.pop_back();
                    _match[open] = idx;
                    _match[idx] = open;
                }
            }
        }
    }

    size_t match_of(size_t idx) const {
        return idx < _match.size() ? _match[idx] : kNoMatch;
    }

    /* ---- token classification helpers ---------------------------------- */

    bool token_starts_type_at(size_t idx) const {
        if (idx >= _toks.size()) {
            return false;
        }
        const TsToken &t = _toks[idx];
        switch (t.kind) {
        case TsTokKind::string_lit:
        case TsTokKind::number:
        case TsTokKind::template_no_sub:
        case TsTokKind::template_head:
            return true;
        case TsTokKind::ident: {
            const kimix::string_view w = raw_of(t);
            if (w == "extends" || w == "implements" || w == "in" || w == "of" || w == "as" ||
                w == "satisfies" || w == "is") {
                return false;
            }
            return true;
        }
        case TsTokKind::punct: {
            const kimix::string_view txt = raw_of(t);
            return txt == "(" || txt == "[" || txt == "{" || txt == "<" || txt == "-" ||
                   txt == "|" || txt == "&";
        }
        default:
            return false;
        }
    }

    bool next_starts_type() const { return token_starts_type_at(_pos + 1); }

    bool token_starts_binding_at(size_t idx) const {
        if (idx >= _toks.size()) {
            return false;
        }
        const TsToken &t = _toks[idx];
        if (t.kind == TsTokKind::ident) {
            return true;
        }
        if (t.kind == TsTokKind::punct) {
            const kimix::string_view txt = raw_of(t);
            return txt == "{" || txt == "[";
        }
        return false;
    }

    bool starts_expression_at(size_t idx) const {
        if (idx >= _toks.size()) {
            return false;
        }
        const TsToken &t = _toks[idx];
        switch (t.kind) {
        case TsTokKind::end:
            return false;
        case TsTokKind::ident:
        case TsTokKind::number:
        case TsTokKind::string_lit:
        case TsTokKind::regex_lit:
        case TsTokKind::template_no_sub:
        case TsTokKind::template_head:
            return true;
        case TsTokKind::punct: {
            const kimix::string_view txt = raw_of(t);
            return txt == "(" || txt == "[" || txt == "{" || txt == "+" || txt == "-" ||
                   txt == "~" || txt == "!" || txt == "++" || txt == "--" || txt == "<" ||
                   txt == "...";
        }
        default:
            return false;
        }
    }

    static bool is_ts_param_modifier(kimix::string_view w) {
        return w == "public" || w == "private" || w == "protected" || w == "readonly" ||
               w == "override";
    }

    bool next_starts_binding_here() const { return token_starts_binding_at(_pos + 1); }

    /* ---- statements ----------------------------------------------------- */

    void consume_semicolon() {
        if (!_ok) {
            return;
        }
        if (cur_is_punct(";")) {
            advance();
            return;
        }
        if (cur_kind() == TsTokKind::end || cur_is_punct("}")) {
            return;
        }
        if (is_line_break_before_cur()) {
            return;
        }
        syntax_error("expected ';'");
    }

    bool is_interface_decl_start() const {
        if (!cur_is_word("interface")) {
            return false;
        }
        if (!peek_kind_is(1, TsTokKind::ident)) {
            return false;
        }
        return peek_is_punct(2, "{") || peek_is_punct(2, "<") || peek_is_word(2, "extends");
    }

    bool is_type_alias_start() const {
        if (!cur_is_word("type")) {
            return false;
        }
        if (!peek_kind_is(1, TsTokKind::ident)) {
            return false;
        }
        return peek_is_punct(2, "=") || peek_is_punct(2, "<");
    }

    bool is_declare_start() const {
        if (!cur_is_word("declare")) {
            return false;
        }
        if (!peek_kind_is(1, TsTokKind::ident)) {
            return false;
        }
        const kimix::string_view w = raw_of(peek_tok(1));
        return w == "const" || w == "let" || w == "var" || w == "function" || w == "class" ||
               w == "interface" || w == "type" || w == "namespace" || w == "module" ||
               w == "global" || w == "enum" || w == "abstract";
    }

    void parse_statement() {
        if (!enter_depth()) {
            return;
        }
        parse_statement_inner();
        leave_depth();
    }

    void parse_statement_inner() {
        if (!_ok) {
            return;
        }
        if (cur_kind() == TsTokKind::end) {
            syntax_error("unexpected end of input");
            return;
        }
        if (cur_is_punct("@")) {
            type_error("decorators are not supported");
            return;
        }
        if (cur_is_punct("{")) {
            parse_block();
            return;
        }
        if (cur_is_punct(";")) {
            advance();
            return;
        }
        if (cur_kind() == TsTokKind::ident && _gt == 0) {
            const kimix::string_view w = cur_raw();
            if (w == "interface" && is_interface_decl_start()) {
                parse_interface_declaration();
                return;
            }
            if (w == "type" && is_type_alias_start()) {
                parse_type_alias_declaration();
                return;
            }
            if (w == "declare" && is_declare_start()) {
                parse_declare_statement();
                return;
            }
            if (w == "enum" && (peek_kind_is(1, TsTokKind::ident) || peek_is_punct(1, "{"))) {
                type_error("enum declarations are not supported");
                return;
            }
            if (w == "namespace" && peek_kind_is(1, TsTokKind::ident)) {
                type_error("namespace declarations are not supported");
                return;
            }
            if (w == "module" &&
                (peek_kind_is(1, TsTokKind::ident) || peek_kind_is(1, TsTokKind::string_lit) ||
                 peek_is_punct(1, "{"))) {
                type_error("module declarations are not supported");
                return;
            }
            if (w == "import") {
                type_error("import declarations are not supported");
                return;
            }
            if (w == "export") {
                type_error("export declarations are not supported");
                return;
            }
            if (w == "abstract" && peek_is_word(1, "class")) {
                type_error("abstract classes are not supported");
                return;
            }
            if (w == "const") {
                if (peek_is_word(1, "enum")) {
                    type_error("const enums are not supported");
                    return;
                }
                if (token_starts_binding_at(_pos + 1)) {
                    parse_var_statement(false);
                    return;
                }
            }
            if (w == "let" && token_starts_binding_at(_pos + 1)) {
                parse_var_statement(false);
                return;
            }
            if (w == "var" && token_starts_binding_at(_pos + 1)) {
                parse_var_statement(false);
                return;
            }
            if (w == "function") {
                parse_function_declaration(false, false);
                return;
            }
            if (w == "async" && peek_is_word(1, "function") && peek_line_same(1)) {
                advance();
                parse_function_declaration(true, false);
                return;
            }
            if (w == "class") {
                parse_class_core(true, false);
                return;
            }
            if (w == "if") {
                parse_if_statement();
                return;
            }
            if (w == "while") {
                parse_while_statement();
                return;
            }
            if (w == "do") {
                parse_do_statement();
                return;
            }
            if (w == "for") {
                parse_for_statement();
                return;
            }
            if (w == "switch") {
                parse_switch_statement();
                return;
            }
            if (w == "try") {
                parse_try_statement();
                return;
            }
            if (w == "with") {
                parse_with_statement();
                return;
            }
            if (w == "return") {
                parse_return_statement();
                return;
            }
            if (w == "throw") {
                parse_throw_statement();
                return;
            }
            if (w == "break" || w == "continue") {
                advance();
                if (cur_kind() == TsTokKind::ident && !is_line_break_before_cur()) {
                    advance();
                }
                consume_semicolon();
                return;
            }
            if (w == "debugger") {
                advance();
                consume_semicolon();
                return;
            }
            if (w != "default" && w != "case" && peek_is_punct(1, ":")) {
                /* labeled statement */
                advance();
                advance();
                parse_statement();
                return;
            }
        }
        parse_expression(false);
        if (!_ok) {
            return;
        }
        consume_semicolon();
    }

    void parse_block() {
        if (!cur_is_punct("{")) {
            syntax_error("expected '{'");
            return;
        }
        advance();
        while (_ok && !cur_is_punct("}")) {
            if (cur_kind() == TsTokKind::end) {
                syntax_error("unterminated block");
                return;
            }
            parse_statement();
        }
        if (_ok) {
            advance();
        }
    }

    void parse_function_body(bool is_async, bool is_generator) {
        if (!cur_is_punct("{")) {
            syntax_error("expected function body");
            return;
        }
        const bool saved_await = _ctx_await;
        const bool saved_generator = _ctx_generator;
        _ctx_await = is_async;
        _ctx_generator = is_generator;
        ++_fn_depth;
        parse_block();
        --_fn_depth;
        _ctx_await = saved_await;
        _ctx_generator = saved_generator;
    }

    void parse_if_statement() {
        advance();
        if (!cur_is_punct("(")) {
            syntax_error("expected '(' after 'if'");
            return;
        }
        advance();
        parse_expression(false);
        if (!_ok) {
            return;
        }
        if (!cur_is_punct(")")) {
            syntax_error("expected ')' after if condition");
            return;
        }
        advance();
        parse_statement();
        if (!_ok) {
            return;
        }
        if (cur_is_word("else")) {
            advance();
            parse_statement();
        }
    }

    void parse_while_statement() {
        advance();
        if (!cur_is_punct("(")) {
            syntax_error("expected '(' after 'while'");
            return;
        }
        advance();
        parse_expression(false);
        if (!_ok) {
            return;
        }
        if (!cur_is_punct(")")) {
            syntax_error("expected ')' after while condition");
            return;
        }
        advance();
        parse_statement();
    }

    void parse_with_statement() {
        advance();
        if (!cur_is_punct("(")) {
            syntax_error("expected '(' after 'with'");
            return;
        }
        advance();
        parse_expression(false);
        if (!_ok) {
            return;
        }
        if (!cur_is_punct(")")) {
            syntax_error("expected ')' after with expression");
            return;
        }
        advance();
        parse_statement();
    }

    void parse_do_statement() {
        advance();
        parse_statement();
        if (!_ok) {
            return;
        }
        if (!cur_is_word("while")) {
            syntax_error("expected 'while' after do body");
            return;
        }
        advance();
        if (!cur_is_punct("(")) {
            syntax_error("expected '(' after 'while'");
            return;
        }
        advance();
        parse_expression(false);
        if (!_ok) {
            return;
        }
        if (!cur_is_punct(")")) {
            syntax_error("expected ')' after while condition");
            return;
        }
        advance();
        if (cur_is_punct(";")) {
            advance();
        }
    }

    void parse_for_statement() {
        advance();
        if (_ctx_await && cur_is_word("await")) {
            advance();
        }
        if (!cur_is_punct("(")) {
            syntax_error("expected '(' after 'for'");
            return;
        }
        advance();
        if (cur_is_punct(";")) {
            advance();
        } else if ((cur_is_word("const") || cur_is_word("let") || cur_is_word("var")) &&
                   token_starts_binding_at(_pos + 1)) {
            advance();
            parse_var_declaration_core(true);
            if (!_ok) {
                return;
            }
        } else {
            parse_expression(true);
            if (!_ok) {
                return;
            }
        }
        if (cur_is_word("of") || cur_is_word("in")) {
            advance();
            parse_assignment_expression(false);
            if (!_ok) {
                return;
            }
            if (!cur_is_punct(")")) {
                syntax_error("expected ')' in for statement");
                return;
            }
            advance();
            parse_statement();
            return;
        }
        if (!cur_is_punct(";")) {
            syntax_error("expected ';' in for statement");
            return;
        }
        advance();
        if (!cur_is_punct(";")) {
            parse_expression(false);
            if (!_ok) {
                return;
            }
        }
        if (!cur_is_punct(";")) {
            syntax_error("expected ';' in for statement");
            return;
        }
        advance();
        if (!cur_is_punct(")")) {
            parse_expression(false);
            if (!_ok) {
                return;
            }
        }
        if (!cur_is_punct(")")) {
            syntax_error("expected ')' in for statement");
            return;
        }
        advance();
        parse_statement();
    }

    void parse_switch_statement() {
        advance();
        if (!cur_is_punct("(")) {
            syntax_error("expected '(' after 'switch'");
            return;
        }
        advance();
        parse_expression(false);
        if (!_ok) {
            return;
        }
        if (!cur_is_punct(")")) {
            syntax_error("expected ')' after switch expression");
            return;
        }
        advance();
        if (!cur_is_punct("{")) {
            syntax_error("expected '{' in switch statement");
            return;
        }
        advance();
        while (_ok && !cur_is_punct("}")) {
            if (cur_kind() == TsTokKind::end) {
                syntax_error("unterminated switch statement");
                return;
            }
            if (cur_is_word("case")) {
                advance();
                parse_expression(false);
                if (!_ok) {
                    return;
                }
                if (!cur_is_punct(":")) {
                    syntax_error("expected ':' after case expression");
                    return;
                }
                advance();
                continue;
            }
            if (cur_is_word("default") && peek_is_punct(1, ":")) {
                advance();
                advance();
                continue;
            }
            parse_statement();
        }
        if (_ok) {
            advance();
        }
    }

    void parse_try_statement() {
        advance();
        if (!cur_is_punct("{")) {
            syntax_error("expected '{' after 'try'");
            return;
        }
        parse_block();
        if (!_ok) {
            return;
        }
        if (cur_is_word("catch")) {
            advance();
            if (cur_is_punct("(")) {
                advance();
                if (cur_is_punct("@")) {
                    type_error("decorators are not supported");
                    return;
                }
                parse_binding_pattern();
                if (!_ok) {
                    return;
                }
                if (cur_is_punct(":")) {
                    const uint32_t start = cur_begin();
                    advance();
                    parse_type();
                    if (!_ok) {
                        return;
                    }
                    erase_range(start, _last_end);
                }
                if (!cur_is_punct(")")) {
                    syntax_error("expected ')' in catch clause");
                    return;
                }
                advance();
            }
            if (!cur_is_punct("{")) {
                syntax_error("expected '{' in catch clause");
                return;
            }
            parse_block();
            if (!_ok) {
                return;
            }
        }
        if (cur_is_word("finally")) {
            advance();
            parse_block();
        }
    }

    void parse_return_statement() {
        if (_fn_depth == 0 && _mode == RunMode::script) {
            syntax_error("'return' outside of a function");
            return;
        }
        advance();
        if (cur_kind() == TsTokKind::end || cur_is_punct(";") || cur_is_punct("}") ||
            is_line_break_before_cur()) {
            consume_semicolon();
            return;
        }
        parse_expression(false);
        if (!_ok) {
            return;
        }
        consume_semicolon();
    }

    void parse_throw_statement() {
        advance();
        parse_expression(false);
        if (!_ok) {
            return;
        }
        consume_semicolon();
    }

    /* ---- variable / binding parsing ------------------------------------ */

    void parse_binding_pattern() {
        if (!_ok) {
            return;
        }
        if (cur_kind() == TsTokKind::ident) {
            advance();
            return;
        }
        if (cur_is_punct("[")) {
            advance();
            while (_ok && !cur_is_punct("]")) {
                if (cur_kind() == TsTokKind::end) {
                    syntax_error("unterminated array binding pattern");
                    return;
                }
                if (cur_is_punct(",")) {
                    advance();
                    continue;
                }
                if (cur_is_punct("...")) {
                    advance();
                    parse_binding_pattern();
                    if (!_ok) {
                        return;
                    }
                    break;
                }
                parse_binding_pattern();
                if (!_ok) {
                    return;
                }
                if (cur_is_punct("=")) {
                    advance();
                    parse_assignment_expression(false);
                    if (!_ok) {
                        return;
                    }
                }
                if (cur_is_punct(",")) {
                    advance();
                    continue;
                }
                if (!cur_is_punct("]")) {
                    syntax_error("expected ']' in array binding pattern");
                    return;
                }
            }
            if (_ok) {
                advance();
            }
            return;
        }
        if (cur_is_punct("{")) {
            advance();
            while (_ok && !cur_is_punct("}")) {
                if (cur_kind() == TsTokKind::end) {
                    syntax_error("unterminated object binding pattern");
                    return;
                }
                if (cur_is_punct(",")) {
                    advance();
                    continue;
                }
                if (cur_is_punct("...")) {
                    advance();
                    parse_binding_pattern();
                    if (!_ok) {
                        return;
                    }
                    if (cur_is_punct(",")) {
                        advance();
                    }
                    if (!cur_is_punct("}")) {
                        syntax_error("expected '}' in object binding pattern");
                        return;
                    }
                    break;
                }
                if (cur_is_punct("[")) {
                    advance();
                    parse_assignment_expression(false);
                    if (!_ok) {
                        return;
                    }
                    if (!cur_is_punct("]")) {
                        syntax_error("expected ']' in computed binding property");
                        return;
                    }
                    advance();
                    if (!cur_is_punct(":")) {
                        syntax_error("expected ':' after computed binding property");
                        return;
                    }
                    advance();
                    parse_binding_pattern();
                    if (!_ok) {
                        return;
                    }
                    if (cur_is_punct("=")) {
                        advance();
                        parse_assignment_expression(false);
                        if (!_ok) {
                            return;
                        }
                    }
                } else if (cur_kind() == TsTokKind::ident ||
                           cur_kind() == TsTokKind::string_lit ||
                           cur_kind() == TsTokKind::number) {
                    advance();
                    if (cur_is_punct(":")) {
                        advance();
                        parse_binding_pattern();
                        if (!_ok) {
                            return;
                        }
                    }
                    if (cur_is_punct("=")) {
                        advance();
                        parse_assignment_expression(false);
                        if (!_ok) {
                            return;
                        }
                    }
                } else {
                    syntax_error("expected property name in object binding pattern");
                    return;
                }
                if (cur_is_punct(",")) {
                    advance();
                    continue;
                }
                if (!cur_is_punct("}")) {
                    syntax_error("expected '}' in object binding pattern");
                    return;
                }
            }
            if (_ok) {
                advance();
            }
            return;
        }
        syntax_error("expected binding pattern");
    }

    void parse_var_declaration_core(bool in_for) {
        for (;;) {
            if (!_ok) {
                return;
            }
            parse_binding_pattern();
            if (!_ok) {
                return;
            }
            if (cur_is_punct("!")) {
                erase_token_here();
                advance();
            }
            if (cur_is_punct(":")) {
                const uint32_t start = cur_begin();
                advance();
                parse_type();
                if (!_ok) {
                    return;
                }
                erase_range(start, _last_end);
            }
            if (cur_is_punct("=")) {
                advance();
                parse_assignment_expression(in_for);
                if (!_ok) {
                    return;
                }
            }
            if (in_for && (cur_is_word("of") || cur_is_word("in"))) {
                return;
            }
            if (cur_is_punct(",")) {
                advance();
                continue;
            }
            return;
        }
    }

    void parse_var_statement(bool in_for) {
        advance(); /* const / let / var */
        parse_var_declaration_core(in_for);
        if (!_ok) {
            return;
        }
        if (!in_for) {
            consume_semicolon();
        }
    }

    /* ---- parameters ----------------------------------------------------- */

    void parse_params(bool type_context) {
        (void)type_context;
        if (!cur_is_punct("(")) {
            syntax_error("expected '('");
            return;
        }
        advance();
        bool first = true;
        while (_ok && !cur_is_punct(")")) {
            if (cur_kind() == TsTokKind::end) {
                syntax_error("unterminated parameter list");
                return;
            }
            if (cur_is_punct("@")) {
                type_error("decorators are not supported");
                return;
            }
            if (cur_kind() == TsTokKind::ident && is_ts_param_modifier(cur_raw()) &&
                next_starts_binding_here()) {
                type_error("parameter properties are not supported");
                return;
            }
            if (first && cur_is_word("this") && peek_is_punct(1, ":")) {
                const uint32_t this_begin = cur_begin();
                advance();
                advance(); /* ':' */
                parse_type();
                if (!_ok) {
                    return;
                }
                if (cur_is_punct(",")) {
                    const uint32_t comma_end = cur_end();
                    advance();
                    erase_range(this_begin, comma_end);
                } else {
                    erase_range(this_begin, _last_end);
                }
                first = false;
                continue;
            }
            if (cur_is_punct("...")) {
                advance();
            }
            parse_binding_pattern();
            if (!_ok) {
                return;
            }
            if (cur_is_punct("?")) {
                erase_token_here();
                advance();
            }
            if (cur_is_punct(":")) {
                const uint32_t start = cur_begin();
                advance();
                parse_type();
                if (!_ok) {
                    return;
                }
                erase_range(start, _last_end);
            }
            if (cur_is_punct("=")) {
                advance();
                parse_assignment_expression(false);
                if (!_ok) {
                    return;
                }
            }
            first = false;
            if (cur_is_punct(",")) {
                advance();
                continue;
            }
            break;
        }
        if (!_ok) {
            return;
        }
        if (!cur_is_punct(")")) {
            syntax_error("expected ')' after parameters");
            return;
        }
        advance();
    }

    void parse_type_predicate_or_type() {
        if (cur_is_word("asserts") && peek_kind_is(1, TsTokKind::ident)) {
            advance();
            advance();
            if (cur_is_word("is")) {
                advance();
                parse_type();
            }
            return;
        }
        if (cur_kind() == TsTokKind::ident && peek_is_word(1, "is")) {
            advance();
            advance();
            parse_type();
            return;
        }
        parse_type();
    }

    void parse_return_type_annotation() {
        if (!cur_is_punct(":")) {
            return;
        }
        const uint32_t start = cur_begin();
        advance();
        parse_type_predicate_or_type();
        if (!_ok) {
            return;
        }
        erase_range(start, _last_end);
    }

    /* ---- type parser ---------------------------------------------------- */

    void parse_type() {
        if (!enter_depth()) {
            return;
        }
        parse_conditional_type();
        leave_depth();
    }

    void parse_conditional_type() {
        parse_union_type();
        if (!_ok) {
            return;
        }
        if (cur_is_word("extends")) {
            const snap s = save();
            advance();
            parse_union_type();
            if (_ok && cur_is_punct("?")) {
                advance();
                parse_type();
                if (!_ok) {
                    return;
                }
                if (!cur_is_punct(":")) {
                    syntax_error("expected ':' in conditional type");
                    return;
                }
                advance();
                parse_type();
                return;
            }
            restore(s);
        }
    }

    void parse_union_type() {
        if (cur_is_punct("|")) {
            advance();
        }
        parse_intersection_type();
        while (_ok && cur_is_punct("|")) {
            advance();
            parse_intersection_type();
        }
    }

    void parse_intersection_type() {
        if (cur_is_punct("&")) {
            advance();
        }
        parse_type_operator();
        while (_ok && cur_is_punct("&")) {
            advance();
            parse_type_operator();
        }
    }

    void parse_type_operator() {
        if (!enter_depth()) {
            return;
        }
        if ((cur_is_word("keyof") || cur_is_word("unique") || cur_is_word("readonly")) &&
            next_starts_type()) {
            advance();
            parse_type_operator();
        } else {
            parse_postfix_type();
        }
        leave_depth();
    }

    void parse_postfix_type() {
        parse_primary_type();
        while (_ok && cur_is_punct("[")) {
            advance();
            if (cur_is_punct("]")) {
                advance();
                continue;
            }
            parse_type();
            if (!_ok) {
                return;
            }
            if (!cur_is_punct("]")) {
                syntax_error("expected ']' in indexed access type");
                return;
            }
            advance();
        }
    }

    void parse_type_args() {
        if (!cur_is_punct("<")) {
            syntax_error("expected '<'");
            return;
        }
        advance();
        for (;;) {
            if (!_ok) {
                return;
            }
            parse_type();
            if (!_ok) {
                return;
            }
            if (cur_is_punct(",")) {
                advance();
                if (starts_with_gt()) {
                    break;
                }
                continue;
            }
            break;
        }
        if (!consume_gt()) {
            syntax_error("expected '>' to close type argument list");
        }
    }

    void parse_type_params() {
        /* cur is '<' */
        const uint32_t start = cur_begin();
        advance();
        for (;;) {
            if (!_ok) {
                return;
            }
            for (;;) {
                if ((cur_is_word("const") || cur_is_word("in") || cur_is_word("out")) &&
                    next_starts_ident_here()) {
                    advance();
                    continue;
                }
                break;
            }
            if (cur_kind() != TsTokKind::ident) {
                syntax_error("expected type parameter name");
                return;
            }
            advance();
            if (cur_is_word("extends")) {
                advance();
                parse_type();
                if (!_ok) {
                    return;
                }
            }
            if (cur_is_punct("=")) {
                advance();
                parse_type();
                if (!_ok) {
                    return;
                }
            }
            if (cur_is_punct(",")) {
                advance();
                if (starts_with_gt()) {
                    break;
                }
                continue;
            }
            break;
        }
        if (!_ok) {
            return;
        }
        if (!consume_gt()) {
            syntax_error("expected '>' to close type parameter list");
            return;
        }
        erase_range(start, _last_end);
    }

    bool next_starts_ident_here() const { return peek_kind_is(1, TsTokKind::ident); }

    void parse_primary_type() {
        if (!_ok) {
            return;
        }
        if (cur_kind() == TsTokKind::end) {
            syntax_error("unexpected end of input in type");
            return;
        }
        if (cur_is_punct("@")) {
            type_error("decorators are not supported");
            return;
        }
        if (cur_is_punct("<")) {
            /* generic function type: <T>(...) => R (JSX is rejected elsewhere) */
            parse_type_params();
            if (!_ok) {
                return;
            }
            if (!cur_is_punct("(")) {
                syntax_error("expected '(' in function type");
                return;
            }
            parse_params(true);
            if (!_ok) {
                return;
            }
            if (!cur_is_punct("=>")) {
                syntax_error("expected '=>' in function type");
                return;
            }
            advance();
            parse_type_predicate_or_type();
            return;
        }
        if (cur_is_punct("(")) {
            const size_t close = match_of(_pos);
            bool is_function_type = false;
            if (close != kNoMatch && close + 1 < _toks.size()) {
                const TsToken &after = _toks[close + 1];
                is_function_type = after.kind == TsTokKind::punct && raw_of(after) == "=>";
            }
            if (is_function_type) {
                parse_params(true);
                if (!_ok) {
                    return;
                }
                if (!cur_is_punct("=>")) {
                    syntax_error("expected '=>' in function type");
                    return;
                }
                advance();
                parse_type_predicate_or_type();
                return;
            }
            advance();
            parse_type();
            if (!_ok) {
                return;
            }
            if (!cur_is_punct(")")) {
                syntax_error("expected ')' in type");
                return;
            }
            advance();
            return;
        }
        if (cur_is_punct("{")) {
            parse_object_type();
            return;
        }
        if (cur_is_punct("[")) {
            parse_tuple_type();
            return;
        }
        if (cur_is_word("new")) {
            advance();
            if (cur_is_punct("<")) {
                parse_type_params();
                if (!_ok) {
                    return;
                }
            }
            if (!cur_is_punct("(")) {
                syntax_error("expected '(' in constructor type");
                return;
            }
            parse_params(true);
            if (!_ok) {
                return;
            }
            if (!cur_is_punct("=>")) {
                syntax_error("expected '=>' in constructor type");
                return;
            }
            advance();
            parse_type_predicate_or_type();
            return;
        }
        if (cur_is_word("typeof")) {
            advance();
            if (cur_is_word("import")) {
                type_error("import types are not supported");
                return;
            }
            if (cur_kind() != TsTokKind::ident) {
                syntax_error("expected identifier after 'typeof'");
                return;
            }
            advance();
            while (cur_is_punct(".") && peek_kind_is(1, TsTokKind::ident)) {
                advance();
                advance();
            }
            if (cur_is_punct("<")) {
                parse_type_args();
            }
            return;
        }
        if (cur_is_word("import")) {
            type_error("import types are not supported");
            return;
        }
        if (cur_is_word("infer")) {
            advance();
            if (cur_kind() != TsTokKind::ident) {
                syntax_error("expected type parameter name after 'infer'");
                return;
            }
            advance();
            if (cur_is_word("extends")) {
                advance();
                parse_union_type();
            }
            return;
        }
        if (cur_is_word("asserts") && peek_kind_is(1, TsTokKind::ident)) {
            advance();
            advance();
            if (cur_is_word("is")) {
                advance();
                parse_type();
            }
            return;
        }
        if (cur_kind() == TsTokKind::ident && peek_is_word(1, "is")) {
            advance();
            advance();
            parse_type();
            return;
        }
        if (cur_is_punct("-")) {
            advance();
            if (cur_kind() != TsTokKind::number) {
                syntax_error("expected numeric literal type");
                return;
            }
            advance();
            return;
        }
        if (cur_kind() == TsTokKind::string_lit || cur_kind() == TsTokKind::number) {
            advance();
            return;
        }
        if (cur_kind() == TsTokKind::template_no_sub) {
            advance();
            return;
        }
        if (cur_kind() == TsTokKind::template_head) {
            advance();
            parse_type();
            if (!_ok) {
                return;
            }
            while (_ok && cur_kind() == TsTokKind::template_middle) {
                advance();
                parse_type();
            }
            if (!_ok) {
                return;
            }
            if (cur_kind() != TsTokKind::template_tail) {
                syntax_error("unterminated template literal type");
                return;
            }
            advance();
            return;
        }
        if (cur_kind() == TsTokKind::ident) {
            advance();
            while (cur_is_punct(".") && peek_kind_is(1, TsTokKind::ident)) {
                advance();
                advance();
            }
            if (cur_is_punct("<")) {
                parse_type_args();
            }
            return;
        }
        syntax_error("unexpected token in type");
    }

    void parse_tuple_type() {
        advance(); /* '[' */
        while (_ok && !cur_is_punct("]")) {
            if (cur_kind() == TsTokKind::end) {
                syntax_error("unterminated tuple type");
                return;
            }
            if (cur_is_punct(",")) {
                advance();
                continue;
            }
            if (cur_is_punct("...")) {
                advance();
                /* optional rest label: `...rest: T[]` */
                if (cur_kind() == TsTokKind::ident && peek_is_punct(1, ":")) {
                    advance();
                    advance(); /* ':' */
                }
                parse_type();
                if (!_ok) {
                    return;
                }
                continue;
            }
            if (cur_kind() == TsTokKind::ident &&
                (peek_is_punct(1, ":") ||
                 (peek_is_punct(1, "?") && peek_is_punct(2, ":")))) {
                advance();
                if (cur_is_punct("?")) {
                    advance();
                }
                advance(); /* ':' */
            }
            parse_type();
            if (!_ok) {
                return;
            }
            if (cur_is_punct("?")) {
                advance();
            }
            if (cur_is_punct(",")) {
                advance();
                continue;
            }
            if (!cur_is_punct("]")) {
                syntax_error("expected ',' or ']' in tuple type");
                return;
            }
        }
        if (_ok) {
            advance(); /* ']' */
        }
    }

    bool member_key_name_follows() const {
        /* True when the current ident word is a modifier (`readonly`) rather
         * than a member name: the next token is not one of the tokens that
         * would make the word itself a key. */
        const TsToken &nx = peek_tok(1);
        if (nx.kind == TsTokKind::punct) {
            const kimix::string_view txt = raw_of(nx);
            if (txt == ":" || txt == "?" || txt == "(" || txt == "<" || txt == ";" ||
                txt == "," || txt == "}" || txt == "=" || txt == ")") {
                return false;
            }
        }
        return true;
    }

    bool is_mapped_type_here() const {
        /* cur is '['; mapped when '[' ident 'in' */
        return cur_is_punct("[") && peek_kind_is(1, TsTokKind::ident) && peek_is_word(2, "in");
    }

    void parse_mapped_type_tail() {
        /* cur is '[' ident 'in' ... */
        advance(); /* '[' */
        advance(); /* ident */
        advance(); /* 'in' */
        parse_type();
        if (!_ok) {
            return;
        }
        if (cur_is_word("as")) {
            advance();
            parse_type();
            if (!_ok) {
                return;
            }
        }
        if (!cur_is_punct("]")) {
            syntax_error("expected ']' in mapped type");
            return;
        }
        advance();
        if ((cur_is_punct("+") || cur_is_punct("-")) && peek_is_punct(1, "?")) {
            advance();
        }
        if (cur_is_punct("?")) {
            advance();
        }
        if (!cur_is_punct(":")) {
            syntax_error("expected ':' in mapped type");
            return;
        }
        advance();
        parse_type();
    }

    void parse_call_signature_tail() {
        if (cur_is_punct("<")) {
            parse_type_params();
            if (!_ok) {
                return;
            }
        }
        if (!cur_is_punct("(")) {
            syntax_error("expected '(' in call signature");
            return;
        }
        parse_params(true);
        if (!_ok) {
            return;
        }
        if (cur_is_punct(":")) {
            advance();
            parse_type_predicate_or_type();
        }
    }

    void parse_type_member_key() {
        if (cur_kind() == TsTokKind::ident || cur_kind() == TsTokKind::string_lit ||
            cur_kind() == TsTokKind::number) {
            advance();
            return;
        }
        syntax_error("expected property name in object type");
    }

    void parse_type_member_tail() {
        if (cur_is_punct("?")) {
            advance();
        }
        if (cur_is_punct("<") || cur_is_punct("(")) {
            parse_call_signature_tail();
            return;
        }
        if (cur_is_punct(":")) {
            advance();
            parse_type();
            return;
        }
        syntax_error("expected ':' in object type member");
    }

    void parse_object_type() {
        if (!cur_is_punct("{")) {
            syntax_error("expected '{' in object type");
            return;
        }
        advance();
        while (_ok && !cur_is_punct("}")) {
            if (cur_kind() == TsTokKind::end) {
                syntax_error("unterminated object type");
                return;
            }
            if (cur_is_punct(";") || cur_is_punct(",")) {
                advance();
                continue;
            }
            if (cur_is_punct("@")) {
                type_error("decorators are not supported");
                return;
            }
            /* mapped-type modifier prefix: readonly / +readonly / -readonly */
            if ((cur_is_punct("+") || cur_is_punct("-")) && peek_is_word(1, "readonly")) {
                advance();
                advance();
            } else if (cur_is_word("readonly") && member_key_name_follows()) {
                advance();
            }
            if (is_mapped_type_here()) {
                parse_mapped_type_tail();
                continue;
            }
            if (cur_is_punct("(") || cur_is_punct("<")) {
                parse_call_signature_tail();
                continue;
            }
            if (cur_is_word("new") && (peek_is_punct(1, "(") || peek_is_punct(1, "<"))) {
                advance();
                parse_call_signature_tail();
                continue;
            }
            if ((cur_is_word("get") || cur_is_word("set")) && member_key_name_follows()) {
                advance();
            }
            if (cur_is_punct("[")) {
                if (peek_kind_is(1, TsTokKind::ident) && peek_is_punct(2, ":")) {
                    /* index signature [key: string]: T */
                    advance();
                    advance();
                    advance(); /* ':' */
                    parse_type();
                    if (!_ok) {
                        return;
                    }
                    if (!cur_is_punct("]")) {
                        syntax_error("expected ']' in index signature");
                        return;
                    }
                    advance();
                    if (!cur_is_punct(":")) {
                        syntax_error("expected ':' in index signature");
                        return;
                    }
                    advance();
                    parse_type();
                    continue;
                }
                /* computed property */
                advance();
                parse_assignment_expression(false);
                if (!_ok) {
                    return;
                }
                if (!cur_is_punct("]")) {
                    syntax_error("expected ']' in computed property name");
                    return;
                }
                advance();
                parse_type_member_tail();
                continue;
            }
            parse_type_member_key();
            if (!_ok) {
                return;
            }
            parse_type_member_tail();
        }
        if (_ok) {
            advance(); /* '}' */
        }
    }

    void parse_interface_decl_inner() {
        advance(); /* 'interface' */
        if (cur_kind() != TsTokKind::ident) {
            syntax_error("expected interface name");
            return;
        }
        advance();
        if (cur_is_punct("<")) {
            parse_type_params();
            if (!_ok) {
                return;
            }
        }
        if (cur_is_word("extends")) {
            advance();
            parse_type();
            if (!_ok) {
                return;
            }
            while (cur_is_punct(",")) {
                advance();
                parse_type();
                if (!_ok) {
                    return;
                }
            }
        }
        if (!cur_is_punct("{")) {
            syntax_error("expected '{' in interface declaration");
            return;
        }
        parse_object_type();
    }

    void parse_interface_declaration() {
        const uint32_t start = cur_begin();
        parse_interface_decl_inner();
        if (!_ok) {
            return;
        }
        erase_whole_statement(start, _last_end);
    }

    void parse_type_alias_inner() {
        advance(); /* 'type' */
        if (cur_kind() != TsTokKind::ident) {
            syntax_error("expected type alias name");
            return;
        }
        advance();
        if (cur_is_punct("<")) {
            parse_type_params();
            if (!_ok) {
                return;
            }
        }
        if (!cur_is_punct("=")) {
            syntax_error("expected '=' in type alias");
            return;
        }
        advance();
        parse_type();
    }

    void parse_type_alias_declaration() {
        const uint32_t start = cur_begin();
        parse_type_alias_inner();
        if (!_ok) {
            return;
        }
        if (cur_is_punct(";")) {
            advance();
        } else if (!(cur_kind() == TsTokKind::end || cur_is_punct("}") ||
                     is_line_break_before_cur())) {
            syntax_error("expected ';' after type alias");
            return;
        }
        erase_whole_statement(start, _last_end);
    }

    void parse_declare_statement() {
        const uint32_t start = cur_begin();
        advance(); /* 'declare' */
        if (!_ok) {
            return;
        }
        if (cur_is_punct("@")) {
            type_error("decorators are not supported");
            return;
        }
        if (cur_kind() != TsTokKind::ident) {
            syntax_error("expected a declaration after 'declare'");
            return;
        }
        const kimix::string_view w = cur_raw();
        if (w == "namespace") {
            type_error("namespace declarations are not supported");
            return;
        }
        if (w == "module" || w == "global") {
            type_error("module declarations are not supported");
            return;
        }
        if (w == "enum") {
            type_error("enum declarations are not supported");
            return;
        }
        if (w == "abstract") {
            type_error("abstract classes are not supported");
            return;
        }
        if (w == "const" && peek_is_word(1, "enum")) {
            type_error("const enums are not supported");
            return;
        }
        if (w == "const" || w == "let" || w == "var") {
            advance();
            parse_var_declaration_core(false);
            if (!_ok) {
                return;
            }
            consume_semicolon();
            if (!_ok) {
                return;
            }
        } else if (w == "function") {
            parse_function_declaration(false, true);
            if (!_ok) {
                return;
            }
            consume_semicolon();
            if (!_ok) {
                return;
            }
        } else if (w == "class") {
            parse_class_core(true, true);
            if (!_ok) {
                return;
            }
        } else if (w == "interface") {
            if (!is_interface_decl_start()) {
                syntax_error("expected interface declaration after 'declare'");
                return;
            }
            parse_interface_decl_inner();
            if (!_ok) {
                return;
            }
        } else if (w == "type") {
            if (!is_type_alias_start()) {
                syntax_error("expected type alias after 'declare'");
                return;
            }
            parse_type_alias_inner();
            if (!_ok) {
                return;
            }
            consume_semicolon();
            if (!_ok) {
                return;
            }
        } else {
            type_error("unsupported ambient declaration");
            return;
        }
        erase_whole_statement(start, _last_end);
    }

    /* ---- functions / classes ------------------------------------------- */

    void parse_function_declaration(bool is_async, bool ambient) {
        advance(); /* 'function' */
        bool is_generator = false;
        if (cur_is_punct("*")) {
            is_generator = true;
            advance();
        }
        if (cur_kind() != TsTokKind::ident) {
            syntax_error("expected function name");
            return;
        }
        advance();
        if (cur_is_punct("<")) {
            parse_type_params();
            if (!_ok) {
                return;
            }
        }
        if (!cur_is_punct("(")) {
            syntax_error("expected '(' in function declaration");
            return;
        }
        parse_params(false);
        if (!_ok) {
            return;
        }
        if (cur_is_punct(":")) {
            parse_return_type_annotation();
            if (!_ok) {
                return;
            }
        }
        if (ambient) {
            if (cur_is_punct("{")) {
                parse_function_body(is_async, is_generator);
            }
            return;
        }
        if (!cur_is_punct("{")) {
            if (cur_is_punct(";") || cur_kind() == TsTokKind::end || cur_is_punct("}") ||
                is_line_break_before_cur()) {
                type_error("function overload signatures without a body are not supported");
            } else {
                syntax_error("expected function body");
            }
            return;
        }
        parse_function_body(is_async, is_generator);
    }

    void parse_function_expression(bool is_async) {
        advance(); /* 'function' */
        bool is_generator = false;
        if (cur_is_punct("*")) {
            is_generator = true;
            advance();
        }
        if (cur_kind() == TsTokKind::ident) {
            advance(); /* optional name */
        }
        if (cur_is_punct("<")) {
            parse_type_params();
            if (!_ok) {
                return;
            }
        }
        if (!cur_is_punct("(")) {
            syntax_error("expected '(' in function expression");
            return;
        }
        parse_params(false);
        if (!_ok) {
            return;
        }
        if (cur_is_punct(":")) {
            parse_return_type_annotation();
            if (!_ok) {
                return;
            }
        }
        if (!cur_is_punct("{")) {
            syntax_error("expected function body");
            return;
        }
        parse_function_body(is_async, is_generator);
    }

    void parse_class_core(bool require_name, bool ambient) {
        advance(); /* 'class' */
        if (cur_kind() == TsTokKind::ident && !cur_is_word("extends") &&
            !cur_is_word("implements")) {
            advance(); /* name */
        } else if (require_name) {
            syntax_error("expected class name");
            return;
        }
        if (cur_is_punct("<")) {
            parse_type_params();
            if (!_ok) {
                return;
            }
        }
        if (cur_is_word("extends")) {
            advance();
            const bool saved_heritage = _heritage_mode;
            _heritage_mode = true;
            parse_primary_expression();
            if (_ok) {
                parse_member_chain();
            }
            _heritage_mode = saved_heritage;
            if (!_ok) {
                return;
            }
        }
        if (cur_is_word("implements")) {
            const uint32_t start = cur_begin();
            advance();
            parse_type();
            if (!_ok) {
                return;
            }
            while (cur_is_punct(",")) {
                advance();
                parse_type();
                if (!_ok) {
                    return;
                }
            }
            erase_range(start, _last_end);
        }
        if (!cur_is_punct("{")) {
            syntax_error("expected '{' in class declaration");
            return;
        }
        parse_class_body(ambient);
    }

    bool class_member_modifier_position() const {
        const TsToken &nx = peek_tok(1);
        if (nx.kind == TsTokKind::ident || nx.kind == TsTokKind::string_lit ||
            nx.kind == TsTokKind::number) {
            return true;
        }
        if (nx.kind == TsTokKind::punct) {
            const kimix::string_view txt = raw_of(nx);
            return txt == "[" || txt == "*";
        }
        return false;
    }

    void parse_class_body(bool ambient) {
        advance(); /* '{' */
        while (_ok && !cur_is_punct("}")) {
            if (cur_kind() == TsTokKind::end) {
                syntax_error("unterminated class body");
                return;
            }
            if (cur_is_punct(";")) {
                advance();
                continue;
            }
            if (cur_is_punct("@")) {
                type_error("decorators are not supported");
                return;
            }
            parse_class_member(ambient);
        }
        if (_ok) {
            advance(); /* '}' */
        }
    }

    void parse_class_member(bool ambient) {
        if (!_ok) {
            return;
        }
        const uint32_t member_start = cur_begin();
        bool member_declare = false;
        bool method_async = false;
        bool method_generator = false;
        if (cur_is_word("static") && peek_is_punct(1, "{")) {
            advance();
            parse_block();
            return;
        }
        for (;;) {
            if (!_ok) {
                return;
            }
            if (cur_is_punct("@")) {
                type_error("decorators are not supported");
                return;
            }
            if (cur_kind() != TsTokKind::ident || _gt != 0) {
                break;
            }
            if (!class_member_modifier_position()) {
                break;
            }
            const kimix::string_view w = cur_raw();
            if (w == "public" || w == "private" || w == "protected" || w == "readonly" ||
                w == "override") {
                erase_token_here();
                advance();
                continue;
            }
            if (w == "abstract") {
                type_error("abstract class members are not supported");
                return;
            }
            if (w == "declare") {
                member_declare = true;
                erase_token_here();
                advance();
                continue;
            }
            if (w == "async") {
                method_async = true;
                advance(); /* real JS keyword: keep it */
                continue;
            }
            if (w == "static" || w == "get" || w == "set") {
                advance(); /* real JS keyword: keep it */
                continue;
            }
            break;
        }
        if (!_ok) {
            return;
        }
        if (cur_is_punct("*")) {
            method_generator = true;
            advance();
        }
        const bool member_ambient = ambient || member_declare;
        /* index signature [key: string]: T */
        if (cur_is_punct("[") && peek_kind_is(1, TsTokKind::ident) && peek_is_punct(2, ":")) {
            advance();
            advance();
            advance();
            parse_type();
            if (!_ok) {
                return;
            }
            if (!cur_is_punct("]")) {
                syntax_error("expected ']' in class index signature");
                return;
            }
            advance();
            if (cur_is_punct(":")) {
                advance();
                parse_type();
                if (!_ok) {
                    return;
                }
            }
            if (cur_is_punct(";")) {
                advance();
            }
            erase_whole_statement(member_start, _last_end);
            return;
        }
        /* property / method name */
        if (cur_is_punct("[")) {
            advance();
            parse_assignment_expression(false);
            if (!_ok) {
                return;
            }
            if (!cur_is_punct("]")) {
                syntax_error("expected ']' in computed member name");
                return;
            }
            advance();
        } else if (cur_kind() == TsTokKind::ident || cur_kind() == TsTokKind::string_lit ||
                   cur_kind() == TsTokKind::number) {
            advance();
        } else {
            syntax_error("expected class member name");
            return;
        }
        if (cur_is_punct("?")) {
            erase_token_here();
            advance();
        }
        if (cur_is_punct("!")) {
            erase_token_here();
            advance();
        }
        if (cur_is_punct("<") || cur_is_punct("(")) {
            if (cur_is_punct("<")) {
                parse_type_params();
                if (!_ok) {
                    return;
                }
            }
            parse_params(false);
            if (!_ok) {
                return;
            }
            if (cur_is_punct(":")) {
                parse_return_type_annotation();
                if (!_ok) {
                    return;
                }
            }
            if (cur_is_punct("{")) {
                parse_function_body(method_async, method_generator);
                if (_ok && member_declare) {
                    erase_whole_statement(member_start, _last_end);
                }
                return;
            }
            if (member_ambient) {
                consume_semicolon();
                if (_ok && member_declare) {
                    erase_whole_statement(member_start, _last_end);
                }
                return;
            }
            if (cur_is_punct(";") || cur_kind() == TsTokKind::end || cur_is_punct("}") ||
                is_line_break_before_cur()) {
                type_error("overload signatures without a body are not supported");
            } else {
                syntax_error("expected method body");
            }
            return;
        }
        /* field */
        if (cur_is_punct(":")) {
            const uint32_t start = cur_begin();
            advance();
            parse_type();
            if (!_ok) {
                return;
            }
            erase_range(start, _last_end);
        }
        if (cur_is_punct("=")) {
            advance();
            parse_assignment_expression(false);
            if (!_ok) {
                return;
            }
        }
        if (cur_is_punct(";")) {
            advance();
        } else if (!(cur_is_punct("}") || cur_kind() == TsTokKind::end ||
                     is_line_break_before_cur())) {
            syntax_error("expected ';' after class field");
            return;
        }
        if (_ok && member_declare) {
            erase_whole_statement(member_start, _last_end);
        }
    }

    /* ---- expressions ---------------------------------------------------- */

    void parse_expression(bool no_in) {
        parse_assignment_expression(no_in);
        while (_ok && cur_is_punct(",")) {
            advance();
            parse_assignment_expression(no_in);
        }
    }

    void parse_assignment_expression(bool no_in) {
        if (!enter_depth()) {
            return;
        }
        parse_assignment_expression_inner(no_in);
        leave_depth();
    }

    void parse_assignment_expression_inner(bool no_in) {
        if (!_ok) {
            return;
        }
        if (try_parse_arrow_function(no_in)) {
            return;
        }
        if (_ctx_generator && cur_is_word("yield")) {
            advance();
            if (cur_is_punct("*")) {
                advance();
            }
            if (!is_line_break_before_cur() && starts_expression_at(_pos)) {
                parse_assignment_expression(no_in);
            }
            return;
        }
        parse_conditional_expression(no_in);
        if (!_ok) {
            return;
        }
        if (is_assignment_operator()) {
            advance();
            parse_assignment_expression(no_in);
        }
    }

    bool is_assignment_operator() const {
        if (cur_kind() != TsTokKind::punct) {
            return false;
        }
        const kimix::string_view t = cur_raw();
        return t == "=" || t == "+=" || t == "-=" || t == "*=" || t == "/=" || t == "%=" ||
               t == "**=" || t == "<<=" || t == ">>=" || t == ">>>=" || t == "&=" || t == "|=" ||
               t == "^=" || t == "&&=" || t == "||=" || t == "??=";
    }

    /* Returns -1 if the tokens are NOT an arrow function (caller restores),
     * 0 when the arrow shape matched and parsing continued (possibly with an
     * error that must be kept). */
    int try_arrow_tail(bool is_async, bool no_in) {
        if (!cur_is_punct("(")) {
            return -1;
        }
        parse_params(false);
        if (!_ok) {
            return -1; /* could be a parenthesised expression: let the caller retry */
        }
        if (cur_is_punct(":")) {
            parse_return_type_annotation();
            if (!_ok) {
                return -1;
            }
        }
        if (!cur_is_punct("=>")) {
            return -1;
        }
        advance();
        parse_arrow_body(is_async, no_in);
        return 0;
    }

    bool try_parse_arrow_function(bool no_in) {
        if (!_ok) {
            return false;
        }
        const snap s = save();
        bool is_async = false;
        if (cur_is_word("async") && _gt == 0) {
            const TsToken &async_tok = _toks[_pos];
            const TsToken &nx = peek_tok(1);
            const bool same_line = nx.kind != TsTokKind::end && nx.line == async_tok.end_line;
            if (!same_line) {
                return false;
            }
            if (nx.kind == TsTokKind::ident && peek_is_punct(2, "=>")) {
                advance(); /* async */
                advance(); /* ident */
                advance(); /* => */
                parse_arrow_body(true, no_in);
                return true;
            }
            if (nx.kind == TsTokKind::ident && peek_is_word(2, "function")) {
                return false; /* async function expression */
            }
            if (nx.kind == TsTokKind::punct) {
                const kimix::string_view nx_txt = raw_of(nx);
                if (nx_txt == "(" || nx_txt == "<") {
                    advance(); /* async */
                    is_async = true;
                } else {
                    return false;
                }
            } else {
                return false;
            }
        }
        if (cur_is_punct("<")) {
            parse_type_params();
            if (!_ok || !cur_is_punct("(")) {
                restore(s);
                return false;
            }
            const int r = try_arrow_tail(is_async, no_in);
            if (r < 0) {
                restore(s);
                return false;
            }
            return true;
        }
        if (cur_is_punct("(")) {
            const size_t close = match_of(_pos);
            if (close == kNoMatch) {
                restore(s);
                return false;
            }
            bool promising = false;
            if (close + 1 < _toks.size()) {
                const TsToken &after = _toks[close + 1];
                if (after.kind == TsTokKind::punct) {
                    const kimix::string_view at = raw_of(after);
                    if (at == "=>" || at == ":") {
                        promising = true;
                    }
                }
            }
            if (!promising) {
                restore(s);
                return false;
            }
            const int r = try_arrow_tail(is_async, no_in);
            if (r < 0) {
                restore(s);
                return false;
            }
            return true;
        }
        if (!is_async && cur_kind() == TsTokKind::ident && peek_is_punct(1, "=>")) {
            advance();
            advance();
            parse_arrow_body(false, no_in);
            return true;
        }
        restore(s);
        return false;
    }

    void parse_arrow_body(bool is_async, bool no_in) {
        if (!_ok) {
            return;
        }
        const bool saved_await = _ctx_await;
        _ctx_await = is_async;
        ++_fn_depth;
        if (cur_is_punct("{")) {
            parse_block();
        } else {
            parse_assignment_expression(no_in);
        }
        --_fn_depth;
        _ctx_await = saved_await;
    }

    void parse_conditional_expression(bool no_in) {
        parse_binary_expression(0, no_in);
        if (!_ok) {
            return;
        }
        if (cur_is_punct("?")) {
            advance();
            parse_assignment_expression(false);
            if (!_ok) {
                return;
            }
            if (!cur_is_punct(":")) {
                syntax_error("expected ':' in conditional expression");
                return;
            }
            advance();
            parse_assignment_expression(no_in);
        }
    }

    bool binary_operator_here(bool no_in, int &prec, bool &right_assoc) const {
        right_assoc = false;
        if (cur_kind() == TsTokKind::ident) {
            const kimix::string_view w = cur_raw();
            if (w == "instanceof") {
                prec = 8;
                return true;
            }
            if (w == "in" && !no_in) {
                prec = 8;
                return true;
            }
            return false;
        }
        if (cur_kind() != TsTokKind::punct) {
            return false;
        }
        const kimix::string_view t = cur_raw();
        if (t == "??") {
            prec = 1;
            return true;
        }
        if (t == "||") {
            prec = 2;
            return true;
        }
        if (t == "&&") {
            prec = 3;
            return true;
        }
        if (t == "|") {
            prec = 4;
            return true;
        }
        if (t == "^") {
            prec = 5;
            return true;
        }
        if (t == "&") {
            prec = 6;
            return true;
        }
        if (t == "==" || t == "!=" || t == "===" || t == "!==") {
            prec = 7;
            return true;
        }
        if (t == "<" || t == ">" || t == "<=" || t == ">=") {
            prec = 8;
            return true;
        }
        if (t == "<<" || t == ">>" || t == ">>>") {
            prec = 9;
            return true;
        }
        if (t == "+" || t == "-") {
            prec = 10;
            return true;
        }
        if (t == "*" || t == "/" || t == "%") {
            prec = 11;
            return true;
        }
        if (t == "**") {
            prec = 12;
            right_assoc = true;
            return true;
        }
        return false;
    }

    void parse_binary_expression(int min_prec, bool no_in) {
        if (!enter_depth()) {
            return;
        }
        parse_binary_expression_inner(min_prec, no_in);
        leave_depth();
    }

    void parse_binary_expression_inner(int min_prec, bool no_in) {
        parse_unary_expression();
        if (!_ok) {
            return;
        }
        for (;;) {
            if (!_ok) {
                return;
            }
            /* `as` / `satisfies` at relational precedence (no line break). */
            if (!is_line_break_before_cur() &&
                (cur_is_word("as") || cur_is_word("satisfies"))) {
                const int prec = 8;
                if (prec < min_prec) {
                    return;
                }
                const uint32_t start = cur_begin();
                const bool is_as = cur_is_word("as");
                advance();
                if (is_as && cur_is_word("const")) {
                    advance();
                    erase_range(start, _last_end);
                } else {
                    parse_type();
                    if (!_ok) {
                        return;
                    }
                    erase_range(start, _last_end);
                }
                continue;
            }
            int prec = 0;
            bool right_assoc = false;
            if (!binary_operator_here(no_in, prec, right_assoc)) {
                return;
            }
            if (prec < min_prec) {
                return;
            }
            advance();
            parse_binary_expression(prec + (right_assoc ? 0 : 1), no_in);
        }
    }

    void parse_unary_expression() {
        if (!enter_depth()) {
            return;
        }
        parse_unary_expression_inner();
        leave_depth();
    }

    void parse_unary_expression_inner() {
        if (!_ok) {
            return;
        }
        if (cur_is_punct("++") || cur_is_punct("--")) {
            advance();
            parse_unary_expression();
            return;
        }
        if (cur_is_punct("+") || cur_is_punct("-") || cur_is_punct("~") || cur_is_punct("!")) {
            advance();
            parse_unary_expression();
            return;
        }
        if (cur_is_word("delete") || cur_is_word("void") || cur_is_word("typeof")) {
            advance();
            parse_unary_expression();
            return;
        }
        if (cur_is_word("await") && _ctx_await && _gt == 0) {
            advance();
            parse_unary_expression();
            return;
        }
        parse_postfix_expression();
    }

    void parse_postfix_expression() {
        parse_lhs_expression();
        if (!_ok) {
            return;
        }
        if ((cur_is_punct("++") || cur_is_punct("--")) && !is_line_break_before_cur()) {
            advance();
        }
    }

    void parse_lhs_expression() {
        parse_primary_expression();
        if (!_ok) {
            return;
        }
        parse_member_chain();
    }

    void parse_call_arguments() {
        if (!cur_is_punct("(")) {
            syntax_error("expected '('");
            return;
        }
        advance();
        if (cur_is_punct(")")) {
            advance();
            return;
        }
        for (;;) {
            if (!_ok) {
                return;
            }
            if (cur_is_punct("...")) {
                advance();
            }
            parse_assignment_expression(false);
            if (!_ok) {
                return;
            }
            if (cur_is_punct(",")) {
                advance();
                if (cur_is_punct(")")) {
                    break;
                }
                continue;
            }
            break;
        }
        if (!cur_is_punct(")")) {
            syntax_error("expected ')' after arguments");
            return;
        }
        advance();
    }

    void parse_member_chain() {
        for (;;) {
            if (!_ok) {
                return;
            }
            if (cur_is_punct(".")) {
                advance();
                if (cur_kind() != TsTokKind::ident) {
                    syntax_error("expected property name after '.'");
                    return;
                }
                advance();
                continue;
            }
            if (cur_is_punct("?.")) {
                advance();
                if (cur_is_punct("(")) {
                    parse_call_arguments();
                    continue;
                }
                if (cur_is_punct("[")) {
                    advance();
                    parse_expression(false);
                    if (!_ok) {
                        return;
                    }
                    if (!cur_is_punct("]")) {
                        syntax_error("expected ']' in optional member access");
                        return;
                    }
                    advance();
                    continue;
                }
                if (cur_is_punct("<")) {
                    const snap s = save();
                    const uint32_t start = cur_begin();
                    parse_type_args();
                    if (_ok && cur_is_punct("(")) {
                        erase_range(start, _last_end);
                        continue;
                    }
                    restore(s);
                }
                if (cur_kind() != TsTokKind::ident) {
                    syntax_error("expected property name after '?.'");
                    return;
                }
                advance();
                continue;
            }
            if (cur_is_punct("[")) {
                advance();
                parse_expression(false);
                if (!_ok) {
                    return;
                }
                if (!cur_is_punct("]")) {
                    syntax_error("expected ']' in computed member access");
                    return;
                }
                advance();
                continue;
            }
            if (cur_is_punct("(")) {
                parse_call_arguments();
                continue;
            }
            if (cur_is_punct("<")) {
                const snap s = save();
                const uint32_t start = cur_begin();
                parse_type_args();
                bool committed = false;
                if (_ok) {
                    if (cur_is_punct("(") || cur_is_punct("?.") ||
                        cur_kind() == TsTokKind::template_no_sub ||
                        cur_kind() == TsTokKind::template_head) {
                        committed = true;
                    } else if (_heritage_mode &&
                               (cur_is_punct("{") || cur_is_word("implements"))) {
                        committed = true;
                    }
                }
                if (!committed) {
                    restore(s);
                    return;
                }
                erase_range(start, _last_end);
                continue;
            }
            if (cur_kind() == TsTokKind::template_no_sub ||
                cur_kind() == TsTokKind::template_head) {
                parse_template_literal();
                continue;
            }
            if (cur_is_punct("!") && !is_line_break_before_cur()) {
                erase_token_here();
                advance();
                continue;
            }
            return;
        }
    }

    void parse_template_literal() {
        if (cur_kind() == TsTokKind::template_no_sub) {
            advance();
            return;
        }
        if (cur_kind() != TsTokKind::template_head) {
            syntax_error("expected template literal");
            return;
        }
        advance();
        parse_expression(false);
        if (!_ok) {
            return;
        }
        while (_ok && cur_kind() == TsTokKind::template_middle) {
            advance();
            parse_expression(false);
        }
        if (!_ok) {
            return;
        }
        if (cur_kind() != TsTokKind::template_tail) {
            syntax_error("unterminated template literal");
            return;
        }
        advance();
    }

    void parse_array_literal() {
        advance(); /* '[' */
        while (_ok && !cur_is_punct("]")) {
            if (cur_kind() == TsTokKind::end) {
                syntax_error("unterminated array literal");
                return;
            }
            if (cur_is_punct(",")) {
                advance();
                continue;
            }
            if (cur_is_punct("...")) {
                advance();
            }
            parse_assignment_expression(false);
            if (!_ok) {
                return;
            }
            if (cur_is_punct(",")) {
                advance();
                continue;
            }
            if (!cur_is_punct("]")) {
                syntax_error("expected ',' or ']' in array literal");
                return;
            }
        }
        if (_ok) {
            advance();
        }
    }

    bool object_key_follows(size_t k) const {
        const TsToken &nx = peek_tok(k);
        if (nx.kind == TsTokKind::ident || nx.kind == TsTokKind::string_lit ||
            nx.kind == TsTokKind::number) {
            return true;
        }
        if (nx.kind == TsTokKind::punct) {
            const kimix::string_view txt = raw_of(nx);
            return txt == "[" || txt == "*";
        }
        return false;
    }

    void parse_object_literal() {
        advance(); /* '{' */
        while (_ok && !cur_is_punct("}")) {
            if (cur_kind() == TsTokKind::end) {
                syntax_error("unterminated object literal");
                return;
            }
            if (cur_is_punct(",")) {
                advance();
                continue;
            }
            if (cur_is_punct("@")) {
                type_error("decorators are not supported");
                return;
            }
            if (cur_is_punct("...")) {
                advance();
                parse_assignment_expression(false);
                if (!_ok) {
                    return;
                }
                if (cur_is_punct(",")) {
                    advance();
                }
                continue;
            }
            bool is_async = false;
            bool is_generator = false;
            if ((cur_is_word("get") || cur_is_word("set") || cur_is_word("async")) &&
                object_key_follows(1)) {
                if (cur_is_word("async")) {
                    is_async = true;
                }
                advance();
                if (cur_is_punct("*")) {
                    is_generator = true;
                    advance();
                }
            } else if (cur_is_punct("*")) {
                is_generator = true;
                advance();
            }
            if (cur_is_punct("[")) {
                advance();
                parse_assignment_expression(false);
                if (!_ok) {
                    return;
                }
                if (!cur_is_punct("]")) {
                    syntax_error("expected ']' in computed property name");
                    return;
                }
                advance();
            } else if (cur_kind() == TsTokKind::ident ||
                       cur_kind() == TsTokKind::string_lit ||
                       cur_kind() == TsTokKind::number) {
                advance();
            } else {
                syntax_error("expected property name in object literal");
                return;
            }
            if (cur_is_punct("<") || cur_is_punct("(")) {
                if (cur_is_punct("<")) {
                    parse_type_params();
                    if (!_ok) {
                        return;
                    }
                }
                parse_params(false);
                if (!_ok) {
                    return;
                }
                if (cur_is_punct(":")) {
                    parse_return_type_annotation();
                    if (!_ok) {
                        return;
                    }
                }
                if (!cur_is_punct("{")) {
                    syntax_error("expected method body");
                    return;
                }
                parse_function_body(is_async, is_generator);
            } else if (cur_is_punct(":")) {
                advance();
                parse_assignment_expression(false);
                if (!_ok) {
                    return;
                }
            } else if (cur_is_punct("=")) {
                /* shorthand default in a destructuring assignment target */
                advance();
                parse_assignment_expression(false);
                if (!_ok) {
                    return;
                }
            }
            if (cur_is_punct(",")) {
                advance();
                continue;
            }
            if (!cur_is_punct("}")) {
                syntax_error("expected ',' or '}' in object literal");
                return;
            }
        }
        if (_ok) {
            advance(); /* '}' */
        }
    }

    void parse_new_expression() {
        advance(); /* 'new' */
        if (cur_is_punct(".")) {
            advance();
            if (!cur_is_word("target")) {
                syntax_error("expected 'target' after 'new.'");
                return;
            }
            advance();
            return;
        }
        parse_lhs_expression();
    }

    void parse_primary_expression() {
        if (!enter_depth()) {
            return;
        }
        parse_primary_expression_inner();
        leave_depth();
    }

    void parse_primary_expression_inner() {
        if (!_ok) {
            return;
        }
        if (cur_kind() == TsTokKind::end) {
            syntax_error("unexpected end of input in expression");
            return;
        }
        if (cur_is_punct("@")) {
            type_error("decorators are not supported");
            return;
        }
        if (cur_is_punct("(")) {
            advance();
            parse_expression(false);
            if (!_ok) {
                return;
            }
            if (!cur_is_punct(")")) {
                syntax_error("expected ')'");
                return;
            }
            advance();
            return;
        }
        if (cur_is_punct("[")) {
            parse_array_literal();
            return;
        }
        if (cur_is_punct("{")) {
            parse_object_literal();
            return;
        }
        if (cur_is_punct("<")) {
            type_error("JSX and angle-bracket type assertions are not supported; use 'as'");
            return;
        }
        if (cur_kind() == TsTokKind::number || cur_kind() == TsTokKind::string_lit ||
            cur_kind() == TsTokKind::regex_lit) {
            advance();
            return;
        }
        if (cur_kind() == TsTokKind::template_no_sub || cur_kind() == TsTokKind::template_head) {
            parse_template_literal();
            return;
        }
        if (cur_kind() == TsTokKind::ident) {
            const kimix::string_view w = cur_raw();
            if (w == "function") {
                parse_function_expression(false);
                return;
            }
            if (w == "async" && peek_is_word(1, "function") && peek_line_same(1)) {
                advance();
                parse_function_expression(true);
                return;
            }
            if (w == "class") {
                parse_class_core(false, false);
                return;
            }
            if (w == "new") {
                parse_new_expression();
                return;
            }
            if (w == "import") {
                type_error("import is not supported");
                return;
            }
            if (w == "export") {
                type_error("export is not supported");
                return;
            }
            advance();
            return;
        }
        syntax_error("unexpected token in expression");
    }

    /* ---- state ---------------------------------------------------------- */

    kimix::string_view _src;
    const kimix::vector<TsToken> &_toks;
    RunMode _mode = RunMode::function_body;
    size_t _pos = 0;
    int _gt = 0;
    uint32_t _last_end = 0;
    uint32_t _last_end_line = 1;
    bool _ok = true;
    Status _err_status = Status::syntax;
    uint32_t _err_line = 1;
    uint32_t _err_col = 1;
    kimix::string _err_msg;
    kimix::vector<erase_op> _erases;
    kimix::vector<size_t> _match;
    int _fn_depth = 0;
    int _depth = 0;
    bool _ctx_await = false;
    bool _ctx_generator = false;
    bool _heritage_mode = false;
};

kimix::string format_strip_error(Status status, const kimix::string &chunk, uint32_t line,
                                 uint32_t col, kimix::string_view reason) {
    const char *prefix = "SYNTAX: ";
    if (status == Status::typecheck) {
        prefix = "TYPE: ";
    } else if (status == Status::limit) {
        prefix = "LIMIT: ";
    }
    return kimix::format("{}{}:{}:{}: {}", prefix, chunk, line == 0 ? 1 : line,
                         col == 0 ? 1 : col, reason);
}

TsStripResult strip_impl(kimix::string_view source, const TsStripOptions &opts) {
    TsStripResult result;
    const kimix::string chunk = detail::sanitize_ts_chunk(opts.chunk_name, "script.ts");

    if (source.size() > opts.max_source_bytes) {
        result.error.status = Status::limit;
        result.error.line = 1;
        result.error.column = 1;
        result.error.message = format_strip_error(Status::limit, chunk, 1, 1,
                                                  "source exceeds max_source_bytes");
        return result;
    }

    size_t bad_offset = 0;
    if (!detail::is_valid_utf8(source, &bad_offset)) {
        uint32_t line = 1;
        uint32_t col = 1;
        detail::offset_to_line_col(source, bad_offset, line, col);
        result.error.status = Status::syntax;
        result.error.line = line;
        result.error.column = col;
        result.error.message =
            format_strip_error(Status::syntax, chunk, line, col, "source is not valid UTF-8");
        return result;
    }

    const TsLexOutput lex = detail::lex_typescript(source);
    if (!lex.ok) {
        result.error.status = Status::syntax;
        result.error.line = lex.error_line;
        result.error.column = lex.error_col;
        result.error.message =
            format_strip_error(Status::syntax, chunk, lex.error_line, lex.error_col, lex.error);
        return result;
    }

    ts_parser parser(source, lex.tokens, opts.mode);
    if (!parser.parse_program()) {
        const Status st = parser.error_status();
        result.error.status = st;
        result.error.line = parser.error_line();
        result.error.column = parser.error_column();
        result.error.message = format_strip_error(st, chunk, parser.error_line(),
                                                  parser.error_column(), parser.error_message());
        return result;
    }

    result.js.assign(source.data() != nullptr ? source.data() : "", source.size());
    for (const erase_op &op : parser.erases()) {
        const uint32_t begin = op.begin <= result.js.size() ? op.begin : static_cast<uint32_t>(result.js.size());
        const uint32_t end = op.end <= result.js.size() ? op.end : static_cast<uint32_t>(result.js.size());
        for (uint32_t i = begin; i < end; ++i) {
            const char c = source[i];
            if (c != '\r' && c != '\n') {
                result.js[i] = ' ';
            }
        }
        if (op.semicolon && begin < end && source[begin] != '\r' && source[begin] != '\n') {
            result.js[begin] = ';';
        }
    }
    result.ok = true;
    return result;
}

} // namespace src_qjs_qjs_ts
using namespace src_qjs_qjs_ts;

namespace detail {

TsLexOutput lex_typescript(kimix::string_view source) { return lex_all(source); }

} // namespace detail

TsStripResult strip_typescript(kimix::string_view source, const TsStripOptions &opts) {
    return strip_impl(source, opts);
}

} // namespace kimix::qjs
