"""Kernel tests for Block B (JSONL search tokenizer + BM25 index).

Native ``kimix_native.search`` results are compared with the ``_compat``
mirrors (and the KIMIX_NATIVE_SEARCH=0 toggle); the direct
``runtime_py.search`` API contracts are covered as well.
"""

from __future__ import annotations

import random

import pytest

import kimix_native
from kimix_native import search

import runtime_py

RP_SEARCH = runtime_py.search

CORPUS = [
    "",
    "Compile my_app 2.0",
    "关于Python安装",
    "日本語の検索",
    "a_b-c.d",
    "e\u0301 é ① Ⅻ ² 𠀀𠀁x",
    "hello, world!",
    "\ud800 lone surrogate",
    "ＡＢＣ fullwidth",
    "\u0558\u058b\u058c \u209d\U000107bb\U0003d000",
]


def test_jsonl_tokenize_native_vs_compat(monkeypatch):
    rng = random.Random(77)
    alphabet = "aZ0_中文日한 -①Ⅻ²" + "𠀀\U0002a6df\u0301é"
    cases = list(CORPUS) + [
        "".join(rng.choice(alphabet) for _ in range(rng.randint(0, 25)))
        for _ in range(500)
    ]
    native = [(t, search.jsonl_tokenize(t)) for t in cases]
    for t, tokens in native:
        norm = search._jsonl_normalize(t)
        assert [
            b.decode("utf-8", "surrogatepass")
            for b in RP_SEARCH.jsonl_tokenize(norm.encode("utf-8", "surrogatepass"))
        ] == tokens
        assert search._compat_jsonl_tokenize_norm(norm) == tokens
    monkeypatch.setenv("KIMIX_NATIVE_SEARCH", "0")
    assert [(t, search.jsonl_tokenize(t)) for t in cases] == native


