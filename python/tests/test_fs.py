"""Tests for the kimix_native.fs shim (runtime_py.fs binding + fallback).

Covers the Phase 2 contract:
- native surface (runtime_py.fs exports exactly the 8 functions) and the
  effective gate (KIMIX_NATIVE_FS=0 / KIMIX_NATIVE=0 / stale extension without
  runtime_py.fs -> pure-Python fallback)
- atomic write bytes/text: create/overwrite/empty/binary, return values, no
  *.tmp leftovers, mode preservation (POSIX), missing parent, target-is-dir,
  encoding failure before touching the target
- append: missing creates, existing concatenates, mode preserved, encoding
  failure untouched
- read: missing/empty/binary/decode error
- error attributes (exc.filename, errno/winerror) and exception classes
- canonical key differential: native vs fallback vs kimi-agent reference
- fallback replace-retry semantics (injected sharing violations)
- mode matrix subprocess (KIMIX_NATIVE=1, auto, 0, KIMIX_NATIVE_FS=0)
"""

from __future__ import annotations

import errno
import json
import os
import stat
import subprocess
import sys
from pathlib import Path

import pytest

import kimix_native
from kimix_native import fs as F

REPO_ROOT = Path(__file__).resolve().parents[2]


def _native_fs():
    import runtime_py

    return getattr(runtime_py, "fs", None)


def _entries(directory: Path) -> list[str]:
    return sorted(p.name for p in directory.iterdir())


def _no_tmp(directory: Path) -> bool:
    return not [name for name in _entries(directory) if name.endswith(".tmp")]


@pytest.fixture(params=["native", "fallback"])
def fs_mode(request, monkeypatch):
    if request.param == "native":
        monkeypatch.delenv("KIMIX_NATIVE_FS", raising=False)
        assert F.native_active(), "fresh runtime_py.fs must be active in native mode"
    else:
        monkeypatch.setenv("KIMIX_NATIVE_FS", "0")
        assert not F.native_active()
    return request.param


# ---------------------------------------------------------------------------
# surface + gate
# ---------------------------------------------------------------------------


def test_native_surface_and_toggle(monkeypatch):
    nfs = _native_fs()
    assert nfs is not None
    expected = [
        "atomic_append_bytes",
        "atomic_append_text",
        "atomic_write_bytes",
        "atomic_write_text",
        "canonical_key",
        "file_lock_keys",
        "read_bytes",
        "read_text",
    ]
    assert sorted(n for n in dir(nfs) if not n.startswith("_")) == expected
    for name in expected:
        assert callable(getattr(nfs, name))

    monkeypatch.delenv("KIMIX_NATIVE_FS", raising=False)
    assert F.native_active()
    for value in ("0", "false", "no", ""):
        monkeypatch.setenv("KIMIX_NATIVE_FS", value)
        assert not F.native_active()
    monkeypatch.delenv("KIMIX_NATIVE_FS", raising=False)
    assert F.native_active()


def test_stale_extension_without_fs_falls_back(tmp_path):
    """A version-matching extension lacking runtime_py.fs behaves like FS=0."""
    fake_dir = tmp_path / "fake_bin"
    fake_dir.mkdir()
    marker = str(REPO_ROOT / "version.txt")
    (fake_dir / "runtime_py.py").write_text(
        "from pathlib import Path\n"
        "def version():\n"
        f"    return 'kimix-runtime ' + Path({marker!r}).read_text().strip()\n"
        "def use_native(kernel):\n"
        "    return True\n",
        encoding="utf-8",
    )
    out_file = tmp_path / "out.txt"
    script = tmp_path / "probe.py"
    script.write_text(
        "import sys\n"
        f"sys.path.insert(0, {str(fake_dir)!r})\n"
        f"sys.path.insert(1, {str(REPO_ROOT / 'python')!r})\n"
        "from kimix_native import fs as F\n"
        "import runtime_py\n"
        "print('has_fs', hasattr(runtime_py, 'fs'))\n"
        "print('version', runtime_py.version())\n"
        "print('active', F.native_active())\n"
        f"print('written', F.atomic_write_text({str(out_file)!r}, 'hello'))\n"
        f"print('read', F.read_text({str(out_file)!r}))\n",
        encoding="utf-8",
    )
    env = os.environ.copy()
    env.pop("KIMIX_NATIVE_FS", None)
    env["KIMIX_NATIVE"] = "auto"
    proc = subprocess.run(
        [sys.executable, str(script)],
        capture_output=True,
        text=True,
        env=env,
        cwd=str(tmp_path),
    )
    assert proc.returncode == 0, proc.stderr
    assert "has_fs False" in proc.stdout
    assert "active False" in proc.stdout
    assert "written 5" in proc.stdout
    assert "read hello" in proc.stdout
    assert out_file.read_text(encoding="utf-8") == "hello"
    assert _entries(tmp_path) == ["fake_bin", "out.txt", "probe.py"]


