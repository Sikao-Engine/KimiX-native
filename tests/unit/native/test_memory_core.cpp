// Unit tests for RepoMem pure kernels: src/runtime/memory/mem_hash.cpp,
// mem_tokenize.cpp, mem_redact.cpp, mem_paths.cpp, mem_diff.cpp.
// All test logic lives in main() scope; no anonymous namespace or static registration.

#include "ut/ut.hpp"

#include <runtime/memory/mem_diff.h>
#include <runtime/memory/mem_hash.h>
#include <runtime/memory/mem_paths.h>
#include <runtime/memory/mem_redact.h>
#include <runtime/memory/mem_tokenize.h>

#include <cstring>

using namespace boost::ut;
using namespace boost::ut::literals;
using namespace kimix::runtime::memory;

namespace tests_unit_native_test_memory_core {

bool contains_str(const kimix::vector<KStr> &v, KStrView needle) {
    for (const auto &s : v) {
        if (s == needle) return true;
    }
    return false;
}

} // namespace tests_unit_native_test_memory_core
using namespace tests_unit_native_test_memory_core;

int main(int argc, char *argv[]) {
    boost::ut::detail::cfg::parse_arg_with_fallback(argc, const_cast<const char **>(argv));

    "hash_and_line_splitting"_test = [] {
        expect(xxh128_hex(KStrView("")) == "99aa06d3014798d86001c324468d497f");
        expect(xxh128_hex(KStrView("abc")) == "06b05ab6733a618578af5f94892f3950");
        expect(blob_hash(KStrView("abc")) == "xxh128:06b05ab6733a618578af5f94892f3950");
        expect(split_lines("") == kimix::vector<KStr>{});
        expect(split_lines("a\r\nb\rc\nd") == kimix::vector<KStr>{"a", "b", "c", "d"});
        expect(split_lines("a\n\n") == kimix::vector<KStr>{"a", ""});

        auto rh1 = range_hash("a\r\nb\r\nc", 1, 3);
        auto rh2 = range_hash("a\nb\nc\n", 1, 3);
        expect(rh1.ok && rh2.ok && rh1.value == rh2.value);
        auto bad = range_hash("abc", 3, 2);
        expect(!bad.ok && bad.err.code == "validation_error");
        auto n1 = norm_hash("    a\n      b\n", 1, 2);
        auto n2 = norm_hash("a\n  b", 1, 2);
        expect(n1.ok && n2.ok && n1.value == n2.value);
    };

    "tokenize_and_fts_queries"_test = [] {
        auto it = identifier_tokens("foo_barBaz ERR_TIMEOUT SRC/foo.py");
        expect(contains_str(it, "foo_barbaz"));
        expect(contains_str(it, "foo"));
        expect(contains_str(it, "bar"));
        expect(contains_str(it, "baz"));
        expect(contains_str(it, "err_timeout"));

        auto ng = ngram_tokens("缓存重试 abc");
        expect(contains_str(ng, "缓存"));
        expect(contains_str(ng, "重试"));
        expect(contains_str(ng, "缓存重"));
        expect(contains_str(ng, "ab"));

        auto nq1 = build_ngram_match_query("缓存");
        expect(!nq1.first.empty() && nq1.second.empty());
        auto nq2 = build_ngram_match_query("缓");
        expect(nq2.first.empty() && nq2.second == "缓");
    };

    "redact_secrets_rules"_test = [] {
        expect(redact_secrets("token Bearer abcdefghijklmnop").find("Bearer [REDACTED:bearer]") != KStr::npos);
        expect(redact_secrets("key sk-abcdefghijklmnopqrstuv").find("[REDACTED:api_key]") != KStr::npos);
        expect(redact_secrets("ghp_abcdefghijklmnopqrstuvwxyz").find("[REDACTED:github_token]") != KStr::npos);
        expect(redact_secrets("https://alice:s3cret@example.com/x").find("alice") == KStr::npos);
        expect(redact_secrets("plain text with nothing sensitive") == "plain text with nothing sensitive");
    };

    "paths_and_globs"_test = [] {
        auto okp = normalize_repo_path("src\\a\\b.py", false);
        expect(okp.ok && okp.value == "src/a/b.py");
        expect(!normalize_repo_path("../escape.py", false).ok);
        expect(!normalize_repo_path("C:/abs.py", false).ok);
        expect(!normalize_repo_path("NUL", false).ok);
        expect(path_glob_match("src/**/*.py", "src/a.py"));
        expect(path_glob_match("src/**/*.py", "src/deep/nested/a.py"));
        expect(!path_glob_match("src/*.py", "src/deep/a.py"));
        expect(path_glob_match("*.py", "mod.py"));
    };

    "diff_and_span_mapping"_test = [] {
        KStr old_t = "one\ntwo\nthree\nfour\n";
        KStr new_t = "zero\none\ntwo\nthree\nfour\n";
        auto hunks = diff_hunks_from_texts(old_t, new_t);
        expect(hunks.size() == 1u);

        KStr bnh = norm_hash(old_t, 1, 2).value;
        auto m = map_span_lines(old_t, new_t, 1, 2, bnh, "", "range");
        expect(m.has_lines && m.start_line == 2 && m.end_line == 3);
        expect(m.match_state == "shifted");

        auto del = map_span_lines(old_t, "unrelated content here\n", 1, 2, bnh, "", "range");
        expect(del.match_state != "unchanged");
    };
}
