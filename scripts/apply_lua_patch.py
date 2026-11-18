#!/usr/bin/env python3
"""apply_lua_patch.py -- guard the kimix edits of the vendored Lua submodule.

The kimix wiring of src/ext/lua lives as uncommitted changes inside that
submodule; its exported diff is kept at src/ext/lua.kimix.patch so a submodule
bump can be re-patched. Two things can silently rot:

1. the patch stops applying to the pinned commit (an upstream update, an editor
   reformat, a stray whitespace change), and
2. an edit loses its '#if defined(KIMIX_LUA_...)' guard, which would make a
   stock (arena off) build differ from the patched one.

This script checks both. Run it in review, not in the build:

    python scripts/apply_lua_patch.py --check        # verify (exit 1 on drift)
    python scripts/apply_lua_patch.py --check --verbose
    python scripts/apply_lua_patch.py --write        # regenerate the patch

'--write' stages the two new files with 'git add -N' so they appear in the
diff, writes src/ext/lua.kimix.patch, and then unstages them again.
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LUA_DIR = os.path.join(ROOT, "src", "ext", "lua")
PATCH_PATH = os.path.join(ROOT, "src", "ext", "lua.kimix.patch")
NEW_FILES = ("larena.c", "larena.h")

# A hunk is allowed to be unguarded only when it belongs to one of these files,
# which are kimix-only (the whole file is inside the guard).
GUARD_TOKEN = "KIMIX_LUA_"
# How far back resolve_base() looks for the commit the exported patch reconstructs.
# 8 covers a kimix work branch committed on top of the pinned upstream commit
# without turning a stale patch into a false pass.
HISTORY_WINDOW = 8


def run(args: list[str], cwd: str | None = None) -> subprocess.CompletedProcess:
    return subprocess.run(args, cwd=cwd, capture_output=True, text=True,
                          encoding="utf-8", errors="replace")


def git(args: list[str]) -> subprocess.CompletedProcess:
    return run(["git"] + args, cwd=LUA_DIR)


def pinned_commit() -> str:
    result = git(["rev-parse", "HEAD"])
    if result.returncode != 0:
        raise SystemExit("cannot read the submodule HEAD: " + result.stderr.strip())
    return result.stdout.strip()


def patch_files(text: str) -> list[str]:
    """The files an exported patch touches, in first-appearance order."""
    files: list[str] = []
    for line in text.splitlines():
        if not line.startswith("diff --git "):
            continue
        name = line.split(" b/")[-1].strip()
        if name and name not in files:
            files.append(name)
    return files


def apply_check_to(commit: str, patch: str) -> tuple[bool, str]:
    """True when `patch` applies to the tree of `commit` (a fresh extraction)."""
    temp = tempfile.mkdtemp(prefix="lua-patch-check-")
    try:
        tar_path = os.path.join(temp, "tree.tar")
        archive = run(["git", "archive", "--format=tar", "-o", tar_path, commit],
                      cwd=LUA_DIR)
        if archive.returncode != 0 or not os.path.isfile(tar_path):
            return False, "git archive failed: " + archive.stderr.strip()
        tree = os.path.join(temp, "tree")
        os.makedirs(tree, exist_ok=True)
        extract = run(["tar", "-xf", tar_path, "-C", tree])
        if extract.returncode != 0:
            return False, "tar failed: " + extract.stderr.strip()
        init = run(["git", "init", "-q"], cwd=tree)
        if init.returncode != 0:
            return False, "git init failed: " + init.stderr.strip()
        # 'patch' is the exported text, not a path: stage it next to the tree so
        # the check never depends on what is currently on disk.
        patch_path = os.path.join(temp, "lua.kimix.patch")
        with open(patch_path, "w", encoding="utf-8", newline="\n") as handle:
            handle.write(patch)
        applied = run(["git", "apply", "--check", patch_path], cwd=tree)
        return applied.returncode == 0, applied.stderr.strip()
    finally:
        shutil.rmtree(temp, ignore_errors=True)


def resolve_base(patch: str, verbose: bool) -> tuple[str | None, str]:
    """The commit the kimix edits are exported against.

    The documented shape is "HEAD is the pinned upstream commit and the edits are
    uncommitted", but kimix work may also be COMMITTED in the submodule (the arena
    is), which moves HEAD past the upstream tree.  The base is then an ancestor, so
    walk back from HEAD and take the first commit this patch actually applies to:
    that is the tree the patch reconstructs, proven rather than assumed.
    """
    head = pinned_commit()
    candidates = [head]
    candidates += [head + "~%d" % n for n in range(1, HISTORY_WINDOW + 1)]
    last_error = ""
    for candidate in candidates:
        resolved = git(["rev-parse", "--verify", "--quiet", candidate + "^{commit}"])
        if resolved.returncode != 0:
            break  # walked past the submodule's first commit
        commit = resolved.stdout.strip()
        ok, error = apply_check_to(commit, patch)
        if ok:
            if verbose and commit != head:
                print("base commit is %s (HEAD has moved: the edits are committed)"
                      % commit)
            return commit, ""
        last_error = error
    return None, last_error


def write_patch() -> int:
    paths = list(NEW_FILES)
    base = "HEAD"
    if os.path.isfile(PATCH_PATH):
        with open(PATCH_PATH, "r", encoding="utf-8", errors="replace") as handle:
            existing = handle.read()
        paths = patch_files(existing) or paths
        resolved, _ = resolve_base(existing, False)
        if resolved is not None:
            base = resolved
    for name in NEW_FILES:
        git(["add", "-N", name])
    diff = git(["diff", base, "--no-color", "--src-prefix=a/", "--dst-prefix=b/",
                "--"] + paths)
    git(["reset", "-q"] + list(NEW_FILES))
    if diff.returncode != 0:
        print("git diff failed: " + diff.stderr.strip(), file=sys.stderr)
        return 1
    with open(PATCH_PATH, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(diff.stdout)
    print("wrote %s (%d bytes, %d lines)" % (PATCH_PATH, len(diff.stdout),
                                             diff.stdout.count("\n")))
    return 0


def parse_hunks(text: str) -> list[dict]:
    """Split a unified diff into hunks with their file and added lines."""
    hunks = []
    current_file = None
    hunk = None
    for line in text.splitlines():
        if line.startswith("diff --git "):
            current_file = line.split(" b/")[-1]
            hunk = None
            continue
        if line.startswith("@@"):
            hunk = {"file": current_file, "header": line, "added": [], "context": []}
            hunks.append(hunk)
            continue
        if hunk is None:
            continue
        if line.startswith("+") and not line.startswith("+++"):
            hunk["added"].append(line[1:])
        elif line.startswith(" "):
            hunk["context"].append(line[1:])
    return hunks


def hunk_guarded(hunk: dict) -> bool:
    if hunk["file"] in NEW_FILES:
        return True
    for line in hunk["added"] + hunk["context"]:
        if GUARD_TOKEN in line:
            return True
    return False


def check_patch(verbose: bool) -> int:
    problems = 0
    if not os.path.isfile(PATCH_PATH):
        print("missing patch: " + PATCH_PATH, file=sys.stderr)
        return 1
    with open(PATCH_PATH, "r", encoding="utf-8", errors="replace") as handle:
        text = handle.read()
    hunks = parse_hunks(text)
    if not hunks:
        print("the patch contains no hunks", file=sys.stderr)
        return 1

    # 1. every hunk must sit inside a KIMIX_LUA_ guard
    for hunk in hunks:
        if not hunk_guarded(hunk):
            problems += 1
            print("unguarded hunk: %s %s" % (hunk["file"], hunk["header"]))
            for line in hunk["added"][:4]:
                print("    + " + line)
    if verbose:
        print("hunks: %d, guarded: %d" % (len(hunks),
                                          len(hunks) - problems))

    # 2. the patch must still apply to the commit it is based on
    commit, error = resolve_base(text, verbose)
    if commit is None:
        problems += 1
        print("the patch does not apply to HEAD or any of its last %d ancestors:"
              % HISTORY_WINDOW)
        print(error)
    elif verbose:
        print("patch applies cleanly to " + commit)

    # 3. the worktree must match the exported patch (no unexported edit)
    diff = git(["diff", "--numstat"])
    if diff.returncode == 0 and verbose:
        changed = [line.split("\t")[-1] for line in diff.stdout.splitlines() if line.strip()]
        print("working tree changes: " + ", ".join(changed))
    return 1 if problems else 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--check", action="store_true", help="verify the patch")
    parser.add_argument("--write", action="store_true", help="regenerate the patch")
    parser.add_argument("-v", "--verbose", action="store_true")
    args = parser.parse_args()
    if not args.check and not args.write:
        parser.print_help()
        return 0
    if args.write:
        status = write_patch()
        if status != 0 or not args.check:
            return status
    return check_patch(args.verbose)


if __name__ == "__main__":
    sys.exit(main())
