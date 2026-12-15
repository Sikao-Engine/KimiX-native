// Test for src/runtime/search/hybrid_tokenizer.h (Block A).
// Covers:
// - is_cjk_cp: all 16 range boundaries + representative non-CJK code points
// - porter_stem_ascii: golden Porter word list + 1-2 char words + y-vowel edges
// - hybrid_tokenize_normalized: empty, ASCII words/camel-split-prepared text,
//   punctuation/underscore/digits, CJK unigram/bigram, mixed flush order,
//   all 16 CJK ranges, astral CJK, non-ASCII Latin/Cyrillic (no stemming),
//   stem=false vs true, WTF-8 lone surrogate bytes

#include "ut/ut.hpp"

#include <runtime/search/hybrid_tokenizer.h>

#include <cstdint>
#include <string>

using namespace boost::ut;
using namespace boost::ut::literals;
using namespace kimix::runtime::search;

namespace tests_unit_native_test_hybrid_tokenizer {

struct Range {
    uint32_t lo;
    uint32_t hi;
};

constexpr Range kRanges[] = {
    {0x4E00, 0x9FFF},   {0xAC00, 0xD7AF},   {0x3040, 0x309F},
    {0x30A0, 0x30FF},   {0x3400, 0x4DBF},   {0x20000, 0x2EBEF},
    {0xF900, 0xFAFF},   {0x2F800, 0x2FA1F}, {0x30000, 0x3134F},
    {0x31350, 0x323AF}, {0x2EBF0, 0x2EE5F}, {0x1100, 0x11FF},
    {0xA960, 0xA97F},   {0xD7B0, 0xD7FF},   {0x31C0, 0x31EF},
    {0x3200, 0x32FF},
};

bool ref_is_cjk(uint32_t cp) {
    for (const Range& r : kRanges) {
        if (cp >= r.lo && cp <= r.hi) {
            return true;
        }
    }
    return false;
}

kimix::string utf8_of(uint32_t cp) {
    kimix::string out;
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    return out;
}

kimix::string join(const kimix::vector<kimix::string>& tokens) {
    kimix::string out;
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (i) {
            out.push_back('|');
        }
        out += tokens[i];
    }
    return out;
}

kimix::string join(const kimix::vector<kimix::string_view>& tokens) {
    kimix::string out;
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (i) {
            out.push_back('|');
        }
        out.append(tokens[i].data(), tokens[i].size());
    }
    return out;
}

kimix::vector<kimix::string> tokenize(kimix::string_view text, bool stem) {
    kimix::vector<kimix::string> out;
    hybrid_tokenize_normalized(text, stem, out);
    return out;
}

kimix::string stem(const kimix::string_view word) {
    kimix::string out;
    porter_stem_ascii(word, out);
    return out;
}

bool has_token(const kimix::vector<kimix::string>& tokens,
               kimix::string_view needle) {
    for (const kimix::string& t : tokens) {
        if (kimix::string_view(t) == needle) {
            return true;
        }
    }
    return false;
}

} // namespace tests_unit_native_test_hybrid_tokenizer
using namespace tests_unit_native_test_hybrid_tokenizer;