# ---------------------------------------------------------------------------
# atomic write
# ---------------------------------------------------------------------------


def test_atomic_write_bytes_create_overwrite_binary(tmp_path, fs_mode):
    d = tmp_path / "w"
    d.mkdir()
    p = d / "f.bin"
    assert F.atomic_write_bytes(p, b"hello") == 5
    assert p.read_bytes() == b"hello"
    assert F.atomic_write_bytes(str(p), b"world") == 5
    assert p.read_bytes() == b"world"
    binary = b"\x00\x01\xff\x00"
    assert F.atomic_write_bytes(p, binary) == 4
    assert p.read_bytes() == binary
    assert F.atomic_write_bytes(p, b"") == 0
    assert p.read_bytes() == b""
    assert _entries(d) == ["f.bin"]


def test_atomic_write_text_roundtrip(tmp_path, fs_mode):
    p = tmp_path / "t.txt"
    assert F.atomic_write_text(p, "h\u00e9llo") == 5
    assert p.read_bytes() == "h\u00e9llo".encode("utf-8")
    assert F.atomic_write_text(p, "abc", encoding="utf-16") == 3
    assert p.read_bytes() == "abc".encode("utf-16")
    assert F.read_text(p, encoding="utf-16") == "abc"
    assert _entries(tmp_path) == ["t.txt"]


def test_preserve_mode(tmp_path, fs_mode):
    p = tmp_path / "m.txt"
    p.write_bytes(b"old")
    if os.name != "nt":
        os.chmod(p, 0o640)
    assert F.atomic_write_bytes(p, b"new", preserve_mode=True) == 3
    assert p.read_bytes() == b"new"
    if os.name != "nt":
        assert stat.S_IMODE(p.stat().st_mode) == 0o640
        assert F.atomic_write_bytes(p, b"new2", preserve_mode=False) == 4
        assert stat.S_IMODE(p.stat().st_mode) == 0o600
        assert _no_tmp(tmp_path)


def test_encoding_failure_leaves_target_untouched(tmp_path, fs_mode):
    p = tmp_path / "enc.txt"
    p.write_bytes(b"old-bytes")
    before = _entries(tmp_path)
    with pytest.raises(UnicodeEncodeError):
        F.atomic_write_text(p, "caf\u00e9", encoding="ascii")
    assert p.read_bytes() == b"old-bytes"
    assert _entries(tmp_path) == before


def test_missing_parent_and_directory_target(tmp_path, fs_mode):
    no_parent = tmp_path / "nope" / "x.txt"
    with pytest.raises(FileNotFoundError) as ei:
        F.atomic_write_bytes(no_parent, b"data")
    assert ei.value.errno == errno.ENOENT
    if fs_mode == "native":
        assert ei.value.filename == str(no_parent)
    assert not (tmp_path / "nope").exists()
    assert _entries(tmp_path) == []

    d = tmp_path / "adir"
    d.mkdir()
    with pytest.raises(OSError) as ei2:
        F.atomic_write_bytes(d, b"data")
    assert isinstance(ei2.value, OSError)
    assert _entries(tmp_path) == ["adir"]


# ---------------------------------------------------------------------------
# append
# ---------------------------------------------------------------------------


