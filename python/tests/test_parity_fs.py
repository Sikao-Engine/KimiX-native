"""Differential parity: kimix_native.fs vs kimi-agent reference helpers.

Compares the native runtime_py.fs binding AND the shim's pure-Python fallback
against the original kimi-agent implementations:

* ``kimi_cli.utils.io.atomic_write_bytes / atomic_write_text``
* ``kaos.local._atomic_write_bytes_sync / LocalKaos.writetext(mode="w")``
* ``kimi_cli.tools.concurrency.canonical_file_key / file_lock_keys``

The reference modules are loaded from the kimi-agent checkout (KIMI_AGENT_ROOT,
default C:/dev/kimi-agent).  When the checkout is unavailable the module skips
(the conftest does not even collect parity_* modules in that case).
"""

from __future__ import annotations

import asyncio
import contextlib
import importlib.util
import os
import stat
import sys
import types
from pathlib import Path

import pytest

from kimix_native import fs as F
from _parity_ref import KIMI_AGENT_ROOT, KIMI_CLI_SRC, KIMIX_SRC, native as parity_native

REPO_ROOT = Path(__file__).resolve().parents[2]

_REF_IO = KIMI_CLI_SRC / "kimi_cli" / "utils" / "io.py"
if not _REF_IO.is_file():  # pragma: no cover - conftest ignores parity modules
    pytest.skip("kimi-agent reference checkout unavailable", allow_module_level=True)

for _p in (str(KIMIX_SRC), str(KIMI_CLI_SRC)):
    if os.path.isdir(_p) and _p not in sys.path:
        sys.path.insert(0, _p)


def _load_module(path: Path, name: str, stubs: dict[str, types.ModuleType] | None = None):
    saved: dict[str, object] = {}
    for key, mod in (stubs or {}).items():
        saved[key] = sys.modules.get(key)
        sys.modules[key] = mod
    try:
        spec = importlib.util.spec_from_file_location(name, path)
        assert spec is not None and spec.loader is not None
        mod = importlib.util.module_from_spec(spec)
        sys.modules[name] = mod
        spec.loader.exec_module(mod)
        return mod
    finally:
        for key, old in saved.items():
            if old is None:
                sys.modules.pop(key, None)
            else:
                sys.modules[key] = old


@pytest.fixture(scope="module")
def ref_mods():
    # Load the reference files directly by path: importing the kimi_cli.tools
    # package pulls streamingjson, which this interpreter does not need for the
    # pure helper functions under test.
    io_mod = _load_module(_REF_IO, "_ref_kimi_cli_utils_io")
    conc_mod = _load_module(
        KIMI_CLI_SRC / "kimi_cli" / "tools" / "concurrency.py",
        "_ref_kimi_cli_tools_concurrency",
    )
    # kaos.local imports aiofiles at module level; only the sync write leaf and
    # writetext(mode="w") are compared, neither of which uses aiofiles.
    stubs: dict[str, types.ModuleType] = {}
    try:
        import aiofiles  # noqa: F401
        import aiofiles.os  # noqa: F401
    except Exception:
        aio = types.ModuleType("aiofiles")
        aio_os = types.ModuleType("aiofiles.os")
        aio.os = aio_os  # type: ignore[attr-defined]
        stubs = {"aiofiles": aio, "aiofiles.os": aio_os}
    local_mod = _load_module(
        KIMI_CLI_SRC / "kaos" / "local.py", "_ref_kaos_local", stubs or None
    )
    return io_mod, conc_mod, local_mod


@contextlib.contextmanager
def pure_reference(mod):
    """Force a reference module off its native dispatch (test additions-safe)."""
    saved = []
    for attr in ("_native_use_native", "_use_native"):
        if hasattr(mod, attr):
            saved.append((attr, getattr(mod, attr)))
            setattr(mod, attr, lambda *_a, **_k: False)
    for attr in ("_NATIVE_FS", "_NATIVE"):
        if hasattr(mod, attr):
            saved.append((attr, getattr(mod, attr)))
            setattr(mod, attr, None)
    if hasattr(mod, "_fs_native_active"):
        saved.append(("_fs_native_active", mod._fs_native_active))
        setattr(mod, "_fs_native_active", lambda: False)
    if hasattr(mod, "_native_fs_active"):
        saved.append(("_native_fs_active", mod._native_fs_active))
        setattr(mod, "_native_fs_active", lambda: None)
    try:
        yield mod
    finally:
        for attr, val in saved:
            setattr(mod, attr, val)