int main(int argc, char* argv[]) {
    boost::ut::detail::cfg::parse_arg_with_fallback(
        argc, const_cast<const char**>(argv));

    "is_cjk_boundaries"_test = [] {
        for (const Range& r : kRanges) {
            const uint32_t probes[] = {r.lo - 1, r.lo, r.hi, r.hi + 1};
            for (uint32_t cp : probes) {
                expect(eq(is_cjk_cp(cp), ref_is_cjk(cp))) << "cp=" << cp;
            }
        }
        expect(!is_cjk_cp(0x41));
        expect(!is_cjk_cp(0x2000));
        expect(!is_cjk_cp(0x3000));
        expect(!is_cjk_cp(0x1F600));
    };

    "porter_golden"_test = [] {
        struct Case {
            const char* word;
            const char* expected;
        };
        const Case cases[] = {
            {"caresses", "caress"},     {"ponies", "poni"},
            {"ties", "ti"},             {"caress", "caress"},
            {"cats", "cat"},            {"feed", "feed"},
            {"agreed", "agre"},         {"plastered", "plaster"},
            {"bled", "bled"},           {"motoring", "motor"},
            {"sing", "sing"},           {"conflated", "conflat"},
            {"troubled", "troubl"},     {"sized", "size"},
            {"hopping", "hop"},         {"tanned", "tan"},
            {"falling", "fall"},        {"hissing", "hiss"},
            {"fizzed", "fizz"},         {"failing", "fail"},
            {"filing", "file"},         {"happy", "happi"},
            {"sky", "sky"},             {"relational", "relat"},
            {"conditional", "condit"},  {"rational", "ration"},
            {"valenci", "valenc"},      {"hesitanci", "hesit"},
            {"digitizer", "digit"},     {"conformabli", "conform"},
            {"radicalli", "radic"},     {"differentli", "differ"},
            {"vileli", "vile"},         {"analogousli", "analog"},
            {"vietnamization", "vietnam"}, {"predication", "predic"},
            {"operator", "oper"},       {"feudalism", "feudal"},
            {"decisiveness", "decis"},  {"hopefulness", "hope"},
            {"callousness", "callous"}, {"formaliti", "formal"},
            {"sensitiviti", "sensit"},  {"sensibiliti", "sensibl"},
            {"triplicate", "triplic"},  {"formative", "form"},
            {"formalize", "formal"},    {"electriciti", "electr"},
            {"electrical", "electr"},   {"hopeful", "hope"},
            {"goodness", "good"},       {"revival", "reviv"},
            {"allowance", "allow"},     {"inference", "infer"},
            {"airliner", "airlin"},     {"gyroscopic", "gyroscop"},
            {"adjustable", "adjust"},   {"defensible", "defens"},
            {"irritant", "irrit"},      {"replacement", "replac"},
            {"adjustment", "adjust"},   {"dependent", "depend"},
            {"adoption", "adopt"},      {"homologou", "homolog"},
            {"communism", "commun"},    {"activate", "activ"},
            {"angulariti", "angular"},  {"homologous", "homolog"},
            {"effective", "effect"},    {"bowdlerize", "bowdler"},
            {"probate", "probat"},      {"rate", "rate"},
            {"cease", "ceas"},          {"a", "a"},
            {"ab", "ab"},               {"xy", "xy"},
            {"by", "by"},               {"cry", "cry"},
            {"dying", "dy"},            {"lying", "ly"},
            {"generation", "gener"},    {"generalization", "gener"},
            {"running", "run"},         {"tree", "tree"},
        };
        for (const Case& c : cases) {
            const kimix::string got = stem(c.word);
            expect(kimix::string_view(got) == c.expected) << c.word;
        }
          // Kernel lowercases ASCII A-Z first.
          expect(kimix::string_view(stem("Caresses")) == "caress");
          expect(kimix::string_view(stem("HOPPING")) == "hop");
          // A literal NUL before 'y' is a non-empty previous consonant for
          // Python's _is_vowel (prev == "\x00" != ""), so 'y' is a vowel:
          // "b\0yy" -> "b\0yi".
          expect(kimix::string_view(stem(kimix::string_view("b\0yy", 4))) ==
                 kimix::string_view("b\0yi", 4));
          expect(kimix::string_view(stem(kimix::string_view("B\0YY", 4))) ==
                 kimix::string_view("b\0yi", 4));
    };

    "hybrid_tokenize_basic"_test = [] {
        expect(tokenize("", false).empty());
        expect(tokenize("", true).empty());

        // Prepared camel-split + lowered tool-schema text (stem=true).
        const kimix::vector<kimix::string> t1 = tokenize(
            "get user profile \xE8\x8E\xB7\xE5\x8F\x96\xE7\x94\xA8\xE6\x88\xB7"
            "\xE4\xBF\xA1\xE6\x81\xAF mcp__github__list_issues",
            true);
        expect(has_token(t1, "get"));
        expect(has_token(t1, "user"));
        expect(has_token(t1, "profil"));
        // 获取 / 取用 / 信息 bigrams from 获取用户信息
        expect(has_token(t1, "\xE8\x8E\xB7\xE5\x8F\x96"));
        expect(has_token(t1, "\xE5\x8F\x96\xE7\x94\xA8"));
        expect(has_token(t1, "\xE4\xBF\xA1\xE6\x81\xAF"));
        expect(has_token(t1, "github"));
        expect(has_token(t1, "issu"));

        expect(kimix::string_view(
                   join(tokenize("compile my_app 2.0 foo-bar", false))) ==
               "compile|my|app|2|0|foo|bar");
        expect(kimix::string_view(join(tokenize("hello_world", false))) ==
               "hello|world");
    };

    "hybrid_tokenize_cjk"_test = [] {
        // CJK unigram vs overlapping bigrams.
        expect(kimix::string_view(join(tokenize("\xE4\xB8\xAD", false))) ==
               "\xE4\xB8\xAD");
        expect(kimix::string_view(join(tokenize("\xE4\xB8\xAD\xE6\x96\x87",
                                                false))) ==
               "\xE4\xB8\xAD\xE6\x96\x87");
        expect(kimix::string_view(join(tokenize(
                   "\xE4\xB8\xAD\xE6\x96\x87\xE6\xB5\x8B", false))) ==
               "\xE4\xB8\xAD\xE6\x96\x87|\xE6\x96\x87\xE6\xB5\x8B");

        // Mixed runs and flush order: latin | cjk | latin.
        expect(kimix::string_view(join(tokenize(
                   "ab\xE4\xB8\xAD\xE6\x96\x87" "cd", false))) ==
               "ab|\xE4\xB8\xAD\xE6\x96\x87|cd");

        // All 16 CJK range representatives: a 2-char run emits the bigram.
        for (const Range& r : kRanges) {
            const uint32_t cp = r.lo;
            const kimix::string one = utf8_of(cp);
            const kimix::vector<kimix::string> single =
                tokenize(kimix::string_view(one), false);
            expect(single.size() == 1u);
            expect(kimix::string_view(single[0]) ==
                   kimix::string_view(one));
            kimix::string two = one;
            two += one;
            const kimix::vector<kimix::string> pair =
                tokenize(kimix::string_view(two), false);
            expect(pair.size() == 1u);
            expect(kimix::string_view(pair[0]) == kimix::string_view(two));
        }

        // Astral CJK bigram.
        const kimix::string astral = utf8_of(0x20000) + utf8_of(0x20001);
        expect(kimix::string_view(join(tokenize(astral, false))) ==
               kimix::string_view(astral));
    };

    "hybrid_tokenize_unicode_and_stem"_test = [] {
        // Non-ASCII Latin / Cyrillic are never stemmed (not ASCII alpha).
        expect(kimix::string_view(join(tokenize(
                   "\xC3\xA9", true))) == "\xC3\xA9");
        expect(kimix::string_view(join(tokenize(
                   "\xD0\xBF\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82",
                   true))) == "\xD0\xBF\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82");

        // stem=false vs stem=true.
        expect(kimix::string_view(join(tokenize("relational", false))) ==
               "relational");
        expect(kimix::string_view(join(tokenize("relational", true))) ==
               "relat");

        // Digits are alnum but not alpha -> no stemming.
        expect(kimix::string_view(join(tokenize("abc123", true))) ==
               "abc123");

        // WTF-8 lone surrogate bytes act as separators (ED A0 80 = U+D800).
        const kimix::string surr("\xED\xA0\x80", 3);
        expect(tokenize(kimix::string_view(surr), true).empty());
        const kimix::string mixed = surr + "abc";
        expect(kimix::string_view(join(tokenize(kimix::string_view(mixed),
                                                false))) == "abc");
    };
}