def test_append_bytes_and_text(tmp_path, fs_mode):
    p = tmp_path / "a.txt"
    assert F.atomic_append_bytes(p, b"abc") == 3
    assert p.read_bytes() == b"abc"
    assert F.atomic_append_bytes(p, b"def") == 3
    assert p.read_bytes() == b"abcdef"
    assert F.atomic_append_text(p, "+\u00e9") == 2
    assert p.read_bytes() == b"abcdef+\xc3\xa9"
    assert _entries(tmp_path) == ["a.txt"]

    with pytest.raises(UnicodeEncodeError):
        F.atomic_append_text(p, "\u00e9", encoding="ascii")
    assert p.read_bytes() == b"abcdef+\xc3\xa9"
    assert _entries(tmp_path) == ["a.txt"]

    with pytest.raises(FileNotFoundError):
        F.atomic_append_bytes(tmp_path / "nodir" / "x.txt", b"x")
    assert _entries(tmp_path) == ["a.txt"]

    if os.name != "nt":
        os.chmod(p, 0o640)
        F.atomic_append_bytes(p, b"!")
        assert stat.S_IMODE(p.stat().st_mode) == 0o640


# ---------------------------------------------------------------------------
# read
# ---------------------------------------------------------------------------


def test_read_bytes_text(tmp_path, fs_mode):
    p = tmp_path / "r.bin"
    p.write_bytes(b"\x00\xff")
    assert F.read_bytes(p) == b"\x00\xff"
    p.write_bytes(b"")
    assert F.read_bytes(p) == b""
    p.write_bytes(b"\xff\xfe")
    with pytest.raises(UnicodeDecodeError):
        F.read_text(p, encoding="utf-8")
    p.write_bytes("h\u00e9llo".encode("utf-8"))
    assert F.read_text(p) == "h\u00e9llo"
    p.write_bytes(b"h\xe9llo")
    assert F.read_text(p, encoding="latin-1") == "h\u00e9llo"


def test_read_error_attributes(tmp_path, fs_mode):
    missing = tmp_path / "missing.txt"
    with pytest.raises(FileNotFoundError) as ei:
        F.read_bytes(missing)
    assert ei.value.filename == str(missing)
    assert ei.value.errno == errno.ENOENT
    if os.name == "nt" and fs_mode == "native":
        assert getattr(ei.value, "winerror", None) in (2, 3)

    d = tmp_path / "dir"
    d.mkdir()
    with pytest.raises(OSError) as ei2:
        F.read_bytes(d)
    assert type(ei2.value).__name__ in ("IsADirectoryError", "PermissionError")
    assert ei2.value.filename == str(d)


# ---------------------------------------------------------------------------
# argument validation
# ---------------------------------------------------------------------------


def test_binding_argument_validation(tmp_path):
    nfs = _native_fs()
    with pytest.raises(TypeError, match="path must be str"):
        nfs.canonical_key(1)
    with pytest.raises(TypeError, match="base must be str"):
        nfs.canonical_key("a", 2)
    with pytest.raises(TypeError, match="paths must be a sequence of str or None"):
        nfs.file_lock_keys("abc")
    with pytest.raises(TypeError, match="paths must be a sequence of str or None"):
        nfs.file_lock_keys([1])
    with pytest.raises(TypeError, match="data must be bytes"):
        nfs.atomic_write_bytes("p", "str")
    with pytest.raises(TypeError, match="text must be str"):
        nfs.atomic_write_text("p", b"bytes")
    with pytest.raises(TypeError, match="encoding must be str"):
        nfs.read_text("p", 3)
    with pytest.raises(TypeError, match="errors must be str"):
        nfs.read_text("p", "utf-8", 3)


def test_shim_argument_validation(tmp_path):
    p = tmp_path / "v.txt"
    with pytest.raises(TypeError, match="data must be bytes"):
        F.atomic_write_bytes(p, "not bytes")
    with pytest.raises(TypeError, match="text must be str"):
        F.atomic_write_text(p, b"not str")
    with pytest.raises(TypeError, match="encoding must be str"):
        F.atomic_write_text(p, "x", encoding=3)
    with pytest.raises(TypeError, match="errors must be str"):
        F.atomic_write_text(p, "x", errors=3)
    with pytest.raises(TypeError):
        F.read_text(p, encoding=3)
    with pytest.raises(TypeError):
        F.canonical_key(1)
    with pytest.raises(TypeError):
        F.file_lock_keys(["a", 1])
    with pytest.raises(TypeError):
        F.atomic_append_bytes(p, "nope")


