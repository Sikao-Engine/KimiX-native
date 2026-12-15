"""Differential parity: Block B JSONL search tokenizer + BM25 index.

Compares the native kernels (``runtime_py.search`` + ``kimix_native.search``)
against the original Python implementation in the kimi-agent checkout
(``kimi_cli.soul.jsonl_search``).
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
    (0x3400, 0x4DBF),
    (0x20000, 0x2EBEF),
    (0xF900, 0xFAFF),
    (0x3000, 0x303F),
    (0x3040, 0x309F),
    (0x30A0, 0x30FF),
    (0xAC00, 0xD7AF),
    (0x1100, 0x11FF),
)

STATE_MACHINE_ALPHABET = (
    "a", "Z", "0", "_", "中", "文", "日", "한", " ", "-", "\u0301",
    "①", "Ⅻ", "²", "𠀀", "𠀁", "\U0002a6df", "\U0002a6e0",
)

TOKENIZE_CORPUS = [
    "",
    "Compile my_app 2.0",
    "关于Python安装",
    "日本語の検索",
    "a_b-c.d",
    "e\u0301 é ① Ⅻ ² 𠀀𠀁x",
    "关于Python安装" * 20,
    "\ud800 lone surrogate",
    "hello, world!",
    "日本語x中",
    "ＡＢＣ fullwidth",
]


def _enc(s: str) -> bytes:
    return s.encode("utf-8", "surrogatepass")


def _dec(b: bytes) -> str:
    return b.decode("utf-8", "surrogatepass")


def _turn(turn_id: int, text: str) -> dict:
    return {
        "turn_id": turn_id,
        "role": "user",
        "text": text,
        "timestamp": 100.0 + turn_id,
        "is_compacted": False,
    }


def test_jsonl_is_cjk_cp_boundaries_samples_and_sweep():
    ref_mod = ref("kimi_cli.soul.jsonl_search")
    with pure_python(ref_mod):
        for lo, hi in CJK_RANGES:
            for cp in (lo - 1, lo, hi, hi + 1):
                expected = ref_mod.is_cjk(chr(cp))
                assert SEARCH.jsonl_is_cjk_cp(cp) is expected, hex(cp)
                assert shim_search.jsonl_is_cjk_cp(cp) is expected, hex(cp)
                assert shim_search._compat_jsonl_is_cjk_cp(cp) is expected, hex(cp)
        rng = random.Random(9981)
        for _ in range(5000):
            cp = rng.randint(0, 0x10FFFF)
            expected = ref_mod.is_cjk(chr(cp))
            assert SEARCH.jsonl_is_cjk_cp(cp) is expected, hex(cp)
            assert shim_search.jsonl_is_cjk_cp(cp) is expected, hex(cp)
        ref_is = ref_mod.is_cjk
        native_is = SEARCH.jsonl_is_cjk_cp
        for cp in range(0x110000):
            assert native_is(cp) == ref_is(chr(cp)), hex(cp)


# regex 2026.12.10 [\p{L}\p{N}] is a strict superset of Python 3.15
# str.isalnum(): these 27 ranges match the reference word class only.
REGEX_WORD_EXTRA_RANGES = (
    (0x0558, 0x0558), (0x058B, 0x058C), (0x208F, 0x208F),
    (0x209D, 0x209F), (0xA7DD, 0xA7DD), (0xA7E2, 0xA7E2),
    (0xAB6C, 0xAB6D), (0x107BB, 0x107BF), (0x10ED9, 0x10EEE),
    (0x11B0A, 0x11B0A), (0x11DF1, 0x11DF1), (0x1246F, 0x1246F),
    (0x12475, 0x1247F), (0x12550, 0x12686), (0x18CD6, 0x18CDA),
    (0x18D1F, 0x18D20), (0x18E00, 0x19191), (0x191A0, 0x191D2),
    (0x1B123, 0x1B128), (0x1B168, 0x1B168), (0x1D6A6, 0x1D6A6),
    (0x1DF1F, 0x1DF24), (0x1DF2B, 0x1DF81), (0x1DF90, 0x1DF96),
    (0x1DFCD, 0x1DFFF), (0x2B81E, 0x2B81E), (0x3D000, 0x3FC3F),
)


def test_jsonl_tokenize_regex_unicode_word_superset():
    ref_mod = ref("kimi_cli.soul.jsonl_search")
    cps = []
    for lo, hi in REGEX_WORD_EXTRA_RANGES:
        for cp in (lo, lo + 1, hi - 1, hi) if hi - lo >= 3 else (lo, hi):
            if cp not in cps:
                cps.append(cp)
    text = " ".join(chr(cp) for cp in cps)
    with pure_python(ref_mod):
        expected = ref_mod.tokenize(text)
        assert shim_search.jsonl_tokenize(text) == expected
        assert [
            _dec(t) for t in SEARCH.jsonl_tokenize(_enc(ref_mod.normalize_text(text)))
        ] == expected
        assert shim_search._compat_jsonl_tokenize_norm(ref_mod.normalize_text(text)) == expected
        for lo, hi in REGEX_WORD_EXTRA_RANGES:
            for cp in (lo, hi):
                assert shim_search._compat_jsonl_is_word_cp(chr(cp)), hex(cp)
        # Non-str input keeps the reference TypeError from normalize_text.
        for bad in (None, 123, b"abc"):
            with pytest.raises(TypeError):
                ref_mod.tokenize(bad)
            with pytest.raises(TypeError):
                shim_search.jsonl_tokenize(bad)


def test_jsonl_tokenize_oracle_and_corpus():
    ref_mod = ref("kimi_cli.soul.jsonl_search")
    alphabet = STATE_MACHINE_ALPHABET
    cases = list(TOKENIZE_CORPUS)
    cases.extend(alphabet)
    cases.extend(first + second for first in alphabet for second in alphabet)
    rng = random.Random(424242)
    alpha_all = "".join(alphabet) + "é中aZ_ ①"
    for _ in range(1000):
        cases.append(
            "".join(rng.choice(alpha_all) for _ in range(rng.randint(0, 30)))
        )
    with pure_python(ref_mod):
        for text in cases:
            expected = ref_mod.tokenize(text)
            got = shim_search.jsonl_tokenize(text)
            assert got == expected, repr(text)
            norm = ref_mod.normalize_text(text)
            direct = [_dec(t) for t in SEARCH.jsonl_tokenize(_enc(norm))]
            assert direct == expected, repr(text)
            compat = shim_search._compat_jsonl_tokenize_norm(
                shim_search._jsonl_normalize(text)
            )
            assert compat == expected, repr(text)


def test_jsonl_index_scenarios():
    ref_mod = ref("kimi_cli.soul.jsonl_search")
    with pure_python(ref_mod):
        docs = [
            (0, "How do I compile Python?"),
            (1, "Use pyinstaller or cx_Freeze."),
            (2, "python python python"),
            (3, "python with a much longer explanation about packaging and deployment"),
            (4, "关于Python安装和配置"),
            (5, "日本語の検索テストです"),
            (6, "OLD 日 50%"),
            (7, "other"),
            (8, "progress is 50% done"),
            (9, 'say "hello" exactly'),
            (10, "path a_b literal"),
            (11, "hello AND goodbye"),
            (12, "TODO: fix this"),
        ]
        ref_idx = ref_mod.InvertedSearchIndex()
        idx = shim_search.JsonlSearchIndex()
        for turn_id, text in docs:
            ref_idx.add_turn(_turn(turn_id, text))
            tokens = ref_mod.tokenize(text)
            assert idx.add_document(turn_id, tokens) is True
        # Duplicate: reference raises ValueError; native returns False.
        with pytest.raises(ValueError):
            ref_idx.add_turn(_turn(0, "dup"))
        assert idx.add_document(0, ["dup"]) is False
        # Accessors mirror the reference internals.
        assert idx.doc_count() == len(ref_idx._turns_by_id)
        assert idx.total_length() == ref_idx._total_length
        for tid in (0, 5, 12):
            assert idx.doc_length(tid) == ref_idx._doc_lengths[tid]
        assert idx.doc_length(999) == 0
        assert idx.has_document(7) and not idx.has_document(999)

        def compare(query: str, **kw):
            normalized = ref_mod.normalize_text(query.strip())
            tokens = ref_mod.tokenize(normalized)
            if not query.strip() or kw.get("top_k", 3) <= 0:
                assert ref_idx.search(query, **kw) == []
                assert idx.search(tokens, kw.get("top_k", 3)) == []
                return
            if ref_mod._needs_literal_fallback(normalized, tokens):
                # Literal fallback stays in the app's Python body.
                assert ref_mod._needs_literal_fallback(normalized, tokens)
                return
            expected = [(r["turn_id"], r["score"]) for r in ref_idx.search(query, **kw)]
            got = idx.search(
                tokens,
                kw.get("top_k", 3),
                kw.get("allow_or_fallback", True),
                kw.get("min_match_ratio", 0.5),
            )
            assert got == expected, (query, kw, got, expected)

        queries = [
            ("compile Python", {}),
            ("python", {}),
            ("python", {"top_k": 1}),
            ("python", {"top_k": 100}),
            ("python", {"top_k": 0}),
            ("python", {"top_k": -1}),
            ("日本語", {}),
            ("配置", {}),
            ("progress done", {}),
            ("progress missing python", {}),
            ("progress missing python", {"min_match_ratio": 0.75}),
            ("progress missing python", {"allow_or_fallback": False}),
            ("total missing", {}),
            ("", {}),
            ("   ", {}),
            ("あい", {"top_k": 2}),
            # literal fallback triggers (reference decides; native not called)
            ("50%", {}),
            ('"hello"', {}),
            ("a_b", {}),
            ("AND", {}),
            ("TODO: fix", {}),
            ("日", {}),
        ]
        for query, kw in queries:
            compare(query, **kw)

        # Fractional-OR fallback scenario (AND finds nothing).
        or_idx = ref_mod.InvertedSearchIndex()
        n_idx = shim_search.JsonlSearchIndex()
        for tid, text in enumerate(["alpha beta", "beta gamma", "alpha gamma"]):
            or_idx.add_turn(_turn(tid, text))
            assert n_idx.add_document(tid, ref_mod.tokenize(text))
        q = ref_mod.tokenize("alpha beta gamma")
        for ratio in (0.5, 0.75, 1.0):
            expected = [(r["turn_id"], r["score"]) for r in or_idx.search(
                "alpha beta gamma", min_match_ratio=ratio)]
            got = n_idx.search(q, 3, True, ratio)
            assert got == expected, ratio
        assert n_idx.search(q, 3, False, 0.5) == []


def test_jsonl_index_fuzz():
    ref_mod = ref("kimi_cli.soul.jsonl_search")
    with pure_python(ref_mod):
        rng = random.Random(7)
        words = ["alpha", "beta", "gamma", "python", "中文", "测试", "x", "_test", "関数"]
        ref_idx = ref_mod.InvertedSearchIndex()
        idx = shim_search.JsonlSearchIndex()
        for tid in range(80):
            text = " ".join(rng.choice(words) for _ in range(rng.randint(1, 20)))
            ref_idx.add_turn(_turn(tid, text))
            assert idx.add_document(tid, ref_mod.tokenize(text))
        for _ in range(200):
            query = " ".join(rng.choice(words[:7]) for _ in range(rng.randint(1, 4)))
            top_k = rng.randint(1, 6)
            ratio = rng.choice([0.5, 0.6, 0.75, 1.0])
            allow = rng.choice([True, False])
            tokens = ref_mod.tokenize(query)
            if ref_mod._needs_literal_fallback(ref_mod.normalize_text(query), tokens):
                continue
            expected = [
                (r["turn_id"], r["score"])
                for r in ref_idx.search(
                    query, top_k, allow_or_fallback=allow, min_match_ratio=ratio
                )
            ]
            got = idx.search(tokens, top_k, allow, ratio)
            assert got == expected, (query, top_k, allow, ratio)


def test_jsonl_native_vs_compat_toggle(monkeypatch):
    texts = TOKENIZE_CORPUS
    native_tokens = [shim_search.jsonl_tokenize(t) for t in texts]
    native_cjk = [shim_search.jsonl_is_cjk_cp(cp) for cp in (0x41, 0x4E00, 0x3000, 0x20000)]
    native_idx = shim_search.JsonlSearchIndex()
    for tid, text in enumerate(["alpha beta", "beta gamma", "alpha gamma"]):
        native_idx.add_document(tid, shim_search.jsonl_tokenize(text))
    q = shim_search.jsonl_tokenize("alpha beta gamma")
    native_hits = native_idx.search(q, 3, True, 0.5)
    native_accessors = (
        native_idx.doc_count(),
        native_idx.total_length(),
        native_idx.doc_length(0),
        native_idx.has_document(2),
    )

    monkeypatch.setenv("KIMIX_NATIVE_SEARCH", "0")
    assert shim_search._ns() is None
    assert [shim_search.jsonl_tokenize(t) for t in texts] == native_tokens
    assert [
        shim_search.jsonl_is_cjk_cp(cp) for cp in (0x41, 0x4E00, 0x3000, 0x20000)
    ] == native_cjk
    compat_idx = shim_search.JsonlSearchIndex()
    for tid, text in enumerate(["alpha beta", "beta gamma", "alpha gamma"]):
        compat_idx.add_document(tid, shim_search.jsonl_tokenize(text))
    assert compat_idx.search(q, 3, True, 0.5) == native_hits
    assert (
        compat_idx.doc_count(),
        compat_idx.total_length(),
        compat_idx.doc_length(0),
        compat_idx.has_document(2),
    ) == native_accessors
    compat_idx.reset()
    assert compat_idx.doc_count() == 0
