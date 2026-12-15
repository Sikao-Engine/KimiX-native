// Test for src/runtime/search/jsonl_search.h (Block B).
// Covers:
// - jsonl_is_cjk_cp: all 9 range boundaries + non-CJK code points
// - jsonl_tokenize_normalized: empty, Latin/code words, CJK bigrams / single
//   char emits nothing, 9-range representatives, astral CJK, combining mark,
//   alnum symbols, underscore, punctuation, WTF-8 lone surrogate bytes
// - JsonlSearchIndex: duplicate add, accessors, BM25 ranking + deterministic
//   tie-break, exact score values, AND-first, fractional-OR fallback,
//   allow_or_fallback, coverage scaling, top_k bounds, reset

#include "ut/ut.hpp"

#include <runtime/search/jsonl_search.h>

#include <cstdint>
#include <string>

using namespace boost::ut;
using namespace boost::ut::literals;
using namespace kimix::runtime::search;

namespace tests_unit_native_test_jsonl_search {

struct Range {
    uint32_t lo;
    uint32_t hi;
};

constexpr Range kRanges[] = {
    {0x1100, 0x11FF},   {0x3000, 0x303F},   {0x3040, 0x309F},
    {0x30A0, 0x30FF},   {0x3400, 0x4DBF},   {0x4E00, 0x9FFF},
    {0xAC00, 0xD7AF},   {0xF900, 0xFAFF},   {0x20000, 0x2EBEF},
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

kimix::string join_views(const kimix::vector<kimix::string_view>& views) {
    kimix::string out;
    for (size_t i = 0; i < views.size(); ++i) {
        if (i) {
            out.push_back('|');
        }
        out.append(views[i].data(), views[i].size());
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

kimix::string join_hits(const kimix::vector<JsonlSearchHit>& hits) {
    kimix::string out;
    for (size_t i = 0; i < hits.size(); ++i) {
        if (i) {
            out.push_back('|');
        }
        out += std::to_string(hits[i].turn_id);
    }
    return out;
}

kimix::vector<kimix::string> tokenize(kimix::string_view text) {
    kimix::vector<kimix::string> out;
    jsonl_tokenize_normalized(text, out);
    return out;
}

void add_text(JsonlSearchIndex& idx, int64_t turn_id, kimix::string_view text) {
    const kimix::vector<kimix::string> toks = tokenize(text);
    kimix::vector<kimix::string_view> views;
    for (const kimix::string& t : toks) {
        views.push_back(kimix::string_view(t));
    }
    expect(idx.add_document(turn_id, views));
}

kimix::vector<JsonlSearchHit> search_text(
    const JsonlSearchIndex& idx, const kimix::vector<kimix::string>& tokens,
    int64_t top_k, bool allow_or_fallback = true,
    double min_match_ratio = 0.5) {
    kimix::vector<kimix::string_view> views;
    for (const kimix::string& t : tokens) {
        views.push_back(kimix::string_view(t));
    }
    kimix::vector<JsonlSearchHit> hits;
    idx.search(views, top_k, allow_or_fallback, min_match_ratio, hits);
    return hits;
}

kimix::vector<kimix::string> make_tokens(
    std::initializer_list<const char*> parts) {
    kimix::vector<kimix::string> out;
    for (const char* p : parts) {
        out.push_back(kimix::string(p));
    }
    return out;
}

} // namespace tests_unit_native_test_jsonl_search
using namespace tests_unit_native_test_jsonl_search;

int main(int argc, char* argv[]) {
    boost::ut::detail::cfg::parse_arg_with_fallback(
        argc, const_cast<const char**>(argv));

    "jsonl_cjk_boundaries"_test = [] {
        for (const Range& r : kRanges) {
            const uint32_t probes[] = {r.lo - 1, r.lo, r.hi, r.hi + 1};
            for (uint32_t cp : probes) {
                expect(eq(jsonl_is_cjk_cp(cp), ref_is_cjk(cp)))
                    << "cp=" << cp;
            }
        }
        expect(!jsonl_is_cjk_cp(0x41));
        expect(!jsonl_is_cjk_cp(0x2000));
        expect(!jsonl_is_cjk_cp(0x31C0)); // in Block A only, not Block B
        expect(!jsonl_is_cjk_cp(0xA960));
        expect(!jsonl_is_cjk_cp(0x1F600));
    };

    "jsonl_tokenize_basic"_test = [] {
        expect(tokenize("").empty());
        expect(kimix::string_view(join(tokenize("compile my_app 2.0"))) ==
               "compile|my_app|2|0");
        expect(kimix::string_view(join(tokenize("a_b-c.d"))) ==
               "a_b|c|d");
        expect(kimix::string_view(join(tokenize("hello, world!"))) ==
               "hello|world");
    };

    "jsonl_tokenize_cjk"_test = [] {
        // 关于 / python / 安装
        expect(kimix::string_view(join(tokenize(
                   "\xE5\x85\xB3\xE4\xBA\x8Epython\xE5\xAE\x89\xE8\xA3\x85"))) ==
               "\xE5\x85\xB3\xE4\xBA\x8E|python|\xE5\xAE\x89\xE8\xA3\x85");
        // 日本語の検索 -> overlapping bigrams.
        expect(kimix::string_view(join(tokenize(
                   "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xE3\x81\xAE"
                   "\xE6\xA4\x9C\xE7\xB4\xA2"))) ==
               "\xE6\x97\xA5\xE6\x9C\xAC|\xE6\x9C\xAC\xE8\xAA\x9E|"
               "\xE8\xAA\x9E\xE3\x81\xAE|\xE3\x81\xAE\xE6\xA4\x9C|"
               "\xE6\xA4\x9C\xE7\xB4\xA2");
        // Single CJK char emits nothing; word around it survives.
        expect(tokenize("\xE4\xB8\xAD").empty());
        expect(kimix::string_view(join(tokenize("a\xE4\xB8\xAD" "b"))) ==
               "a|b");
        // CJK punctuation range (U+3001 U+3001) counts as CJK bigram.
        expect(kimix::string_view(join(tokenize(
                   "\xE3\x80\x81\xE3\x80\x81"))) ==
               "\xE3\x80\x81\xE3\x80\x81");

        // CJK Ext B astral bigram.
        const kimix::string extb = utf8_of(0x20000) + utf8_of(0x20001);
        expect(kimix::string_view(join(tokenize(extb))) ==
               kimix::string_view(extb));
    };

    "jsonl_tokenize_unicode_edges"_test = [] {
        // Combining mark U+0301 is a separator.
        expect(kimix::string_view(join(tokenize("a\xCC\x81" "b"))) == "a|b");
        // Alnum symbols stay in the word run.
        expect(kimix::string_view(join(tokenize(
                   "\xE2\x91\xA0\xE2\x85\xAB\xC2\xB2"))) ==
               "\xE2\x91\xA0\xE2\x85\xAB\xC2\xB2");
        // WTF-8 lone surrogate bytes are separators.
        const kimix::string surr("\xED\xA0\x80", 3);
        expect(tokenize(kimix::string_view(surr)).empty());
          const kimix::string mixed = surr + "x";
          expect(kimix::string_view(join(tokenize(kimix::string_view(mixed)))) ==
                 "x");
          // regex [\p{L}\p{N}] matches newer Unicode letters that Python
          // 3.15 str.isalnum() does not: all 27 extra ranges are word chars.
          const Range extra[] = {
              {0x0558, 0x0558},   {0x058B, 0x058C},   {0x208F, 0x208F},
              {0x209D, 0x209F},   {0xA7DD, 0xA7DD},   {0xA7E2, 0xA7E2},
              {0xAB6C, 0xAB6D},   {0x107BB, 0x107BF}, {0x10ED9, 0x10EEE},
              {0x11B0A, 0x11B0A}, {0x11DF1, 0x11DF1}, {0x1246F, 0x1246F},
              {0x12475, 0x1247F}, {0x12550, 0x12686}, {0x18CD6, 0x18CDA},
              {0x18D1F, 0x18D20}, {0x18E00, 0x19191}, {0x191A0, 0x191D2},
              {0x1B123, 0x1B128}, {0x1B168, 0x1B168}, {0x1D6A6, 0x1D6A6},
              {0x1DF1F, 0x1DF24}, {0x1DF2B, 0x1DF81}, {0x1DF90, 0x1DF96},
              {0x1DFCD, 0x1DFFF}, {0x2B81E, 0x2B81E}, {0x3D000, 0x3FC3F},
          };
          for (const Range& r : extra) {
              // CJK ranges take precedence (0x2B81E lies inside
              // 0x20000-0x2EBEF); a single CJK char emits nothing.
              if (ref_is_cjk(r.lo)) {
                  expect(tokenize(utf8_of(r.lo)).empty());
              } else {
                  const kimix::string lo = utf8_of(r.lo);
                  expect(kimix::string_view(join(tokenize(lo))) ==
                         kimix::string_view(lo))
                      << "lo=" << r.lo;
              }
              if (ref_is_cjk(r.hi)) {
                  expect(tokenize(utf8_of(r.hi)).empty());
              } else {
                  const kimix::string hi = utf8_of(r.hi);
                  expect(kimix::string_view(join(tokenize(hi))) ==
                         kimix::string_view(hi))
                      << "hi=" << r.hi;
              }
          }
          // Two adjacent extra-range letters form one word.
          const kimix::string pair = utf8_of(0x058B) + utf8_of(0x058C);
          expect(kimix::string_view(join(tokenize(pair))) ==
                 kimix::string_view(pair));
    };

    "jsonl_index_basic"_test = [] {
        JsonlSearchIndex idx;
        expect(eq(idx.doc_count(), int64_t{0}));
        expect(eq(idx.total_length(), int64_t{0}));
        expect(!idx.has_document(0));

        const kimix::vector<kimix::string> t = make_tokens({"a", "b", "a"});
        kimix::vector<kimix::string_view> views;
        for (const kimix::string& s : t) {
            views.push_back(kimix::string_view(s));
        }
        expect(idx.add_document(0, views));
        expect(!idx.add_document(0, views)); // duplicate -> false
        expect(eq(idx.doc_count(), int64_t{1}));
        expect(eq(idx.total_length(), int64_t{3}));
        expect(idx.has_document(0));
        expect(eq(idx.doc_length(0), int64_t{3}));
        expect(eq(idx.doc_length(7), int64_t{0}));
        expect(!idx.has_document(7));

        idx.reset();
        expect(eq(idx.doc_count(), int64_t{0}));
        expect(eq(idx.total_length(), int64_t{0}));
        expect(!idx.has_document(0));
    };

    "jsonl_index_bm25_ranking"_test = [] {
        JsonlSearchIndex idx;
        add_text(idx, 0, "python python python");
        add_text(idx, 1,
                 "python with a much longer explanation about packaging "
                 "and deployment");
        add_text(idx, 2, "python python python");
        const kimix::vector<kimix::string> q = make_tokens({"python"});
        const kimix::vector<JsonlSearchHit> hits = search_text(idx, q, 3);
        expect(eq(hits.size(), size_t{3}));
        expect(kimix::string_view(join_hits(hits)) == "0|2|1");
        expect(hits[0].score == 0.23154211923069928);
        expect(hits[1].score == hits[0].score);
        expect(hits[2].score == 0.09833274101220074);

        // top_k truncation and non-positive top_k.
        expect(eq(search_text(idx, q, 1).size(), size_t{1}));
        expect(search_text(idx, q, 0).empty());
        expect(search_text(idx, q, -1).empty());
        // Empty token list -> empty result.
        const kimix::vector<kimix::string> no_tokens;
        expect(search_text(idx, no_tokens, 3).empty());
    };

    "jsonl_index_and_first"_test = [] {
        JsonlSearchIndex idx;
        add_text(idx, 0, "alpha beta gamma");
        add_text(idx, 1, "alpha beta");
        add_text(idx, 2, "alpha gamma");
        add_text(idx, 3, "delta alpha");

        const kimix::vector<kimix::string> q = make_tokens({"alpha", "beta"});
        const kimix::vector<JsonlSearchHit> hits = search_text(idx, q, 3);
        expect(kimix::string_view(join_hits(hits)) == "1|0");
        expect(hits[0].score == 0.836531872228142);
        expect(hits[1].score == 0.702686772671639);

        // Single token: ties broken by ascending turn_id.
        const kimix::vector<kimix::string> alpha = make_tokens({"alpha"});
        const kimix::vector<JsonlSearchHit> single =
            search_text(idx, alpha, 10);
        expect(kimix::string_view(join_hits(single)) == "1|2|3|0");
        expect(single[0].score == 0.11037768307010383);
    };

    "jsonl_index_or_fallback"_test = [] {
        JsonlSearchIndex idx;
        add_text(idx, 0, "alpha beta");
        add_text(idx, 1, "beta gamma");
        add_text(idx, 2, "alpha gamma");
        const kimix::vector<kimix::string> q =
            make_tokens({"alpha", "beta", "gamma"});

        // 3 tokens * 0.5 -> ceil(1.5) = 2 required: every doc matches 2.
        const kimix::vector<JsonlSearchHit> hits = search_text(idx, q, 3);
        expect(kimix::string_view(join_hits(hits)) == "0|1|2");
        expect(hits[0].score == 0.6266715056609808);
        expect(hits[1].score == hits[0].score);
        expect(hits[2].score == hits[0].score);

        // ratio 0.75 -> ceil(2.25) = 3 required: none.
        expect(search_text(idx, q, 3, true, 0.75).empty());
        // ratio 1.0 -> 3 required: none.
        expect(search_text(idx, q, 3, true, 1.0).empty());
        // allow_or_fallback=False -> no hits.
        expect(search_text(idx, q, 3, false).empty());

        // Single query token missing -> no hits (no fallback with <= 1 token).
        const kimix::vector<kimix::string> missing = make_tokens({"zzz"});
        expect(search_text(idx, missing, 3).empty());
    };
}
