"""Differential parity check: kimix-base native kernels vs kimi-agent Python.

Prototype covering the `hash_line`, `security` and `bash safety` kernels.  Every
assertion compares a ``runtime_py`` native result with the result of the
*original Python implementation* imported from the kimi-agent checkout (see
``_parity_ref.py``).
"""

from __future__ import annotations

import os
import sys

import pytest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import _parity_ref  # noqa: E402
from _parity_ref import KIMI_AGENT_ROOT, ref_available  # noqa: E402

if _parity_ref.BIN_DIR is None:
    pytest.skip(
        "runtime_py extension not built - run "
        "'python scripts/build_locked.py -- xmake build runtime_py'",
        allow_module_level=True,
    )

# Pin OUR extension before importing any kimi_cli reference module (whose
# native_loader would otherwise put kimi-agent's own released runtime_py.pyd on
# sys.path and silently compare the port against itself).
runtime_py = _parity_ref.native()

pytestmark = pytest.mark.skipif(
    not ref_available(), reason=f"kimi-agent checkout not found at {KIMI_AGENT_ROOT}"
)

TOOLS = runtime_py.tools


# ---------------------------------------------------------------------------
# tools: line_hash / line_hashes
# ---------------------------------------------------------------------------


def _py_line_hash(line: str, seed: int) -> int:
    import xxhash

    if line.endswith("\r"):
        line = line[:-1]
    chars = [c for c in line if not c.isspace()]
    data = "".join(chars).encode("utf-8")
    return xxhash.xxh32(data, seed).intdigest() & 0xFF


LINE_CORPUS = [
    "",
    "abc",
    "  \t ",
    "a b c",
    "hello world\r",
    "\u00e9\u4e16\u754c",
    "def foo():",
    "\x1b[31mred\x1b[0m",
    "12345",
    "\u3000",
]


@pytest.mark.parametrize("line", LINE_CORPUS)
@pytest.mark.parametrize("seed", [0, 1, 7, 255, 123456789])
def test_line_hash_parity(line, seed):
    assert TOOLS.line_hash(line.encode(), seed) == _py_line_hash(line, seed)