def _entries(d: Path) -> list[str]:
    return sorted(p.name for p in d.iterdir())


def _no_tmp(d: Path) -> bool:
    return not [n for n in _entries(d) if n.endswith(".tmp")]


def _native_fs():
    return parity_native().fs


# ---------------------------------------------------------------------------
# canonical keys / lock keys
# ---------------------------------------------------------------------------


def test_parity_canonical_keys_and_lock_keys(tmp_path, monkeypatch, ref_mods):
    _io, conc_mod, _local = ref_mods
    nfs = _native_fs()

    target = tmp_path / "real.txt"
    target.write_text("x", encoding="utf-8")
    sub = tmp_path / "sub"
    sub.mkdir()
    utf = tmp_path / "caf\u00e9_\u6d4b\u8bd5.txt"
    utf.write_text("u", encoding="utf-8")
    link = tmp_path / "link.txt"
    have_link = False
    try:
        os.symlink(target, link)
        have_link = True
    except (OSError, NotImplementedError):
        pass
    real_dir = tmp_path / "realdir"
    real_dir.mkdir()
    link_dir = tmp_path / "linkdir"
    have_link_dir = False
    try:
        os.symlink(real_dir, link_dir, target_is_directory=True)
        have_link_dir = True
    except (OSError, NotImplementedError):
        pass

    monkeypatch.chdir(tmp_path)
    cases: list[tuple[str, str | None]] = [
        ("sub/x.txt", None),
        (str(sub / "x.txt"), None),
        ("a.txt", str(tmp_path)),
          (str(target), str(tmp_path)),
          ("a.txt", "sub"),
          ("", None),
          (".", None),
          (str(sub) + "/", None),
          (str(sub), None),
          (str(tmp_path / "missing-leaf") + os.sep, None),
          ("", str(tmp_path)),
          (".", str(tmp_path)),
          ("", "sub"),
          (".", "sub"),
          (str(utf), None),
        (str(tmp_path / "logical.txt"), None),
        (str(tmp_path / "physical.txt"), None),
    ]
    if os.name == "nt":
        cases.append((str(target).lower().replace("\\", "/"), None))
        cases.append((str(target).upper().replace("\\", "/"), None))
    if have_link:
        cases.append((str(link), None))
    if have_link_dir:
        cases.append((str(link_dir / "missing.txt"), None))

    with pure_reference(conc_mod):
        for path, base in cases:
            expected = conc_mod.canonical_file_key(path, base=base)
            assert nfs.canonical_key(path, base) == expected, (path, base)
            if base is None:
                assert F._compat_canonical_key(path) == expected, (path, base)
            else:
                assert F._compat_canonical_key(path, base) == expected, (path, base)

        paths = [str(target), None, str(utf), "a.txt", str(target)]
        base_kw = str(tmp_path)
        native_keys = nfs.file_lock_keys(paths, base_kw)
        compat_keys = F.file_lock_keys(paths, base=base_kw)
        expected_keys = conc_mod.file_lock_keys(*paths, base=base_kw)
        assert native_keys == expected_keys
        assert compat_keys == expected_keys
        assert list(native_keys) == sorted(set(native_keys))

        # VFS-style two-path input: logical + physical stay two keys unless
        # they canonicalize identically.
        logical = tmp_path / "vfs_logical.txt"
        physical = tmp_path / "vfs_physical.txt"
        two = conc_mod.file_lock_keys(str(logical), None, str(physical))
        assert len(two) == 2
        assert nfs.file_lock_keys([str(logical), None, str(physical)]) == two


# ---------------------------------------------------------------------------
# atomic write parity vs kimi_cli.utils.io
# ---------------------------------------------------------------------------


