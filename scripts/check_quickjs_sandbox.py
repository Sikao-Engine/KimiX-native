#!/usr/bin/env python3
"""check_quickjs_sandbox.py -- the source lint of the QuickJS PTC sandbox.

WHY THIS EXISTS
---------------
The QuickJS engine is C code: a memory-safety bug in the interpreter would be a
worker-process compromise.  The containment story therefore rests on properties
of the whole tree, not of one function:

  * only src/qjs/qjs_engine.h may include <quickjs.h>; no other module, test or
    header may name a QuickJS C API symbol, so the engine cannot leak into the
    trusted host process;
  * quickjs-libc (std / os modules), the qjs / qjsc CLIs and the module loader
    hook are never compiled or called -- the sandbox environment has no module
    system, no timers, no stdlib/os modules;
  * process creation only happens through src/builtin_tools/process_runner.*;
    src/qjs/ and src/ptc/ never touch reproc directly;
  * PTC code always runs inside the throw-away worker: src/ptc/ never
    instantiates qjs::Sandbox in-process;
  * any local edit to the vendored src/ext/quickjs-ng submodule must be recorded
    in src/ext/quickjs-ng.kimix.patch as a real diff so the pin can be audited
    and replayed on upgrade.

A future contributor who "just needs os for one script" would silently undo
the sandbox.  This lint is the cheap guard that survives that change.

WHAT IT FLAGS (in priority order)
---------------------------------
  1. #include of quickjs.h outside src/qjs/qjs_engine.h, and #include of
     quickjs-libc.h anywhere;
  2. direct QuickJS C API calls (JS_NewRuntime, JS_NewRuntime2, JS_NewContext,
     JS_NewContextRaw, JS_Eval, JS_AddIntrinsicEval, js_init_module_std,
     js_init_module_os) outside src/qjs/;
  3. JS_SetModuleLoaderFunc anywhere in src/ or tests/;
  4. compiling quickjs-libc / qjs.c / qjsc.c in src/ext/xmake.lua or
     src/qjs/xmake.lua;
  5. direct reproc includes/calls in src/qjs/ and src/ptc/;
  6. direct qjs::Sandbox usage / instantiation in src/ptc/;
  7. a dirty src/ext/quickjs-ng working tree without a real diff recorded in
     src/ext/quickjs-ng.kimix.patch.

Comments (C/C++ // and /* */, Lua -- / --[[ ]], Python #) are stripped before
matching so prose such as "never calls reproc directly" never triggers a false
positive.  Strings are scanned on purpose: an include is an include.

USAGE
-----
  python scripts/check_quickjs_sandbox.py            # check the whole tree
  python scripts/check_quickjs_sandbox.py -v         # list every scanned file
  python scripts/check_quickjs_sandbox.py --root .   # explicit project root

Exit codes: 0 = clean, 1 = at least one violation, 2 = bad invocation.
"""

from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys

C_EXTENSIONS = (".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inl")
LUA_EXTENSIONS = (".lua",)
PYTHON_EXTENSIONS = (".py",)
SOURCE_EXTENSIONS = C_EXTENSIONS + LUA_EXTENSIONS + PYTHON_EXTENSIONS

# Directories that never contain project source.
SKIP_DIRECTORIES = {
    ".git",
    ".deps",
    ".xmake",
    ".kimix_cache",
    ".vscode",
    ".gates",
    "build",
    "bin",
    "out",
    "node_modules",
}

# The vendored QuickJS submodule itself is skipped: it is the engine.
SKIP_PREFIXES = ("src/ext/quickjs-ng",)

# Rule 1: quickjs.h / quickjs-libc.h includes.
INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]')
QUICKJS_INCLUDE_ALLOWED = "src/qjs/qjs_engine.h"

# Rule 2: direct QuickJS C API calls outside src/qjs/.
QUICKJS_C_API = (
    "JS_NewRuntime",
    "JS_NewRuntime2",
    "JS_NewContext",
    "JS_NewContextRaw",
    "JS_Eval",
    "JS_AddIntrinsicEval",
    "js_init_module_std",
    "js_init_module_os",
)
QUICKJS_C_API_RE = re.compile(r"\b(" + "|".join(re.escape(name) for name in QUICKJS_C_API) + r")\b")

# Rule 3: module loader hook is forbidden everywhere in src/ and tests/.
MODULE_LOADER_RE = re.compile(r"\bJS_SetModuleLoaderFunc[A-Za-z0-9_]*\b")

