"""Differential parity: Block A hybrid tokenizer + Porter stemmer.

Compares the native kernels (``runtime_py.search`` + the ``kimix_native.search``
shim) against the original Python implementation in the kimi-agent checkout
(``kimix.retrieval``: ``is_cjk_char``, ``HybridWordCjkTokenizer``,
``porter_stem``).
"""

from __future__ import annotations

import os
import random
import sys

import pytest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import _parity_ref  # noqa: E402
from _parity_ref import KIMI_AGENT_ROOT, pure_python, ref, ref_available  # noqa: E402

if _parity_ref.BIN_DIR is None:
    pytest.skip(
        "runtime_py extension not built - run "
        "'python scripts/build_locked.py -- xmake build runtime_py'",
        allow_module_level=True,
    )

# Pin OUR extension before importing any kimi_cli reference module.
runtime_py = _parity_ref.native()

pytestmark = pytest.mark.skipif(
    not ref_available(), reason=f"kimi-agent checkout not found at {KIMI_AGENT_ROOT}"
)

SEARCH = runtime_py.search

import kimix_native  # noqa: E402
from kimix_native import search as shim_search  # noqa: E402

assert shim_search._native is runtime_py

CJK_RANGES = (
    (0x4E00, 0x9FFF),
    (0xAC00, 0xD7AF),
    (0x3040, 0x309F),
    (0x30A0, 0x30FF),
    (0x3400, 0x4DBF),
    (0x20000, 0x2EBEF),
    (0xF900, 0xFAFF),
    (0x2F800, 0x2FA1F),
    (0x30000, 0x3134F),
    (0x31350, 0x323AF),
    (0x2EBF0, 0x2EE5F),
    (0x1100, 0x11FF),
    (0xA960, 0xA97F),
    (0xD7B0, 0xD7FF),
    (0x31C0, 0x31EF),
    (0x3200, 0x32FF),
)

GOLDEN_WORDS = [
    "caresses", "ponies", "ties", "caress", "cats", "feed", "agreed",
    "plastered", "bled", "motoring", "sing", "conflated", "troubled",
    "sized", "hopping", "tanned", "falling", "hissing", "fizzed",
    "failing", "filing", "happy", "sky", "relational", "conditional",
    "rational", "valenci", "hesitanci", "digitizer", "conformabli",
    "radicalli", "differentli", "vileli", "analogousli", "vietnamization",
    "predication", "operator", "feudalism", "decisiveness",
    "hopefulness", "callousness", "formaliti", "sensitiviti",
    "sensibiliti", "triplicate", "formative", "formalize",
    "electriciti", "electrical", "hopeful", "goodness", "revival",
    "allowance", "inference", "airliner", "gyroscopic", "adjustable",
    "defensible", "irritant", "replacement", "adjustment", "dependent",
    "adoption", "homologou", "communism", "activate", "angulariti",
    "homologous", "effective", "bowdlerize", "probate", "rate", "cease",
    "a", "ab", "xy", "by", "cry", "dying", "lying", "generation",
    "generalization", "running", "tree",
]
# A literal NUL before 'y' must be treated as a non-empty previous
# consonant by _is_vowel (Python prev == "\x00" != ""), not as "no prev".
GOLDEN_WORDS += [
    "b" + chr(0) + "yy",
    "B" + chr(0) + "YY",
    "y" + chr(0) + "Y5D" + chr(1) + "QCg_C1py",
]

HYBRID_CORPUS = [
    "",
    "getUserProfile 获取用户信息 mcp__github__list_issues",
    "XMLHttpRequest",
    "get2HTTPResponse",
    "ABCdef",
    "HTTPServer2JSON",
    "Compile my_app 2.0",
    "foo-bar_baz.qux",
    "日本語の検索",
    "你好世界",
    "한국어 텍스트",
    "a中b文c",
    "中",
    "中文",
    "中文测试文本内容",
    "\u4e00\u4e00\U00020000\U00020001",
    "é É À Ü ñ",
    "Привет мир",
    "Ελληνικά",
    "emoji 🎉🎉 test",
    "e\u0301 combining",
    "\ud800 lone surrogate",
    "\ud800\udc00 pair",
    "   ",
    "hello\nworld\t!",
    "a" * 130,
    "中文" * 80,
    "mcp__github__list_issues",
    "getHTTPResponseCode 2xx",
]


def _enc(s: str) -> bytes:
    return s.encode("utf-8", "surrogatepass")


def _dec(b: bytes) -> str:
    return b.decode("utf-8", "surrogatepass")