# ---------------------------------------------------------------------------
# canonical key differential
# ---------------------------------------------------------------------------


def test_canonical_key_differential(tmp_path, monkeypatch):
    nfs = _native_fs()
    ref_mod = None
    try:
        from _parity_ref import ref, ref_available

        if ref_available():
            ref_mod = ref("kimi_cli.tools.concurrency")
    except Exception:
        ref_mod = None

    f = tmp_path / "CaseFile.txt"
    f.write_text("x", encoding="utf-8")
    sub = tmp_path / "sub"
    sub.mkdir()
    utf = tmp_path / "caf\u00e9_\u6d4b\u8bd5.txt"
    utf.write_text("u", encoding="utf-8")
    link = tmp_path / "link.txt"
    have_link = False
    try:
        os.symlink(f, link)
        have_link = True
    except (OSError, NotImplementedError):
        pass
    linkdir = tmp_path / "linkdir"
    have_linkdir = False
    try:
        os.symlink(sub, linkdir, target_is_directory=True)
        have_linkdir = True
    except (OSError, NotImplementedError):
        pass

    monkeypatch.chdir(tmp_path)
    cases: list[tuple[str, str | None]] = [
        (str(f), None),
        ("CaseFile.txt", str(tmp_path)),
        ("CaseFile.txt", None),
        (str(tmp_path), None),
        (".", None),
        ("", None),
        (str(tmp_path / "missing.txt"), None),
          ("missing.txt", str(sub)),
          ("missing.txt", "sub"),
          (str(sub) + "/", None),
          (str(sub), None),
          (os.path.join(str(tmp_path), "missing-leaf") + os.sep, None),
          ("", str(tmp_path)),
          (".", str(tmp_path)),
          (str(utf), None),
        (str(tmp_path / "logical.txt"), None),
        (str(tmp_path / "physical.txt"), None),
    ]
    if os.name == "nt":
        cases.append((str(f).upper().replace("\\", "/"), None))
        cases.append((str(f).lower().replace("\\", "/"), None))
    if have_link:
        cases.append((str(link), None))
    if have_linkdir:
        cases.append((str(linkdir / "missing.txt"), None))

    for path, base in cases:
        native = nfs.canonical_key(path, base)
        compat = F._compat_canonical_key(path, base)
        assert native == compat, f"{path!r} base={base!r}"
        if ref_mod is not None:
            expected = ref_mod.canonical_file_key(path, base=base)
            assert native == expected, f"{path!r} base={base!r}"

    paths = [str(f), None, str(sub), "CaseFile.txt", str(f), str(utf)]
    native_keys = nfs.file_lock_keys(paths, str(tmp_path))
    compat_keys = F._compat_file_lock_keys(
        [None if p is None else F._as_str(p) for p in paths], str(tmp_path)
    )
    assert native_keys == compat_keys
    assert list(native_keys) == sorted(set(native_keys))
    if ref_mod is not None:
        assert native_keys == ref_mod.file_lock_keys(*paths, base=tmp_path)


def test_trailing_separator_write_read_normalized(tmp_path, fs_mode):
    target = tmp_path / "slash.txt"
    with_slash = str(target) + "/"
    assert F.atomic_write_bytes(with_slash, b"abc") == 3
    assert target.read_bytes() == b"abc"
    assert F.atomic_write_bytes(with_slash, b"abc") == 3
    assert F.atomic_append_bytes(with_slash, b"def") == 3
    assert target.read_bytes() == b"abcdef"
    assert F.read_bytes(with_slash) == b"abcdef"
    assert F.read_text(with_slash) == "abcdef"
    assert F.atomic_write_text(with_slash, "xyz") == 3
    assert target.read_bytes() == b"xyz"
    assert _entries(tmp_path) == ["slash.txt"]
    if os.name == "nt":
        with_bslash = str(target) + "\\"
        assert F.atomic_write_bytes(with_bslash, b"win") == 3
        assert target.read_bytes() == b"win"
        assert F.read_bytes(with_bslash) == b"win"