# Rule 4: quickjs-libc / CLI sources must never be compiled by the build files.
BUILD_FILES = ("src/ext/xmake.lua", "src/qjs/xmake.lua")
QUICKJS_LIBC_BUILD_RE = re.compile(r"\bquickjs-libc(?:\.c)?\b|\bqjs\.c\b|\bqjsc\.c\b")

# Rule 5: reproc use is confined to src/builtin_tools/process_runner.*.
REPROC_RE = re.compile(r"\breproc[A-Za-z0-9_]*\b")
REPROC_FORBIDDEN_PREFIXES = ("src/qjs/", "src/ptc/")

# Rule 6: src/ptc/ must never use qjs::Sandbox in-process.
SANDBOX_RE = re.compile(r"\bSandbox\b")
SANDBOX_FORBIDDEN_PREFIXES = ("src/ptc/",)

# Rule 7: dirty submodule -> patch file must carry a real diff.
SUBMODULE_REL = "src/ext/quickjs-ng"
PATCH_REL = "src/ext/quickjs-ng.kimix.patch"
DIFF_GIT_RE = re.compile(r"(?m)^diff --git ")
DIFF_OLD_RE = re.compile(r"(?m)^--- ")
DIFF_NEW_RE = re.compile(r"(?m)^\+\+\+ ")

RULE_SUMMARY = (
    ("rule 1", "quickjs.h include confined to src/qjs/qjs_engine.h (quickjs-libc.h banned)"),
    ("rule 2", "QuickJS C API calls confined to src/qjs/"),
    ("rule 3", "JS_SetModuleLoaderFunc forbidden in src/ and tests/"),
    ("rule 4", "quickjs-libc / qjs.c / qjsc.c not compiled by xmake.lua"),
    ("rule 5", "reproc confined to src/builtin_tools/process_runner.* (banned in src/qjs, src/ptc)"),
    ("rule 6", "qjs::Sandbox banned in src/ptc/"),
    ("rule 7", "dirty src/ext/quickjs-ng recorded in src/ext/quickjs-ng.kimix.patch"),
)


def normalize(path: str) -> str:
    return path.replace(os.sep, "/")


def language_of(relative: str):
    if relative.endswith(C_EXTENSIONS):
        return "c"
    if relative.endswith(LUA_EXTENSIONS):
        return "lua"
    if relative.endswith(PYTHON_EXTENSIONS):
        return "python"
    return None


def strip_c_comments(text: str) -> str:
    """Blank out // and /* */ comments, keeping length and newlines intact.

    String and character literals (including C++ raw strings) are skipped so a
    '//' inside a literal is not mistaken for a comment.
    """
    out = list(text)
    n = len(text)
    i = 0
    state = "code"
    while i < n:
        c = text[i]
        if state == "code":
            if c == "/" and i + 1 < n and text[i + 1] == "/":
                out[i] = " "
                out[i + 1] = " "
                state = "line"
                i += 2
                continue
            if c == "/" and i + 1 < n and text[i + 1] == "*":
                out[i] = " "
                out[i + 1] = " "
                state = "block"
                i += 2
                continue
            if (
                c == "R"
                and i + 1 < n
                and text[i + 1] == '"'
                and (i == 0 or not (text[i - 1].isalnum() or text[i - 1] == "_"))
            ):
                j = i + 2
                while j < n and text[j] not in "(\n":
                    j += 1
                if j < n and text[j] == "(":
                    closing = ")" + text[i + 2 : j] + '"'
                    end = text.find(closing, j + 1)
                    if end != -1:
                        i = end + len(closing)
                        continue
                i += 1
                continue
            if c == '"':
                state = "string"
                i += 1
                continue
            if c == "'":
                state = "char"
                i += 1
                continue
            i += 1
            continue
        if state == "line":
            if c == "\n":
                state = "code"
                i += 1
                continue
            out[i] = " "
            i += 1
            continue
        if state == "block":
            if c == "*" and i + 1 < n and text[i + 1] == "/":
                out[i] = " "
                out[i + 1] = " "
                state = "code"
                i += 2
                continue
            if c != "\n":
                out[i] = " "
            i += 1
            continue
        # string / char literal
        quote = '"' if state == "string" else "'"
        if c == "\\" and i + 1 < n:
            i += 2
            continue
        if c == quote or c == "\n":
            state = "code"
        i += 1
    return "".join(out)


def lua_long_bracket_open(text: str, i: int):
    """Return (level, after_open_index) when text[i:] opens [[ / [=[ / ..., else None."""
    if i >= len(text) or text[i] != "[":
        return None
    j = i + 1
    while j < len(text) and text[j] == "=":
        j += 1
    if j < len(text) and text[j] == "[":
        return (j - i - 1, j + 1)
    return None


