"""Kernel tests for Block C (browser compact snapshot renderer).

Native ``kimix_native.tools.render_compact_snapshot`` results are compared
with the ``_compat`` mirror (and KIMIX_NATIVE_TOOLS=0); the direct
``runtime_py.tools`` keyword-only API contract is covered as well.
"""

from __future__ import annotations

import pytest

import kimix_native
from kimix_native import tools

import runtime_py

RP_TOOLS = runtime_py.tools

FIXTURE = [
    {"element": 1, "tag": "input", "role": "checkbox",
     "label": "Select user37", "value": None, "checked": True},
    {"element": 2, "tag": "a", "role": "link", "label": "user37",
     "href": "/users/37"},
    {"element": 3, "tag": "input", "role": "email", "label": "Email",
     "value": "a@b.com", "required": True},
    {"element": 4, "tag": "button", "role": "button",
     "label": "More options", "expanded": False},
    {"element": 5, "tag": "button", "role": "button", "label": "Submit",
     "disabled": True},
]

KW = {
    "url": "https://example.com/users",
    "title": "Users",
    "tab": 1,
    "tab_count": 2,
    "element_total": 138,
    "snapshot_id": "snap123",
}


def _assert_native_compat(elements, **extra):
    kwargs = dict(KW)
    kwargs.update(extra)
    native = tools.render_compact_snapshot(elements=elements, **kwargs)
    compat = tools._compat_render_compact_snapshot(elements=elements, **kwargs)
    assert native == compat
    assert RP_TOOLS.render_compact_snapshot(elements=elements, **kwargs) == native
    return native


def test_browser_snapshot_native_vs_compat(monkeypatch):
    out = _assert_native_compat(FIXTURE)
    assert 'e1 checkbox "Select user37" [checked]' in out
    assert 'e2 link "user37" [href=/users/37]' in out
    assert 'e3 textbox "Email" [value="a@b.com", required]' in out
    assert 'e4 button "More options" [expanded=false]' in out
    assert 'e5 button "Submit" [disabled]' in out
    assert "showing 5/138, 133 omitted; snapshot_id=snap123" in out

    _assert_native_compat([], element_total=10)
    _assert_native_compat([], console=["a", "b"], network_failures=[{"x": 1}])
    _assert_native_compat(
        [{"element": 1, "tag": "p", "role": "text", "label": " a\nb "}],
    )
    _assert_native_compat(
        [{"element": 1, "tag": "p", "role": "text", "label": "中" * 121}],
    )
    _assert_native_compat(
        [{"element": 1, "tag": "input", "role": "text", "label": "V",
          "value": "v" * 81, "selected": True, "expanded": True}],
    )

    native = tools.render_compact_snapshot(elements=FIXTURE, **KW)
    monkeypatch.setenv("KIMIX_NATIVE_TOOLS", "0")
    assert tools.render_compact_snapshot(elements=FIXTURE, **KW) == native
    assert tools._compat_render_compact_snapshot(elements=FIXTURE, **KW) == native


def test_browser_snapshot_dict_subclass_methods():
    class GetDict(dict):
        def get(self, key, default=None):
            if key == "label":
                return "OVERRIDDEN"
            return super().get(key, default)

    class ContainsDict(dict):
        def __contains__(self, key):
            if key == "expanded":
                return False
            return super().__contains__(key)

    class GetItemDict(dict):
        def __getitem__(self, key):
            if key == "expanded":
                return False
            return super().__getitem__(key)

    elements = [
        GetDict(element=1, tag="p", role="text", label="orig"),
        ContainsDict(element=2, tag="button", role="button", expanded=True),
        GetItemDict(element=3, tag="button", role="button", expanded=True),
    ]
    out = _assert_native_compat(elements)
    assert 'e1 text "OVERRIDDEN"' in out
    assert "e2 button" in out and "expanded" not in out.split("\n")[2]
    assert "e3 button [expanded=false]" in out


def test_browser_snapshot_errors_and_keyword_only():
    kwargs = dict(KW)
    with pytest.raises(ValueError):
        tools.render_compact_snapshot(elements=[{"element": "abc"}], **kwargs)
    with pytest.raises(TypeError):
        tools.render_compact_snapshot(elements=[{"element": None}], **kwargs)
    with pytest.raises(TypeError):
        tools.render_compact_snapshot(elements=[], console=5, **kwargs)
    with pytest.raises(TypeError):
        tools.render_compact_snapshot(elements=5, **kwargs)
    with pytest.raises(TypeError):
        RP_TOOLS.render_compact_snapshot(FIXTURE, "u", "t", 1, 1, 5, "s")