def test_embedded_nul_path_rejected(tmp_path, fs_mode):
    target = tmp_path / "nul-target"
    bad = str(target) + "\x00suffix"
    with pytest.raises(ValueError):
        F.atomic_write_bytes(bad, b"data")
    assert not target.exists()
    with pytest.raises(ValueError):
        F.atomic_write_text(bad, "data")
    with pytest.raises(ValueError):
        F.atomic_append_bytes(bad, b"data")
    with pytest.raises(ValueError):
        F.atomic_append_text(bad, "data")
    with pytest.raises(ValueError):
        F.read_bytes(bad)
    with pytest.raises(ValueError):
        F.read_text(bad)
    assert not target.exists()
    assert _entries(tmp_path) == []
    # The lock key preserves the complete spelling instead of truncating at NUL.
    key = F.canonical_key(bad)
    assert "\x00suffix" in key
    if os.name == "nt":
        assert key == F._compat_canonical_key(bad)


# ---------------------------------------------------------------------------
# fallback retry semantics
# ---------------------------------------------------------------------------

def test_fallback_replace_retry(tmp_path, monkeypatch):
    p = tmp_path / "retry.txt"
    p.write_bytes(b"old")
    real_replace = os.replace
    calls = {"n": 0}
    sleeps: list[float] = []

    def flaky(src, dst):
        calls["n"] += 1
        if calls["n"] < 3:
            raise OSError(errno.EACCES, "busy")
        return real_replace(src, dst)

    monkeypatch.setattr(F.os, "replace", flaky)
    monkeypatch.setattr(F.time, "sleep", lambda d: sleeps.append(d))
    assert F._compat_atomic_write_bytes(p, b"new", True) == 3
    assert calls["n"] == 3
    assert sleeps == [0.02, 0.04]
    assert p.read_bytes() == b"new"
    assert _entries(tmp_path) == ["retry.txt"]

    # exhaustion: exactly 5 attempts, delays 20/40/80/160 ms, temp cleaned.
    p.write_bytes(b"old2")
    calls2 = {"n": 0}
    sleeps2: list[float] = []

    def always_busy(src, dst):
        calls2["n"] += 1
        raise OSError(errno.EACCES, "busy")

    monkeypatch.setattr(F.os, "replace", always_busy)
    monkeypatch.setattr(F.time, "sleep", lambda d: sleeps2.append(d))
    with pytest.raises(OSError):
        F._compat_atomic_write_bytes(p, b"new", True)
    assert calls2["n"] == 5
    assert sleeps2 == [0.02, 0.04, 0.08, 0.16]
    assert p.read_bytes() == b"old2"
    assert _entries(tmp_path) == ["retry.txt"]

    # non-transient failure: one attempt, no sleep.
    calls3 = {"n": 0}
    sleeps3: list[float] = []

    def hard_fail(src, dst):
        calls3["n"] += 1
        raise OSError(errno.EIO, "hard")

    monkeypatch.setattr(F.os, "replace", hard_fail)
    monkeypatch.setattr(F.time, "sleep", lambda d: sleeps3.append(d))
    with pytest.raises(OSError):
        F._compat_atomic_write_bytes(p, b"new", True)
    assert calls3["n"] == 1
    assert sleeps3 == []
    assert p.read_bytes() == b"old2"
    assert _entries(tmp_path) == ["retry.txt"]


# ---------------------------------------------------------------------------
# mode matrix subprocess
# ---------------------------------------------------------------------------