def strip_lua_comments(text: str) -> str:
    """Blank out Lua -- line comments and --[[ ]] long comments (length kept)."""
    out = list(text)
    n = len(text)
    i = 0
    state = "code"
    long_close = ""
    string_quote = ""
    while i < n:
        c = text[i]
        if state == "code":
            if c == "-" and i + 1 < n and text[i + 1] == "-":
                opened = lua_long_bracket_open(text, i + 2)
                if opened is not None:
                    level, after = opened
                    out[i] = " "
                    out[i + 1] = " "
                    for k in range(i + 2, after):
                        out[k] = " "
                    state = "long_comment"
                    long_close = "]" + "=" * level + "]"
                    i = after
                    continue
                out[i] = " "
                out[i + 1] = " "
                state = "line_comment"
                i += 2
                continue
            if c == "[":
                opened = lua_long_bracket_open(text, i)
                if opened is not None:
                    level, after = opened
                    state = "long_string"
                    long_close = "]" + "=" * level + "]"
                    i = after
                    continue
            if c in ('"', "'"):
                state = "string"
                string_quote = c
                i += 1
                continue
            i += 1
            continue
        if state == "line_comment":
            if c == "\n":
                state = "code"
                i += 1
                continue
            out[i] = " "
            i += 1
            continue
        if state == "long_comment":
            if text.startswith(long_close, i):
                for k in range(i, i + len(long_close)):
                    out[k] = " "
                i += len(long_close)
                state = "code"
                continue
            if c != "\n":
                out[i] = " "
            i += 1
            continue
        if state == "string":
            if c == "\\" and i + 1 < n:
                i += 2
                continue
            if c == string_quote or c == "\n":
                state = "code"
            i += 1
            continue
        if state == "long_string":
            if text.startswith(long_close, i):
                i += len(long_close)
                state = "code"
                continue
            i += 1
    return "".join(out)


def strip_python_comments(text: str) -> str:
    """Blank out Python # comments outside string literals (length kept)."""
    out = list(text)
    n = len(text)
    i = 0
    state = "code"
    quote = ""
    triple = False
    while i < n:
        c = text[i]
        if state == "code":
            if c == "#":
                out[i] = " "
                state = "comment"
                i += 1
                continue
            if c in ('"', "'"):
                if text.startswith(c * 3, i):
                    state = "string"
                    quote = c
                    triple = True
                    i += 3
                    continue
                state = "string"
                quote = c
                triple = False
                i += 1
                continue
            i += 1
            continue
        if state == "comment":
            if c == "\n":
                state = "code"
                i += 1
                continue
            out[i] = " "
            i += 1
            continue
        # string state
        if c == "\\" and i + 1 < n:
            i += 2
            continue
        if triple:
            if text.startswith(quote * 3, i):
                i += 3
                state = "code"
                continue
            i += 1
            continue
        if c == quote or c == "\n":
            state = "code"
        i += 1
    return "".join(out)


def strip_comments(text: str, language: str) -> str:
    if language == "c":
        return strip_c_comments(text)
    if language == "lua":
        return strip_lua_comments(text)
    if language == "python":
        return strip_python_comments(text)
    return text


def iter_sources(root: str):
    for directory, subdirectories, files in os.walk(root):
        rel_dir = normalize(os.path.relpath(directory, root))
        if rel_dir == ".":
            rel_dir = ""
        kept = []
        for name in subdirectories:
            if name in SKIP_DIRECTORIES:
                continue
            child = (rel_dir + "/" + name) if rel_dir else name
            if any(child == prefix or child.startswith(prefix + "/") for prefix in SKIP_PREFIXES):
                continue
            kept.append(name)
        subdirectories[:] = kept
        for name in files:
            if not name.endswith(SOURCE_EXTENSIONS):
                continue
            path = os.path.join(directory, name)
            relative = normalize(os.path.relpath(path, root))
            yield path, relative


