"""Differential parity: Block C browser compact snapshot renderer.

Compares the native kernel (``runtime_py.tools.render_compact_snapshot`` +
``kimix_native.tools.render_compact_snapshot``) against the original Python
implementation in the kimi-agent checkout
(``kimi_cli.tools.browser_use.backend.render_compact_snapshot``).
"""

from __future__ import annotations

import itertools
import os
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

TOOLS = runtime_py.tools

import kimix_native  # noqa: E402
from kimix_native import tools as shim_tools  # noqa: E402

assert shim_tools._native is runtime_py


def _app_fixture() -> list[dict]:
    elements = [
        {
            "element": 1,
            "tag": "input",
            "role": "checkbox",
            "label": "Select user37",
            "value": None,
            "name": "sel_37",
            "input_type": "checkbox",
            "checked": True,
            "bounds": [12, 48, 18, 18],
        },
        {
            "element": 2,
            "tag": "a",
            "role": "link",
            "label": "user37",
            "value": None,
            "name": None,
            "input_type": None,
            "checked": None,
            "href": "/users/37",
            "bounds": [40, 48, 120, 20],
        },
        {
            "element": 3,
            "tag": "input",
            "role": "email",
            "label": "Email",
            "value": "a@b.com",
            "name": "email",
            "input_type": "email",
            "checked": None,
            "required": True,
            "bounds": [40, 80, 220, 32],
        },
        {
            "element": 4,
            "tag": "button",
            "role": "button",
            "label": "More options",
            "value": None,
            "name": None,
            "input_type": None,
            "checked": None,
            "expanded": False,
            "bounds": [280, 80, 100, 32],
        },
        {
            "element": 5,
            "tag": "button",
            "role": "button",
            "label": "Submit",
            "value": None,
            "name": None,
            "input_type": None,
            "checked": None,
            "disabled": True,
            "bounds": [40, 130, 90, 32],
        },
    ] * 10
    for i, el in enumerate(elements, start=1):
        elements[i - 1] = {**el, "element": i}
    return elements


def _base_kwargs(elements=None) -> dict:
    return {
        "url": "https://example.com/users",
        "title": "Users",
        "tab": 1,
        "tab_count": 2,
        "element_total": 138 if elements is None else len(elements),
        "snapshot_id": "snap123",
    }


def _assert_parity(elements, **extra):
    backend = ref("kimi_cli.tools.browser_use.backend")
    kwargs = _base_kwargs(elements)
    kwargs.update(extra)
    with pure_python(backend):
        expected = backend.render_compact_snapshot(elements=elements, **kwargs)
    assert shim_tools.render_compact_snapshot(elements=elements, **kwargs) == expected
    assert TOOLS.render_compact_snapshot(elements=elements, **kwargs) == expected


def test_parity_fixture_and_empty():
    _assert_parity(_app_fixture())
    _assert_parity(_app_fixture()[:5], element_total=138)
    _assert_parity([], element_total=10)
    _assert_parity([], element_total=0)
    _assert_parity([], element_total=0, console=[], network_failures=[])
    _assert_parity([], console=[{"text": "a"}, {"text": "b"}],
                   network_failures=[{"url": "x", "status": 500}])
    _assert_parity([], console={"a": 1, "b": 2})
    _assert_parity([], console="abc")
    _assert_parity([], tab=2, tab_count=5, title="", url="", snapshot_id="")


def test_parity_role_and_tag_matrix():
    elements = []
    idx = 0
    for tag, role in itertools.product(
        ("a", "textarea", "input", "select", "button", "div", "span", "", None),
        ("a", "link", "text", "email", "search", "url", "tel", "password",
         "number", "checkbox", "radio", "switch", "button", "submit",
         "combobox", "", None),
    ):
        idx += 1
        item = {"element": idx, "label": f"{tag}-{role}"}
        if tag is not None:
            item["tag"] = tag
        if role is not None:
            item["role"] = role
        elements.append(item)
    _assert_parity(elements)