_MODE_SCRIPT = r"""
import hashlib
import json
import os
import sys
from pathlib import Path

repo = Path(sys.argv[1])
work = Path(sys.argv[2])
bin_dir = sys.argv[3]
sys.path.insert(0, str(bin_dir))
sys.path.insert(0, str(repo / "python"))

import kimix_native  # noqa: F401
from kimix_native import fs

result = {}
result["active"] = fs.native_active()
result["runtime_imported"] = "runtime_py" in sys.modules
result["write_bytes"] = fs.atomic_write_bytes(work / "b.bin", b"\x00\xff")
result["write_text"] = fs.atomic_write_text(work / "a.txt", "h\u00e9llo")
result["append_text"] = fs.atomic_append_text(work / "a.txt", "+tail")
result["append_bytes"] = fs.atomic_append_bytes(work / "b.bin", b"\x01")

(work / "enc.txt").write_bytes(b"old")
try:
    fs.atomic_write_text(work / "enc.txt", "\u00e9", encoding="ascii")
    result["encode_error"] = "none"
except Exception as exc:  # noqa: BLE001
    result["encode_error"] = type(exc).__name__
result["enc_bytes"] = (work / "enc.txt").read_bytes().decode("latin-1")

try:
    fs.atomic_write_text(work / "missing" / "x.txt", "x")
    result["missing_parent"] = "none"
except Exception as exc:  # noqa: BLE001
    result["missing_parent"] = type(exc).__name__

(work / "adir").mkdir(exist_ok=True)
try:
    fs.atomic_write_bytes(work / "adir", b"x")
    result["dir_target"] = "none"
except Exception as exc:  # noqa: BLE001
    result["dir_target"] = type(exc).__name__

try:
    fs.read_bytes(work / "nope.txt")
    result["missing_read"] = "none"
except Exception as exc:  # noqa: BLE001
    result["missing_read"] = type(exc).__name__

result["read_text"] = fs.read_text(work / "a.txt")
result["read_bytes_hex"] = fs.read_bytes(work / "b.bin").hex()
result["canonical"] = fs.canonical_key(work / "a.txt")
result["lock_keys"] = list(fs.file_lock_keys([work / "b.bin", None, work / "a.txt"], base=str(work)))
result["entries"] = sorted(p.name for p in work.iterdir())
digest = hashlib.sha256()
for name in result["entries"]:
    p = work / name
    if p.is_file():
        digest.update(name.encode() + b"\x00" + p.read_bytes())
result["tree_digest"] = digest.hexdigest()
print(json.dumps(result, sort_keys=True))
"""


def test_mode_matrix_subprocess(tmp_path):
    script = tmp_path / "matrix.py"
    script.write_text(_MODE_SCRIPT, encoding="utf-8")
    bin_dir = REPO_ROOT / "bin" / "release"
    results = {}
    modes = {
        "native_1": {"KIMIX_NATIVE": "1"},
        "auto": {"KIMIX_NATIVE": "auto"},
        "python_0": {"KIMIX_NATIVE": "0"},
        "fs_0": {"KIMIX_NATIVE": "auto", "KIMIX_NATIVE_FS": "0"},
    }
    for name, extra in modes.items():
        work = tmp_path / f"work_{name}"
        work.mkdir()
        env = os.environ.copy()
        env.pop("KIMIX_NATIVE", None)
        env.pop("KIMIX_NATIVE_FS", None)
        env.update(extra)
        proc = subprocess.run(
            [sys.executable, str(script), str(REPO_ROOT), str(work), str(bin_dir)],
            capture_output=True,
            text=True,
            env=env,
            cwd=str(tmp_path),
        )
        assert proc.returncode == 0, proc.stderr
        results[name] = json.loads(proc.stdout)

    baseline = dict(results["python_0"])
    assert baseline["active"] is False
    assert baseline["runtime_imported"] is False
    for name in ("native_1", "auto", "fs_0"):
        assert results[name]["active"] is (name != "fs_0"), name
        assert results[name]["runtime_imported"] is True, name
    # Everything except the gate flags must be identical across all modes.
    for name, res in results.items():
        comparable = {k: v for k, v in res.items() if k not in ("active", "runtime_imported")}
        expected = {
            k: v
            for k, v in baseline.items()
            if k not in ("active", "runtime_imported")
        }
        # canonical/lock_keys embed the absolute work dir, which differs per
        # mode; normalize those two fields before comparison.
        comparable.pop("canonical", None)
        expected.pop("canonical", None)
        comparable["lock_keys_count"] = len(comparable.pop("lock_keys"))
        expected["lock_keys_count"] = len(expected.pop("lock_keys"))
        assert comparable == expected, name
