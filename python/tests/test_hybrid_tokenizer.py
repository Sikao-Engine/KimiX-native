"""Kernel tests for Block A (hybrid tokenizer + Porter stemmer).

Runs the ``kimix_native.search`` shim in native and ``_compat`` modes and
compares results; exercises the direct ``runtime_py.search`` API contracts.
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
    "getUserProfile 获取用户信息 mcp__github__list_issues",
    "XMLHttpRequest",
    "get2HTTPResponse",
    "ABCdef",
    "Compile my_app 2.0",
    "日本語の検索",
    "你好世界",
    "é É À Ü ñ",
    "Привет мир",
    "emoji 🎉 test",
    "e\u0301 combining",
    "\ud800 lone surrogate",
    "a" * 130,
    "中" * 50,
]

WORDS = [
    "caresses", "ponies", "relational", "conditional", "running", "tree",
    "a", "xy", "dying", "lying", "generalization", "ÉCOLE", "Привет",
    "aé", "",
]
WORDS += [
    "b" + chr(0) + "yy",
    "B" + chr(0) + "YY",
    "y" + chr(0) + "Y5D" + chr(1) + "QCg_C1py",
]


def test_is_cjk_cp_native_vs_compat(monkeypatch):
    samples = [0, 0x41, 0x1100, 0x11FF, 0x1200, 0x3040, 0x3000, 0x4E00,
               0x9FFF, 0xA000, 0xAC00, 0xD7AF, 0x20000, 0x2EBEF, 0x2F800,
               0x30000, 0x3134F, 0x3200, 0x1F600]
    rng = random.Random(5)
    samples.extend(rng.randint(0, 0x10FFFF) for _ in range(500))
    native = [(cp, search.is_cjk_cp(cp)) for cp in samples]
    for cp, value in native:
        assert search._compat_is_cjk_cp(cp) is value
        assert RP_SEARCH.is_cjk_cp(cp) is value
    monkeypatch.setenv("KIMIX_NATIVE_SEARCH", "0")
    assert [(cp, search.is_cjk_cp(cp)) for cp in samples] == native
    # Negative / out-of-range code points are simply not CJK.
    assert RP_SEARCH.is_cjk_cp(-1) is False
    assert RP_SEARCH.is_cjk_cp(0x110000) is False
    assert RP_SEARCH.is_cjk_cp(2**80) is False
    with pytest.raises(TypeError):
        RP_SEARCH.is_cjk_cp("x")


def test_porter_stem_native_vs_compat(monkeypatch):
    rng = random.Random(11)
    words = list(WORDS)
    words.extend(
        "".join(rng.choice("abcdefghijklmnopqrstuvwxyz")
                for _ in range(rng.randint(0, 18)))
        for _ in range(2000)
    )
    native = [(w, search.porter_stem(w)) for w in words]
    for w, stem in native:
        assert search._compat_porter_stem(w) == stem
        if w.isascii():
            assert RP_SEARCH.porter_stem(w.encode("ascii")).decode("ascii") == stem
    monkeypatch.setenv("KIMIX_NATIVE_SEARCH", "0")
    assert [(w, search.porter_stem(w)) for w in words] == native


def test_hybrid_tokenize_native_vs_compat(monkeypatch):
    native = {}
    for text in CORPUS:
        for stem in (False, True):
            for split in (False, True):
                got = search.hybrid_tokenize(text, stem=stem, split_camel=split)
                compat = search._compat_hybrid_tokenize_norm(
                    search._hybrid_normalize(
                        search._camel_split(text) if split else text
                    ),
                    stem,
                )
                assert got == compat, (repr(text), stem, split)
                native[(text, stem, split)] = got
    monkeypatch.setenv("KIMIX_NATIVE_SEARCH", "0")
    for (text, stem, split), expected in native.items():
        assert search.hybrid_tokenize(
            text, stem=stem, split_camel=split
        ) == expected


def test_camel_split_matches_reference_positions():
    assert search._camel_split("XMLHttpRequest") == "XML Http Request"
    assert search._camel_split("get2HTTPResponse") == "get2 HTTP Response"
    assert search._camel_split("ABCdef") == "AB Cdef"
    assert search._camel_split("aB") == "a B"
    assert search._camel_split("ab") == "ab"
    assert search._camel_split("") == ""


def test_direct_kernel_contracts():
    assert RP_SEARCH.hybrid_tokenize(b"", True) == []
    assert RP_SEARCH.hybrid_tokenize(b"get user profile", True) == [
        b"get", b"user", b"profil"]
    assert RP_SEARCH.porter_stem(b"Caresses") == b"caress"
    # A literal NUL before 'y' is a non-empty previous consonant.
    assert RP_SEARCH.porter_stem(b"b\x00yy") == b"b\x00yi"
    assert search._compat_porter_stem("b\x00yy") == "b\x00yi"
    with pytest.raises(TypeError):
        RP_SEARCH.hybrid_tokenize("not bytes", True)
    with pytest.raises(TypeError):
        RP_SEARCH.porter_stem("not bytes")