def test_parity_labels_values_and_flags():
    labels = [
        "", "   ", "\n", " a\nb ", "中文\u3000测试", "\u00a0x\u200b",
        "x" * 120, "x" * 121, "中" * 120, "中" * 121, "\ud800bad",
        "  \u3000\t\nx\r\n ", "😀" * 121,
    ]
    elements = []
    for i, label in enumerate(labels, 1):
        elements.append({"element": i, "tag": "p", "role": "text",
                         "label": label})
    for i, val in enumerate(
        ["", "v" * 80, "v" * 81, "中" * 81, "a\nb", '"quoted"', "😀" * 81,
         "\ud800", None, 123, ["a"]], start=100
    ):
        elements.append({"element": i, "tag": "input", "role": "text",
                         "label": "V", "value": val})
    for checked in (True, False, None, 1, 0, "yes", ""):
        for role in ("checkbox", "radio", "switch", "textbox"):
            elements.append({"element": len(elements) + 1, "tag": "input",
                             "role": role, "checked": checked})
    for expanded in (True, False, None, 0, 1, "yes", "", []):
        elements.append({"element": len(elements) + 1, "tag": "button",
                         "role": "button", "expanded": expanded})
    for key in ("selected", "required", "readonly", "disabled"):
        for value in (True, False, None, 1, 0, "yes"):
            elements.append({"element": len(elements) + 1, "tag": "div",
                             "role": "generic", key: value})
    for href in ("", "x", "/users/1?q=1", 123, None, ["a"], "中文"):
        elements.append({"element": len(elements) + 1, "tag": "a",
                         "role": "link", "href": href})
    for element in (0, "12", 3.9, -5):
        elements.append({"element": element, "tag": "p", "role": "text",
                         "label": "e"})
    _assert_parity(elements)
    # Error cases (same exception type on both paths).
    backend = ref("kimi_cli.tools.browser_use.backend")
    kwargs = _base_kwargs([])
    for bad in (
        [{"element": "abc"}],
        [{"element": None}],
        [1],
    ):
        with pure_python(backend):
            with pytest.raises(Exception) as ref_exc:
                backend.render_compact_snapshot(elements=bad, **kwargs)
        with pytest.raises(type(ref_exc.value)):
            shim_tools.render_compact_snapshot(elements=bad, **kwargs)
        with pytest.raises(type(ref_exc.value)):
            TOOLS.render_compact_snapshot(elements=bad, **kwargs)
    # console truthy without len -> TypeError.
    with pure_python(backend):
        with pytest.raises(TypeError):
            backend.render_compact_snapshot(elements=[], console=5, **kwargs)
    with pytest.raises(TypeError):
        shim_tools.render_compact_snapshot(elements=[], console=5, **kwargs)


def test_parity_dict_subclass_get_and_contains():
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
    _assert_parity(elements)


def test_parity_native_vs_compat_toggle(monkeypatch):
    elements = _app_fixture() + [
        {"element": 99, "tag": "input", "role": "text",
         "label": "  a\nb  ", "value": "v" * 81, "required": True,
         "expanded": True, "selected": True, "readonly": True, "disabled": True},
    ]
    kwargs = _base_kwargs(elements)
    kwargs.update({"console": ["a"], "network_failures": [{"x": 1}]})
    native = shim_tools.render_compact_snapshot(elements=elements, **kwargs)

    monkeypatch.setenv("KIMIX_NATIVE_TOOLS", "0")
    assert shim_tools.use_native("TOOLS") is False
    compat = shim_tools.render_compact_snapshot(elements=elements, **kwargs)
    assert compat == native
    assert shim_tools._compat_render_compact_snapshot(
        elements=elements, **kwargs
    ) == native


def test_render_compact_snapshot_keyword_only():
    with pytest.raises(TypeError):
        TOOLS.render_compact_snapshot([], "u", "t", 1, 1, 0, "s")