def test_is_cjk_cp_boundaries_samples_and_full_sweep():
    ref_mod = ref("kimix.retrieval")
    with pure_python(ref_mod):
        for lo, hi in CJK_RANGES:
            for cp in (lo - 1, lo, hi, hi + 1):
                expected = ref_mod.is_cjk_char(chr(cp))
                assert SEARCH.is_cjk_cp(cp) is expected, hex(cp)
                assert shim_search.is_cjk_cp(cp) is expected, hex(cp)
                assert shim_search._compat_is_cjk_cp(cp) is expected, hex(cp)
        rng = random.Random(20240811)
        for _ in range(5000):
            cp = rng.randint(0, 0x10FFFF)
            expected = ref_mod.is_cjk_char(chr(cp))
            assert SEARCH.is_cjk_cp(cp) is expected, hex(cp)
            assert shim_search.is_cjk_cp(cp) is expected, hex(cp)
        # Full sweep: every Unicode code point.
        ref_is = ref_mod.is_cjk_char
        native_is = SEARCH.is_cjk_cp
        for cp in range(0x110000):
            assert native_is(cp) == ref_is(chr(cp)), hex(cp)


def test_porter_stem_golden_fuzz_and_nonascii():
    ref_mod = ref("kimix.retrieval")
    with pure_python(ref_mod):
        for word in GOLDEN_WORDS:
            expected = ref_mod.porter_stem(word)
            assert SEARCH.porter_stem(_enc(word)) == _enc(expected), word
            assert shim_search.porter_stem(word) == expected, word
            assert shim_search._compat_porter_stem(word) == expected, word
        rng = random.Random(1234)
        for _ in range(5000):
            word = "".join(
                rng.choice("abcdefghijklmnopqrstuvwxyz")
                for _ in range(rng.randint(0, 20))
            )
            expected = ref_mod.porter_stem(word)
            assert SEARCH.porter_stem(_enc(word)) == _enc(expected), word
            assert shim_search.porter_stem(word) == expected, word
            assert shim_search._compat_porter_stem(word) == expected, word
        # Non-ASCII words go through the shim's pure-Python mirror.
        for word in ["ÉCOLE", "Привет", "中日", "aé", "ß", "İ", "Σίσυφος"]:
            expected = ref_mod.porter_stem(word)
            assert shim_search.porter_stem(word) == expected, word
            assert shim_search._compat_porter_stem(word) == expected, word


def test_hybrid_tokenize_corpus_all_combinations():
    ref_mod = ref("kimix.retrieval")
    with pure_python(ref_mod):
        for text in HYBRID_CORPUS:
            for stem in (False, True):
                for split_camel in (False, True):
                    tok = ref_mod.HybridWordCjkTokenizer(
                        stem=stem, split_camel=split_camel
                    )
                    expected = tok.tokenize(text)
                    got = shim_search.hybrid_tokenize(
                        text, stem=stem, split_camel=split_camel
                    )
                    assert got == expected, (repr(text), stem, split_camel, got, expected)
                    # Direct kernel with the caller-normalized text.
                    prepared = (
                        ref_mod._CAMEL_SPLIT_RE.sub(" ", text)
                        if split_camel
                        else text
                    )
                    norm = ref_mod.HybridWordCjkTokenizer.normalize(prepared)
                    direct = [
                        _dec(t) for t in SEARCH.hybrid_tokenize(_enc(norm), stem)
                    ]
                    assert direct == expected, (repr(text), stem, split_camel)
                    compat = shim_search._compat_hybrid_tokenize_norm(
                        shim_search._hybrid_normalize(prepared), stem
                    )
                    assert compat == expected, (repr(text), stem, split_camel)
            if split_camel:
                prepared_ref = ref_mod._CAMEL_SPLIT_RE.sub(" ", text)
                assert shim_search._camel_split(text) == prepared_ref, repr(text)


def test_hybrid_tokenize_bmp_code_points():
    """BMP sweep: exercises is_alnum_cp / is_cjk_cp classification parity."""
    ref_mod = ref("kimix.retrieval")
    tokenizer = ref_mod.HybridWordCjkTokenizer(stem=False, split_camel=True)
    with pure_python(ref_mod):
        for cp in range(0x10000):
            ch = chr(cp)
            expected = tokenizer.tokenize(ch)
            got = shim_search.hybrid_tokenize(ch, stem=False, split_camel=True)
            assert got == expected, hex(cp)


def test_native_vs_compat_toggle(monkeypatch):
    texts = HYBRID_CORPUS
    native_hybrid = [
        shim_search.hybrid_tokenize(t, stem=True, split_camel=True) for t in texts
    ]
    native_stem = [shim_search.porter_stem(w) for w in GOLDEN_WORDS]
    native_cjk = [shim_search.is_cjk_cp(cp) for cp in (0x41, 0x4E00, 0x3000, 0x1F600)]

    monkeypatch.setenv("KIMIX_NATIVE_SEARCH", "0")
    assert shim_search._ns() is None
    assert [
        shim_search.hybrid_tokenize(t, stem=True, split_camel=True) for t in texts
    ] == native_hybrid
    assert [shim_search.porter_stem(w) for w in GOLDEN_WORDS] == native_stem
    assert [
        shim_search.is_cjk_cp(cp) for cp in (0x41, 0x4E00, 0x3000, 0x1F600)
    ] == native_cjk