def scan_stripped(relative: str, language: str, code: str):
    """Return a list of (line_number, rule, message) for one stripped file."""
    findings = []
    lines = code.splitlines()

    is_c = language == "c"
    in_qjs = relative.startswith("src/qjs/")
    in_ptc = relative.startswith("src/ptc/")
    in_src_or_tests = relative.startswith("src/") or relative.startswith("tests/")

    for index, line in enumerate(lines, start=1):
        if is_c:
            # Rule 1: quickjs.h / quickjs-libc.h includes.
            include_match = INCLUDE_RE.match(line)
            if include_match is not None:
                include_path = include_match.group(1).replace("\\", "/")
                basename = include_path.rsplit("/", 1)[-1]
                if basename == "quickjs-libc.h":
                    findings.append(
                        (
                            index,
                            "quickjs-libc-include",
                            "quickjs-libc.h must never be included (no stdlib/os modules)",
                        )
                    )
                elif basename == "quickjs.h" and relative != QUICKJS_INCLUDE_ALLOWED:
                    findings.append(
                        (
                            index,
                            "quickjs-include",
                            "quickjs.h may only be included by src/qjs/qjs_engine.h",
                        )
                    )

            # Rule 2: direct QuickJS C API outside src/qjs/.
            if not in_qjs:
                api_match = QUICKJS_C_API_RE.search(line)
                if api_match is not None:
                    findings.append(
                        (
                            index,
                            "quickjs-c-api",
                            api_match.group(1) + " may only be called inside src/qjs/",
                        )
                    )

            # Rule 3: module loader hook forbidden in src/ and tests/.
            if in_src_or_tests:
                loader_match = MODULE_LOADER_RE.search(line)
                if loader_match is not None:
                    findings.append(
                        (
                            index,
                            "module-loader",
                            loader_match.group(0) + " is forbidden everywhere in src/ and tests/",
                        )
                    )

        # Rule 5: reproc in src/qjs/ or src/ptc/ (C/C++ and Lua).
        if relative.startswith(REPROC_FORBIDDEN_PREFIXES):
            reproc_match = REPROC_RE.search(line)
            if reproc_match is not None:
                findings.append(
                    (
                        index,
                        "reproc-in-sandbox",
                        "direct reproc use is forbidden in src/qjs/ and src/ptc/ "
                        "(use src/builtin_tools/process_runner.*)",
                    )
                )

        # Rule 6: qjs::Sandbox in src/ptc/ (C/C++ and Lua).
        if in_ptc:
            sandbox_match = SANDBOX_RE.search(line)
            if sandbox_match is not None:
                findings.append(
                    (
                        index,
                        "sandbox-in-ptc",
                        "qjs::Sandbox must never be used in src/ptc/ "
                        "(PTC runs only inside kimix_qjs_worker)",
                    )
                )

    return findings


def needs_comment_strip(relative: str, language: str, text: str) -> bool:
    """Cheap substring pre-filter: most files mention none of the guarded names."""
    is_c = language == "c"
    in_qjs = relative.startswith("src/qjs/")
    in_src_or_tests = relative.startswith("src/") or relative.startswith("tests/")
    if is_c:
        if "quickjs.h" in text or "quickjs-libc" in text:
            return True
        if not in_qjs:
            for token in (
                "JS_NewRuntime",
                "JS_NewContext",
                "JS_Eval",
                "JS_AddIntrinsicEval",
                "js_init_module_std",
                "js_init_module_os",
            ):
                if token in text:
                    return True
        if in_src_or_tests and "JS_SetModuleLoaderFunc" in text:
            return True
    if relative.startswith(REPROC_FORBIDDEN_PREFIXES) and "reproc" in text:
        return True
    if relative.startswith(SANDBOX_FORBIDDEN_PREFIXES) and "Sandbox" in text:
        return True
    return False


def scan_build_file(relative: str, text: str):
    """Rule 4: quickjs-libc / qjs.c / qjsc.c are never compiled."""
    findings = []
    code = strip_lua_comments(text)
    for index, line in enumerate(code.splitlines(), start=1):
        match = QUICKJS_LIBC_BUILD_RE.search(line)
        if match is not None:
            findings.append(
                (
                    index,
                    "quickjs-libc-build",
                    "compiling '" + match.group(0) + "' is forbidden (engine core only)",
                )
            )
    return findings