def _atomic_scenario(base: Path, write_bytes, write_text) -> dict:
    d = base / "scenario"
    d.mkdir(parents=True, exist_ok=True)
    p = d / "f.bin"
    log: dict = {}
    write_bytes(p, b"alpha", preserve_mode=True)
    log["create"] = p.read_bytes()
    log["create_entries"] = _entries(d)
    write_bytes(p, b"beta", preserve_mode=True)
    log["overwrite"] = p.read_bytes()
    write_bytes(p, b"\x00\xff", preserve_mode=True)
    log["binary"] = p.read_bytes()
    write_bytes(p, b"", preserve_mode=True)
    log["empty"] = p.read_bytes()
    log["entries_after"] = _entries(d)
    if os.name != "nt":
        os.chmod(p, 0o640)
        write_bytes(p, b"mode", preserve_mode=True)
        log["mode"] = stat.S_IMODE(p.stat().st_mode)
    p.write_bytes(b"old")
    before = _entries(d)
    try:
        write_text(p, "caf\u00e9", encoding="ascii")
        log["encode_error"] = "none"
    except Exception as exc:  # noqa: BLE001
        log["encode_error"] = type(exc).__name__
    log["encode_after"] = p.read_bytes()
    log["encode_entries_after"] = _entries(d)
    assert log["encode_entries_after"] == before

    try:
        write_bytes(d / "missing" / "x.bin", b"x", preserve_mode=True)
        log["missing_parent"] = "none"
    except Exception as exc:  # noqa: BLE001
        log["missing_parent"] = type(exc).__name__
    log["missing_parent_exists"] = (d / "missing").exists()

    adir = d / "adir"
    adir.mkdir()
    try:
        write_bytes(adir, b"x", preserve_mode=True)
        log["dir_target"] = "none"
    except Exception as exc:  # noqa: BLE001
        log["dir_target"] = type(exc).__name__
    log["tmp_free"] = _no_tmp(d)
    return log


def test_parity_atomic_write_vs_io(tmp_path, monkeypatch, ref_mods):
    io_mod, _conc, _local = ref_mods
    nfs = _native_fs()

    monkeypatch.delenv("KIMIX_NATIVE_FS", raising=False)
    assert F.native_active()
    native_log = _atomic_scenario(
        tmp_path / "native",
        lambda p, d, preserve_mode=True: nfs.atomic_write_bytes(
            str(p), d, preserve_mode
        ),
        lambda p, t, encoding="utf-8", errors="strict", preserve_mode=True: nfs.atomic_write_text(
            str(p), t, encoding, errors, preserve_mode
        ),
    )
    fallback_log = _atomic_scenario(
        tmp_path / "fallback_input",
        lambda p, d, preserve_mode=True: _fallback_write_bytes(p, d, preserve_mode),
        lambda p, t, encoding="utf-8", errors="strict", preserve_mode=True: _fallback_write_text(
            p, t, encoding, errors, preserve_mode
        ),
    )
    with pure_reference(io_mod):
        ref_log = _atomic_scenario(
            tmp_path / "ref", io_mod.atomic_write_bytes, io_mod.atomic_write_text
        )
    assert native_log == ref_log
    assert fallback_log == ref_log


def _fallback_write_bytes(p, d, preserve_mode=True):
    old = os.environ.get("KIMIX_NATIVE_FS")
    os.environ["KIMIX_NATIVE_FS"] = "0"
    try:
        return F.atomic_write_bytes(p, d, preserve_mode)
    finally:
        if old is None:
            os.environ.pop("KIMIX_NATIVE_FS", None)
        else:
            os.environ["KIMIX_NATIVE_FS"] = old


def _fallback_write_text(p, t, encoding="utf-8", errors="strict", preserve_mode=True):
    old = os.environ.get("KIMIX_NATIVE_FS")
    os.environ["KIMIX_NATIVE_FS"] = "0"
    try:
        return F.atomic_write_text(p, t, encoding, errors, preserve_mode)
    finally:
        if old is None:
            os.environ.pop("KIMIX_NATIVE_FS", None)
        else:
            os.environ["KIMIX_NATIVE_FS"] = old


# ---------------------------------------------------------------------------
# parity vs kaos.local write leaf
# ---------------------------------------------------------------------------


def test_parity_kaos_local_write(tmp_path, monkeypatch, ref_mods):
    _io, _conc, local_mod = ref_mods
    nfs = _native_fs()

    def run_with(write_fn, text_fn, base: Path) -> dict:
        d = base / "local"
        d.mkdir(parents=True, exist_ok=True)
        p = d / "f.txt"
        log: dict = {}
        log["ret_bytes"] = write_fn(p, b"hello")
        log["bytes"] = p.read_bytes()
        log["entries"] = _entries(d)
        if os.name != "nt":
            os.chmod(p, 0o640)
            log["ret_overwrite"] = write_fn(p, b"world!")
            log["mode"] = stat.S_IMODE(p.stat().st_mode)
        log["overwrite"] = p.read_bytes()
        log["ret_text"] = text_fn(d / "t.txt", "h\u00e9llo")
        log["text_bytes"] = (d / "t.txt").read_bytes()
        log["tmp_free"] = _no_tmp(d)
        return log

    def ref_write(p: Path, data: bytes) -> int:
        return local_mod._atomic_write_bytes_sync(Path(p), data)

    def ref_text(p: Path, text: str) -> int:
        kaos = local_mod.LocalKaos()
        return asyncio.run(kaos.writetext(str(p), text, encoding="utf-8"))

    def native_write(p: Path, data: bytes) -> int:
        return nfs.atomic_write_bytes(str(p), data, True)

    def native_text(p: Path, text: str) -> int:
        return nfs.atomic_write_text(str(p), text, "utf-8", "strict", True)

    def fallback_write(p: Path, data: bytes) -> int:
        return _fallback_write_bytes(p, data, True)

    def fallback_text(p: Path, text: str) -> int:
        return _fallback_write_text(p, text, "utf-8", "strict", True)

    with pure_reference(local_mod):
        ref_log = run_with(ref_write, ref_text, tmp_path / "ref")
    native_log = run_with(native_write, native_text, tmp_path / "native")
    fallback_log = run_with(fallback_write, fallback_text, tmp_path / "fallback")
    assert native_log == ref_log
    assert fallback_log == ref_log