def test_jsonl_regex_word_unicode_superset(monkeypatch):
    extra = (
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
    for lo, hi in extra:
        for cp in (lo, hi):
            ch = chr(cp)
            assert search._compat_jsonl_is_word_cp(ch), hex(cp)
            expected = [] if search._compat_jsonl_is_cjk_cp(cp) else [ch.encode("utf-8")]
            assert RP_SEARCH.jsonl_tokenize(ch.encode("utf-8")) == expected, hex(cp)
    text = " ".join(chr(cp) for lo, hi in extra for cp in (lo, hi))
    native = search.jsonl_tokenize(text)
    assert native == search._compat_jsonl_tokenize_norm(text)
    for bad in (None, 123, b"abc"):
        with pytest.raises(TypeError):
            search.jsonl_tokenize(bad)


def test_jsonl_is_cjk_cp(monkeypatch):
    samples = [0, 0x41, 0x1100, 0x3000, 0x303F, 0x3040, 0x3400, 0x4E00,
               0x9FFF, 0xAC00, 0xF900, 0x20000, 0x2EBEF, 0x31C0, 0x1F600]
    native = [(cp, search.jsonl_is_cjk_cp(cp)) for cp in samples]
    for cp, value in native:
        assert search._compat_jsonl_is_cjk_cp(cp) is value
        assert RP_SEARCH.jsonl_is_cjk_cp(cp) is value
    # In the hybrid 16-range predicate but NOT in the jsonl 9-range one.
    assert search.is_cjk_cp(0x31C0) is True
    assert search.jsonl_is_cjk_cp(0x31C0) is False
    monkeypatch.setenv("KIMIX_NATIVE_SEARCH", "0")
    assert [(cp, search.jsonl_is_cjk_cp(cp)) for cp in samples] == native


def _build_pair():
    idx = search.JsonlSearchIndex()
    compat = search._compat_JsonlSearchIndex()
    docs = [
        (0, "python python python"),
        (1, "python with a much longer explanation about packaging and deployment"),
        (2, "python python python"),
        (3, "关于Python安装和配置"),
        (4, "日本語の検索テストです"),
        (5, "alpha beta"),
        (6, "beta gamma"),
        (7, "alpha gamma"),
    ]
    for tid, text in docs:
        tokens = search.jsonl_tokenize(text)
        assert idx.add_document(tid, tokens) is True
        assert compat.add_document(tid, tokens) is True
    return idx, compat


def test_jsonl_index_native_vs_compat(monkeypatch):
    idx, compat = _build_pair()
    assert idx.add_document(0, []) is False
    assert compat.add_document(0, []) is False
    queries = [
        ("python", 3, True, 0.5),
        ("python", 1, True, 0.5),
        ("python", 0, True, 0.5),
        ("python", -1, True, 0.5),
        ("python", 100, True, 0.5),
        ("关于 python", 3, True, 0.5),
        ("alpha beta gamma", 3, True, 0.5),
        ("alpha beta gamma", 3, True, 0.75),
        ("alpha beta gamma", 3, True, 1.0),
        ("alpha beta gamma", 3, False, 0.5),
        ("missing token", 3, True, 0.5),
    ]
    for query, top_k, allow, ratio in queries:
        tokens = search.jsonl_tokenize(query)
        native = idx.search(tokens, top_k, allow, ratio)
        assert native == compat.search(tokens, top_k, allow, ratio), query
        assert RP_SEARCH.JsonlSearchIndex.search  # attribute exists
    for i in (idx, compat):
        assert i.doc_count() == 8
        assert i.total_length() == sum(i.doc_length(t) for t in range(8))
        assert i.doc_length(0) == 3
        assert i.doc_length(999) == 0
        assert i.has_document(7) and not i.has_document(999)
    # Coverage / tie-break golden values on a minimal 3-doc corpus.
    small = search.JsonlSearchIndex()
    small_compat = search._compat_JsonlSearchIndex()
    for tid, text in enumerate(["alpha beta", "beta gamma", "alpha gamma"]):
        toks = search.jsonl_tokenize(text)
        assert small.add_document(tid, toks)
        assert small_compat.add_document(tid, toks)
    q = search.jsonl_tokenize("alpha beta gamma")
    hits = small.search(q, 3, True, 0.5)
    assert hits == small_compat.search(q, 3, True, 0.5)
    assert [h[0] for h in hits] == [0, 1, 2]
    assert all(h[1] == 0.6266715056609808 for h in hits)
    assert small.search(q, 3, True, 0.75) == []
    assert small.search(q, 3, False, 0.5) == []

    bm = search.JsonlSearchIndex()
    for tid, text in ((0, "python python python"), (2, "python python python"),
                      (1, "python with a much longer explanation about packaging and deployment")):
        bm.add_document(tid, search.jsonl_tokenize(text))
    python_hits = bm.search(search.jsonl_tokenize("python"), 3)
    assert [h[0] for h in python_hits] == [0, 2, 1]
    assert python_hits[0][1] == 0.23154211923069928
    assert python_hits[2][1] == 0.09833274101220074

    monkeypatch.setenv("KIMIX_NATIVE_SEARCH", "0")
    idx2, compat2 = _build_pair()
    assert idx2._native is None
    for query, top_k, allow, ratio in queries:
        tokens = search.jsonl_tokenize(query)
        assert idx2.search(tokens, top_k, allow, ratio) == idx.search(
            tokens, top_k, allow, ratio
        )
    idx.reset()
    assert idx.doc_count() == 0 and idx.total_length() == 0


def test_jsonl_index_direct_contracts_and_errors():
    idx = RP_SEARCH.JsonlSearchIndex()
    assert idx.add_document(0, [b"a", b"b"]) is True
    assert idx.add_document(0, [b"a"]) is False
    assert idx.doc_count() == 1
    assert idx.total_length() == 2
    assert idx.doc_length(0) == 2
    assert idx.has_document(0) is True
    assert idx.search([b"a"], 3) == [(0, idx.search([b"a"], 3)[0][1])]
    with pytest.raises(TypeError):
        idx.add_document(0, ["not bytes"])
    with pytest.raises(TypeError):
        idx.add_document(0, "not a list")
    with pytest.raises(TypeError):
        idx.search(["not bytes"], 3)
    idx.reset()
    assert idx.doc_count() == 0