def check_submodule_patch(root: str):
    """Rule 7: dirty src/ext/quickjs-ng needs a real diff in the patch ledger."""
    submodule = os.path.join(root, "src", "ext", "quickjs-ng")
    patch_path = os.path.join(root, "src", "ext", "quickjs-ng.kimix.patch")
    try:
        proc = subprocess.run(
            ["git", "-C", submodule, "status", "--porcelain"],
            capture_output=True,
            text=True,
            timeout=60,
        )
    except (OSError, subprocess.SubprocessError) as error:
        return [
            (
                SUBMODULE_REL,
                0,
                "submodule-patch",
                "could not run git status in the submodule: " + str(error),
            )
        ]
    if proc.returncode != 0:
        detail_lines = (proc.stderr or proc.stdout).strip().splitlines()
        detail = detail_lines[0] if detail_lines else ("git exited with " + str(proc.returncode))
        return [
            (
                SUBMODULE_REL,
                0,
                "submodule-patch",
                "git status failed: " + detail,
            )
        ]
    dirty_lines = [line for line in proc.stdout.splitlines() if line.strip()]
    if not dirty_lines:
        return []
    if not os.path.isfile(patch_path):
        return [
            (
                PATCH_REL,
                0,
                "submodule-patch",
                "src/ext/quickjs-ng is dirty but " + PATCH_REL + " does not exist",
            )
        ]
    try:
        with open(patch_path, "r", encoding="utf-8", errors="replace") as handle:
            patch_text = handle.read()
    except OSError as error:
        return [
            (
                PATCH_REL,
                0,
                "submodule-patch",
                "could not read the patch file: " + str(error),
            )
        ]
    has_diff = DIFF_GIT_RE.search(patch_text) is not None or (
        DIFF_OLD_RE.search(patch_text) is not None and DIFF_NEW_RE.search(patch_text) is not None
    )
    if not has_diff:
        return [
            (
                PATCH_REL,
                0,
                "submodule-patch",
                "src/ext/quickjs-ng is dirty but the patch file contains no diff "
                "('diff --git' or '--- '/'+++ ' lines missing); first dirty line: "
                + dirty_lines[0].strip(),
            )
        ]
    return []


def main(argv) -> int:
    parser = argparse.ArgumentParser(
        description="Reject QuickJS C API leaks, quickjs-libc, reproc and in-process Sandbox misuse."
    )
    parser.add_argument("--root", default=None, help="project root (default: the parent of scripts/)")
    parser.add_argument("-v", "--verbose", action="store_true", help="list every scanned file")
    args = parser.parse_args(argv)

    root = args.root or os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    if not os.path.isdir(root):
        print(f"error: not a directory: {root}", file=sys.stderr)
        return 2
    if not os.path.isdir(os.path.join(root, "src", "qjs")):
        print(f"error: {root} does not look like the kimix-native project root", file=sys.stderr)
        return 2

    violations = []  # (file, line, rule, message, source_line)
    scanned = 0
    for path, relative in sorted(iter_sources(root)):
        scanned += 1
        if args.verbose:
            print(f"scan {relative}")
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as handle:
                text = handle.read()
        except OSError as error:  # pragma: no cover - unreadable file
            violations.append((relative, 0, "read-error", str(error), ""))
            continue
        language = language_of(relative)
        if language is not None and needs_comment_strip(relative, language, text):
            code = strip_comments(text, language)
            code_lines = code.splitlines()
            for line_number, rule, message in scan_stripped(relative, language, code):
                source_line = (
                    code_lines[line_number - 1].strip() if 0 < line_number <= len(code_lines) else ""
                )
                violations.append((relative, line_number, rule, message, source_line))
        if relative in BUILD_FILES:
            build_lines = strip_lua_comments(text).splitlines()
            for line_number, rule, message in scan_build_file(relative, text):
                source_line = (
                    build_lines[line_number - 1].strip() if 0 < line_number <= len(build_lines) else ""
                )
                violations.append((relative, line_number, rule, message, source_line))

    for relative, line_number, rule, message in check_submodule_patch(root):
        violations.append((relative, line_number, rule, message, ""))

    for relative, line_number, rule, message, source_line in violations:
        location = f"{relative}:{line_number}" if line_number > 0 else relative
        if source_line:
            print(f"{location}: {rule}: {message}: {source_line}")
        else:
            print(f"{location}: {rule}: {message}")

    failed_rules = {item[2] for item in violations}
    rule_failed = (
        any(rule in failed_rules for rule in ("quickjs-include", "quickjs-libc-include")),
        "quickjs-c-api" in failed_rules,
        "module-loader" in failed_rules,
        "quickjs-libc-build" in failed_rules,
        "reproc-in-sandbox" in failed_rules,
        "sandbox-in-ptc" in failed_rules,
        "submodule-patch" in failed_rules or "read-error" in failed_rules,
    )
    for (label, description), failed in zip(RULE_SUMMARY, rule_failed):
        print(f"{label}: {description} ... {'FAIL' if failed else 'ok'}")

    if violations:
        print(
            f"check_quickjs_sandbox: {len(violations)} violation(s) in {scanned} file(s)",
            file=sys.stderr,
        )
        return 1
    print(f"check_quickjs_sandbox: clean ({scanned} file(s) scanned, {len(RULE_SUMMARY)} checks)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