# ---------------------------------------------------------------------------
# append semantics vs the write.py old+new rewrite pattern
# ---------------------------------------------------------------------------


def test_parity_append_matches_old_plus_new_rewrite(tmp_path, monkeypatch, ref_mods):
    io_mod, _conc, _local = ref_mods

    def run_ref(base: Path) -> dict:
        d = base / "append_ref"
        d.mkdir(parents=True, exist_ok=True)
        log: dict = {}
        p = d / "a.txt"
        # write.py append pattern: read old, rewrite old + new.
        old = p.read_text(encoding="utf-8") if p.exists() else ""
        new_text = old + "chunk1"
        with pure_reference(io_mod):
            io_mod.atomic_write_text(p, new_text)
        old = p.read_text(encoding="utf-8")
        with pure_reference(io_mod):
            io_mod.atomic_write_text(p, old + "chunk2")
        log["text"] = p.read_text(encoding="utf-8")
        q = d / "b.bin"
        oldb = q.read_bytes() if q.exists() else b""
        with pure_reference(io_mod):
            io_mod.atomic_write_bytes(q, oldb + b"\x00\x01")
        log["bytes"] = q.read_bytes()
        log["entries"] = _entries(d)
        return log

    def run_shim(base: Path, native: bool) -> dict:
        d = base / ("append_native" if native else "append_fallback")
        d.mkdir(parents=True, exist_ok=True)
        log: dict = {}
        p = d / "a.txt"
        q = d / "b.bin"
        old_extra = os.environ.get("KIMIX_NATIVE_FS")
        if not native:
            os.environ["KIMIX_NATIVE_FS"] = "0"
        else:
            os.environ.pop("KIMIX_NATIVE_FS", None)
        try:
            log["ret1"] = F.atomic_append_text(p, "chunk1")
            log["ret2"] = F.atomic_append_text(p, "chunk2")
            log["text"] = p.read_text(encoding="utf-8")
            log["bret1"] = F.atomic_append_bytes(q, b"\x00\x01")
            log["bytes"] = q.read_bytes()
            log["entries"] = _entries(d)
            assert not [n for n in log["entries"] if n.endswith(".tmp")]
        finally:
            if old_extra is None:
                os.environ.pop("KIMIX_NATIVE_FS", None)
            else:
                os.environ["KIMIX_NATIVE_FS"] = old_extra
        return log

    expected = run_ref(tmp_path)
    native_log = run_shim(tmp_path, True)
    fallback_log = run_shim(tmp_path, False)
    for log in (native_log, fallback_log):
        assert log["text"] == expected["text"] == "chunk1chunk2"
        assert log["bytes"] == expected["bytes"] == b"\x00\x01"
        assert log["ret1"] == 6 and log["ret2"] == 6
        assert log["bret1"] == 2
        assert log["entries"] == expected["entries"]


# ---------------------------------------------------------------------------
# mirror check
# ---------------------------------------------------------------------------


def test_shim_mirror_byte_identical():
    src = REPO_ROOT / "python" / "kimix_native" / "fs.py"
    mirror = KIMI_AGENT_ROOT / "bin" / "kimix_native" / "fs.py"
    if not mirror.is_file():
        pytest.skip("kimi-agent bin/kimix_native/fs.py mirror not present")
    assert src.read_bytes() == mirror.read_bytes()
    init_src = REPO_ROOT / "python" / "kimix_native" / "__init__.py"
    init_mirror = KIMI_AGENT_ROOT / "bin" / "kimix_native" / "__init__.py"
    if init_mirror.is_file():
        assert init_src.read_bytes() == init_mirror.read_bytes()
