# `kimix_api` — the C FFI shared library

`kimix_api` is a shared library (`src/api`) that puts a **plain C ABI** on top of
`kimix-core`, so a caller in C, C#, Zig, Rust, Python (ctypes/cffi), Julia,
Node `ffi-napi` or any other FFI host can use the kimix base facilities without
C++ or pybind11 in the picture. It exports eleven feature areas plus a small common
header: the version/ABI/status/layout queries of
`kimix_api_*` / `kimix_status_name`, the mimalloc allocator vocabulary
(`kimix_mem_*`), the byte-buffer container `kimix::vector<std::byte>` as an inline
caller-owned object (`kimix_vec_*`, including its strict UTF-16 -> UTF-8 append),
the opaque `uint64 -> uint64` hash map over `kimix::unordered_map` behind a handle
(`kimix_map_*`), the `kimix::fiber` job fan-out that runs N C-callable jobs over the
worker pool (`kimix_fiber_*`), the yyjson JSON read/build/write surface with
the mimalloc allocator baked in (`kimix_yyjson_*`), `kimix::repair()` for
malformed LLM tool-call JSON (`kimix_repair*` / `kimix_json_*`), deterministic
canonical JSON (`kimix_canonical_json*`), the SQLite3 database C API re-exported
over the vendored amalgamation (`kimix_sqlite_*`), the kimix-graph-db graph
database C ABI re-exported from `src/graph_db/graph_c_api.h` (`kimix_graphdb_*`),
and the Lua script sandbox (`kimix_lua_*`) -- a bounded, capability-restricted
Lua interpreter that aborts a run on any denied side effect, including its
host-function surface (`kimix_lua_host_bind` / `_global_set` / `_globals_clear` /
`_run_call` / `_last_host_calls`), so a foreign caller can extend a run without
ever seeing a `lua_State`, and the QuickJS sandbox (`kimix_qjs_*`) -- an
  in-process TRUSTED-embedding-only JavaScript sandbox with frozen `tools.*` C
  callbacks returning Promises and an explicit two-step TypeScript prepare
  (NOT an isolation boundary for untrusted PTC code).
Every entry point
is declared in a pure-C header under `src/api`; this document is the searchable
index of all of them.

## Getting the library

| Item | Value |
|---|---|
| Build target | `kimix_api` (`set_kind("shared")` in `src/api/xmake.lua`) |
| Build command | `xmake build kimix_api` (or `python bootstrap.py`) |
| Output | `bin/<mode>/kimix_api.dll` + `kimix_api.lib` on Windows, `bin/<mode>/libkimix_api.so` on Linux (`<mode>` = `debug` / `release`) |
| Umbrella header | `#include <api/kimix_api.h>` — include dir is `src/` |
| Area headers | `<api/ffi_common.h>`, `<api/ffi_mem.h>`, `<api/ffi_vec.h>`, `<api/ffi_map.h>`, `<api/ffi_parallel.h>`, `<api/ffi_yyjson.h>`, `<api/ffi_repair.h>`, `<api/ffi_canonical.h>`, `<api/ffi_sqlite.h>`, `<api/ffi_graphdb.h>`, `<api/ffi_lua.h>`, `<api/ffi_qjs.h>` |
| Dependencies | `kimix-core` carries mimalloc / yyjson / marl (compiled **into** this image); `kimix-sqlite3`, `kimix-graph-db`, `kimix-script` (which in turn links the vendored `lua` static archive) and `kimix-qjs` (which in turn links the vendored `quickjs-ng` core archive) are declared on this target directly, the same way `kimix-llm` declares its extra third-party deps |

The headers are valid for a **C99/C11 compiler and for C++17 or newer**: opaque
pointer typedefs, fixed-size POD structs, `size_t`, `<stdint.h>` scalars, `bool`
and `const char *` — no templates, no namespaces, no references, no overloads.

Linkage is decided by `KIMIX_FFI` (= `KIMIX_API_API`, from
`<core/dll_export.h>`), which has three states:

| What you are doing | Macro to define | `KIMIX_FFI` expands to |
|---|---|---|
| Building `kimix_api` itself | `KIMIX_API_EXPORT_DLL` (the target does this in `on_load`) | `__declspec(dllexport)` / `visibility("default")` |
| Linking the import library / the `.so` | nothing | `__declspec(dllimport)` / nothing |
| `dlopen()` / `LoadLibrary()` and resolving symbols yourself, or merging the objects statically | `KIMIX_API_STATIC` | nothing (plain `extern` declaration) |

A `dlopen` user therefore compiles the headers with `-DKIMIX_API_STATIC` and
resolves the names against the loaded image; a link-time user needs no define at
all. In the standalone leg the library also propagates KIMIX_CORE_STATIC (and
NOMINMAX, _CRT_SECURE_NO_WARNINGS on Windows) publicly, because the core code
inside this DLL is the static copy. The external leg uses shared kimix-core.

Every header is pure 7-bit ASCII with no BOM, so any C or C++ compiler can read
it with its default settings - no `/utf-8`, no execution-charset flag, no
`C4819`. (The library's own `.c`/`.cpp` sources are also ASCII.)

The `KIMIX_IN` / `KIMIX_IN_OUT` / `KIMIX_OUT` / `KIMIX_TRANSFER` /
`KIMIX_BORROWED` / `KIMIX_NULLABLE` / `KIMIX_NOTNULL` tokens in front of
parameters **expand to nothing**: they are contract keywords that stay readable
in the declarations. They are reproduced in the signatures below for that
reason; a binding ignores them and reads the `Ownership:` line instead.

## Rules that apply everywhere

**One heap, and the matching free.** All memory a caller receives comes from the
single mimalloc heap inside this library. Freeing it with the caller module's
`malloc`/`free` (or with a `kimix_mem_free` resolved out of a *different* copy of
this library) is undefined behaviour. The pairing is fixed:

| What you got | From | Release it with |
|---|---|---|
| a raw block | `kimix_mem_malloc` / `_calloc` / `_zalloc` / `_realloc` / `_expand` / `*_aligned` / `_rezalloc` / `_recalloc` / `_strdup` / `_strndup` / `_posix_memalign` | `kimix_mem_free` (or `kimix_mem_free_size` / `kimix_mem_free_aligned` as documented) |
| any memory, in place | `kimix_mem_copy` / `_move` / `_swap` / `_set` / `_zero` / `_compare` / `_equals` / `_find_byte` / `_count_byte` | nothing — these operate in place, allocate nothing, transfer nothing |
| a `kimix_vec` you embedded/stack-allocated | `kimix_vec_default_init` / `_init_from` / `_copy_init` / `_move_init` | `kimix_vec_destroy` |
| a `kimix_vec *` handle | `kimix_vec_new` / `kimix_vec_new_from` / `kimix_repair_new` | `kimix_vec_free` |
| a `kimix_map *` handle | `kimix_map_new` | `kimix_map_free` (never the caller's `free`) |
| a graph-db session | `kimix_graphdb_open` | `kimix_graphdb_close` (the only object the graphdb family allocates; there is no other free to pair) |
| a fiber job run | `kimix_fiber_run` — allocates nothing and leaves no scheduler bound | nothing — the callback and its context stay the caller's |
| a JSON output string | `kimix_yyjson_write` / `_val_write` / `_mut_write` / `_mut_val_write` | `kimix_yyjson_str_free` |
| an immutable document | `kimix_yyjson_read` / `_read_str` / `_mut_doc_imut_copy` | `kimix_yyjson_doc_free` |
| a mutable document | `kimix_yyjson_mut_doc_new` / `kimix_yyjson_doc_mut_copy` / `kimix_yyjson_mut_doc_mut_copy` | `kimix_yyjson_mut_doc_free` |
| a JSON value (`val` / `mut_val`) | created by or looked up in a document | never on its own — it dies with its document |
| a `const char *` from a `_version_string` / `_build_info` / `_status_name` / `_type_desc` / `_get_str` call | static storage or a borrowed document buffer | never — do not free |

**No exceptions, no RTTI across the boundary.** The project is built with
`kimix_enable_exception=false` and `kimix_rtti=false`; every failure is a return
value and out-parameters are written only on success.

**Status codes.** Every fallible call returns `kimix_status` (a plain C `enum`,
so `int` wide), with `KIMIX_OK == 0` so `if (kimix_...(...))` reads as a failure.
`kimix_status_name()` turns a code into its textual name.

| Code | Value | Meaning the headers give it |
|---|---|---|
| `KIMIX_OK` | 0 | Success. |
| `KIMIX_ERR_INVALID_ARG` | 1 | A pointer argument was NULL where `KIMIX_NOTNULL` is required, or a scalar argument was outside its accepted range (e.g. a length that overflows). |
| `KIMIX_ERR_OUT_OF_MEMORY` | 2 | mimalloc could not satisfy the request; the object is left exactly as it was before the call. |
| `KIMIX_ERR_OUT_OF_RANGE` | 3 | An index / range argument is outside `[0, size())`. |
| `KIMIX_ERR_INVALID_STATE` | 4 | The object is not usable: a caller-owned placeholder never initialised (or already destroyed), or an operation needing a non-empty buffer. Detected through the guard word, so use-after-destroy is reported instead of applied to dead memory. |
| `KIMIX_ERR_INVALID_INPUT` | 5 | The bytes handed to a parser/decoder are not acceptable input. Produced by `kimix_vec_append_utf16()`: an unpaired surrogate rejects the whole call and leaves the vector exactly as it was. The JSON and repair areas still report a bad input through their own out-parameters (a failed read, an empty repair result). |
| `KIMIX_ERR_NOT_FOUND` | 6 | Reserved - a lookup did not hit. The lookup entry points return the neutral value (NULL / 0 / false) instead. |
| `KIMIX_ERR_FAILED` | 7 | Reserved - the library could not comply for another reason. No current entry point produces it. |

Note that several areas return the *neutral value* instead of a status:
allocation functions return `NULL`, `kimix_vec_size()`/`kimix_vec_capacity()`
return `(size_t)-1`, and the JSON accessors return `false` / `0` / `NULL` for a
NULL or wrong-typed argument. A binding's error mapping should therefore test the
pointer/flag it got back first and the status second. As currently implemented,
`KIMIX_ERR_INVALID_ARG` and `KIMIX_ERR_INVALID_STATE` are what the status-returning
`kimix_vec_*`, `kimix_map_*`, `kimix_repair*`, `kimix_fiber_run` and
`kimix_mem_posix_memalign` calls report, `KIMIX_ERR_OUT_OF_RANGE` comes back from
the range-checked `kimix_vec_*` accessors and from `kimix_map_entry_at`,
`KIMIX_ERR_INVALID_INPUT` only from `kimix_vec_append_utf16`, and
`KIMIX_ERR_OUT_OF_MEMORY` only from `kimix_mem_posix_memalign` (and only if the
host replaced mimalloc's aborting error handler — see the top of `api/ffi_mem.h`),
while `KIMIX_ERR_NOT_FOUND` and `KIMIX_ERR_FAILED` are defined by the contract but
returned by no entry point: treat them as reserved. A map LOOKUP is not a
status-returning call: a miss is `false` plus an untouched out-parameter, exactly
like a JSON accessor returning `NULL` for a missing key.

**`bool` is one byte** (C99 `_Bool` / C++ `bool`, never `int`) on both sides of
the boundary; `sizeof(bool)` is also reported by `kimix_api_layout_info()`.

**Lengths are BYTES of UTF-8**, never code points. C strings are NUL-terminated
UTF-8; wherever a function has a `_str` / `_n` spelling, `_str` takes a
NUL-terminated string and the plain spelling takes `(ptr, len)`.

**Borrowed vs transferred.** `KIMIX_BORROWED` pointers stay valid only until the
owning object is freed or mutated; `KIMIX_TRANSFER` hands ownership to the callee
(or to the caller, for a returned pointer). The rules section above and each
entry's `Ownership:` line say which is which.

**Platforms.** x64 and arm64 only (the platforms this project builds): one
calling convention per OS, `size_t` == pointer width.

**Thread-safety (contract rule 6 of `ffi_common.h`).** Every function is
re-entrant and thread-safe as long as the objects it is given are not shared
concurrently — the same rule as plain `malloc` plus STL containers. mimalloc
keeps a heap per thread; a thread this library did not create may bracket its
use with `kimix_mem_thread_init()` / `kimix_mem_thread_done()`. Individual
entries below only add a note where they deviate from that general rule.

**The ABI guard.** `KIMIX_API_ABI_VERSION` (currently `5u`) is bumped whenever
the exported surface changes in a way a compiled binding must know about. A
binding should assert once at load time:

```c
#include <api/kimix_api.h>
#include <stdlib.h>          /* abort() */

static void assert_kimix_abi(void) {
    if (kimix_api_abi_version() != KIMIX_API_ABI_VERSION) abort();
    kimix_layout_info li;
    if (kimix_api_layout_info(&li) != KIMIX_OK) abort();
    if (li.size_of_size_t != sizeof(size_t) || li.size_of_pointer != sizeof(void *) ||
        li.size_of_bool != 1 || li.vec_abi_bytes != KIMIX_VEC_BYTES ||
        li.vec_abi_align != KIMIX_VEC_ALIGN) abort();
}
```

A binding that never embeds `kimix_vec` only needs the version check; one that
does embed it should check `vec_abi_bytes` / `vec_abi_align` as above and compare
`vec_inner_bytes` against its own expectation once, at load time.

`kimix_api_layout_info()` reports the layout the *running library* actually has,
including `sizeof` / `alignof` of the C++ object inside a `kimix_vec`, so a
binding that embeds the placeholder never trusts the header alone.

**What ABI 3 changed** (2 → 3, with the Lua script sandbox's host surface). Three
reasons, and a binding built against 2 must be rebuilt, not merely reloaded:

- **Five new entry points** in `<api/ffi_lua.h>`: `kimix_lua_host_bind`,
  `kimix_lua_global_set`, `kimix_lua_globals_clear`, `kimix_lua_run_call`,
  `kimix_lua_last_host_calls` — the family went from 14 to 19.
- **`kimix_lua_limits` grew 88 → 96 bytes.** The three `uint32_t` host budgets
  (`max_host_calls`, `max_host_args`, `max_host_ret_values`) sit immediately after
  `max_result_depth`, so every field from `hook_granularity` on is 12 bytes further
  along than in ABI 2. The field MOVE is the break; the size alone is not.
- **`kimix_lua_value` is new**: 48 bytes on x64/arm64, the value type of the host
  surface (see the Lua section). `kimix_lua_result` is still 64 bytes.

`kimix_lua_default_limits()` reports the new defaults (10'000 host calls per run,
16 arguments, 16 results).

What ABI 4 changed (3 -> 4, with the QuickJS sandbox C ABI). One additive
reason, and a binding built against 3 may keep working but should pin 4 if it
uses the new area:

- Eight new entry points in `<api/ffi_qjs.h>`: `kimix_qjs_limits_default`,
  `kimix_qjs_status_name`, `kimix_qjs_sandbox_create`,
  `kimix_qjs_sandbox_destroy`, `kimix_qjs_sandbox_cancel`,
  `kimix_qjs_tool_bind`, `kimix_qjs_run` and `kimix_qjs_typescript_prepare`
  -- the family went from 0 to 8.
- Four new fixed-size POD structs: `kimix_qjs_limits` (112 bytes),
  `kimix_qjs_stats` (48 bytes), `kimix_qjs_value` (40 bytes) and
  `kimix_qjs_result` (120 bytes).
- No existing area, struct layout or field offset changed.

REMINDER: the in-process QuickJS library is for TRUSTED embedding only. It is
NOT an isolation boundary for untrusted PTC code; PTC runs in a throw-away
worker process behind `src/ptc`.

**What ABI 5 changed** (4 -> 5, QuickJS version queries + snapshot accessors).
One additive reason, and a binding built against 4 may keep working but should
pin 5 if it uses the new QuickJS surface:

- Two new entry points in `<api/ffi_qjs.h>`: `kimix_qjs_abi_version()` and
  `kimix_qjs_version_string()` (symmetry with the Lua family), plus four
  handle-snapshot accessors: `kimix_qjs_last_message`,
  `kimix_qjs_last_output`, `kimix_qjs_last_value_text` and
  `kimix_qjs_last_js`. The QuickJS family went from 8 to 14 entry points.
- The `last_*` accessors copy the result of the most recent
  `kimix_qjs_run` / `kimix_qjs_typescript_prepare` out of the handle WITHOUT
  re-executing the script or the TypeScript checker. The snapshot is valid
  until the next run/prepare, is untouched by a call rejected with
  `KIMIX_ERR_INVALID_ARG`, is cleared/updated by prepare (value/output cleared,
  JS set), and is empty on a fresh handle.
- No existing area, POD struct layout or field offset changed.

REMINDER: the in-process QuickJS library is for TRUSTED embedding only. It is
NOT an isolation boundary for untrusted PTC code; PTC runs in a throw-away
worker process behind `src/ptc`.

---

## Library and ABI queries — `<api/ffi_common.h>`

The basement: who is loaded, which ABI it speaks, and what a status code means.
Five functions; you need them at binding-initialisation time, and
`kimix_status_name()` whenever you surface an error to your own user.

### Version, status names and layout

#### `uint32_t kimix_api_abi_version(void)`
The ABI version this build of the library was compiled with — the value of `KIMIX_API_ABI_VERSION`. Compare it against the constant your binding was generated against.
- Wraps: the `KIMIX_API_ABI_VERSION` macro, returned as compiled into the image.
- Ownership: nothing to free.
- Errors: never fails.

| `kimix_api_version_string` | ABI | The `kimix-core` version string this library was built against, e.g. `"kimix 1.2.3"`. NUL-terminated UTF-8. |
| `kimix_canonical_json` | canonical | Deterministic canonical JSON: strict yyjson parse (raw numbers) + key-sorted, minified re-emit into a `kimix_vec`. |
| `kimix_canonical_json_str` | canonical | The NUL-terminated spelling of the same canonicalisation. |
| `kimix_fiber_run` | parallel |
- Ownership: static storage owned by the library — never free it; valid for the process lifetime.
- Errors: never fails.

#### `const char *kimix_api_build_info(void)`
A human-readable build stamp for bug reports: platform, architecture, build mode, compiler (`"windows x64 release msvc"` shape; the ABI number is `kimix_api_abi_version()`, not part of this string).
- Ownership: static storage — never free it.
- Errors: never fails.

#### `const char *kimix_status_name(KIMIX_IN kimix_status code)`
The textual name of a status code (`"KIMIX_OK"`, `"KIMIX_ERR_OUT_OF_MEMORY"`, …).
- Ownership: static storage — never free it.
- Errors: returns `NULL` for a value that is not one of the eight defined codes.

#### `kimix_status kimix_api_layout_info(KIMIX_OUT kimix_layout_info *out)`
Fills the POD `kimix_layout_info` (`abi_version`, `_reserved`, `size_of_size_t`, `size_of_pointer`, `size_of_bool`, `vec_abi_bytes`, `vec_abi_align`, `vec_inner_bytes`, `vec_inner_align`) with the layout facts of the running library.
- Ownership: `out` is caller-owned storage; every field is written on success. `_reserved` is always 0 — do not rely on it.
- Errors: `KIMIX_ERR_INVALID_ARG` when `out` is NULL.
- Notes: a binding that hard-codes a struct size should check this once at load time instead of trusting the header.

---

## Allocation — `<api/ffi_mem.h>` (`kimix_mem_*`)

The vendored mimalloc (3.5.2) behind stable names, so a binding can allocate its
own buffers on the very heap the library uses, hand them to the other areas, and
free everything through one family.

Every allocation entry point forwards to the **`kimix::allocate` / `kimix::deallocate`
gateway** (`src/core/memory.h`, implemented in `src/core/memory.cpp`) — the one place in
project code that calls the mimalloc family — so the FFI heap and the container heap are
literally the same call path, and a debug build configured with
`--kimix_memory_strict=true` sees FFI blocks in its exit-time leak report like any other.
`ffi_mem.cpp` still includes `<mimalloc.h>`, but only for the non-allocation calls it
re-exports (`MI_MALLOC_VERSION`, `mi_thread_init`/`mi_thread_done`, `mi_collect`,
`mi_is_redirected`); no `mi_*` name appears in the public header.

Side note for binding authors: because the vendored mimalloc objects are compiled
into this image with `MI_SHARED_LIB` + `MI_SHARED_LIB_EXPORT` (propagated by the
`mimalloc` target, see `src/ext/xmake.lua`), the DLL *also* exports the plain
`mi_malloc` / `mi_free` / ... names, plus the decorated `kimix::` core symbols.
They resolve if you need them, but they are an implementation detail: the stable,
documented surface is the `kimix_mem_*` family, and only that is covered by
`KIMIX_API_ABI_VERSION`.
Two global caveats from the header: **failures return `NULL`**, but this build
sets `MI_XMALLOC=1`, so a real exhaustion aborts the process unless the host
replaced mimalloc's error handler — check for NULL anyway, it is the promised
contract. And **size 0 is not an error**: `mi_malloc(0)` hands back a fresh
minimum-size block (never dereference it, still free it), and `mi_realloc(p, 0)`
shrinks to such a block instead of the C runtime's free-and-return-NULL.
Aligned calls take **`size` first, `alignment` second** (mimalloc's order, the
opposite of `posix_memalign`); only `kimix_mem_posix_memalign` keeps the posix
order. Alignment is a property of the block, not of a second heap: every block
here is freed with `kimix_mem_free`.

### Core allocation (the malloc family)

Returned blocks belong to the library heap and are released with
`kimix_mem_free()` — never with the caller's own `free()`.

#### `void *kimix_mem_malloc(size_t size)`
Allocates `size` uninitialised bytes.
- Wraps `kimix::allocate(size)` (mimalloc)
- Ownership: caller owns the block; free with `kimix_mem_free`.
- Errors: `NULL` on failure. `size == 0` still returns a fresh non-NULL minimum block (not dereferenceable, still freeable).

#### `void *kimix_mem_calloc(size_t count, size_t size)`
Allocates a zero-filled array of `count` elements of `size` bytes.
- Wraps `kimix::allocate_n(count, size)` (mimalloc) — same argument order, `count` first.
- Ownership: caller owns the block; free with `kimix_mem_free`.
- Errors: `NULL` on failure; an overflow of `count * size` fails like an out-of-memory (NULL, never a partial buffer).

#### `void *kimix_mem_zalloc(size_t size)`
Allocates `size` bytes filled with zero.
- Wraps `kimix::allocate_zeroed(size)` (mimalloc)
- Ownership: caller owns the block; free with `kimix_mem_free`.
- Errors: `NULL` on failure; `size == 0` behaves like `kimix_mem_malloc(0)`.

#### `void *kimix_mem_realloc(void *p, size_t newsize)`
Re-sizes a block, possibly moving it.
- Wraps `kimix::reallocate(p, newsize)` (mimalloc) — the `(p, size)` order of mimalloc/C.
- Ownership: on success the old block is consumed by the library heap and the returned pointer (which may differ from `p`) owns the buffer; on failure `p` is untouched and still owned by the caller. `p == NULL` behaves like `kimix_mem_malloc`. Free the result with `kimix_mem_free`.
- Errors: `NULL` on failure. `newsize == 0` shrinks to a zero-sized block and returns non-NULL — unlike the C runtime, it does not free-and-return-NULL.

#### `void *kimix_mem_expand(void *p, size_t newsize)`
Tries to resize in place; never copies and never silently falls back to a new block.
- Wraps `kimix::expand(p, newsize)` (mimalloc)
- Ownership: ownership never moves unless the call returned `p` for a shrink — then the caller owns the smaller view of the same block and frees it with `kimix_mem_free`.
- Errors: returns `p` when the block's usable size already covers `newsize` (grow or shrink), `NULL` when it does not, with `p` left completely intact and its content still valid, so the caller can fall back to `kimix_mem_realloc`. `p == NULL` returns `NULL`.
- Notes: discover the room available with `kimix_mem_usable_size`.

#### `void kimix_mem_free(void *p)`
Releases a block back to the library heap.
- Wraps `kimix::deallocate(p)` (mimalloc)
- Ownership: accepts any pointer returned by this area **or by another area of this library** (JSON writer strings, `kimix_vec_new()` storage, …). `p == NULL` is ignored.
- Errors: none (no return value).
- Notes: a wrong-heap pointer (the caller's own `malloc`, or a block from another build of this library) is UB; mimalloc validates the page pointer and reports it in secure/debug builds, the release build does not promise to catch it.

#### `char *kimix_mem_strdup(const char *s)`
Copies a NUL-terminated UTF-8 string onto the library heap.
- Wraps `kimix::duplicate_string(s)` (mimalloc)
- Ownership: the copy is caller-owned; free with `kimix_mem_free`.
- Errors: `NULL` for a NULL `s` (guarded explicitly) or on allocation failure.

#### `char *kimix_mem_strndup(const char *s, size_t n)`
Copies at most `n` bytes of `s` and always NUL-terminates the copy.
- Wraps `kimix::duplicate_string_n(s, n)` (mimalloc) — C `strndup` semantics: when `strlen(s) < n` only `strlen(s) + 1` bytes are allocated.
- Ownership: the copy is caller-owned; free with `kimix_mem_free`.
- Errors: `NULL` for a NULL `s`, on allocation failure, or for an over-long string.

### Aligned allocation

`alignment` must be a positive power of two; mimalloc's release build does **not**
diagnose a non-power-of-two alignment, so validating it is the caller's job. All
of these blocks are freed with `kimix_mem_free()`.

#### `void *kimix_mem_malloc_aligned(size_t size, size_t alignment)`
Allocates `size` bytes at an address that satisfies `alignment`.
- Wraps `kimix::allocate_aligned(size, alignment)` (mimalloc)
- Ownership: caller owns the block; free with `kimix_mem_free` (or `kimix_mem_free_aligned`).
- Errors: `NULL` on failure.

#### `void *kimix_mem_malloc_aligned_at(size_t size, size_t alignment, size_t offset)`
Allocates an offset-aligned block whose address `a` satisfies `a % alignment == offset % alignment`.
- Wraps `kimix::allocate_aligned_at(size, alignment, offset)` (mimalloc); the address `a` satisfies `(a + offset) % alignment == 0`
- Ownership: caller owns the block; free with `kimix_mem_free`.
- Errors: `NULL` on failure.

#### `void *kimix_mem_zalloc_aligned(size_t size, size_t alignment)`
Allocates `size` zero-filled bytes at an aligned address.
- Wraps `kimix::allocate_zeroed_aligned(size, alignment)` (mimalloc)
- Ownership: caller owns the block; free with `kimix_mem_free`.
- Errors: `NULL` on failure.

#### `void *kimix_mem_calloc_aligned(size_t count, size_t size, size_t alignment)`
Allocates an aligned, zero-filled array of `count` elements of `size` bytes.
- Wraps `kimix::allocate_n_aligned(count, size, alignment)` (mimalloc) — count, then element size, then alignment.
- Ownership: caller owns the block; free with `kimix_mem_free`.
- Errors: `NULL` on failure.

#### `void *kimix_mem_realloc_aligned(void *p, size_t newsize, size_t alignment)`
Re-sizes an aligned block, keeping the same alignment.
- Wraps `kimix::reallocate_aligned(p, newsize, alignment)` (mimalloc)
- Ownership: the old block is consumed on success and left intact on failure; `p == NULL` behaves like `kimix_mem_malloc_aligned`. Free the result with `kimix_mem_free`.
- Errors: `NULL` on failure.

#### `void kimix_mem_free_aligned(void *p, size_t alignment)`
Frees an aligned block, passing the alignment it was allocated with.
- Wraps `kimix::deallocate_aligned(p, alignment)` (mimalloc)
- Ownership: `p == NULL` is ignored.
- Errors: none.
- Notes: in mimalloc's release builds the `alignment` argument only feeds a debug assertion and the block is freed exactly like `kimix_mem_free()` would — this is documentation made executable.

#### `void kimix_mem_free_size(void *p, size_t size)`
Frees a block, passing the size originally requested.
- Wraps `kimix::deallocate_size(p, size)` (mimalloc)
- Ownership: `p == NULL` is ignored.
- Errors: none.
- Notes: `size` is a hint that selects the small-block fast path (`mi_free_small`) instead of re-deriving the page; a wrong-but-plausible size does not corrupt anything in release builds (the debug build reports mismatches).

### Size queries

#### `size_t kimix_mem_usable_size(const void *p)`
The real usable size of a block — the number of bytes that may be written to `p` (always >= the requested size).
- Wraps `kimix::usable_size(p)` (mimalloc)
- Ownership: nothing to free.
- Errors: `0` for `p == NULL` (guarded here; mimalloc treats NULL as 0 as well).
- Notes: the standard way to find out what `kimix_mem_expand()` can grow into. A pointer that is not a live block of this heap is UB.

#### `size_t kimix_mem_good_size(size_t size)`
The block size mimalloc would hand out for `size` (rounded up to a size class).
- Wraps `kimix::good_size(size)` (mimalloc)
- Ownership: nothing to free.
- Errors: never fails.
- Notes: use it to allocate in batches without per-block padding surprises.

### Zero-initialising re-allocation

Valid **only** on blocks that were originally allocated zero-initialised (`kimix_mem_calloc`, `kimix_mem_zalloc`, the aligned zero variants, or results of these two calls). Resizing memory that was never zero-initialised is a programming error mimalloc does not diagnose in release builds.

#### `void *kimix_mem_rezalloc(void *p, size_t newsize)`
Like `kimix_mem_realloc`, but the newly exposed tail bytes are zeroed.
- Wraps `kimix::reallocate_zeroed(p, newsize)` (mimalloc)
- Ownership: old block consumed on success, kept on failure; `p == NULL` acts as a zalloc. Free the result with `kimix_mem_free`.
- Errors: `NULL` on failure.

#### `void *kimix_mem_recalloc(void *p, size_t newcount, size_t size)`
The calloc-shaped `rezalloc`: resize the array to `newcount` elements of `size` bytes, zeroing the grown tail.
- Wraps `kimix::reallocate_n(p, newcount, size)` (mimalloc) — argument order `p`, `newcount`, `size`.
- Ownership: as `kimix_mem_rezalloc`; free with `kimix_mem_free`.
- Errors: `NULL` on failure.

### posix-shaped aligned allocation

#### `kimix_status kimix_mem_posix_memalign(void **p, size_t alignment, size_t size)`
`posix_memalign` with this library's error vocabulary.
- Wraps `kimix::allocate_aligned(size, alignment)` (mimalloc) after validating the posix rule itself; the `(p, alignment, size)` order is this entry point's own signature, because it mirrors the posix prototype 1:1.
- Ownership: the aligned block is written into `*p` on success and is caller-owned; free with `kimix_mem_free`.
- Errors: `KIMIX_ERR_INVALID_ARG` when `p` is NULL or `alignment` is not a power of two >= `sizeof(void *)` (the posix rule); `KIMIX_ERR_OUT_OF_MEMORY` when the allocation fails, leaving `*p` exactly untouched; `KIMIX_OK` otherwise.
- Notes: arguments are validated **before** entering mimalloc, so a malformed request cannot reach the MI_XMALLOC aborting error handler.

### Thread and heap management for foreign threads

mimalloc attaches a heap to every thread that allocates through it. A binding
driving foreign threads (a host thread pool, a scripting runtime, GC threads)
should bracket each thread's use: `kimix_mem_thread_init()` before the first
allocation, `kimix_mem_thread_done()` before the thread exits. Blocks still owned
by that heap are **not** freed by `thread_done`: they stay valid and freeable from
any thread until collected.

#### `void kimix_mem_thread_init(void)`
Registers a mimalloc heap for the calling thread.
- Wraps: `mi_thread_init()`
- Ownership: nothing to free.
- Errors: never fails; calling it twice on one thread is harmless.
- Notes: mimalloc calls it implicitly on first use — pre-register only to avoid a first-allocation hiccup or to re-register after `kimix_mem_thread_done()`.

#### `void kimix_mem_thread_done(void)`
Releases the calling thread's heap registration.
- Wraps: `mi_thread_done()`
- Ownership: still-live blocks remain valid and may be freed from any thread until the pages are collected.
- Errors: never fails.
- Notes: pair with `kimix_mem_thread_init()` before a foreign thread exits; the thread may keep using the library afterwards (the next allocation re-initialises implicitly, explicit re-init is the clean way).

#### `void kimix_mem_collect(bool force)`
Asks mimalloc to return cached/abandoned memory to the OS now.
- Wraps: `mi_collect(force)`
- Ownership: nothing to free.
- Errors: never fails.
- Notes: `true` performs a full (slower) collection including the thread's heap, `false` a cheap opportunistic pass. Safe from any thread; useful after a large burst of frees from foreign threads that never ran `kimix_mem_thread_done()`.

### Identity

#### `uint32_t kimix_mem_version(void)`
The mimalloc version number this library was built with, encoding `major * 10000 + minor * 100 + patch` (two decimal digits each) — `30502` is mimalloc 3.5.2.
- Wraps: the compile-time `MI_MALLOC_VERSION` macro of the vendored `mimalloc.h`, returned unchanged.
- Ownership: nothing to free.
- Errors: never fails.
- Notes: the `mi_*` code is compiled **into** this DLL, so there is no version skew — this is the version of the exact heap the caller's buffers live in. Assert on it once at load time; `kimix_mem_version_string()` gives the human form.

#### `const char *kimix_mem_version_string(void)`
The same version as text: `major.minor.patch` without leading zeros (`"3.5.2"` for `30502`).
- Wraps: compile-time decimal decomposition of `MI_MALLOC_VERSION` (the vendored header provides no `..._MAJOR/MINOR/PATCH` macros).
- Ownership: static storage owned by the library, valid for the process lifetime — never free it.
- Errors: never `NULL`, never fails.

#### `bool kimix_mem_is_redirected(void)`
True when mimalloc has taken over the process-wide allocator, i.e. the host's libc `malloc`/`free` (or the Windows heap) is redirected into this same heap.
- Wraps: `mi_is_redirected()`
- Ownership: nothing to free.
- Errors: never fails.
- Notes: this library is built with `MI_WIN_NOREDIRECT` on Windows, so the normal answer there is `false` — only memory obtained through `kimix_mem_*` or the library itself is mimalloc. Where an override is compiled in it may return `true`, in which case even the caller's own malloc traffic shares this heap.

### Raw block operations (copy / move / swap / fill / compare / search)

The C `<string.h>` vocabulary (`memcpy` / `memmove` / `memset` / `memcmp` / `memchr`)
applied to any memory — a library-heap block or the caller's own buffer.
Nothing here allocates, frees, or transfers ownership, and none of these
touch the debug-build leak tracker. All ranges are byte counts. Every entry
is NULL-safe only for `n == 0` (the C contract: when nothing is read or
written, any pointer value is acceptable); a NULL pointer with `n > 0` is UB,
deliberately not turned into an error return — exactly as with the C
functions these map to. `kimix_mem_copy` requires disjoint ranges;
`kimix_mem_move` is overlap-safe in either direction; `kimix_mem_swap`
requires disjoint ranges (`a == b` is a no-op).

#### `void kimix_mem_copy(void *dst, const void *src, size_t n)`
Copies `n` bytes from `src` to `dst`.
- Wraps: `memcpy` semantics — the ranges must NOT overlap (use `kimix_mem_move` when they might).
- Ownership: both ranges stay with the caller; nothing is allocated.
- Errors: none (void return). `n == 0` is a no-op for any pointer values.

#### `void kimix_mem_move(void *dst, const void *src, size_t n)`
Copies `n` bytes from `src` to `dst`, overlap-safe in either direction.
- Wraps: `memmove` semantics.
- Ownership: both ranges stay with the caller; nothing is allocated.
- Errors: none (void return). `n == 0` is a no-op for any pointer values.

#### `void kimix_mem_swap(void *a, void *b, size_t n)`
Exchanges the `n` bytes at `a` and `b` in place, element by element — no scratch block, so it allocates nothing and is safe even from a foreign thread that never registered with the heap.
- Ownership: both ranges stay with the caller.
- Errors: none (void return). `a == b` is a no-op; overlapping-but-unequal ranges are UB (same contract as a hand-rolled exchange loop).

#### `void kimix_mem_set(void *dst, int byte, size_t n)`
Sets `n` bytes at `dst` to `(unsigned char)byte`.
- Wraps: `memset` semantics.
- Ownership: the range stays with the caller; nothing is allocated.
- Errors: none (void return). `n == 0` is a no-op for any pointer value.

#### `void kimix_mem_zero(void *dst, size_t n)`
Zeros `n` bytes at `dst` — the common `kimix_mem_set(dst, 0, n)` case spelled out.
- Wraps: `memset(dst, 0, n)`.
- Ownership: the range stays with the caller; nothing is allocated.
- Errors: none (void return). `n == 0` is a no-op for any pointer value.

#### `int kimix_mem_compare(const void *a, const void *b, size_t n)`
Lexicographic byte comparison of `a` and `b` over `n` bytes.
- Wraps: `memcmp` semantics, normalised to a strict `-1` / `0` / `+1` so a binding sees exactly one of three values instead of `memcmp`'s arbitrary sign and magnitude.
- Ownership: both ranges stay with the caller; nothing is allocated.
- Errors: none (int return). `n == 0` compares equal (`0`) without touching the pointers.

#### `bool kimix_mem_equals(const void *a, const void *b, size_t n)`
True when all `n` bytes are equal — the `kimix_mem_compare(a, b, n) == 0` common case spelled out.
- Ownership: both ranges stay with the caller; nothing is allocated.
- Errors: never fails. `n == 0` returns true without touching the pointers.

#### `size_t kimix_mem_find_byte(const void *p, size_t n, unsigned char byte)`
Offset of the first occurrence of `byte` within the first `n` bytes of `p`.
- Wraps: `memchr` with an offset result: returns the byte offset on a hit, `(size_t)-1` when the byte is absent — so "not found" can never be confused with "found at offset 0" the way a NULL return could.
- Ownership: the range stays with the caller; nothing is allocated.
- Errors: never fails; `(size_t)-1` means "not in the first `n` bytes". `n == 0` returns `(size_t)-1` without touching the pointer.

#### `size_t kimix_mem_count_byte(const void *p, size_t n, unsigned char byte)`
The number of occurrences of `byte` within the first `n` bytes of `p`.
- Ownership: the range stays with the caller; nothing is allocated.
- Errors: never fails; `0` means "none". `n == 0` returns `0` without touching the pointer.


---

## Byte vectors — `<api/ffi_vec.h>` (`kimix_vec_*`)

`kimix::vector<std::byte>` — the mimalloc-backed growable byte buffer of
`src/core/stl/vector.h` — exported as an **inline placeholder object** the caller
stores in its own memory (a struct field, an array element, a stack slot) instead
of a heap handle plus a dereference in every call. `sizeof` and `alignof` of that
C++ object are compile-time constants of the library build, which is what makes
embedding legal. The placeholder is 64 bytes wide and 16-byte aligned:

```c
#define KIMIX_VEC_BYTES 64u
#define KIMIX_VEC_ALIGN 16u
typedef struct kimix_vec {
    KIMIX_ALIGNAS(KIMIX_VEC_ALIGN) unsigned char _storage[KIMIX_VEC_BYTES];
} kimix_vec;
```

Inside the library, `api/detail.h` + `ffi_vec.cpp` do the object surgery: each
entry point reads an 8-byte **guard word** at the tail of `_storage`
(`k_vec_live_guard == "KIX_VECT"`, `k_vec_dead_guard == 0`) through
`std::memcpy`, and only when it says "live" does it re-derive the C++ object from
the raw storage bytes with `std::launder(reinterpret_cast<vector<std::byte> *>(_storage))`.
Construction is placement `new` into the storage, destruction is the explicit
`~vector()` plus clearing the guard. Consequences for a binding:

* the RAII pair is **mandatory**: `init` … use … `destroy`, exactly once each;
* touching a never-initialised or already-destroyed placeholder returns
  `KIMIX_ERR_INVALID_STATE` (or the neutral value) instead of corrupting memory —
  a memset-to-zero placeholder is "raw storage", stack garbage is "raw storage";
* `ffi_vec.cpp` `static_assert`s freeze the ABI: `sizeof(kimix_vec) == KIMIX_VEC_BYTES`,
  `alignof(kimix_vec) == KIMIX_VEC_ALIGN`, `sizeof(vector) + 8 <= KIMIX_VEC_BYTES`,
  `alignof(vector) <= KIMIX_VEC_ALIGN`, the guard slot not overlapping the object,
  `sizeof/alignof(vector<char>) == sizeof/alignof(vector<std::byte>)` (the
  `ffi_repair` bridge), `sizeof(std::byte) == sizeof(char) == 1`, and
  `KIMIX_VEC_BYTES == 64u && KIMIX_VEC_ALIGN == 16u`. If one ever fires, the fix
  is to raise `KIMIX_VEC_BYTES` (and `KIMIX_API_ABI_VERSION`), never to shrink the
  object — which is why the numbers are generous, not `sizeof` exactly: an MSVC
  `_ITERATOR_DEBUG_LEVEL=2` build stores a debug proxy pointer (40 bytes) where
  libstdc++ release needs 24.
* **moves are the only cheap transfer**: a moved-from placeholder stays
  initialised and valid but empty, and still has to be destroyed exactly once.
  Copying the raw bytes of a placeholder is *not* a copy of the vector — use
  `kimix_vec_copy_init()`.
* these calls never report `KIMIX_ERR_OUT_OF_MEMORY` for the vector's own buffer:
  `kimix::allocator` reports exhaustion by calling `kimix::allocation_failure()`
  and aborting (no exceptions in this build, so `std::bad_alloc` never unwinds into
  this FFI). The code is still listed because it does apply to the heap helpers
  (`kimix_vec_new*`), which allocate the placeholder storage with `kimix::allocate_aligned` and
  can genuinely fail.

Callers may embed the placeholder in any struct, array or stack slot and may
`memset` it to zero to get raw storage, but must **never read `_storage`** and
must not treat a raw byte copy as a copy of the vector. `KIMIX_ALIGNAS(N)` maps
`alignas` / `_Alignas` / `__declspec(align(N))` / `__attribute__((aligned(N)))` to
the right spelling per compiler, and `KIMIX_VEC_SIZEOF` is
`((size_t)sizeof(kimix_vec))` as the caller sees it.

### ABI facts

#### `size_t kimix_vec_abi_bytes(void)`
The fixed inline-storage size a caller must reserve (`KIMIX_VEC_BYTES`, 64).
- Ownership: nothing to free.
- Errors: never fails.

#### `size_t kimix_vec_abi_align(void)`
The fixed alignment a caller must give the placeholder (`KIMIX_VEC_ALIGN`, 16).
- Ownership: nothing to free.
- Errors: never fails.

#### `size_t kimix_vec_inner_bytes(void)`
`sizeof` of the C++ `kimix::vector<std::byte>` the library actually constructs inside the storage.
- Ownership: nothing to free.
- Errors: never fails.
- Notes: must always be `<= kimix_vec_abi_bytes()`; a change here means the STL or the debug-iterator level changed under you.

#### `size_t kimix_vec_inner_align(void)`
`alignof` of that C++ object.
- Ownership: nothing to free.
- Errors: never fails.
- Notes: must always be `<= kimix_vec_abi_align()`.

#### `bool kimix_vec_is_initialized(KIMIX_IN const kimix_vec *v)`
True when `v` currently holds a live C++ vector (initialised and not yet destroyed).
- Ownership: `v` stays caller-owned; nothing is read out of it but the guard word.
- Errors: `false` for a NULL `v`.
- Notes: every other `kimix_vec_*` call performs this check itself, so this exists for your own teardown assertions.

### Construction and destruction (the RAII pair)

#### `kimix_status kimix_vec_default_init(KIMIX_OUT kimix_vec *v)`
Constructs an EMPTY vector in `v`.
- Wraps: `new (storage) std::vector<std::byte>()`
- Ownership: `v` must be raw storage — not yet initialised, or memset to zero. On success `v` holds a live vector that must be destroyed exactly once with `kimix_vec_destroy`.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `v`; `KIMIX_ERR_INVALID_STATE` when `v` already holds a live vector (constructing again would leak its buffer).

#### `kimix_status kimix_vec_init_from(KIMIX_OUT kimix_vec *v, KIMIX_IN const void *data, size_t len)`
Constructs `v` as a copy of the bytes `[data, data + len)`.
- Wraps: `new (storage) std::vector<std::byte>(first, last)`
- Ownership: `data` is read during the call only; the buffer the vector allocates belongs to the library heap. Same pre-conditions as `kimix_vec_default_init`.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `v` or a NULL `data` with `len > 0`; `KIMIX_ERR_INVALID_STATE` when `v` already holds a live vector.

#### `kimix_status kimix_vec_copy_init(KIMIX_OUT kimix_vec *dst, KIMIX_IN const kimix_vec *src)`
Constructs `dst` (raw storage) as a deep **copy** of the live vector `src`.
- Wraps: `new (storage) std::vector<std::byte>(*src)`
- Ownership: allocates `len(src)` bytes on the library heap; `dst` must be destroyed once. `src` is unchanged.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL argument; `KIMIX_ERR_INVALID_STATE` when `src` is not live or `dst` is not raw storage.

#### `kimix_status kimix_vec_move_init(KIMIX_OUT kimix_vec *dst, KIMIX_TRANSFER kimix_vec *src)`
Constructs `dst` (raw storage) by **moving** the live vector `src`.
- Wraps: `new (storage) std::vector<std::byte>(std::move(*src))`
- Ownership: the buffer pointer travels with the move, so it stays owned by the heap that made it. After success `src` is still initialised and valid but empty, and must still be destroyed exactly once.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL argument, for `dst == src` (moving an object onto itself), or when `src` is not live; `KIMIX_ERR_INVALID_STATE` when `dst` is not raw storage.

#### `kimix_status kimix_vec_destroy(KIMIX_IN_OUT kimix_vec *v)`
Destroys the vector in `v` and releases its buffer to the library heap.
- Wraps: `v->~vector()` plus clearing the guard word.
- Ownership: after this the placeholder is raw storage again and may be re-initialised.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `v`; `KIMIX_ERR_INVALID_STATE` — touching nothing — when `v` was never initialised or already destroyed.

### Assignment (both sides must already hold a live vector)

#### `kimix_status kimix_vec_assign(KIMIX_IN_OUT kimix_vec *dst, KIMIX_IN const kimix_vec *src)`
`dst = *src` — a deep copy.
- Wraps: `std::vector::operator=` (copy)
- Ownership: `dst`'s old content is released on the library heap; both placeholders stay live and each is still destroyed once.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL argument; `KIMIX_ERR_INVALID_STATE` when either side is not a live vector.

#### `kimix_status kimix_vec_move_assign(KIMIX_IN_OUT kimix_vec *dst, KIMIX_TRANSFER kimix_vec *src)`
`dst = std::move(*src)`.
- Wraps: `std::vector::operator=` (move)
- Ownership: `dst`'s old content is freed, `src` becomes empty but stays initialised (and destroyable).
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL argument or `dst == src`; `KIMIX_ERR_INVALID_STATE` when either side is not a live vector.

#### `kimix_status kimix_vec_assign_bytes(KIMIX_IN_OUT kimix_vec *v, KIMIX_IN const void *data, size_t len)`
Replaces the content with the bytes `[data, data + len)`.
- Wraps: `std::vector::assign(first, last)`
- Ownership: `data` is read during the call; the old buffer returns to the library heap.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `data` with `len > 0`; `KIMIX_ERR_INVALID_STATE` for a dead placeholder.

### Observation

#### `size_t kimix_vec_size(KIMIX_IN const kimix_vec *v)`
The number of bytes stored (0 for an empty vector).
- Wraps: `std::vector::size()`
- Ownership: nothing to free.
- Errors: `(size_t)-1` when `v` is NULL or not initialised — an out-of-band size no buffer can ever have.

#### `size_t kimix_vec_capacity(KIMIX_IN const kimix_vec *v)`
The allocated capacity in bytes.
- Wraps: `std::vector::capacity()`
- Ownership: nothing to free.
- Errors: `(size_t)-1` on an invalid `v`.

#### `bool kimix_vec_empty(KIMIX_IN const kimix_vec *v)`
True when `size() == 0`.
- Wraps: `std::vector::empty()`
- Ownership: nothing to free.
- Errors: `false` on an invalid `v` (so a dead placeholder also reads as "empty" — use `kimix_vec_is_initialized` to tell).

#### `unsigned char *kimix_vec_data(KIMIX_BORROWED kimix_vec *v)`
The pointer to the contiguous bytes.
- Wraps: `std::vector::data()`
- Ownership: BORROWED from the vector: valid until any call that resizes, reserves, assigns or destroys it. NULL for an invalid `v`, and — as with `std::vector` — also for an empty vector, whose pointer must not be dereferenced.
- Errors: no status; NULL is the only failure signal.

#### `kimix_status kimix_vec_at(KIMIX_BORROWED kimix_vec *v, size_t index, KIMIX_OUT unsigned char **out)`
Bounds-checked element address: `*out == &data()[index]`.
- Wraps: range check plus `data() + index`
- Ownership: `*out` is BORROWED from `v`, with the same invalidation rule as `kimix_vec_data`. `out` is written only on success (`*out` is neutralised to NULL first).
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `out`; `KIMIX_ERR_OUT_OF_RANGE` when `index >= size()`; `KIMIX_ERR_INVALID_ARG` / `KIMIX_ERR_INVALID_STATE` on a NULL / dead `v`.

#### `kimix_status kimix_vec_read(KIMIX_IN const kimix_vec *v, size_t offset, KIMIX_OUT void *dst, size_t len)`
Copies `len` bytes **out of** the vector starting at `offset`.
- Wraps: `std::memcpy` from `data() + offset`
- Ownership: `dst` is caller-owned memory; the vector is not modified.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `dst` with `len > 0`; `KIMIX_ERR_OUT_OF_RANGE` unless the whole `[offset, offset + len)` lies inside the vector (resize/reserve first); `KIMIX_ERR_INVALID_ARG` / `KIMIX_ERR_INVALID_STATE` on a NULL / dead `v`.

#### `kimix_status kimix_vec_write(KIMIX_IN_OUT kimix_vec *v, size_t offset, KIMIX_IN const void *src, size_t len)`
Copies `len` bytes **into** the vector starting at `offset` — it never grows the vector.
- Wraps: `std::memcpy` into `data() + offset`
- Ownership: `src` is read during the call; `v` keeps its own buffer.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `src` with `len > 0`; `KIMIX_ERR_OUT_OF_RANGE` unless the whole range lies inside the vector; `KIMIX_ERR_INVALID_ARG` / `KIMIX_ERR_INVALID_STATE` on a NULL / dead `v`.

#### `kimix_status kimix_vec_equals(KIMIX_IN const kimix_vec *a, KIMIX_IN const kimix_vec *b, KIMIX_OUT bool *out_equal)`
Element-wise equality of two vectors (size and content).
- Wraps: `std::vector::operator==`
- Ownership: both operands are read only. `*out_equal` is written (1/0) on success.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `out_equal` (it is pre-set to `false`); `KIMIX_ERR_INVALID_ARG` / `KIMIX_ERR_INVALID_STATE` for a NULL / dead `a` or `b`.

### Modification

Every one of these may reallocate and therefore invalidates a previously returned
`kimix_vec_data()` / `kimix_vec_at()` pointer.

#### `kimix_status kimix_vec_resize(KIMIX_IN_OUT kimix_vec *v, size_t n)`
`v.resize(n)` — grows with zero bytes or shrinks.
- Wraps: `std::vector::resize(n)`
- Ownership: size becomes `n`; capacity may grow.
- Errors: `KIMIX_ERR_INVALID_ARG` / `KIMIX_ERR_INVALID_STATE` on a NULL / dead `v`.

#### `kimix_status kimix_vec_resize_fill(KIMIX_IN_OUT kimix_vec *v, size_t n, unsigned char fill)`
`v.resize(n, fill)` — grows with `fill` bytes instead of zeros.
- Wraps: `std::vector::resize(n, value)`
- Ownership: as `kimix_vec_resize`.
- Errors: `KIMIX_ERR_INVALID_ARG` / `KIMIX_ERR_INVALID_STATE` on a NULL / dead `v`.

#### `kimix_status kimix_vec_reserve(KIMIX_IN_OUT kimix_vec *v, size_t n)`
`v.reserve(n)` — capacity only, size unchanged; may reallocate.
- Wraps: `std::vector::reserve(n)`
- Ownership: as `kimix_vec_resize`.
- Errors: `KIMIX_ERR_INVALID_ARG` / `KIMIX_ERR_INVALID_STATE` on a NULL / dead `v`.

#### `kimix_status kimix_vec_shrink_to_fit(KIMIX_IN_OUT kimix_vec *v)`
`v.shrink_to_fit()` — release unused capacity.
- Wraps: `std::vector::shrink_to_fit()`
- Ownership: may move the buffer; the old one returns to the library heap.
- Errors: `KIMIX_ERR_INVALID_ARG` / `KIMIX_ERR_INVALID_STATE` on a NULL / dead `v`.

#### `kimix_status kimix_vec_clear(KIMIX_IN_OUT kimix_vec *v)`
`v.clear()` — size becomes 0, capacity is kept.
- Wraps: `std::vector::clear()`
- Ownership: the buffer stays allocated in the vector.
- Errors: `KIMIX_ERR_INVALID_ARG` / `KIMIX_ERR_INVALID_STATE` on a NULL / dead `v`.

#### `kimix_status kimix_vec_push_back(KIMIX_IN_OUT kimix_vec *v, unsigned char b)`
`v.push_back(b)` — append one byte.
- Wraps: `std::vector::push_back(value)`
- Ownership: as above.
- Errors: `KIMIX_ERR_INVALID_ARG` / `KIMIX_ERR_INVALID_STATE` on a NULL / dead `v`.

#### `kimix_status kimix_vec_pop_back(KIMIX_IN_OUT kimix_vec *v)`
`v.pop_back()` — remove the last byte.
- Wraps: `std::vector::pop_back()`
- Ownership: size decreases by one.
- Errors: `KIMIX_ERR_OUT_OF_RANGE` when the vector is empty; `KIMIX_ERR_INVALID_ARG` / `KIMIX_ERR_INVALID_STATE` on a NULL / dead `v`.

#### `kimix_status kimix_vec_append(KIMIX_IN_OUT kimix_vec *v, KIMIX_IN const void *data, size_t len)`
Appends the bytes `[data, data + len)` at the end.
- Wraps: `std::vector::insert(end(), first, last)`
- Ownership: `data` is read during the call only.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `data` with `len > 0`; `KIMIX_ERR_INVALID_ARG` / `KIMIX_ERR_INVALID_STATE` on a NULL / dead `v`. `len == 0` succeeds without touching anything.

#### `kimix_status kimix_vec_append_utf16(KIMIX_IN_OUT kimix_vec *v, KIMIX_IN const uint16_t *utf16, size_t count)`
Decodes the UTF-16 code units `[utf16, utf16 + count)` (BMP characters plus surrogate pairs) and appends their UTF-8 encoding to the vector.
- Wraps: a two-pass strict transcoder in `ffi_vec.cpp` (`utf16_measure()` then `utf16_encode()`), appending through `std::vector::reserve` + `resize` — the insert-at-end shape of `kimix_vec_append()` with the transcoding step in front of it. Nothing in kimix-core does this job (core converts narrow <-> wide only through Win32 `MultiByteToWideChar`, and `runtime/common/utf8.h` is UTF-8-only and belongs to another library), so the encoder lives here, and it writes standard RFC 3629 shortest form: no overlongs, no CESU-8-style escaping of surrogates.
- Ownership: `utf16` is caller-owned input read during the call; `v` keeps its own buffer, which may move (a previously returned `kimix_vec_data()` is invalidated like by any growing call).
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `v`, for a NULL `utf16` with `count > 0`, or for a `count` whose worst case (3 bytes per unit) would overflow `size_t`; `KIMIX_ERR_INVALID_ARG` / `KIMIX_ERR_INVALID_STATE` on a NULL / dead `v`; `KIMIX_ERR_INVALID_INPUT` when the range holds an unpaired surrogate — then the vector is left exactly as it was. Never `KIMIX_ERR_OUT_OF_MEMORY`.
- Notes: `count` counts 16-bit CODE UNITS, not bytes and not code points: a surrogate pair is 2 units and yields 4 bytes, so the output length is between `count` and 3*`count` bytes. The first pass validates and measures without touching the vector, which is what makes "rejected input changes nothing" implementable without a rollback or a scratch buffer. This is the call a UTF-16 host (.NET, Java, the Win32 wide APIs) uses to hand text over without first materialising a managed UTF-8 staging copy of it.

#### `kimix_status kimix_vec_insert(KIMIX_IN_OUT kimix_vec *v, size_t index, KIMIX_IN const void *data, size_t len)`
Inserts the bytes `[data, data + len)` **before** `index`.
- Wraps: `std::vector::insert(begin() + index, first, last)`
- Ownership: `data` is read during the call only.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `data` with `len > 0`; `KIMIX_ERR_OUT_OF_RANGE` when `index > size()` (so `index == size()` appends); `KIMIX_ERR_INVALID_ARG` / `KIMIX_ERR_INVALID_STATE` on a NULL / dead `v`.

#### `kimix_status kimix_vec_erase(KIMIX_IN_OUT kimix_vec *v, size_t index, size_t len)`
Removes the byte range `[index, index + len)`.
- Wraps: `std::vector::erase(begin() + index, begin() + index + len)`
- Ownership: size shrinks by `len`; capacity is kept.
- Errors: `KIMIX_ERR_OUT_OF_RANGE` when the range is not inside the vector (`len` may be 0); `KIMIX_ERR_INVALID_ARG` / `KIMIX_ERR_INVALID_STATE` on a NULL / dead `v`.

#### `kimix_status kimix_vec_swap(KIMIX_IN_OUT kimix_vec *a, KIMIX_IN_OUT kimix_vec *b)`
Swaps the two vectors' buffers in O(1).
- Wraps: `std::vector::swap(other)`
- Ownership: both placeholders stay initialised, neither is copied and no allocation happens; each keeps being destroyed exactly once by its own owner.
- Errors: `KIMIX_ERR_INVALID_ARG` / `KIMIX_ERR_INVALID_STATE` on a NULL / dead `a` or `b`.

### Heap convenience (a handle instead of inline storage)

#### `kimix_vec *kimix_vec_new(void)`
Allocates one placeholder on the library heap and default-constructs an empty vector in it.
- Wraps `kimix::allocate_aligned(KIMIX_VEC_BYTES, KIMIX_VEC_ALIGN)` (mimalloc; the header describes it as `kimix_mem_malloc_aligned()`) plus the placement construction of `kimix_vec_default_init`.
- Ownership: the caller owns the handle and must release it with `kimix_vec_free()`.
- Errors: `NULL` on allocation failure.
- Notes: the storage is allocated with the placeholder's 16-byte alignment because it holds an over-aligned C++ object — a plain `kimix_mem_malloc` block is not a valid substitute.

#### `kimix_vec *kimix_vec_new_from(KIMIX_IN const void *data, size_t len)`
Same, but initialised with the bytes `[data, data + len)`.
- Wraps: `kimix_vec_new()` plus `std::vector::assign(first, last)` on the fresh object.
- Ownership: release with `kimix_vec_free()`.
- Errors: `NULL` on allocation failure or a NULL `data` with `len > 0`.

#### `void kimix_vec_free(KIMIX_TRANSFER kimix_vec *v)`
Destroys the vector and releases the placeholder storage.
- Wraps the explicit `~vector()` of `kimix_vec_destroy` plus `kimix::deallocate(v)` (mimalloc).
- Ownership: `v` must have come from `kimix_vec_new()` / `kimix_vec_new_from()` (or `kimix_repair_new()`); a stack-allocated placeholder must be released with `kimix_vec_destroy()`. NULL is ignored.
- Errors: none (no return value); a placeholder whose guard already says "dead" simply is not destroyed twice, and its storage is still returned to the heap.

---

## Byte maps — `<api/ffi_map.h>` (`kimix_map_*`)

An **opaque `uint64 -> uint64` hash map behind a handle**: the object is a
`kimix::unordered_map<uint64_t, uint64_t>` (`src/core/stl/unordered_map.h` — the
ankerl dense table of `core/stl/unordered_dense.h` bound to `kimix::hash`,
`std::equal_to<>`, `kimix::allocator` and `kimix::vector` storage), created by
`kimix_map_new()` on this library's mimalloc heap and released by exactly one
`kimix_map_free()`. Keys and values are plain scalars, so nothing but a handle and
`uint64_t`s ever crosses the boundary: no lengths to pair with pointers, no
borrowed buffer whose lifetime a binding has to model. The intended content is a
digest table — content hash -> id / count / offset — which is why a key is already
a 64-bit hash; the container still mixes it (`kimix::hash` is not tagged
`is_avalanching`, so `mixed_hash()` in `core/stl/unordered_dense.h` applies the
table's own wyhash on top of it — one extra integer mix per lookup, and the
distribution guarantee stays with the table).

**Why a handle and not an inline placeholder** like `kimix_vec`: the table owns TWO
heap arrays (the hole-free dense vector of entries and the bucket index), and both
are reallocated as a unit whenever the map grows. The C++ object is not the
interesting part — the storage is — so the area exposes one pointer and keeps the
object's size a private detail of the library build, exactly like
`kimix_yyjson_doc` / `kimix_yyjson_val` do. Embedding it in caller memory (the
`ffi_vec.h` trick) would freeze an ABI-relevant layout for no benefit.

**Neutral values, as everywhere in this library.** `kimix_map_get`,
`kimix_map_remove` and `kimix_map_contains` answer `false`, `kimix_map_size` and
`kimix_map_allocated_count` answer `0`, and every status-returning call answers
`KIMIX_ERR_INVALID_ARG` for a NULL handle. A lookup miss leaves `*out_value`
untouched, so a caller's own sentinel survives it; a NULL `out_value` is reported
the same way a miss is (`false`), because there is no status code on that call to
report it with.

**Threading.** One map is a plain container: concurrent mutation of the SAME map is
not supported (contract rule 6). Distinct maps are fully independent, which is what
lets the per-handle byte ledger be summed from any thread.

### Iteration order — what `kimix_map_entry_at()` actually guarantees

The container stores every entry in ONE hole-free dense vector (`m_values`, its own
comment in `core/stl/unordered_dense.h`) and iterates that vector, so `entry_at(i)`
is literally `m_values[i]`. Read off the implementation, the guarantees are:

| operation | effect on the walk |
|---|---|
| insert a NEW key | appended at the end => the walk is insertion order |
| `kimix_map_set()` of an EXISTING key | assigned in place: the entry keeps its index, no rehash, no move |
| `kimix_map_reserve()` / the container's own rehash | only the bucket index is rebuilt; the value array is relocated with its order intact |
| `kimix_map_remove()` | **reorders**: the backward-shift delete moves the LAST entry into the hole and pops the back, so an index at or above the hole may name a different pair afterwards |
| `kimix_map_clear()` | empties the array; the next insertions start a fresh insertion order |

So: a walk is an insertion-ordered snapshot as long as nothing is removed, and a
permutation of the survivors once something is. Never cache a dense index across a
`kimix_map_remove()`. The walk is never hash order.

### Entry points

#### `kimix_map *kimix_map_new(void)`
Creates an empty map on the library heap. Allocates nothing but the object itself: the dense array and the bucket index arrive with the first growth.
- Wraps `kimix::allocate_aligned(sizeof(kimix_map), alignof(kimix_map))` (mimalloc) plus placement construction of `{kimix::unordered_map<uint64_t,uint64_t>, dense_capacity = 0}`.
- Ownership: the caller owns the handle and must release it with `kimix_map_free()`; every array the map later allocates comes from the same heap.
- Errors: `NULL` on allocation failure (the only entry point of the area that can report one; `kimix::allocator` itself aborts instead of throwing).

#### `void kimix_map_free(KIMIX_TRANSFER kimix_map *map)`
Destroys the map and returns the object plus both of its arrays to the library heap.
- Wraps the explicit destructor of the container (which deallocates through `kimix::allocator` / `kimix::vector`, i.e. the same gateway) followed by `kimix::deallocate(map)`.
- Ownership: `map` must have come from `kimix_map_new()`. NULL is ignored, so a cleanup path may call it unconditionally. After the call the pointer is dangling and `kimix_map_allocated_count()` of a NULL handle is 0 — the point a leak ledger closes on.
- Errors: none (no return value); freeing twice is undefined behaviour, like freeing any object twice.

#### `kimix_status kimix_map_reserve(KIMIX_IN_OUT kimix_map *map, uint64_t count)`
Reserves room for `count` entries so a caller that knows the cardinality pays for one growth instead of `log2(n)` of them.
- Wraps: `kimix::unordered_map::reserve(n)` — `m_values.reserve(n)` plus the bucket-index sizing the table derives from `n` — driven by the FFI's own doubling ladder (see `map_reserve_slots()` in `ffi_map.cpp`).
- Ownership: grows the two internal arrays; the old ones return to the library heap. Entries keep their identity and their order through the call.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `map`, `KIMIX_OK` otherwise.
- Notes: like `std::vector::reserve` it only ever GROWS — a `count` at or below what the map already holds (or `0`) is a successful no-op, and nothing releases capacity before `kimix_map_free()`. The recorded capacity is always 0 or a power of two >= 8, which is what makes `kimix_map_allocated_count()` reproducible from the call sequence alone.

#### `kimix_status kimix_map_clear(KIMIX_IN_OUT kimix_map *map)`
Removes every entry in O(n).
- Wraps: `std::unordered_map::clear()` on the container (`m_values.clear()` + a memset of the bucket index).
- Ownership: releases NOTHING — the reserved capacity and the bucket array are kept for reuse, so `kimix_map_allocated_count()` is unchanged afterwards (unlike the `kimix_vec` case, no `shrink` entry point exists here).
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `map`, `KIMIX_OK` otherwise.

#### `kimix_status kimix_map_set(KIMIX_IN_OUT kimix_map *map, uint64_t key, uint64_t value)`
Insert-or-overwrite: after the call the map holds `value` under `key`.
- Wraps: `map::operator[](key) = value` (the table's `try_emplace(key).first->second`), preceded by the FFI's capacity check so the append never reallocates behind the recorded capacity.
- Ownership: a new key is appended to the dense array; an existing key is overwritten in place and keeps its `entry_at()` index.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `map`, `KIMIX_OK` otherwise.

#### `bool kimix_map_get(KIMIX_IN const kimix_map *map, uint64_t key, KIMIX_OUT uint64_t *out_value)`
Looks `key` up.
- Wraps: `map::find(key)` over the bucket index, reading the dense entry it points at.
- Ownership: a hit writes `*out_value` and returns `true`; a miss writes NOTHING and returns `false`, so the caller's pre-initialised sentinel survives. `map` is borrowed and unmodified.
- Errors: none — this is a neutral-value call. `false` for a NULL `map` and for a NULL `out_value` ("no value delivered" is the same answer either way; a caller that must tell the cases apart checks its handle first).

#### `bool kimix_map_remove(KIMIX_IN_OUT kimix_map *map, uint64_t key)`
Removes `key` when present.
- Wraps: `map::erase(key)`, whose backward-shift delete also repairs the bucket index and moves the last dense entry into the hole.
- Ownership: returns `true` when an entry was erased, `false` when there was nothing to erase (and for a NULL `map`). Capacity is kept.
- Errors: none (neutral value).
- Notes: reorders the walk — see the iteration-order table above.

#### `bool kimix_map_contains(KIMIX_IN const kimix_map *map, uint64_t key)`
Whether `key` is present.
- Wraps: `map::find(key) != map::end()`.
- Ownership: reads only.
- Errors: none; `false` for a NULL `map`.

#### `uint64_t kimix_map_size(KIMIX_IN const kimix_map *map)`
The number of entries.
- Wraps: `map::size()` (the length of the dense array, not the bucket count).
- Ownership: reads only.
- Errors: none; `0` for a NULL or empty map.

#### `kimix_status kimix_map_entry_at(KIMIX_IN const kimix_map *map, uint64_t index, KIMIX_OUT uint64_t *out_key, KIMIX_OUT uint64_t *out_value)`
The entry at dense index `index`, written through both out-parameters — the walk a C binding uses instead of a C++ iterator object.
- Wraps: `*(map::begin() + index)`; the dense array is random access (asserted in `ffi_map.cpp`), so this is O(1) per step, not a scan from the front.
- Ownership: reads only; `0 <= index < kimix_map_size(map)` covers every entry exactly once, in the order the iteration table above describes.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `map` or a NULL `out_key` / `out_value`, `KIMIX_ERR_OUT_OF_RANGE` when `index >= size()`; both out-parameters are untouched on any error.

#### `uint64_t kimix_map_allocated_count(KIMIX_IN const kimix_map *map)`
The bytes this map currently owns on the library heap — the per-instance number a leak ledger sums (the property the managed port proves with an interlocked counter).
- Wraps: a pure layout sum of the three pieces the object holds: `sizeof(kimix_map)` + `dense_capacity * sizeof(pair<uint64,uint64>)` + `bucket_count() * sizeof(bucket)`. The bucket term reads the container's public `bucket_count()`; the dense term is the capacity the FFI itself requested from the container (which is why it is exactly the real one — see the "WHY dense_capacity" block at the top of `ffi_map.cpp`).
- Ownership: reads only; it is therefore stable across any sequence of calls that does not mutate the map, and identical for two maps driven by the same call sequence.
- Errors: none; `0` for a NULL `map`, which is what makes a new/set/free ledger balance to zero.
- Notes: a LOWER bound on the bytes actually occupied: mimalloc's per-block rounding, heap bookkeeping and anything the caller allocated for its own keys or values are deliberately not counted, so the number stays a build-independent function of the call sequence. It does not fall on `kimix_map_clear()` (capacity kept) nor on `kimix_map_remove()` (removal never shrinks) — only `kimix_map_free()` releases storage.

---

## Fiber job fan-out — `<api/ffi_parallel.h>` (`kimix_fiber_*`)

`kimix::fiber` (`src/core/fiber.h`, the header-only facade over the vendored marl
scheduler) behind C: hand over a plain function pointer, a `void *context` and a job
count, and the library calls `fn(context, i)` for every `i` in `[0, job_count)`
across the pool's worker threads. It is the "map this loop over the workers" seam —
the shape a bulk scoring pass or a read fan-out in a foreign host needs — and it is
deliberately the ONLY shape exported: `scheduler`, `event`, `counter` and
`Future<T>` are ref-counted C++ handles over marl state whose lifetime the library
owns, none of which is representable in C (contract rule 3).

**Who owns the pool.** A marl scheduler is bound per THREAD, and libraries never
create or own one: a root `main()` binds the process-wide pool, and a thread with
none transiently binds `kimix::fiber::shared_scheduler()` for the duration of the
work and unbinds it on the way out — the pattern `src/builtin_tools/grep_engine.cpp`
implements and `kimix::fiber::schedule_background()` performs inline.
`kimix_fiber_run()` follows exactly that: a bound caller keeps its AMBIENT pool (this
area never rebinds or replaces it), an unbound caller (the normal case for a C#,
Python or Rust host thread) gets the shared pool for the duration of the call and is
left unbound afterwards, on every exit path. The shared pool is intentionally never
destroyed, so the unbind cannot hang. A run that cannot fan out — `job_count < 2` or
`task_limit == 1` — binds nothing at all and runs every job inline on the calling
thread, so a degenerate call pays no pool cost.

**Contract on the callback.** It is invoked from several workers CONCURRENTLY with
different `job_index` values, exactly like the body of `kimix::fiber::parallel()`:
make `context` thread-safe yourself (disjoint array elements, or your own locking; a
plain atomic counter is fine). Every callback returns before `kimix_fiber_run()`
returns, so `context` may point at the calling frame's stack. No two callbacks ever
get the same index in one run. The callback must not throw (this build has no
exceptions) and must not park its worker on a std wait for long — a fiber that
blocks the OS thread starves the fibers queued behind it on that thread (see
`.agents/skills/fiber/SKILL.md`).

### Observation

#### `uint64_t kimix_fiber_worker_count(void)`
How many worker threads the CALLING thread can fan out over right now.
- Wraps: `kimix::fiber::worker_thread_count()` — the bound scheduler's worker count, or 1 when the calling thread has no scheduler bound.
- Ownership: nothing to free.
- Errors: never fails.
- Notes: this is NOT `std::thread::hardware_concurrency()`: it describes the pool a call can actually use. A host thread that never bound a pool therefore reads 1 outside a `kimix_fiber_run()` and the pool's width from inside a job (a foreign thread reads the ambient value while the transient binding is in effect). Use it to size batches, the same rule the C++ side follows.

### Running jobs

#### `kimix_status kimix_fiber_run(uint64_t job_count, KIMIX_NOTNULL kimix_fiber_job_fn fn, KIMIX_NULLABLE void *context, uint64_t task_limit, KIMIX_NULLABLE const volatile bool *cancel, KIMIX_NULLABLE bool *out_completed)`
Runs `fn(context, i)` for every `i` in `[0, job_count)` across the pool, blocking until every job that was started has returned.
- Wraps: `kimix::fiber::parallel(job_count, body, /*internal_jobs=*/1, /*task_limit=*/...)` — the job-id form, one id per claim of the split's shared atomic cursor — over a `par_job_state` on the calling frame, with `par_fiber_bind_guard` for the transient shared-pool binding. Waits happen in marl's `counter::wait()` (a fiber yield), so no OS thread is parked by the library itself.
- Ownership: `fn` and `context` are caller-owned and borrowed for the duration of the call only; `cancel` is a caller-owned 1-byte flag the library only ever READS (`const volatile bool *`); `*out_completed` is written on success. Nothing is allocated by this call.
- Errors: `KIMIX_ERR_INVALID_ARG` when `fn` is NULL (nothing is scheduled and no out-parameter is written). `KIMIX_OK` otherwise — a job's own failure is the caller's business (report it through its context), because one failing job must not stop the others, and the split cannot fail: on a single-worker pool or a collapsed split it runs inline instead of aborting.
- Notes:
  - `task_limit == 0` means "no explicit cap" and lets the split use the whole pool the thread can reach; a cap larger than the pool is clamped to the pool, and a cap of 1 serialises the jobs inline without binding anything. The cap bounds the number of TASKS, which is what bounds the number of jobs in flight (each task runs one job at a time).
  - `job_count` is `uint64_t` while marl's job-id split is `uint32_t`: ids are dispatched in consecutive windows of at most 2^32 - 1, one blocking `parallel()` per window, with `base + i` handed to the callback, so a caller never sees the seam.
  - `cancel`: when the flag is true before a job starts, that job and every later one is skipped. The check is per job, taken under the split's atomic claim cursor, so it is cheap but NOT a barrier — a job already running runs to completion, and jobs other workers claimed at the moment the flag went up may still run. Cancellation is a "stop starting new work" request, never a kill. NULL means "never cancel".
  - `out_completed` (nullable) is written on `KIMIX_OK` only: `true` when every job in `[0, job_count)` actually ran, `false` when the run stopped early on `*cancel`. `job_count == 0` is a no-op success with `completed == true`.
  - Re-entrancy: several threads may call this at once (the shared pool accepts many bound threads, like `schedule_background()`), and a job body may itself call it; a nested run consumes pool capacity on top of its parent's jobs, so a caller that caps both is responsible for the sum of those caps.

---

## JSON — `<api/ffi_yyjson.h>` (`kimix_yyjson_*`)

The vendored yyjson (a 0.13.0 fork) read / build / write surface, exported with
the **allocator hidden**: yyjson is allocator-parametric (`yyjson_alc` is three
function pointers plus a context), and letting a caller install a libc allocator
would produce exactly the cross-heap free this FFI exists to prevent. So no
exported function takes an `yyjson_alc`; internally every call gets
`kimix::api::yyjson_mi_alc()`, the library's mimalloc heap. The corollaries a
binding must internalise: documents are released with `kimix_yyjson_doc_free()` /
`kimix_yyjson_mut_doc_free()`; writer output is released with
`kimix_yyjson_str_free()` (its body is `kimix::deallocate`) and with nothing else; and the
short libc-allocating convenience forms `yyjson_read` / `yyjson_write` /
`yyjson_val_write` / `yyjson_mut_write` are never called here — only the
`*_opts` variants.

Four types cross the boundary, all **opaque** (forward declarations of the same
struct tags; no size, no field, no `yyjson.h` include): `kimix_yyjson_doc`
(immutable document), `kimix_yyjson_val` (a value in it, BORROWED),
`kimix_yyjson_mut_doc` (mutable document), `kimix_yyjson_mut_val` (a value in it,
BORROWED). Immutable and mutable values have **different layouts** (16 vs 24
bytes): sections 2–5 take `kimix_yyjson_val`, sections 9–11 take
`kimix_yyjson_mut_val`, and mixing them up reads the wrong fields — the FFI
cannot detect it. Convert with `kimix_yyjson_doc_mut_copy()` /
`kimix_yyjson_mut_doc_imut_copy()`.

**NULL safety:** every function below checks its pointer arguments and returns the
documented neutral value (`false` / `0` / `NULL`) instead of dereferencing NULL.
Nothing throws; every failure is a return value.

**Deliberately not exported:** the allocator interface and `yyjson_alc_*` helpers;
the `*_file` / `*_fp` entry points (a `FILE *` is a CRT object — open the file in
the caller and hand the bytes to `kimix_yyjson_read()`); the `unsafe_yyjson_*`
family (unchecked dereferences); the `yyjson_set_*` family (in-place retagging of
immutable values — build a mutable document instead); JSON-Pointer (`*_ptr_*`),
Merge-Patch (`yyjson_*_patch`) and the deprecated `*_get_pointer*` spellings; the
iterators `yyjson_arr_iter` / `yyjson_obj_iter` (POD structs whose layout would
become ABI — use the index/key accessors); and the mutable-document pool tunables
(`yyjson_mut_doc_set_str_pool_size` / `_set_val_pool_size`).

**Constants are macros, not objects.** yyjson declares its `yyjson_read_flag`,
`yyjson_write_flag`, `yyjson_type` and error-code values as `static const`
objects, which cannot cross a boundary; the `KIMIX_YYJSON_*` macros below are
copies of those literals and `ffi_yyjson.cpp` `static_assert`s every one against
the real header, so a fork that changes a value breaks the build instead of the
caller. Value types are `KIMIX_YYJSON_TYPE_NONE` (0, "a NULL pointer was passed"),
`_RAW` 1, `_NULL` 2, `_BOOL` 3, `_NUM` 4, `_STR` 5, `_ARR` 6, `_OBJ` 7. Read
flags: `KIMIX_YYJSON_READ_NOFLAG` (0, strict RFC 8259), `_INSITU` 1,
`_STOP_WHEN_DONE` 2, `_ALLOW_TRAILING_COMMAS` 4, `_ALLOW_COMMENTS` 8,
`_ALLOW_INF_AND_NAN` 16, `_NUMBER_AS_RAW` 32, `_ALLOW_INVALID_UNICODE` 64,
`_BIGNUM_AS_RAW` 128, `_ALLOW_BOM` 256, `_ALLOW_EXT_NUMBER` 512,
`_ALLOW_EXT_ESCAPE` 1024, `_ALLOW_EXT_WHITESPACE` 2048,
`_ALLOW_SINGLE_QUOTED_STR` 4096, `_ALLOW_UNQUOTED_KEY` 8192,
`_ALLOW_UNESCAPED_CTRL` 16384, combined as
`KIMIX_YYJSON_READ_JSON5` (= 32284). Write flags: `_NOFLAG` 0 (minify), `_PRETTY`
1, `_ESCAPE_UNICODE` 2, `_ESCAPE_SLASHES` 4, `_ALLOW_INF_AND_NAN` 8,
`_INF_AND_NAN_AS_NULL` 16, `_ALLOW_INVALID_UNICODE` 32, `_PRETTY_TWO_SPACES` 64,
`_NEWLINE_AT_END` 128, `_LOWERCASE_HEX` 256, plus the format helpers
`KIMIX_YYJSON_WRITE_FP_TO_FIXED(prec)` (`prec` in 1..15, in the top 4 bits),
`KIMIX_YYJSON_WRITE_FP_TO_FLOAT` (`1u << 27`) and the field-width macros
`KIMIX_YYJSON_WRITE_FP_FLAG_BITS` / `_FP_PREC_BITS`. Read error codes are
`KIMIX_YYJSON_READ_SUCCESS` (0) through `KIMIX_YYJSON_READ_ERROR_DEPTH` (15),
write codes `KIMIX_YYJSON_WRITE_SUCCESS` (0) through
`KIMIX_YYJSON_WRITE_ERROR_DEPTH` (8); the `_FILE_OPEN` / `_FILE_READ` codes and
`KIMIX_YYJSON_READ_ERROR_MORE` are unreachable through this surface.

The two error records are caller-side mirrors of yyjson's PODs (same field order
and widths, but filled field by field, never reinterpret-cast):
`kimix_yyjson_read_err { uint32_t code; const char *msg; size_t position; }` and
`kimix_yyjson_write_err { uint32_t code; const char *msg; }`. `msg` is a constant
owned by the library's static storage — BORROWED, never free it, and `NULL` on
success. A NULL `err` argument means "I do not want the reason"; the return value
alone still tells success from failure.

### 0. Identity

#### `uint32_t kimix_yyjson_version(void)`
The yyjson version the library was built against, as a hex number.
- Wraps: `yyjson_version()`
- Ownership: nothing to free.
- Errors: never fails.
- Notes: encoded `major << 16 | minor << 8 | patch`, so 0.13.0 is `0x000D00`.

### 1. Immutable document: parse and lifecycle

#### `kimix_yyjson_doc *kimix_yyjson_read(KIMIX_IN const char *data, size_t len, uint32_t flags, KIMIX_OUT KIMIX_NULLABLE kimix_yyjson_read_err *err)`
Parses JSON into a new immutable document.
- Wraps: `yyjson_read_opts()` with the library's mimalloc allocator.
- Ownership: the document is TRANSFERred to the caller — release with `kimix_yyjson_doc_free()`. `data` is read during the call; without `KIMIX_YYJSON_READ_INSITU` the input is copied into the document, so `data` may be released as soon as the call returns. **With INSITU** the caller must keep `data` alive *and writable* for the whole life of the document, padded by at least 4 zero bytes past `len` (the fork's `YYJSON_PADDING_SIZE`): INSITU on a truly const or unpadded buffer is UB, which is why this FFI hands out a `const char *`. `len` is bytes; no NUL terminator required. `err` is always written (success appears there as `code == KIMIX_YYJSON_READ_SUCCESS`).
- Errors: `NULL` on failure; the reason is in `err->code` / `err->msg` / `err->position`.

#### `kimix_yyjson_doc *kimix_yyjson_read_str(KIMIX_IN const char *str, uint32_t flags, KIMIX_OUT KIMIX_NULLABLE kimix_yyjson_read_err *err)`
The NUL-terminated spelling: the input length is `strlen(str)`.
- Wraps: `yyjson_read_opts()` on the `strlen`-derived range.
- Ownership: as `kimix_yyjson_read`; free the document with `kimix_yyjson_doc_free()`.
- Errors: `NULL` on failure.
- Notes: `KIMIX_YYJSON_READ_INSITU` is dropped here (a plain C string is not guaranteed to be padded — yyjson's own `yyjson_read` does the same).

#### `void kimix_yyjson_doc_free(KIMIX_TRANSFER KIMIX_NULLABLE kimix_yyjson_doc *doc)`
Releases a document and every value it owns.
- Wraps: `yyjson_doc_free()` — the frees go to the mimalloc heap recorded in the document.
- Ownership: after this every `kimix_yyjson_val *` from it is dangling. NULL is ignored.
- Errors: none.

#### `kimix_yyjson_val *kimix_yyjson_doc_root(KIMIX_BORROWED const kimix_yyjson_doc *doc)`
The root value of a parsed document.
- Wraps: `yyjson_doc_get_root()`
- Ownership: BORROWED from `doc`; never free it on its own. NULL if `doc` is NULL.
- Errors: none.

#### `size_t kimix_yyjson_doc_read_size(KIMIX_IN const kimix_yyjson_doc *doc)`
The number of input bytes the document was read from.
- Wraps: `yyjson_doc_get_read_size()`
- Ownership: nothing to free.
- Errors: `0` for a NULL document.

#### `size_t kimix_yyjson_doc_val_count(KIMIX_IN const kimix_yyjson_doc *doc)`
The number of values stored in the document.
- Wraps: `yyjson_doc_get_val_count()`
- Ownership: nothing to free.
- Errors: `0` for a NULL document.

#### `kimix_yyjson_mut_doc *kimix_yyjson_doc_mut_copy(KIMIX_IN const kimix_yyjson_doc *doc)`
Deep-copies an immutable document into a mutable one.
- Wraps: `yyjson_doc_mut_copy()` with the mimalloc allocator.
- Ownership: a new document owned by the caller — free with `kimix_yyjson_mut_doc_free()`. Strings are copied into the new document's pool, so the source may be freed right afterwards.
- Errors: `NULL` for a NULL input, a document without a root, or an allocation failure.

### 2. Immutable value: type checks

Read-only predicates; each returns `false` when `v` is NULL or the value has
another type, and none of them converts.

#### `bool kimix_yyjson_is_raw(KIMIX_IN const kimix_yyjson_val *v)`
True for a `KIMIX_YYJSON_TYPE_RAW` value (a number kept as its text).
- Wraps: `yyjson_is_raw()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_is_null(KIMIX_IN const kimix_yyjson_val *v)`
True for the `null` literal.
- Wraps: `yyjson_is_null()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_is_true(KIMIX_IN const kimix_yyjson_val *v)`
True for the `true` literal (a bool subtype test).
- Wraps: `yyjson_is_true()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_is_false(KIMIX_IN const kimix_yyjson_val *v)`
True for the `false` literal (the other bool subtype test).
- Wraps: `yyjson_is_false()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_is_bool(KIMIX_IN const kimix_yyjson_val *v)`
True for either bool.
- Wraps: `yyjson_is_bool()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_is_uint(KIMIX_IN const kimix_yyjson_val *v)`
True for a non-negative integer stored as `uint64_t`.
- Wraps: `yyjson_is_uint()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_is_sint(KIMIX_IN const kimix_yyjson_val *v)`
True for a negative integer stored as `int64_t`.
- Wraps: `yyjson_is_sint()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_is_int(KIMIX_IN const kimix_yyjson_val *v)`
True for uint **or** sint — the fork's integer test.
- Wraps: `yyjson_is_int()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_is_real(KIMIX_IN const kimix_yyjson_val *v)`
True for a floating-point number.
- Wraps: `yyjson_is_real()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_is_num(KIMIX_IN const kimix_yyjson_val *v)`
True for any number subtype (uint, sint or real).
- Wraps: `yyjson_is_num()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_is_str(KIMIX_IN const kimix_yyjson_val *v)`
True for a string.
- Wraps: `yyjson_is_str()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_is_arr(KIMIX_IN const kimix_yyjson_val *v)`
True for an array.
- Wraps: `yyjson_is_arr()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_is_obj(KIMIX_IN const kimix_yyjson_val *v)`
True for an object.
- Wraps: `yyjson_is_obj()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_is_ctn(KIMIX_IN const kimix_yyjson_val *v)`
True for a container: array or object.
- Wraps: `yyjson_is_ctn()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `uint8_t kimix_yyjson_get_type(KIMIX_IN const kimix_yyjson_val *v)`
The value's type as one of the `KIMIX_YYJSON_TYPE_*` macros (the 3 type bits of the tag).
- Wraps: `yyjson_get_type()`
- Ownership: nothing to free.
- Errors: `KIMIX_YYJSON_TYPE_NONE` (0) for a NULL `v` — "not a value".

#### `const char *kimix_yyjson_get_type_desc(KIMIX_IN const kimix_yyjson_val *v)`
A static description: `"raw"`, `"null"`, `"string"`, `"array"`, `"object"`, `"true"`, `"false"`, `"uint"`, `"sint"`, `"real"` or `"unknown"`.
- Wraps: `yyjson_get_type_desc()`
- Ownership: BORROWED from the library's static storage — never free it; unlike the other borrowed pointers it outlives the document.
- Errors: `NULL` for a NULL `v`.

### 3. Immutable value: content getters

All read-only, all NULL-safe, and **none converts**: check with the section 2
predicate first, otherwise you get the neutral value below.

#### `bool kimix_yyjson_get_bool(KIMIX_IN const kimix_yyjson_val *v)`
The value as true/false.
- Wraps: `yyjson_get_bool()`
- Ownership: nothing to free.
- Errors: `false` for NULL or a non-bool (so `false` does not prove the value was `false` — use `kimix_yyjson_is_false`).

#### `uint64_t kimix_yyjson_get_uint(KIMIX_IN const kimix_yyjson_val *v)`
The value as an unsigned integer.
- Wraps: `yyjson_get_uint()`
- Ownership: nothing to free.
- Errors: `0` for NULL or a non-uint.

#### `int64_t kimix_yyjson_get_sint(KIMIX_IN const kimix_yyjson_val *v)`
The value as a signed integer.
- Wraps: `yyjson_get_sint()`
- Ownership: nothing to free.
- Errors: `0` for NULL or a non-sint.

#### `int32_t kimix_yyjson_get_int(KIMIX_IN const kimix_yyjson_val *v)`
The value as an integer truncated to 32 bits.
- Wraps: `yyjson_get_int()` — which the fork declares as plain `int`; `ffi_yyjson.cpp` static_asserts `int` is 32 bits on every supported platform, so the cast does not change the width.
- Ownership: nothing to free.
- Errors: `0` for NULL or a non-integer.

#### `double kimix_yyjson_get_real(KIMIX_IN const kimix_yyjson_val *v)`
The value as a double, only when it really is a real.
- Wraps: `yyjson_get_real()`
- Ownership: nothing to free.
- Errors: `0.0` for NULL or a non-real.

#### `double kimix_yyjson_get_num(KIMIX_IN const kimix_yyjson_val *v)`
Any number as a double (uint, sint and real are all converted).
- Wraps: `yyjson_get_num()`
- Ownership: nothing to free.
- Errors: `0.0` for NULL or a non-number.
- Notes: a `uint64` too large for a double loses precision, exactly as in yyjson.

#### `const char *kimix_yyjson_get_str(KIMIX_BORROWED const kimix_yyjson_val *v)`
The string content as NUL-terminated UTF-8.
- Wraps: `yyjson_get_str()`
- Ownership: BORROWED from the document — valid until `kimix_yyjson_doc_free()`, and no longer than `kimix_yyjson_get_len()` says.
- Errors: `NULL` for NULL or a non-string.
- Notes: an embedded NUL truncates C-string handling; use `kimix_yyjson_get_len` / `kimix_yyjson_equals_strn` for data that may contain one.

#### `size_t kimix_yyjson_get_len(KIMIX_IN const kimix_yyjson_val *v)`
The byte length of a string, raw or container value.
- Wraps: `yyjson_get_len()`
- Ownership: nothing to free.
- Errors: `0` for NULL or a type without a length.

#### `const char *kimix_yyjson_get_raw(KIMIX_BORROWED const kimix_yyjson_val *v)`
The literal text of a `KIMIX_YYJSON_TYPE_RAW` value.
- Wraps: `yyjson_get_raw()`
- Ownership: NUL-terminated, BORROWED from the document (it usually points into the input buffer of `kimix_yyjson_read`).
- Errors: `NULL` for NULL or a non-raw value.

#### `bool kimix_yyjson_equals_str(KIMIX_IN const kimix_yyjson_val *v, KIMIX_IN const char *str)`
Is the value a string equal to the NUL-terminated `str`?
- Wraps: `yyjson_equals_str()`
- Ownership: both arguments are read only.
- Errors: `false` for a NULL argument.

#### `bool kimix_yyjson_equals_strn(KIMIX_IN const kimix_yyjson_val *v, KIMIX_IN const char *str, size_t len)`
Is the value a string equal to the `str` / `len` bytes (no terminator required)?
- Wraps: `yyjson_equals_strn()`
- Ownership: both arguments are read only.
- Errors: `false` for a NULL value or a NULL `str`.

### 4. Immutable value: array access

#### `size_t kimix_yyjson_arr_size(KIMIX_IN const kimix_yyjson_val *arr)`
The number of elements.
- Wraps: `yyjson_arr_size()`
- Ownership: nothing to free.
- Errors: `0` for NULL or a non-array.

#### `kimix_yyjson_val *kimix_yyjson_arr_get(KIMIX_BORROWED const kimix_yyjson_val *arr, size_t idx)`
The element at `idx`.
- Wraps: `yyjson_arr_get()`
- Ownership: BORROWED from the document.
- Errors: `NULL` when `idx` is out of range, `arr` is NULL, or `arr` is not an array.
- Notes: O(1) for a "flat" array (all elements inline in the parent's block), O(idx) otherwise — sequential traversal through this accessor is quadratic for such arrays.

#### `kimix_yyjson_val *kimix_yyjson_arr_get_first(KIMIX_BORROWED const kimix_yyjson_val *arr)`
The first element.
- Wraps: `yyjson_arr_get_first()`
- Ownership: BORROWED from the document.
- Errors: `NULL` for an empty array, a NULL `arr` or a non-array.

#### `kimix_yyjson_val *kimix_yyjson_arr_get_last(KIMIX_BORROWED const kimix_yyjson_val *arr)`
The last element.
- Wraps: `yyjson_arr_get_last()`
- Ownership: BORROWED from the document.
- Errors: `NULL` for an empty array, a NULL `arr` or a non-array.

### 5. Immutable value: object access

#### `size_t kimix_yyjson_obj_size(KIMIX_IN const kimix_yyjson_val *obj)`
The number of key-value pairs.
- Wraps: `yyjson_obj_size()`
- Ownership: nothing to free.
- Errors: `0` for NULL or a non-object.

#### `kimix_yyjson_val *kimix_yyjson_obj_get(KIMIX_BORROWED const kimix_yyjson_val *obj, KIMIX_IN const char *key)`
The value stored under the NUL-terminated `key`.
- Wraps: `yyjson_obj_get()` — a hash lookup.
- Ownership: BORROWED from the document.
- Errors: `NULL` when the key is missing, `obj` is NULL or `obj` is not an object.

#### `kimix_yyjson_val *kimix_yyjson_obj_getn(KIMIX_BORROWED const kimix_yyjson_val *obj, KIMIX_IN const char *key, size_t key_len)`
The value stored under the exact key `key` / `key_len` (no NUL terminator required).
- Wraps: `yyjson_obj_getn()`
- Ownership: BORROWED from the document.
- Errors: as `kimix_yyjson_obj_get`.

### 6. Writing an immutable document / value

#### `char *kimix_yyjson_write(KIMIX_IN const kimix_yyjson_doc *doc, uint32_t flags, KIMIX_OUT KIMIX_NULLABLE size_t *len, KIMIX_OUT KIMIX_NULLABLE kimix_yyjson_write_err *err)`
Serialises a whole document into a freshly allocated, NUL-terminated UTF-8 string.
- Wraps: `yyjson_write_opts()` with the library's mimalloc allocator — deliberately not the `yyjson_write()` convenience form, which allocates with libc malloc and would be freed in the wrong heap.
- Ownership: the string is TRANSFERred to the caller and **must** be released with `kimix_yyjson_str_free()`. `len` (nullable) is set to 0, then written with the byte length excluding the NUL on success; `err` (nullable) is always written.
- Errors: `NULL` when `doc` is NULL, has no root, or the write failed (unserializable value type, NaN/Infinity without the matching flag, allocation failure) — see `err->code`.
- Notes: `flags` is 0 or a combination of the `KIMIX_YYJSON_WRITE_*` macros.

#### `char *kimix_yyjson_val_write(KIMIX_IN const kimix_yyjson_val *v, uint32_t flags, KIMIX_OUT KIMIX_NULLABLE size_t *len, KIMIX_OUT KIMIX_NULLABLE kimix_yyjson_write_err *err)`
Serialises ONE value of an immutable document.
- Wraps: `yyjson_val_write_opts()` with the mimalloc allocator.
- Ownership: same TRANSFER rule — free the result with `kimix_yyjson_str_free()`.
- Errors: `NULL` for a NULL `v`, or on a write failure (`err->code`).

#### `size_t kimix_yyjson_write_buf(KIMIX_OUT char *buf, size_t buf_len, KIMIX_IN const kimix_yyjson_doc *doc, uint32_t flags, KIMIX_OUT KIMIX_NULLABLE kimix_yyjson_write_err *err)`
Serialises a document into the caller's own buffer: no allocation at all, nothing to free.
- Wraps: `yyjson_write_buf()`
- Ownership: `buf` / `buf_len` is the caller's output window; a successful call NUL-terminates the result.
- Errors: returns the number of bytes written (excluding the NUL), or `0` when `buf` or `doc` is NULL, the buffer is too small, or the document cannot be serialized — on failure nothing in `buf` is meaningful.
- Notes: the buffer must be LARGER than the final JSON size, because yyjson reserves temporary space while writing.

#### `void kimix_yyjson_str_free(KIMIX_TRANSFER KIMIX_NULLABLE char *s)`
Releases a string returned by `kimix_yyjson_write()`, `kimix_yyjson_val_write()`, `kimix_yyjson_mut_write()` or `kimix_yyjson_mut_val_write()`.
- Wraps `kimix::deallocate(s)` (mimalloc)
- Ownership: such a buffer is mimalloc memory of this library's heap: it must not be released with the caller's `free()` nor through a `kimix_mem_free()` resolved in another module. NULL is ignored.
- Errors: none.

### 7. Mutable document: lifecycle

#### `kimix_yyjson_mut_doc *kimix_yyjson_mut_doc_new(void)`
Creates an empty mutable document (no root yet).
- Wraps: `yyjson_mut_doc_new()` with the library's mimalloc allocator.
- Ownership: TRANSFERred to the caller — release with `kimix_yyjson_mut_doc_free()`. Every creator and mutator of sections 8–11 needs this pointer: the values it makes belong to the document, never to the caller.
- Errors: `NULL` when the allocation failed.

#### `void kimix_yyjson_mut_doc_free(KIMIX_TRANSFER KIMIX_NULLABLE kimix_yyjson_mut_doc *doc)`
Releases a mutable document and all of its values.
- Wraps: `yyjson_mut_doc_free()`
- Ownership: every `kimix_yyjson_mut_val *` from it becomes dangling. NULL is ignored.
- Errors: none.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_doc_root(KIMIX_IN_OUT KIMIX_NULLABLE kimix_yyjson_mut_doc *doc)`
The root value of a mutable document.
- Wraps: `yyjson_mut_doc_get_root()`
- Ownership: BORROWED from `doc`.
- Errors: `NULL` when `doc` is NULL or has no root yet.

#### `void kimix_yyjson_mut_doc_set_root(KIMIX_IN_OUT KIMIX_NULLABLE kimix_yyjson_mut_doc *doc, KIMIX_TRANSFER KIMIX_NULLABLE kimix_yyjson_mut_val *root)`
Sets — or with a NULL `root` clears — the document's root.
- Wraps: `yyjson_mut_doc_set_root()`
- Ownership: `root` must be a value made by the SAME document and not yet attached anywhere else; on success the document owns it. A NULL `doc` does nothing.
- Errors: none — the call cannot fail, so a foreign value corrupts the document exactly as it would in yyjson (yyjson cannot check it either).

#### `kimix_yyjson_doc *kimix_yyjson_mut_doc_imut_copy(KIMIX_IN const kimix_yyjson_mut_doc *doc)`
Deep-copies a mutable document into a new immutable one — the usual last step before using the section 2–6 accessors.
- Wraps: `yyjson_mut_doc_imut_copy()` with the mimalloc allocator.
- Ownership: TRANSFERred — release with `kimix_yyjson_doc_free()`.
- Errors: `NULL` for a NULL input, a document with no root, or an allocation failure.
- Notes: recursive, so a very deep tree can exhaust the stack, exactly as in yyjson.

#### `kimix_yyjson_mut_doc *kimix_yyjson_mut_doc_mut_copy(KIMIX_IN const kimix_yyjson_mut_doc *doc)`
Deep-copies a mutable document into a new mutable one.
- Wraps: `yyjson_mut_doc_mut_copy()` with the mimalloc allocator.
- Ownership: TRANSFERred — release with `kimix_yyjson_mut_doc_free()`.
- Errors: `NULL` for a NULL input, a value too deep for the recursive copy, or an allocation failure. A source with no root yields a NEW EMPTY mutable document, not NULL (the fork's behaviour).

### 8. Mutable value creators

Each takes one node out of `doc`'s pools and returns it **BORROWED** from `doc`:
never free a value by itself — it disappears with `kimix_yyjson_mut_doc_free()`.
Attach it with sections 10–11 or make it the root. A NULL `doc`, or an allocation
that could not be satisfied, yields `NULL`. The document passed in MUST be the one
the value ends up in.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_null(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc)`
Creates a `null` value.
- Wraps: `yyjson_mut_null()`
- Ownership: BORROWED from `doc`.
- Errors: `NULL` for a NULL `doc` or an allocation failure.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_true(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc)`
Creates the `true` literal.
- Wraps: `yyjson_mut_true()`
- Ownership: BORROWED from `doc`.
- Errors: `NULL` for a NULL `doc` or an allocation failure.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_false(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc)`
Creates the `false` literal.
- Wraps: `yyjson_mut_false()`
- Ownership: BORROWED from `doc`.
- Errors: `NULL` for a NULL `doc` or an allocation failure.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_bool(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, bool val)`
Creates `true` or `false` from a 1-byte `bool`.
- Wraps: `yyjson_mut_bool()`
- Ownership: BORROWED from `doc`.
- Errors: `NULL` for a NULL `doc` or an allocation failure.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_uint(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, uint64_t num)`
Creates an unsigned integer value.
- Wraps: `yyjson_mut_uint()`
- Ownership: BORROWED from `doc`.
- Errors: `NULL` for a NULL `doc` or an allocation failure.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_sint(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, int64_t num)`
Creates a signed integer value.
- Wraps: `yyjson_mut_sint()`
- Ownership: BORROWED from `doc`.
- Errors: `NULL` for a NULL `doc` or an allocation failure.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_int(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, int64_t num)`
The signed integer creator taking a wide argument.
- Wraps: `yyjson_mut_int()` — an alias of `yyjson_mut_sint()`.
- Ownership: BORROWED from `doc`.
- Errors: `NULL` for a NULL `doc` or an allocation failure.
- Notes: reading it back with `kimix_yyjson_mut_get_int()` truncates to 32 bits.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_real(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, double num)`
Creates a floating-point value.
- Wraps: `yyjson_mut_real()`
- Ownership: BORROWED from `doc`.
- Errors: `NULL` for a NULL `doc` or an allocation failure.
- Notes: writing a NaN/Infinity needs `KIMIX_YYJSON_WRITE_ALLOW_INF_AND_NAN` (or `..._AS_NULL`).

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_str(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN const char *str)`
Creates a string value that **references** `str`: the pointer and its `strlen` are stored, nothing is copied.
- Wraps: `yyjson_mut_str()`
- Ownership: BORROWED from `doc`, but the bytes stay the CALLER's — keep `str` alive and unmodified for the whole remaining life of `doc`. `str` must be NUL-terminated.
- Errors: `NULL` for a NULL `str` (or NULL `doc` / allocation failure).
- Notes: use `kimix_yyjson_mut_strcpy()` when the text is temporary.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_strn(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN const char *str, size_t len)`
The no-copy form with an explicit byte length.
- Wraps: `yyjson_mut_strn()`
- Ownership: as `kimix_yyjson_mut_str` — the bytes must stay alive and unmodified.
- Errors: `NULL` for a NULL `str` / `doc`, or an allocation failure.
- Notes: a NUL terminator is not required.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_strcpy(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN const char *str)`
Creates a string value and COPIES the text into the document's string pool.
- Wraps: `yyjson_mut_strcpy()`
- Ownership: BORROWED from `doc`; the caller's buffer may be reused or released immediately after the call. `str` must be NUL-terminated.
- Errors: `NULL` for a NULL argument or an allocation failure.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_strncpy(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN const char *str, size_t len)`
The copying form with an explicit byte length (no NUL terminator required).
- Wraps: `yyjson_mut_strncpy()`
- Ownership: BORROWED from `doc`; the bytes are duplicated into the pool.
- Errors: `NULL` for a NULL argument or an allocation failure.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_arr(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc)`
Creates an EMPTY array, ready for section 10.
- Wraps: `yyjson_mut_arr()`
- Ownership: BORROWED from `doc`.
- Errors: `NULL` for a NULL `doc` or an allocation failure.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_obj(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc)`
Creates an EMPTY object, ready for section 11.
- Wraps: `yyjson_mut_obj()`
- Ownership: BORROWED from `doc`.
- Errors: `NULL` for a NULL `doc` or an allocation failure.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_raw(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN const char *str)`
Creates a raw value: `str` is emitted verbatim as JSON text.
- Wraps: `yyjson_mut_raw()`
- Ownership: nothing is copied — the value is BORROWED from `doc` but the text is the caller's, so keep `str` alive for the life of `doc`.
- Errors: `NULL` for a NULL argument or an allocation failure.
- Notes: `str` must already be valid JSON, because the writer does not check it.

### 9. Mutable value: type checks, content getters and lookup

The sections 2–5 surface mirrored for **mutable** values; each wraps the
`yyjson_mut_*` accessor of the same name. Handing a `kimix_yyjson_mut_val` to a
section 2–5 function (or an immutable `kimix_yyjson_val` to one of these) makes
yyjson read the wrong fields of a differently shaped node — a caller bug the FFI
cannot detect. All of them are NULL-safe and return the neutral value.

#### `bool kimix_yyjson_mut_is_raw(KIMIX_IN const kimix_yyjson_mut_val *v)`
True for a raw value.
- Wraps: `yyjson_mut_is_raw()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_mut_is_null(KIMIX_IN const kimix_yyjson_mut_val *v)`
True for `null`.
- Wraps: `yyjson_mut_is_null()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_mut_is_true(KIMIX_IN const kimix_yyjson_mut_val *v)`
True for the `true` literal.
- Wraps: `yyjson_mut_is_true()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_mut_is_false(KIMIX_IN const kimix_yyjson_mut_val *v)`
True for the `false` literal.
- Wraps: `yyjson_mut_is_false()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_mut_is_bool(KIMIX_IN const kimix_yyjson_mut_val *v)`
True for either bool.
- Wraps: `yyjson_mut_is_bool()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_mut_is_uint(KIMIX_IN const kimix_yyjson_mut_val *v)`
True for a uint-subtype number.
- Wraps: `yyjson_mut_is_uint()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_mut_is_sint(KIMIX_IN const kimix_yyjson_mut_val *v)`
True for a sint-subtype number.
- Wraps: `yyjson_mut_is_sint()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_mut_is_int(KIMIX_IN const kimix_yyjson_mut_val *v)`
True for uint **or** sint.
- Wraps: `yyjson_mut_is_int()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_mut_is_real(KIMIX_IN const kimix_yyjson_mut_val *v)`
True for a real.
- Wraps: `yyjson_mut_is_real()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_mut_is_num(KIMIX_IN const kimix_yyjson_mut_val *v)`
True for any number subtype.
- Wraps: `yyjson_mut_is_num()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_mut_is_str(KIMIX_IN const kimix_yyjson_mut_val *v)`
True for a string.
- Wraps: `yyjson_mut_is_str()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_mut_is_arr(KIMIX_IN const kimix_yyjson_mut_val *v)`
True for an array.
- Wraps: `yyjson_mut_is_arr()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_mut_is_obj(KIMIX_IN const kimix_yyjson_mut_val *v)`
True for an object.
- Wraps: `yyjson_mut_is_obj()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `bool kimix_yyjson_mut_is_ctn(KIMIX_IN const kimix_yyjson_mut_val *v)`
True for a container (array or object).
- Wraps: `yyjson_mut_is_ctn()`
- Ownership: reads only.
- Errors: `false` for NULL or a wrong type.

#### `uint8_t kimix_yyjson_mut_get_type(KIMIX_IN const kimix_yyjson_mut_val *v)`
The value's type as a `KIMIX_YYJSON_TYPE_*` macro.
- Wraps: `yyjson_mut_get_type()`
- Ownership: nothing to free.
- Errors: `KIMIX_YYJSON_TYPE_NONE` (0) for NULL.

#### `const char *kimix_yyjson_mut_get_type_desc(KIMIX_IN const kimix_yyjson_mut_val *v)`
A static description string of the type.
- Wraps: `yyjson_mut_get_type_desc()`
- Ownership: static storage — never free it.
- Errors: `NULL` for a NULL `v`.

#### `bool kimix_yyjson_mut_get_bool(KIMIX_IN const kimix_yyjson_mut_val *v)`
The value as true/false.
- Wraps: `yyjson_mut_get_bool()`
- Ownership: nothing to free.
- Errors: `false` for NULL or a non-bool.

#### `uint64_t kimix_yyjson_mut_get_uint(KIMIX_IN const kimix_yyjson_mut_val *v)`
The value as an unsigned integer.
- Wraps: `yyjson_mut_get_uint()`
- Ownership: nothing to free.
- Errors: `0` for NULL or a non-uint.

#### `int64_t kimix_yyjson_mut_get_sint(KIMIX_IN const kimix_yyjson_mut_val *v)`
The value as a signed integer.
- Wraps: `yyjson_mut_get_sint()`
- Ownership: nothing to free.
- Errors: `0` for NULL or a non-sint.

#### `int32_t kimix_yyjson_mut_get_int(KIMIX_IN const kimix_yyjson_mut_val *v)`
The value truncated to 32 bits.
- Wraps: `yyjson_mut_get_int()`
- Ownership: nothing to free.
- Errors: `0` for NULL or a non-integer.

#### `double kimix_yyjson_mut_get_real(KIMIX_IN const kimix_yyjson_mut_val *v)`
The value as a double, only for a real.
- Wraps: `yyjson_mut_get_real()`
- Ownership: nothing to free.
- Errors: `0.0` for NULL or a non-real.

#### `double kimix_yyjson_mut_get_num(KIMIX_IN const kimix_yyjson_mut_val *v)`
Any number as a double.
- Wraps: `yyjson_mut_get_num()`
- Ownership: nothing to free.
- Errors: `0.0` for NULL or a non-number.

#### `const char *kimix_yyjson_mut_get_str(KIMIX_BORROWED const kimix_yyjson_mut_val *v)`
The string content.
- Wraps: `yyjson_mut_get_str()`
- Ownership: BORROWED from the document — and with the no-copy creators (`kimix_yyjson_mut_str` / `_strn` / `kimix_yyjson_mut_raw`) those bytes are the CALLER's, so the pointer is only as valid as the buffer handed to the creator.
- Errors: `NULL` for NULL or a non-string.

#### `size_t kimix_yyjson_mut_get_len(KIMIX_IN const kimix_yyjson_mut_val *v)`
The byte length of a string, raw or container value.
- Wraps: `yyjson_mut_get_len()`
- Ownership: nothing to free.
- Errors: `0` for NULL or a type without a length.

#### `const char *kimix_yyjson_mut_get_raw(KIMIX_BORROWED const kimix_yyjson_mut_val *v)`
The literal text of a raw value.
- Wraps: `yyjson_mut_get_raw()`
- Ownership: BORROWED (caller-owned bytes when created by `kimix_yyjson_mut_raw`).
- Errors: `NULL` for NULL or a non-raw value.

#### `bool kimix_yyjson_mut_equals_str(KIMIX_IN const kimix_yyjson_mut_val *v, KIMIX_IN const char *str)`
Is the value a string equal to the NUL-terminated `str`?
- Wraps: `yyjson_mut_equals_str()`
- Ownership: both arguments read only.
- Errors: `false` for a NULL argument.

#### `bool kimix_yyjson_mut_equals_strn(KIMIX_IN const kimix_yyjson_mut_val *v, KIMIX_IN const char *str, size_t len)`
Is the value a string equal to the `str` / `len` bytes?
- Wraps: `yyjson_mut_equals_strn()`
- Ownership: both arguments read only.
- Errors: `false` for a NULL value or a NULL `str`.

#### `size_t kimix_yyjson_mut_arr_size(KIMIX_IN const kimix_yyjson_mut_val *arr)`
The number of elements of a mutable array.
- Wraps: `yyjson_mut_arr_size()`
- Ownership: nothing to free.
- Errors: `0` for NULL or a non-array.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_arr_get(KIMIX_BORROWED const kimix_yyjson_mut_val *arr, size_t idx)`
The element at `idx` of a mutable array.
- Wraps: `yyjson_mut_arr_get()`
- Ownership: BORROWED from the document.
- Errors: `NULL` out of range, for NULL, or for a non-array.
- Notes: a mutable array is a linked chain, so this walks it — O(idx) with no flat fast path (unlike the immutable accessor).

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_arr_get_first(KIMIX_BORROWED const kimix_yyjson_mut_val *arr)`
The first element of a mutable array.
- Wraps: `yyjson_mut_arr_get_first()`
- Ownership: BORROWED from the document.
- Errors: `NULL` for an empty array, NULL, or a non-array.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_arr_get_last(KIMIX_BORROWED const kimix_yyjson_mut_val *arr)`
The last element of a mutable array.
- Wraps: `yyjson_mut_arr_get_last()`
- Ownership: BORROWED from the document.
- Errors: `NULL` for an empty array, NULL, or a non-array.

#### `size_t kimix_yyjson_mut_obj_size(KIMIX_IN const kimix_yyjson_mut_val *obj)`
The number of pairs of a mutable object.
- Wraps: `yyjson_mut_obj_size()`
- Ownership: nothing to free.
- Errors: `0` for NULL or a non-object.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_obj_get(KIMIX_BORROWED const kimix_yyjson_mut_val *obj, KIMIX_IN const char *key)`
The value under the NUL-terminated `key` in a mutable object.
- Wraps: `yyjson_mut_obj_get()`
- Ownership: BORROWED from the document.
- Errors: `NULL` when the key is missing, for NULL, or for a non-object.
- Notes: a mutable object is an unordered bucket list — the lookup is a linear scan, O(obj_size), and a duplicate key (possible with `kimix_yyjson_mut_obj_add()`) returns the first match.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_obj_getn(KIMIX_BORROWED const kimix_yyjson_mut_val *obj, KIMIX_IN const char *key, size_t key_len)`
The value under the exact key `key` / `key_len` (no NUL terminator required).
- Wraps: `yyjson_mut_obj_getn()`
- Ownership: BORROWED from the document.
- Errors: as `kimix_yyjson_mut_obj_get`.

### 10. Mutable array mutation

The plain mutators take `val` as TRANSFER: on success the array owns it and it
must not be freed or attached a second time; on failure (NULL argument, `arr` not
an array, out-of-range index) nothing is inserted and the caller still owns it.
The `add_*` sugar takes `doc` because it creates the element for you — it must be
the document that owns `arr`. Each wraps its same-named `yyjson_mut_arr_*()`.

#### `bool kimix_yyjson_mut_arr_append(KIMIX_IN_OUT kimix_yyjson_mut_val *arr, KIMIX_TRANSFER KIMIX_NULLABLE kimix_yyjson_mut_val *val)`
Appends `val` at the end of the array.
- Wraps: `yyjson_mut_arr_append()`
- Ownership: on success the array owns `val`.
- Errors: `false` when nothing was inserted (NULL arguments, `arr` not an array); `val` stays the caller's.

#### `bool kimix_yyjson_mut_arr_prepend(KIMIX_IN_OUT kimix_yyjson_mut_val *arr, KIMIX_TRANSFER KIMIX_NULLABLE kimix_yyjson_mut_val *val)`
Inserts `val` at the front of the array.
- Wraps: `yyjson_mut_arr_prepend()`
- Ownership: on success the array owns `val`.
- Errors: `false` as above.

#### `bool kimix_yyjson_mut_arr_insert(KIMIX_IN_OUT kimix_yyjson_mut_val *arr, KIMIX_TRANSFER KIMIX_NULLABLE kimix_yyjson_mut_val *val, size_t idx)`
Inserts `val` at position `idx`.
- Wraps: `yyjson_mut_arr_insert()`
- Ownership: on success the array owns `val`.
- Errors: `false` for a NULL argument, a non-array or an out-of-range index.
- Notes: a valid `idx` is `0..size` (`idx == size` appends).

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_arr_remove(KIMIX_IN_OUT kimix_yyjson_mut_val *arr, size_t idx)`
Takes the element at `idx` out of the array.
- Wraps: `yyjson_mut_arr_remove()` — the fork returns the node that left the array, not a bool, so this does too.
- Ownership: the result is BORROWED from the document: it may be re-inserted elsewhere or ignored, and it is never freed alone.
- Errors: `NULL` when nothing was removed.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_arr_remove_first(KIMIX_IN_OUT kimix_yyjson_mut_val *arr)`
Removes and returns the first element.
- Wraps: `yyjson_mut_arr_remove_first()`
- Ownership: BORROWED from the document, as `kimix_yyjson_mut_arr_remove`.
- Errors: `NULL` on an empty array or bad arguments.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_arr_remove_last(KIMIX_IN_OUT kimix_yyjson_mut_val *arr)`
Removes and returns the last element.
- Wraps: `yyjson_mut_arr_remove_last()`
- Ownership: BORROWED from the document.
- Errors: `NULL` on an empty array or bad arguments.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_arr_replace(KIMIX_IN_OUT kimix_yyjson_mut_val *arr, size_t idx, KIMIX_TRANSFER KIMIX_NULLABLE kimix_yyjson_mut_val *val)`
Puts `val` at `idx` and returns the element it displaced.
- Wraps: `yyjson_mut_arr_replace()`
- Ownership: on success the array owns `val`; the returned node is BORROWED from the document.
- Errors: `NULL` for a NULL argument, a non-array or an out-of-range index — the array is then unchanged and `val` is still owned by the caller.

#### `bool kimix_yyjson_mut_arr_clear(KIMIX_IN_OUT kimix_yyjson_mut_val *arr)`
Drops all elements of the array.
- Wraps: `yyjson_mut_arr_clear()`
- Ownership: the nodes stay in the document's pool and get reused.
- Errors: `false` for a NULL `arr` or a non-array.

#### `bool kimix_yyjson_mut_arr_add_null(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN_OUT kimix_yyjson_mut_val *arr)`
Creates a `null` and appends it.
- Wraps: `yyjson_mut_arr_add_null()`
- Ownership: `doc` (which must be the owner of `arr`) provides the node.
- Errors: `false` when nothing was appended (bad arguments or an allocation failure).

#### `bool kimix_yyjson_mut_arr_add_bool(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN_OUT kimix_yyjson_mut_val *arr, bool val)`
Creates a bool from `val` and appends it.
- Wraps: `yyjson_mut_arr_add_bool()`
- Ownership: the node comes from `doc`.
- Errors: `false` on bad arguments or allocation failure.

#### `bool kimix_yyjson_mut_arr_add_uint(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN_OUT kimix_yyjson_mut_val *arr, uint64_t num)`
Creates an unsigned integer and appends it.
- Wraps: `yyjson_mut_arr_add_uint()`
- Ownership: the node comes from `doc`.
- Errors: `false` on bad arguments or allocation failure.

#### `bool kimix_yyjson_mut_arr_add_sint(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN_OUT kimix_yyjson_mut_val *arr, int64_t num)`
Creates a signed integer and appends it.
- Wraps: `yyjson_mut_arr_add_sint()`
- Ownership: the node comes from `doc`.
- Errors: `false` on bad arguments or allocation failure.

#### `bool kimix_yyjson_mut_arr_add_real(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN_OUT kimix_yyjson_mut_val *arr, double num)`
Creates a real and appends it.
- Wraps: `yyjson_mut_arr_add_real()`
- Ownership: the node comes from `doc`.
- Errors: `false` on bad arguments or allocation failure.

#### `bool kimix_yyjson_mut_arr_add_str(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN_OUT kimix_yyjson_mut_val *arr, KIMIX_IN const char *str)`
Appends a string **without copying it**.
- Wraps: `yyjson_mut_arr_add_str()`
- Ownership: the bytes must stay alive and unmodified for the life of `doc`.
- Errors: `false` on bad arguments or allocation failure.

#### `bool kimix_yyjson_mut_arr_add_strn(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN_OUT kimix_yyjson_mut_val *arr, KIMIX_IN const char *str, size_t len)`
Appends a string of an explicit byte length, still without copying.
- Wraps: `yyjson_mut_arr_add_strn()`
- Ownership: the bytes must stay alive and unmodified for the life of `doc`.
- Errors: `false` on bad arguments or allocation failure.

#### `bool kimix_yyjson_mut_arr_add_strcpy(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN_OUT kimix_yyjson_mut_val *arr, KIMIX_IN const char *str)`
Appends a string and COPIES it into the document's string pool.
- Wraps: `yyjson_mut_arr_add_strcpy()`
- Ownership: the caller's buffer may be reused or released right after the call.
- Errors: `false` on bad arguments or allocation failure.

#### `bool kimix_yyjson_mut_arr_add_val(KIMIX_IN_OUT kimix_yyjson_mut_val *arr, KIMIX_TRANSFER KIMIX_NULLABLE kimix_yyjson_mut_val *val)`
Appends an existing value.
- Wraps: `yyjson_mut_arr_add_val()` — an alias of `yyjson_mut_arr_append()`.
- Ownership: the array takes ownership of `val` on success.
- Errors: `false` on bad arguments; `val` stays the caller's.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_arr_add_arr(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN_OUT kimix_yyjson_mut_val *arr)`
Appends a NEW empty array and returns it, so a nested container can be filled without a create-then-append pair.
- Wraps: `yyjson_mut_arr_add_arr()`
- Ownership: BORROWED from `doc`.
- Errors: `NULL` on failure.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_arr_add_obj(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN_OUT kimix_yyjson_mut_val *arr)`
Appends a NEW empty object under `arr` and returns it.
- Wraps: `yyjson_mut_arr_add_obj()`
- Ownership: BORROWED from `doc`.
- Errors: `NULL` on failure.

### 11. Mutable object mutation

In the two-value form `key` must be a string value made by THIS document's
creators (section 8); `val` becomes owned by the document on success. Each wraps
its same-named `yyjson_mut_obj_*()`.

#### `bool kimix_yyjson_mut_obj_add(KIMIX_IN_OUT kimix_yyjson_mut_val *obj, KIMIX_TRANSFER KIMIX_NULLABLE kimix_yyjson_mut_val *key, KIMIX_TRANSFER KIMIX_NULLABLE kimix_yyjson_mut_val *val)`
Appends a key-value pair **without de-duplicating**.
- Wraps: `yyjson_mut_obj_add()`
- Ownership: on success the object owns `key` and `val`.
- Errors: `false` when `obj` is not an object, `key` is not a string value, `val` is NULL, or the document could not allocate.
- Notes: the object may then hold two pairs with the same key; a lookup returns the first one. Use `kimix_yyjson_mut_obj_put()` for unique keys.

#### `bool kimix_yyjson_mut_obj_put(KIMIX_IN_OUT kimix_yyjson_mut_val *obj, KIMIX_TRANSFER KIMIX_NULLABLE kimix_yyjson_mut_val *key, KIMIX_TRANSFER KIMIX_NULLABLE kimix_yyjson_mut_val *val)`
Sets a key-value pair, removing every existing pair with the same key first.
- Wraps: `yyjson_mut_obj_put()`
- Ownership: on success the object owns `key` and `val`.
- Errors: `false` on bad arguments or allocation failure. A NULL `val` deletes the key, like `kimix_yyjson_mut_obj_remove()`.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_obj_remove(KIMIX_IN_OUT kimix_yyjson_mut_val *obj, KIMIX_IN const char *key)`
Removes every pair with the NUL-terminated `key` and returns the FIRST value removed.
- Wraps: `yyjson_mut_obj_remove_key()` — note: NOT the fork's `yyjson_mut_obj_remove()`, which takes a key *value* instead of a C string.
- Ownership: the returned value is BORROWED from the document; NULL means the key was not there.
- Errors: `NULL` when nothing was removed (missing key, NULL arguments, non-object).
- Notes: a linear scan.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_obj_remove_keyn(KIMIX_IN_OUT kimix_yyjson_mut_val *obj, KIMIX_IN const char *key, size_t key_len)`
The same with an explicit key length (no NUL terminator required).
- Wraps: `yyjson_mut_obj_remove_keyn()`
- Ownership: as `kimix_yyjson_mut_obj_remove`.
- Errors: `NULL` when nothing was removed.

#### `bool kimix_yyjson_mut_obj_clear(KIMIX_IN_OUT kimix_yyjson_mut_val *obj)`
Drops all pairs of the object.
- Wraps: `yyjson_mut_obj_clear()`
- Ownership: the nodes stay in the document's pool.
- Errors: `false` for a NULL `obj` or a non-object.

#### `bool kimix_yyjson_mut_obj_rename_key(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN_OUT kimix_yyjson_mut_val *obj, KIMIX_IN const char *key, KIMIX_IN const char *new_key)`
Renames an existing key in place: the pair keeps its position, only the key's text changes.
- Wraps: `yyjson_mut_obj_rename_key()`
- Ownership: `new_key` is COPIED into the document's string pool.
- Errors: `false` when `obj` is not an object, `key` is missing, or the copy failed.

#### `bool kimix_yyjson_mut_obj_add_null(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN_OUT kimix_yyjson_mut_val *obj, KIMIX_IN const char *key)`
Adds a freshly created `null` pair under `key`.
- Wraps: `yyjson_mut_obj_add_null()`
- Ownership: `doc` must own `obj`; the key is created by yyjson from `key` and is NOT copied, so `key` must stay alive for the life of `doc`.
- Errors: `false` on bad arguments or allocation failure.

#### `bool kimix_yyjson_mut_obj_add_bool(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN_OUT kimix_yyjson_mut_val *obj, KIMIX_IN const char *key, bool val)`
Adds a freshly created bool pair.
- Wraps: `yyjson_mut_obj_add_bool()`
- Ownership: the key is not copied — keep `key` alive for the life of `doc`.
- Errors: `false` on bad arguments or allocation failure.

#### `bool kimix_yyjson_mut_obj_add_uint(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN_OUT kimix_yyjson_mut_val *obj, KIMIX_IN const char *key, uint64_t val)`
Adds an unsigned integer pair.
- Wraps: `yyjson_mut_obj_add_uint()`
- Ownership: the key is not copied.
- Errors: `false` on bad arguments or allocation failure.

#### `bool kimix_yyjson_mut_obj_add_sint(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN_OUT kimix_yyjson_mut_val *obj, KIMIX_IN const char *key, int64_t val)`
Adds a signed integer pair.
- Wraps: `yyjson_mut_obj_add_sint()`
- Ownership: the key is not copied.
- Errors: `false` on bad arguments or allocation failure.

#### `bool kimix_yyjson_mut_obj_add_real(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN_OUT kimix_yyjson_mut_val *obj, KIMIX_IN const char *key, double val)`
Adds a real pair.
- Wraps: `yyjson_mut_obj_add_real()`
- Ownership: the key is not copied.
- Errors: `false` on bad arguments or allocation failure.

#### `bool kimix_yyjson_mut_obj_add_str(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN_OUT kimix_yyjson_mut_val *obj, KIMIX_IN const char *key, KIMIX_IN const char *val)`
Adds a string pair with the value bytes NOT copied.
- Wraps: `yyjson_mut_obj_add_str()`
- Ownership: both `key` and `val` must stay alive for the life of `doc`.
- Errors: `false` on bad arguments or allocation failure.

#### `bool kimix_yyjson_mut_obj_add_strn(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN_OUT kimix_yyjson_mut_val *obj, KIMIX_IN const char *key, KIMIX_IN const char *val, size_t len)`
The same with an explicit value length, still no copy.
- Wraps: `yyjson_mut_obj_add_strn()`
- Ownership: `key` and `val` must stay alive for the life of `doc`.
- Errors: `false` on bad arguments or allocation failure.

#### `bool kimix_yyjson_mut_obj_add_strcpy(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN_OUT kimix_yyjson_mut_val *obj, KIMIX_IN const char *key, KIMIX_IN const char *val)`
Adds a string pair, COPYING the value into the document's pool.
- Wraps: `yyjson_mut_obj_add_strcpy()`
- Ownership: the key is still not copied; the value buffer may be reused immediately.
- Errors: `false` on bad arguments or allocation failure.

#### `bool kimix_yyjson_mut_obj_add_val(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN_OUT kimix_yyjson_mut_val *obj, KIMIX_IN const char *key, KIMIX_TRANSFER KIMIX_NULLABLE kimix_yyjson_mut_val *val)`
Attaches an existing value under `key`.
- Wraps: `yyjson_mut_obj_add_val()`
- Ownership: the key is created by yyjson (not copied) and `val` becomes owned by `doc` on success.
- Errors: `false` on bad arguments or allocation failure.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_obj_add_arr(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN_OUT kimix_yyjson_mut_val *obj, KIMIX_IN const char *key)`
Adds a NEW empty array under `key` and returns it.
- Wraps: `yyjson_mut_obj_add_arr()`
- Ownership: BORROWED from `doc`; the key is not copied.
- Errors: `NULL` on failure.

#### `kimix_yyjson_mut_val *kimix_yyjson_mut_obj_add_obj(KIMIX_IN_OUT kimix_yyjson_mut_doc *doc, KIMIX_IN_OUT kimix_yyjson_mut_val *obj, KIMIX_IN const char *key)`
Adds a NEW empty object under `key` and returns it.
- Wraps: `yyjson_mut_obj_add_obj()`
- Ownership: BORROWED from `doc`; the key is not copied.
- Errors: `NULL` on failure.

### 12. Writing a mutable document / value

#### `char *kimix_yyjson_mut_write(KIMIX_IN const kimix_yyjson_mut_doc *doc, uint32_t flags, KIMIX_OUT KIMIX_NULLABLE size_t *len, KIMIX_OUT KIMIX_NULLABLE kimix_yyjson_write_err *err)`
Serialises a mutable document into a freshly allocated string.
- Wraps: `yyjson_mut_write_opts()` with the library's mimalloc allocator — never the libc-allocating `yyjson_mut_write()` convenience form.
- Ownership: exactly as `kimix_yyjson_write()`: the string is TRANSFERred and must be released with `kimix_yyjson_str_free()`.
- Errors: `NULL` on failure (no root, unserializable value, NaN/Infinity without the flag, allocation failure); `err->code` says which.

#### `size_t kimix_yyjson_mut_write_buf(KIMIX_OUT char *buf, size_t buf_len, KIMIX_IN const kimix_yyjson_mut_doc *doc, uint32_t flags, KIMIX_OUT KIMIX_NULLABLE kimix_yyjson_write_err *err)`
The allocation-free variant into the caller's buffer.
- Wraps: `yyjson_mut_write_buf()`
- Ownership: nothing to free; `buf` is the caller's.
- Errors: returns the bytes written, or `0` on any failure.
- Notes: `buf` must be larger than the final JSON size — see `kimix_yyjson_write_buf()`.

#### `char *kimix_yyjson_mut_val_write(KIMIX_IN const kimix_yyjson_mut_val *v, uint32_t flags, KIMIX_OUT KIMIX_NULLABLE size_t *len, KIMIX_OUT KIMIX_NULLABLE kimix_yyjson_write_err *err)`
Serialises one value of a mutable document.
- Wraps: `yyjson_mut_val_write_opts()` with the mimalloc allocator.
- Ownership: TRANSFERred — free the result with `kimix_yyjson_str_free()`.
- Errors: `NULL` for a NULL `v` or on failure.

---

## JSON repair — `<api/ffi_repair.h>` (`kimix_repair*`, `kimix_json_*`)

`kimix::repair()` (`src/core/json_repair.h`) behind C: a tolerant, non-recursive
re-parse of the malformed JSON LLMs emit for tool calls — markdown fences,
double-quoted or unquoted keys, `True`/`None`/`NaN`/`0x1A`, dropped commas and
colons, unclosed containers, values cut off at the token limit, raw newlines in
strings, prose wrapped around the object — re-serialised as canonical JSON a
strict parser accepts. Results are delivered into a `kimix_vec`, so the whole
`ffi_vec.h` contract (init/destroy pair, guard word, one heap, moves are the only
cheap transfer) applies unchanged.

**The result convention** — the one thing to remember: `kimix::repair()` uses
EMPTYNESS as its status. An EMPTY result means the input was already strictly
valid JSON (nothing to hand back; parse the bytes you already have) — and, for
completeness, an input the tolerant parser could not turn into valid JSON is also
empty, because the library never emits invalid JSON. A NON-EMPTY result is the
repaired, strictly valid JSON whose LAST byte is the NUL terminator, so
`kimix_vec_size()` is text length + 1 and the JSON text is the first `size() - 1`
bytes. Nothing here throws; failures are a `kimix_status`, NULL or `false`.

The borrowed result pair is the POD `kimix_str_view { const char *data; size_t
length; }` — the C shape of `kimix::string_view`: `data` is NOT NUL-terminated
and `length` is in BYTES (both 0/NULL for the empty view).

### Validity probe

#### `bool kimix_json_is_valid(KIMIX_IN const void *json, size_t len)`
"Would `kimix_repair()` return an empty result for these bytes because they need no repair?" — the strict validity check `kimix::repair()` performs as its very first step.
- Wraps: re-implements the `is_valid_json()` helper of `src/core/json_repair.cpp` (anonymous namespace, not exported) with `yyjson_read_opts()` over the library's mimalloc `yyjson_alc` — a full parse, not a peek: the non-INSITU reader copies the input into a padded buffer and allocates the value/string pools, then this call frees everything before returning.
- Ownership: nothing is handed to the caller: no `kimix_vec`, no repaired text, one parse and one allocation round-trip, both released internally. `json` need not be NUL-terminated; `len` is bytes.
- Errors: returns `true`/`false` only — it cannot fail. NULL `json` with `len == 0` is `false`, not an error.
- Notes: an EMPTY input is NOT valid (`len == 0` yields `false`, which is what the probe answers anyway: yyjson rejects an empty document and `kimix::repair("")` produces the text `"null"`). Consistency: `true` ⇒ the result vector is EMPTY; `false` does NOT guarantee a non-empty result.

#### `bool kimix_json_is_valid_str(KIMIX_IN const char *nul_terminated_json)`
The NUL-terminated spelling of the same probe; the length is `strlen(nul_terminated_json)`.
- Wraps: `yyjson_read_opts()` on the `strlen`-derived range.
- Ownership: nothing to free.
- Errors: `false` for NULL (an empty input is not valid, and it is not an error).
- Notes: embedded NULs are not representable here, and the bytes must be valid UTF-8 for the parser to accept them at all.

### Repairing into a placeholder

#### `kimix_status kimix_repair(KIMIX_OUT kimix_vec *out, KIMIX_IN const void *json, size_t len)`
Repairs `[json, json + len)` and MOVES the result into the raw storage of `out`.
- Wraps: `kimix::vector<char> kimix::repair(kimix::string_view json)`, moved through `kimix::api::vec_construct_move_from_char()` — the same way `kimix_vec_init_from()` constructs its vector, so no byte of the repaired text is copied across the boundary.
- Ownership: `out` needs no prior init and does not have to be destroyed and re-created between calls (use `kimix_repair_assign()` for that); on success it holds a live vector its owner destroys with `kimix_vec_destroy()`. `json` is caller-owned input read during the call; `len` is bytes, no terminator required.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `out` or a NULL `json` with `len > 0`; `KIMIX_ERR_INVALID_STATE` when `out` already holds a live vector; `KIMIX_OK` otherwise — including when the input was already valid, which yields an EMPTY vector ("nothing to repair" is a success). Never `KIMIX_ERR_OUT_OF_MEMORY` (the vector's allocator aborts on exhaustion). On any error `out` is left untouched.
- Notes: a NULL `json` with `len == 0` is the empty input, which core repairs to the text `"null"` — so the result is NON-empty. A non-empty result ends with `'\0'` as its last byte.

#### `kimix_status kimix_repair_str(KIMIX_OUT kimix_vec *out, KIMIX_IN const char *nul_terminated_json)`
The NUL-terminated spelling of `kimix_repair()`; the input length is `strlen(nul_terminated_json)`.
- Wraps: `kimix::repair()` on the `strlen`-derived view, moved into `out`.
- Ownership: same result convention and same ownership as `kimix_repair()`.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `nul_terminated_json` (there is no length to fall back on — pass `""` or `kimix_repair(out, NULL, 0)` to repair the empty input), `KIMIX_ERR_INVALID_STATE` when `out` already holds a live vector, `KIMIX_OK` otherwise.

#### `kimix_status kimix_repair_assign(KIMIX_IN_OUT kimix_vec *out, KIMIX_IN const void *json, size_t len)`
Same as `kimix_repair()`, but ASSIGNs into a placeholder that already holds a live vector (`*out = std::move(repaired)`).
- Wraps: `kimix::repair()` plus `std::vector::operator=` (move).
- Ownership: the previous content is released on the library heap and the repaired bytes take its place; `out` stays initialised and keeps being the object its owner destroys exactly once. This is the call to use to repair into a long-lived buffer in a loop.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `out` or a NULL `json` with `len > 0`; `KIMIX_ERR_INVALID_STATE` when `out` is NOT initialised (nothing to assign into); `KIMIX_OK` otherwise, and on error the vector keeps its old content.
- Notes: an empty result still replaces the previous content — by nothing.

#### `kimix_vec *kimix_repair_new(KIMIX_IN const void *json, size_t len)`
Heap convenience for bindings that prefer a pointer over embedding a placeholder: allocates one `kimix_vec` on the library heap and fills it with the repair of `[json, json + len)`.
- Wraps: `kimix_vec_new()` semantics + `kimix::repair()`
- Ownership: the caller owns the placeholder and MUST release it with `kimix_vec_free()`, never with its own `free()`.
- Errors: `NULL` on an allocation failure or a NULL `json` with `len > 0` (nothing leaks — the placeholder is freed again before NULL is returned).
- Notes: to distinguish "was already valid", check `kimix_vec_size() == 0`.

### Reading a result

#### `kimix_status kimix_repaired_view(KIMIX_BORROWED const kimix_vec *result, KIMIX_OUT kimix_str_view *out_view)`
The repaired text WITHOUT its trailing `'\0'` — the first `size() - 1` bytes of `result`.
- Wraps: `kimix::repaired_view(const vector<char>&)` of `src/core/json_repair.h`; the placeholder is validated through the public accessor semantics (the guard word of `api/detail.h`) before a single byte is read.
- Ownership: the view is BORROWED from `result`: it dies with any call that resizes, assigns, moves-from or destroys the vector, and with `kimix_vec_destroy()` / `kimix_vec_free()`. `*out_view` is `{ NULL, 0 }` plus `KIMIX_OK` for a live but EMPTY result (the input was already valid), `{ data(), size() - 1 }` for a live non-empty one.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `out_view` or NULL `result`; `KIMIX_ERR_INVALID_STATE` for a dead placeholder — `*out_view` is neutralised to `{ NULL, 0 }` first.
- Notes: the helper drops the LAST byte unconditionally, exactly like the C++ one, so call it on an unmodified result: a buffer you mutated through `ffi_vec.h` loses its real last byte.

#### `const char *kimix_repaired_cstr(KIMIX_BORROWED const kimix_vec *result)`
The same text as a NUL-terminated C string — a non-empty result already ends with `'\0'` inside its buffer, so this simply returns `data()`: no copy, no allocation.
- Wraps: the vector's `data()` under core's trailing-NUL convention.
- Ownership: BORROWED from `result` — invalid after any mutation of the vector (resize / reserve / assign / append / swap / move-from) and after `kimix_vec_destroy()` / `kimix_vec_free()`. Never free it.
  - Errors: `NULL` for an empty result (the input was already valid: there is no text to point at), for a dead placeholder and for a NULL `result`.
---
## SQLite — `<api/ffi_sqlite.h>` (`kimix_sqlite_*`)

The SQLite3 C API re-exported over the vendored amalgamation (`src/ext/sqlite_amalgamation`,
built as the `kimix-sqlite3` target with FTS5 and `SQLITE_THREADSAFE=1`). The handles
(`kimix_sqlite_db *`, `kimix_sqlite_stmt *`) are the real `sqlite3` / `sqlite3_stmt`
behind opaque typedefs — this area adds no bookkeeping, so every SQLite semantic
(lazy open, error latching, busy handling, statement ownership) carries over
untouched. What it does add is the contract of the whole surface: NULL handles are
answered with `KIMIX_ERR_INVALID_ARG` (or the documented neutral value) instead of
being passed to SQLite, and a SQLite failure maps to `KIMIX_ERR_FAILED` — except
`SQLITE_RANGE`, which maps to `KIMIX_ERR_OUT_OF_RANGE` (the caller's parameter index,
not the data, is wrong). `kimix_sqlite_step()` returns the raw `int` result code:
the `KIMIX_SQLITE_ROW` / `KIMIX_SQLITE_DONE` / extended-code vocabulary IS its API.
The constants in `kimix_sqlite_rc` / `kimix_sqlite_type` / `kimix_sqlite_open_flags`
are SQLite's own published values, frozen across releases — a binding may hard-code
them. `kimix_sqlite_open` forces `SQLITE_OPEN_FULLMUTEX`, so a connection is
serialized and may cross threads.

**One heap, one owned buffer.** The ONLY buffer this area hands ownership of is the
`kimix_sqlite_exec()` error message — a NUL-terminated UTF-8 string on this library's
mimalloc heap (the wrapper copies the SQLite text), released with `kimix_mem_free()`,
never with `sqlite3_free()` or the caller's own `free()`. Everything else returned
here (`errmsg`, `libversion`, `column_text`, `column_blob`, `column_name`) is
BORROWED with the lifetime the entries below state; never free it.

### Library
#### `const char *kimix_sqlite_libversion(void)`
The SQLite library version string, e.g. `"3.46.1"`.
- Wraps: `sqlite3_libversion()`.
- Ownership: static library storage; never free it.
- Errors: never fails.
#### `int kimix_sqlite_libversion_number(void)`
The SQLite version as `(major * 1 000 000) + (minor * 1 000) + patch`, e.g. `3046001`.
- Wraps: `sqlite3_libversion_number()`.
- Ownership: nothing.
- Errors: never fails.
#### `bool kimix_sqlite_threadsafe(void)`
True when SQLite was compiled serialized or multi-threaded (this build: always true).
- Wraps: `sqlite3_threadsafe()`.
- Ownership: nothing.
- Errors: never fails.
### Connection lifetime
#### `kimix_status kimix_sqlite_open(KIMIX_IN const char *filename, KIMIX_OUT kimix_sqlite_db **out_db)`
Opens (or creates) `filename` READWRITE | CREATE | FULLMUTEX — `":memory:"` for a private in-memory database, `""` for a private temporary on-disk one.
- Wraps: `sqlite3_open_v2()`.
- Ownership: on success the caller owns `*out_db` and releases it with exactly one `kimix_sqlite_close()`; `*out_db` is written only on success.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `filename` or `out_db`; `KIMIX_ERR_FAILED` when the open itself failed (no connection exists afterwards, so nothing to read the message from). A SUCCESSFUL open does NOT prove the file is usable — SQLite opens lazily; the first real operation reports a missing/corrupt file.
#### `kimix_status kimix_sqlite_open_v2(KIMIX_IN const char *filename, KIMIX_OUT kimix_sqlite_db **out_db, KIMIX_IN int flags)`
`kimix_sqlite_open()` with the caller choosing the mode; `flags` is an OR of `kimix_sqlite_open_flags` (0 behaves like READONLY). FULLMUTEX is forced on regardless.
- Wraps: `sqlite3_open_v2()`.
- Ownership: same as `kimix_sqlite_open()`.
- Errors: same as `kimix_sqlite_open()`.
#### `kimix_status kimix_sqlite_close(KIMIX_TRANSFER kimix_sqlite_db *db)`
Closes the connection, silently finalizing every statement still attached to it (a forgotten `kimix_sqlite_finalize()` is cleaned up here, exactly like `sqlite3_close()`).
- Wraps: `sqlite3_close()`.
- Ownership: the handle dangles after the call; closing twice is undefined behaviour, like `sqlite3_close()` twice.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `db`; `KIMIX_OK` on a clean close.
### Error reporting
#### `const char *kimix_sqlite_errmsg(KIMIX_IN const kimix_sqlite_db *db)`
The English message of the most recent failed call on this connection (SQLite's own `"not an error"` text when nothing failed yet).
- Wraps: `sqlite3_errmsg()`.
- Ownership: BORROWED from the connection — valid until the next SQLite call on the same connection or `kimix_sqlite_close()`; never free it.
- Errors: `NULL db` yields `""` (the neutral string). Never fails.
#### `int kimix_sqlite_errcode(KIMIX_IN const kimix_sqlite_db *db)`
The primary result code of the most recent failed call (`KIMIX_SQLITE_OK` when nothing failed yet).
- Wraps: `sqlite3_errcode()`.
- Ownership: nothing.
- Errors: `NULL db` yields `KIMIX_SQLITE_MISUSE`. Never fails.
#### `int kimix_sqlite_extended_errcode(KIMIX_IN const kimix_sqlite_db *db)`
The extended result code of the most recent failed call (primary code ORed with the sub-code, e.g. `2067` for `SQLITE_CONSTRAINT_UNIQUE`; equal to the primary code when there is no sub-code).
- Wraps: `sqlite3_extended_errcode()`.
- Ownership: nothing.
- Errors: `NULL db` yields `KIMIX_SQLITE_MISUSE`. Never fails.
### One-shot execution
#### `kimix_status kimix_sqlite_exec(KIMIX_IN_OUT kimix_sqlite_db *db, KIMIX_IN const char *sql, KIMIX_OUT KIMIX_NULLABLE char **out_errmsg)`
Runs one or more `;`-separated SQL statements (no parameters, no result rows — DDL/DML/PRAGMA; SELECT goes through a prepared statement).
- Wraps: `sqlite3_exec()` (without a row callback).
- Ownership: on failure, when `out_errmsg` is not NULL, `*out_errmsg` receives a NUL-terminated UTF-8 message on THIS library's mimalloc heap — release with `kimix_mem_free()` (never `sqlite3_free()` / the caller's `free()`). On success `*out_errmsg` is untouched. The same message stays readable through `kimix_sqlite_errmsg()` without any heap involvement.
- Errors: `KIMIX_OK` when every statement ran; `KIMIX_ERR_INVALID_ARG` for a NULL `db` or `sql`; `KIMIX_ERR_FAILED` when a statement failed.
### Changes
#### `int64_t kimix_sqlite_last_insert_rowid(KIMIX_IN const kimix_sqlite_db *db)`
The rowid of the most recent successful INSERT (0 when none).
- Wraps: `sqlite3_last_insert_rowid()`.
- Ownership: nothing.
- Errors: 0 for a NULL `db`. Never fails. SQLite resets it on every new INSERT — read it right after the step that inserted.
#### `int64_t kimix_sqlite_changes(KIMIX_IN const kimix_sqlite_db *db)`
The rows modified by the most recent completed INSERT/UPDATE/DELETE.
- Wraps: `sqlite3_changes64()`.
- Ownership: nothing.
- Errors: 0 for a NULL `db`. Never fails. Reset by SQLite on every new data-changing statement — read it right after the step.
#### `kimix_status kimix_sqlite_busy_timeout(KIMIX_IN_OUT kimix_sqlite_db *db, KIMIX_IN int milliseconds)`
How long SQLite waits for a locked database file before returning `KIMIX_SQLITE_BUSY` (0 = no wait, the SQLite default).
- Wraps: `sqlite3_busy_timeout()`.
- Ownership: nothing.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `db`; `KIMIX_OK` otherwise.
### Prepared statements: lifetime
#### `kimix_status kimix_sqlite_prepare(KIMIX_IN kimix_sqlite_db *db, KIMIX_IN const char *sql, KIMIX_OUT kimix_sqlite_stmt **out_stmt)`
Compiles the ONE statement `sql` into a statement owned by `db` (trailing SQL after the first complete statement is ignored).
- Wraps: `sqlite3_prepare_v2()`.
- Ownership: on success the caller owns `*out_stmt` and releases it with exactly one `kimix_sqlite_finalize()`; the statement borrows its connection and dangles with it. `*out_stmt` is written only on success.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `db`, `sql` or `out_stmt`; `KIMIX_ERR_FAILED` for a compile error — `kimix_sqlite_errmsg(db)` describes it.
#### `int kimix_sqlite_step(KIMIX_IN_OUT kimix_sqlite_stmt *stmt)`
Advances the statement: `KIMIX_SQLITE_ROW` when a row is ready (read it with the `kimix_sqlite_column_*` family, then step again), `KIMIX_SQLITE_DONE` when the statement finished; any other value is an error (`kimix_sqlite_errmsg()` on the owning connection). A fresh statement starts before the first row.
- Wraps: `sqlite3_step()`.
- Ownership: nothing (the row the `KIMIX_SQLITE_ROW` exposes is borrowed — valid until the next step/reset/finalize).
- Errors: `KIMIX_SQLITE_MISUSE` for a NULL `stmt`.
#### `kimix_status kimix_sqlite_finalize(KIMIX_TRANSFER kimix_sqlite_stmt *stmt)`
Releases the statement; reports what the last step could not.
- Wraps: `sqlite3_finalize()`.
- Ownership: the handle dangles after the call.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `stmt`; `KIMIX_OK` when the statement ran cleanly; `KIMIX_ERR_FAILED` when its last step itself failed (the error the statement died with).
#### `kimix_status kimix_sqlite_reset(KIMIX_IN_OUT kimix_sqlite_stmt *stmt)`
Back to the starting state WITHOUT clearing the parameter bindings — the cheap way to re-run an INSERT in a loop (the same bound values apply).
- Wraps: `sqlite3_reset()`.
- Ownership: nothing.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `stmt`; `KIMIX_ERR_FAILED` when the most recent step failed.
#### `kimix_status kimix_sqlite_clear_bindings(KIMIX_IN_OUT kimix_sqlite_stmt *stmt)`
Clears every parameter binding back to SQL NULL (the values, not the parameter count).
- Wraps: `sqlite3_clear_bindings()`.
- Ownership: nothing.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `stmt`; `KIMIX_OK` otherwise.
### Prepared statements: parameter binding
#### `int kimix_sqlite_bind_parameter_count(KIMIX_IN const kimix_sqlite_stmt *stmt)`
The number of parameters (`?`, `?NNN`, `:name`, `@name`, `$name`).
- Wraps: `sqlite3_bind_parameter_count()`.
- Ownership: nothing.
- Errors: 0 for a NULL `stmt`. Never fails.
#### `int kimix_sqlite_bind_parameter_index(KIMIX_IN const kimix_sqlite_stmt *stmt, KIMIX_IN const char *name)`
The 1-based index of the parameter called `name` (leading `:`/`@`/`$` INCLUDED in the lookup).
- Wraps: `sqlite3_bind_parameter_index()`.
- Ownership: nothing.
- Errors: 0 when the name is not a parameter, and for a NULL `stmt` or `name` (the neutral value doubles as the error). Never fails.
#### `kimix_status kimix_sqlite_bind_int64(KIMIX_IN_OUT kimix_sqlite_stmt *stmt, KIMIX_IN int index, KIMIX_IN int64_t value)`
Binds a signed 64-bit integer to 1-based `index`.
- Wraps: `sqlite3_bind_int64()`.
- Ownership: the value is copied into the statement; a binding survives step/reset and is cleared by `kimix_sqlite_clear_bindings()` or the next bind on the same index.
- Errors: `KIMIX_ERR_INVALID_ARG` for a NULL `stmt`; `KIMIX_ERR_OUT_OF_RANGE` for an `index` outside `[1, bind_parameter_count()]`.
#### `kimix_status kimix_sqlite_bind_double(KIMIX_IN_OUT kimix_sqlite_stmt *stmt, KIMIX_IN int index, KIMIX_IN double value)`
Binds an IEEE-754 double.
- Wraps: `sqlite3_bind_double()`.
- Ownership / Errors: same as `kimix_sqlite_bind_int64()`.
#### `kimix_status kimix_sqlite_bind_null(KIMIX_IN_OUT kimix_sqlite_stmt *stmt, KIMIX_IN int index)`
Binds the SQL NULL value.
- Wraps: `sqlite3_bind_null()`.
- Ownership / Errors: same as `kimix_sqlite_bind_int64()`.
#### `kimix_status kimix_sqlite_bind_text(KIMIX_IN_OUT kimix_sqlite_stmt *stmt, KIMIX_IN int index, KIMIX_IN KIMIX_NULLABLE const char *text, KIMIX_IN int length)`
Binds UTF-8 text, `length` BYTES (not code points). `length == 0` or `text == NULL` binds SQL NULL — pass `1` with a pointer to `""` for an empty string.
- Wraps: `sqlite3_bind_text()` with `SQLITE_TRANSIENT` (the statement copies the bytes at bind time, so the caller's buffer may die immediately).
- Ownership / Errors: same as `kimix_sqlite_bind_int64()`, plus `KIMIX_ERR_INVALID_ARG` for `length < 0`.
#### `kimix_status kimix_sqlite_bind_blob(KIMIX_IN_OUT kimix_sqlite_stmt *stmt, KIMIX_IN int index, KIMIX_IN KIMIX_NULLABLE const void *data, KIMIX_IN int length)`
Binds an opaque blob, `length` BYTES. `length == 0` or `data == NULL` binds SQL NULL — pass `1` with any pointer for a zero-length blob.
- Wraps: `sqlite3_bind_blob()` with `SQLITE_TRANSIENT`.
- Ownership / Errors: same as `kimix_sqlite_bind_text()`.
### Result columns
#### `int kimix_sqlite_column_count(KIMIX_IN const kimix_sqlite_stmt *stmt)`
The number of columns of the current (or next) result row — the SELECT-list width, also for PRAGMA results.
- Wraps: `sqlite3_column_count()`.
- Ownership: nothing.
- Errors: 0 for a NULL `stmt`. Never fails.
#### `int kimix_sqlite_column_type(KIMIX_IN const kimix_sqlite_stmt *stmt, KIMIX_IN int col)`
The storage class of column `col` in the CURRENT row (a `kimix_sqlite_type` value) — read it before choosing which typed accessor to call.
- Wraps: `sqlite3_column_type()`.
- Ownership: nothing.
- Errors: `KIMIX_SQLITE_NULL` for a NULL `stmt` or an out-of-range `col`. Never fails.
#### `int64_t kimix_sqlite_column_int64(KIMIX_IN const kimix_sqlite_stmt *stmt, KIMIX_IN int col)`
The value of column `col` as a signed 64-bit integer (SQLite converts; unparsing text becomes 0, a REAL truncates toward zero).
- Wraps: `sqlite3_column_int64()`.
- Ownership: nothing.
- Errors: 0 for a NULL `stmt` or an out-of-range `col`. Never fails.
#### `double kimix_sqlite_column_double(KIMIX_IN const kimix_sqlite_stmt *stmt, KIMIX_IN int col)`
The value of column `col` as a double (integers widen exactly).
- Wraps: `sqlite3_column_double()`.
- Ownership: nothing.
- Errors: 0.0 for a NULL `stmt` or an out-of-range `col`. Never fails.
#### `int kimix_sqlite_column_bytes(KIMIX_IN const kimix_sqlite_stmt *stmt, KIMIX_IN int col)`
The byte length of the column's text/blob value (call AFTER the matching `column_text()`/`column_blob()` when the length matters — the accessor that produced the value defines the encoding width).
- Wraps: `sqlite3_column_bytes()`.
- Ownership: nothing.
- Errors: 0 for a NULL `stmt`, an out-of-range `col`, or a SQL NULL value. Never fails.
#### `const char *kimix_sqlite_column_text(KIMIX_IN const kimix_sqlite_stmt *stmt, KIMIX_IN int col)`
The text value of column `col` as NUL-terminated UTF-8.
- Wraps: `sqlite3_column_text()` (its historical `unsigned char *` spelling is cast back to `char *`).
- Ownership: BORROWED — valid until the next step/reset/finalize on this statement; never free it.
- Errors: `NULL` for a SQL NULL value (test `kimix_sqlite_column_type()` first), a NULL `stmt` or an out-of-range `col`.
#### `const void *kimix_sqlite_column_blob(KIMIX_IN const kimix_sqlite_stmt *stmt, KIMIX_IN int col)`
The blob value of column `col` as raw bytes, `kimix_sqlite_column_bytes()` long.
- Wraps: `sqlite3_column_blob()`.
- Ownership: BORROWED with the same lifetime as `column_text()`; never free it.
- Errors: `NULL` for a SQL NULL value, an empty blob, a NULL `stmt` or an out-of-range `col` — treat 0 bytes as empty whether the pointer is NULL or not.
#### `const char *kimix_sqlite_column_name(KIMIX_IN const kimix_sqlite_stmt *stmt, KIMIX_IN int col)`
The name of column `col` as declared in the SELECT list (the `AS` alias when present), NUL-terminated UTF-8.
- Wraps: `sqlite3_column_name()`.
- Ownership: BORROWED with the same lifetime as `column_text()`; never free it.
- Errors: `NULL` for a NULL `stmt` or an out-of-range `col`; SQLite synthesizes names like `"column"` when the query names nothing.
---
## Graph database — `<api/ffi_graphdb.h>` (`kimix_graphdb_*`)

The C ABI of `kimix-graph-db` (`src/graph_db/graph_c_api.h`, built as the `kimix-graph-db` static archive) re-exported one line per entry point (see `api/ffi_graphdb.cpp`): 72 `kimix_graphdb_*` functions that forward to their `kimix_gdb_*` twins with identical signatures and types, so every graph semantic of the archive carries over untouched. The wrappers exist because `graph_c_api.cpp` has no export macro and nothing of it leaves a shared image otherwise — this family puts it behind the house `KIMIX_FFI` surface without touching `src/graph_db`. The POD structs (`kimix_gdb_*`) and the `KIMIX_GDB_*` constants are the archive's own, included through `<api/ffi_graphdb.h>`, never re-declared.

**Status contract.** Every fallible entry point returns `int32_t`, one of the GDI status codes (0 ok, 1..2 warnings, 3..62 errors) — NOT `kimix_status`: the numbers are identical to `kimix::graph_db::GdiStatus` and to the managed `Semevia.Gdi.GdiError`, and `KIMIX_GDB_ERR_ARGUMENT` (4), not `KIMIX_ERR_INVALID_ARG`, is what a NULL argument answers. `kimix_graphdb_status_name()` names a code. A failed call leaves the caller's out-parameters untouched.

**Two-phase, caller-owned buffers.** There is NO library allocation on read paths. Every variable-length result follows one protocol: call once with the array pointer NULL (or capacity 0) to learn `*out_count` / `*out_scratch_bytes`, then call again with caller-owned storage; too-small storage answers `KIMIX_GDB_ERR_BUFFER` and still reports the needed sizes. Variable-length payloads (property values, schema names) land in a caller-provided scratch buffer that each record indexes with (offset, length).

**Ownership.** The ONLY object the family allocates is the session (`kimix_graphdb_open`); it is released by exactly one `kimix_graphdb_close`, and no other call in the family ever hands the caller a pointer to free — so there is no cross-heap free to get wrong. `version_string` / `status_name` return static library storage; never free it.

**One open transaction per session.** `tx_begin` twice (or commit/abort with none open) is `KIMIX_GDB_ERR_TRANSACTION`; the collective scope is read-only and every write inside answers `KIMIX_GDB_ERR_READ_ONLY_TRANSACTION`. Threading follows the archive: one session per worker, single-threaded per session.

### 1. Library / ABI queries

#### `uint32_t kimix_graphdb_abi_version(void);`
The `KIMIX_GDB_ABI_VERSION` the graph archive was compiled with. Assert it before trusting a mirrored layout.
- Wraps: `kimix_gdb_abi_version()` — a one-line forward, nothing added.
- Ownership: nothing to free.
- Errors: never fails.

#### `const char *kimix_graphdb_version_string(void);`
The graph-db version string (`"graph db 1.2.3"` shape), from the archive's `KIMIX_GRAPH_DB_VERSION`.
- Wraps: `kimix_gdb_version_string()` — a one-line forward, nothing added.
- Ownership: static library storage; never free it.
- Errors: never fails.

#### `int32_t kimix_graphdb_layout_info(kimix_gdb_layout *out);`
Fills the POD `kimix_gdb_layout` with the struct sizes of the running image (`sizeof_property`, `sizeof_vertex_key`, ...), so a binding can check its own mirrors before the first call.
- Wraps: `kimix_gdb_layout_info()` — a one-line forward, nothing added.
- Ownership: `out` is caller-owned storage, fully written on success.
- Errors: `KIMIX_GDB_ERR_ARGUMENT` (4) for a NULL `out`.

#### `const char *kimix_graphdb_status_name(int32_t status);`
The textual name of a status code (`"ok"`, `"error_vertex"`, ...).
- Wraps: `kimix_gdb_status_name()` — a one-line forward, nothing added.
- Ownership: static library storage; never free it.
- Errors: never fails; an unknown code answers `"status_unknown"` (never NULL).

### 2. Session lifecycle

The session is the family's ONLY allocation: nothing else here ever hands the caller a pointer to free. `directory = NULL` (or `""`) opens a purely in-memory database.

#### `int32_t kimix_graphdb_open(const kimix_gdb_open_options *options, kimix_gdb_session **out);`
Opens a session over `*options` (a NULL `options` uses the library defaults: auto-create schema on, unique keys enforced, parallel/self edges allowed, 64 MiB journal).
- Wraps: `kimix_gdb_open()` — a one-line forward, nothing added.
- Ownership: on `KIMIX_GDB_OK` the caller owns `*out` and releases it with exactly one `kimix_graphdb_close()`; `*out` is written only on success.
- Errors: `KIMIX_GDB_ERR_ARGUMENT` for a NULL `out` or an unusable `directory`; the store's own open failures pass through.

#### `void kimix_graphdb_close(kimix_gdb_session *session);`
Closes and destroys the session (an open transaction is aborted first).
- Wraps: `kimix_gdb_close()` — a one-line forward, nothing added.
- Ownership: the handle dangles afterwards; a second close is undefined behaviour.
- Errors: no return value; a NULL `session` is ignored.

#### `int32_t kimix_graphdb_capabilities(kimix_gdb_session *session, kimix_gdb_capability *out);`
Fills `*out` (`kimix_gdb_capability`) with the honest advertisement of this backend — read once at open and translate byte-for-byte.
- Wraps: `kimix_gdb_capabilities()` — a one-line forward, nothing added.
- Ownership: nothing is allocated.
- Errors: `KIMIX_GDB_ERR_ARGUMENT` for a NULL `session` or `out`.

#### `int32_t kimix_graphdb_persist(kimix_gdb_session *session, uint8_t full);`
Saves the store. `full != 0` rewrites every record; 0 writes exactly the dirty ones.
- Wraps: `kimix_gdb_persist()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: `KIMIX_GDB_ERR_NO_SUCH_FILE` (28) for an in-memory session (no store configured) or a closed one.

#### `int32_t kimix_graphdb_load(kimix_gdb_session *session);`
Re-reads the store into the open session.
- Wraps: `kimix_gdb_load()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: `KIMIX_GDB_ERR_NO_SUCH_FILE` for an in-memory session.

### 3. Vertices

#### `int32_t kimix_graphdb_vertex_create(kimix_gdb_session *session, const kimix_gdb_vertex_spec *spec, kimix_gdb_guid *out_uid, uint8_t *out_warning);`
Creates one keyed vertex from `*spec` (label + external id key, optional extra labels / named properties / opaque content).
- Wraps: `kimix_gdb_vertex_create()` — a one-line forward, nothing added.
- Ownership: `*out_uid` is written on `KIMIX_GDB_OK` and on the warning; `*out_warning` is 1 exactly with `KIMIX_GDB_WARNING_NON_UNIQUE_ID`.
- Errors: `KIMIX_GDB_ERR_NON_UNIQUE_ID` (29) for a duplicate key when `key_mode` is enforce; `KIMIX_GDB_ERR_LABEL` for an unregistered key label; `KIMIX_GDB_ERR_ARGUMENT` for a NULL `spec` / `out_uid`.
- Notes: the uid lands in a caller `kimix_gdb_guid`; the library keeps its own copy.

#### `int32_t kimix_graphdb_vertex_get_or_create(kimix_gdb_session *session, const kimix_gdb_vertex_spec *spec, kimix_gdb_guid *out_uid, uint8_t *out_created);`
The MERGE shape: an existing key is adopted, never an error.
- Wraps: `kimix_gdb_vertex_get_or_create()` — a one-line forward, nothing added.
- Ownership: `*out_created` is 1 when a vertex was made, 0 when an existing one matched; both written on success.
- Errors: `KIMIX_GDB_ERR_ARGUMENT` for a NULL `spec` / `out_uid` / `out_created`.

#### `int32_t kimix_graphdb_vertex_translate(kimix_gdb_session *session, const kimix_gdb_vertex_key *key, kimix_gdb_guid *out_uid, uint8_t *out_found);`
Resolves the `(label, external_id)` key to a uid.
- Wraps: `kimix_gdb_vertex_translate()` — a one-line forward, nothing added.
- Ownership: `*out_found` is 1 on a hit (then `*out_uid` is written) and 0 on a miss (then `*out_uid` is untouched).
- Errors: a miss is NOT an error — `KIMIX_GDB_OK` with `*out_found` 0.

#### `int32_t kimix_graphdb_vertex_free(kimix_gdb_session *session, kimix_gdb_guid vertex);`
Removes a vertex and cascades its edges away.
- Wraps: `kimix_gdb_vertex_free()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: `KIMIX_GDB_ERR_VERTEX` (50) for an unknown uid.

#### `int32_t kimix_graphdb_vertex_free_guarded(kimix_gdb_session *session, kimix_gdb_guid vertex);`
The guarded delete: refuses while the vertex still carries any edge.
- Wraps: `kimix_gdb_vertex_free_guarded()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: `KIMIX_GDB_ERR_EDGE` (15) when edges remain; `KIMIX_GDB_ERR_VERTEX` for an unknown uid.

### 4. Labels on vertices and edges

Attach / detach a registered label id, then read the set back with the two-phase protocol.

#### `int32_t kimix_graphdb_vertex_label_add(kimix_gdb_session *session, kimix_gdb_guid vertex, uint32_t label);`
Attaches one registered label to a vertex.
- Wraps: `kimix_gdb_vertex_label_add()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: `KIMIX_GDB_ERR_LABEL` for an unregistered id, `KIMIX_GDB_ERR_VERTEX` for an unknown vertex, `KIMIX_GDB_ERR_READ_ONLY_TRANSACTION` inside a collective tx.

#### `int32_t kimix_graphdb_vertex_label_remove(kimix_gdb_session *session, kimix_gdb_guid vertex, uint32_t label);`
Detaches one label (the key label is not removable through this call).
- Wraps: `kimix_gdb_vertex_label_remove()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: same codes as `kimix_graphdb_vertex_label_add`.

#### `int32_t kimix_graphdb_vertex_labels(kimix_gdb_session *session, kimix_gdb_guid vertex, uint32_t *labels, size_t capacity, size_t *out_count);`
Reads the vertex's labels. The FIRST entry is the key label (GDI's `GetLabelsOfVertex` order).
- Wraps: `kimix_gdb_vertex_labels()` — a one-line forward, nothing added.
- Ownership: `labels` is caller-owned output storage; `*out_count` receives the full count even for a NULL `labels`.
- Errors: `KIMIX_GDB_ERR_BUFFER` (6) when `capacity` is smaller than the count; `KIMIX_GDB_ERR_VERTEX` for an unknown uid; `KIMIX_GDB_ERR_ARGUMENT` for a NULL `out_count`.

#### `int32_t kimix_graphdb_edge_label_add(kimix_gdb_session *session, kimix_gdb_guid edge, uint32_t label);`
Attaches one registered label to an edge.
- Wraps: `kimix_gdb_edge_label_add()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: `KIMIX_GDB_ERR_LABEL` / `KIMIX_GDB_ERR_EDGE` for an unknown id.

#### `int32_t kimix_graphdb_edge_label_remove(kimix_gdb_session *session, kimix_gdb_guid edge, uint32_t label);`
Detaches one label from an edge.
- Wraps: `kimix_gdb_edge_label_remove()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: `KIMIX_GDB_ERR_LABEL` / `KIMIX_GDB_ERR_EDGE` for an unknown id.

#### `int32_t kimix_graphdb_edge_labels(kimix_gdb_session *session, kimix_gdb_guid edge, uint32_t *labels, size_t capacity, size_t *out_count);`
Reads the edge's labels (two-phase; no key-label rule here).
- Wraps: `kimix_gdb_edge_labels()` — a one-line forward, nothing added.
- Ownership: `labels` is caller-owned storage; `*out_count` carries the full count.
- Errors: `KIMIX_GDB_ERR_BUFFER` for too small a `capacity`; `KIMIX_GDB_ERR_EDGE` for an unknown uid.

### 5. Properties on vertices and edges

One write shape (add / set / update / remove) and one read shape (values, then declarations) per entity, driven by `KIMIX_GDB_KIND_*` property structs on input and `kimix_gdb_property_record` + scratch on output. The name is a property-type id from section 9.

#### `int32_t kimix_graphdb_vertex_property_add(kimix_gdb_session *session, kimix_gdb_guid vertex, uint32_t name, const kimix_gdb_property *value);`
Add a property to a vertex. Fails when the name is already carried.
- Wraps: `kimix_gdb_vertex_property_add()` — a one-line forward, nothing added.
- Ownership: the value is decoded and stored on the library side; nothing is handed back.
- Errors: `KIMIX_GDB_ERR_PROPERTY_EXISTS` (34) when the name is present, `KIMIX_GDB_ERR_PROPERTY_TYPE` (35) for an unregistered name, `KIMIX_GDB_ERR_WRONG_TYPE` (51) / `KIMIX_GDB_ERR_COUNT` (9) when the value does not match the declaration, `KIMIX_GDB_ERR_VERTEX` (50) for an unknown uid, `KIMIX_GDB_ERR_ARGUMENT` for a NULL `value`.

#### `int32_t kimix_graphdb_vertex_property_set(kimix_gdb_session *session, kimix_gdb_guid vertex, uint32_t name, const kimix_gdb_property *value);`
Set a property on a vertex: requires the name to be present, then overwrites it.
- Wraps: `kimix_gdb_vertex_property_set()` — a one-line forward, nothing added.
- Ownership: the value is stored on the library side.
- Errors: `KIMIX_GDB_ERR_NO_PROPERTY` (26) when the name is absent, plus the same type / unknown-entity codes as the `add` twin.

#### `int32_t kimix_graphdb_vertex_property_update(kimix_gdb_session *session, kimix_gdb_guid vertex, uint32_t name, const kimix_gdb_property *value);`
Update a property on a vertex: an UPSERT — insert or overwrite, never an existence error.
- Wraps: `kimix_gdb_vertex_property_update()` — a one-line forward, nothing added.
- Ownership: the value is stored on the library side.
- Errors: the type / unknown-entity codes of the `add` twin, but no `PROPERTY_EXISTS` / `NO_PROPERTY`.

#### `int32_t kimix_graphdb_vertex_properties_remove(kimix_gdb_session *session, kimix_gdb_guid vertex, const uint32_t *names, size_t name_count);`
Removes the named properties from a vertex.
- Wraps: `kimix_gdb_vertex_properties_remove()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: `KIMIX_GDB_ERR_ARGUMENT` for a NULL `names` with `name_count > 0`; `KIMIX_GDB_ERR_VERTEX` for an unknown uid. Names the entity does not carry are skipped, not an error.

#### `int32_t kimix_graphdb_vertex_properties(kimix_gdb_session *session, kimix_gdb_guid vertex, kimix_gdb_property_record *items, size_t capacity, uint8_t *scratch, size_t scratch_capacity, size_t *out_count, size_t *out_scratch_bytes);`
Two-phase read of every property of a vertex: records plus a scratch buffer for the payloads.
- Wraps: `kimix_gdb_vertex_properties()` — a one-line forward, nothing added.
- Ownership: `items` and `scratch` are caller-owned output storage; each record's `payload_offset` / `payload_len` index into `scratch`. The probe (`items == NULL && scratch == NULL`) reports `*out_count` and `*out_scratch_bytes` and writes nothing.
- Errors: `KIMIX_GDB_ERR_BUFFER` when the capacity is too small (the full sizes are still reported); `KIMIX_GDB_ERR_VERTEX` for an unknown uid; `KIMIX_GDB_ERR_ARGUMENT` for a NULL `out_count` / `out_scratch_bytes`.

#### `int32_t kimix_graphdb_vertex_property_types(kimix_gdb_session *session, kimix_gdb_guid vertex, kimix_gdb_property_type *items, size_t capacity, uint8_t *scratch, size_t scratch_capacity, size_t *out_count, size_t *out_scratch_bytes);`
Two-phase read of the DECLARATION (`kimix_gdb_property_type`) of every property a vertex carries; `name_offset` / `name_len` index into `scratch`.
- Wraps: `kimix_gdb_vertex_property_types()` — a one-line forward, nothing added.
- Ownership: `items` / `scratch` caller-owned, same probe rule as the property read.
- Errors: `KIMIX_GDB_ERR_BUFFER` when too small; `KIMIX_GDB_ERR_VERTEX` for an unknown uid.

#### `int32_t kimix_graphdb_edge_property_add(kimix_gdb_session *session, kimix_gdb_guid edge, uint32_t name, const kimix_gdb_property *value);`
Add a property to a edge. Fails when the name is already carried.
- Wraps: `kimix_gdb_edge_property_add()` — a one-line forward, nothing added.
- Ownership: the value is decoded and stored on the library side; nothing is handed back.
- Errors: `KIMIX_GDB_ERR_PROPERTY_EXISTS` (34) when the name is present, `KIMIX_GDB_ERR_PROPERTY_TYPE` (35) for an unregistered name, `KIMIX_GDB_ERR_WRONG_TYPE` (51) / `KIMIX_GDB_ERR_COUNT` (9) when the value does not match the declaration, `KIMIX_GDB_ERR_EDGE` (15) for an unknown uid, `KIMIX_GDB_ERR_ARGUMENT` for a NULL `value`.

#### `int32_t kimix_graphdb_edge_property_set(kimix_gdb_session *session, kimix_gdb_guid edge, uint32_t name, const kimix_gdb_property *value);`
Set a property on a edge: requires the name to be present, then overwrites it.
- Wraps: `kimix_gdb_edge_property_set()` — a one-line forward, nothing added.
- Ownership: the value is stored on the library side.
- Errors: `KIMIX_GDB_ERR_NO_PROPERTY` (26) when the name is absent, plus the same type / unknown-entity codes as the `add` twin.

#### `int32_t kimix_graphdb_edge_property_update(kimix_gdb_session *session, kimix_gdb_guid edge, uint32_t name, const kimix_gdb_property *value);`
Update a property on an edge: an UPSERT — insert or overwrite, never an existence error.
- Wraps: `kimix_gdb_edge_property_update()` — a one-line forward, nothing added.
- Ownership: the value is stored on the library side.
- Errors: the type / unknown-entity codes of the `add` twin, but no `PROPERTY_EXISTS` / `NO_PROPERTY`.

#### `int32_t kimix_graphdb_edge_properties_remove(kimix_gdb_session *session, kimix_gdb_guid edge, const uint32_t *names, size_t name_count);`
Removes the named properties from a edge.
- Wraps: `kimix_gdb_edge_properties_remove()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: `KIMIX_GDB_ERR_ARGUMENT` for a NULL `names` with `name_count > 0`; `KIMIX_GDB_ERR_EDGE` for an unknown uid. Names the entity does not carry are skipped, not an error.

#### `int32_t kimix_graphdb_edge_properties(kimix_gdb_session *session, kimix_gdb_guid edge, kimix_gdb_property_record *items, size_t capacity, uint8_t *scratch, size_t scratch_capacity, size_t *out_count, size_t *out_scratch_bytes);`
Two-phase read of every property of a edge: records plus a scratch buffer for the payloads.
- Wraps: `kimix_gdb_edge_properties()` — a one-line forward, nothing added.
- Ownership: `items` and `scratch` are caller-owned output storage; each record's `payload_offset` / `payload_len` index into `scratch`. The probe (`items == NULL && scratch == NULL`) reports `*out_count` and `*out_scratch_bytes` and writes nothing.
- Errors: `KIMIX_GDB_ERR_BUFFER` when the capacity is too small (the full sizes are still reported); `KIMIX_GDB_ERR_EDGE` for an unknown uid; `KIMIX_GDB_ERR_ARGUMENT` for a NULL `out_count` / `out_scratch_bytes`.

#### `int32_t kimix_graphdb_edge_property_types(kimix_gdb_session *session, kimix_gdb_guid edge, kimix_gdb_property_type *items, size_t capacity, uint8_t *scratch, size_t scratch_capacity, size_t *out_count, size_t *out_scratch_bytes);`
Two-phase read of the DECLARATION (`kimix_gdb_property_type`) of every property a edge carries; `name_offset` / `name_len` index into `scratch`.
- Wraps: `kimix_gdb_edge_property_types()` — a one-line forward, nothing added.
- Ownership: `items` / `scratch` caller-owned, same probe rule as the property read.
- Errors: `KIMIX_GDB_ERR_BUFFER` when too small; `KIMIX_GDB_ERR_EDGE` for an unknown uid.

### 6. Edges

First-class edges with a uid, two endpoints and a direction. `edge_create` takes the endpoints as uids (both must be live vertices).

#### `int32_t kimix_graphdb_edge_create(kimix_gdb_session *session, kimix_gdb_guid origin, kimix_gdb_guid target, uint8_t direction, const uint32_t *labels, size_t label_count, const uint32_t *property_names, const kimix_gdb_property *properties, size_t property_count, const kimix_gdb_guid *uid, kimix_gdb_guid *out_edge);`
Connects `origin` to `target` (direction `KIMIX_GDB_EDGE_DIRECTED` / `_UNDIRECTED`) with optional labels and properties, and returns the new edge uid. ABI 8: `uid` names the uid the edge must have (NULL or an all-zero guid = generate one).
- Wraps: `kimix_gdb_edge_create()` — a one-line forward, nothing added.
- Ownership: `*out_edge` is written on success only.
- Errors: `KIMIX_GDB_ERR_VERTEX` for an unknown endpoint, `KIMIX_GDB_ERR_LABEL` for an unregistered label, `KIMIX_GDB_ERR_ARGUMENT` for a NULL `out_edge`, `KIMIX_GDB_ERR_NON_UNIQUE_ID` when a LIVE edge already holds `uid` (nothing is created); parallel/self edges follow the open options.

#### `int32_t kimix_graphdb_edge_free(kimix_gdb_session *session, kimix_gdb_guid edge);`
Removes one edge.
- Wraps: `kimix_gdb_edge_free()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: `KIMIX_GDB_ERR_EDGE` for an unknown uid.

#### `int32_t kimix_graphdb_edge_set_origin(kimix_gdb_session *session, kimix_gdb_guid edge, kimix_gdb_guid origin);`
Re-points the edge's origin (the new endpoint must be a live vertex).
- Wraps: `kimix_gdb_edge_set_origin()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: `KIMIX_GDB_ERR_EDGE` / `KIMIX_GDB_ERR_VERTEX`.

#### `int32_t kimix_graphdb_edge_set_target(kimix_gdb_session *session, kimix_gdb_guid edge, kimix_gdb_guid target);`
Re-points the edge's target.
- Wraps: `kimix_gdb_edge_set_target()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: `KIMIX_GDB_ERR_EDGE` / `KIMIX_GDB_ERR_VERTEX`.

#### `int32_t kimix_graphdb_edge_set_direction(kimix_gdb_session *session, kimix_gdb_guid edge, uint8_t direction);`
Flips the edge between directed and undirected.
- Wraps: `kimix_gdb_edge_set_direction()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: `KIMIX_GDB_ERR_EDGE` for an unknown uid.

#### `int32_t kimix_graphdb_edge_endpoints(kimix_gdb_session *session, kimix_gdb_guid edge, kimix_gdb_guid *out_origin, kimix_gdb_guid *out_target);`
Reads the two endpoints of one edge (GDI's `GetVerticesOfEdge`).
- Wraps: `kimix_gdb_edge_endpoints()` — a one-line forward, nothing added.
- Ownership: `*out_origin` / `*out_target` caller storage, written on success.
- Errors: `KIMIX_GDB_ERR_EDGE` for an unknown uid; `KIMIX_GDB_ERR_ARGUMENT` for a NULL out-parameter.

### 7. Filtered, oriented, paged reads

The paged neighbour reads. `constraint` is an id from section 10 (`0` = none); `orientation` is `KIMIX_GDB_ORIENTATION_OUTGOING` / `_INCOMING` / `_BOTH`. Each read is two-phase: pass `items == NULL` to learn `*out_count` / `*out_total`, then fetch. `cap` limits the page; `*out_total` always reports the full (uncapped) count, so `cap == 0` yields an empty page plus the total.

#### `int32_t kimix_graphdb_edges_of_vertex(kimix_gdb_session *session, kimix_gdb_guid vertex, uint32_t constraint, uint8_t orientation, int64_t cap, kimix_gdb_edge_record *items, size_t capacity, size_t *out_count, size_t *out_total);`
Paged read of the EDGE records incident to a vertex.
- Wraps: `kimix_gdb_edges_of_vertex()` — a one-line forward, nothing added.
- Ownership: `items` caller-owned output; each `kimix_gdb_edge_record` carries the edge uid plus both endpoints.
- Errors: `KIMIX_GDB_ERR_BUFFER` when `capacity` is below the page; `KIMIX_GDB_ERR_VERTEX` for an unknown vertex; `KIMIX_GDB_ERR_CONSTRAINT` for an unknown constraint id.

#### `int32_t kimix_graphdb_neighbors_of_vertex(kimix_gdb_session *session, kimix_gdb_guid vertex, uint32_t constraint, uint8_t orientation, int64_t cap, kimix_gdb_guid *items, size_t capacity, size_t *out_count, size_t *out_total);`
The same walk returning the neighbour VERTEX uids.
- Wraps: `kimix_gdb_neighbors_of_vertex()` — a one-line forward, nothing added.
- Ownership: `items` caller-owned output.
- Errors: same codes as `edges_of_vertex`.

#### `int32_t kimix_graphdb_count_neighbors(kimix_gdb_session *session, kimix_gdb_guid vertex, uint32_t constraint, uint8_t orientation, size_t *out_count);`
How many neighbours the `(constraint, orientation)` pair has.
- Wraps: `kimix_gdb_count_neighbors()` — a one-line forward, nothing added.
- Ownership: `*out_count` caller storage.
- Errors: `KIMIX_GDB_ERR_VERTEX` / `KIMIX_GDB_ERR_CONSTRAINT`; `KIMIX_GDB_ERR_ARGUMENT` for a NULL `out_count`.

#### `int32_t kimix_graphdb_exists_neighbor(kimix_gdb_session *session, kimix_gdb_guid vertex, uint32_t constraint, uint8_t orientation, uint8_t *out_exists);`
Whether the pair has at least one neighbour (`*out_exists` 0/1).
- Wraps: `kimix_gdb_exists_neighbor()` — a one-line forward, nothing added.
- Ownership: `*out_exists` caller storage.
- Errors: `KIMIX_GDB_ERR_VERTEX` / `KIMIX_GDB_ERR_CONSTRAINT`; `KIMIX_GDB_ERR_ARGUMENT` for a NULL `out_exists`.

### 8. Transactions (one open transaction per session)

Begin, commit or abort the session's ONE transaction; a second begin (or a commit/abort with none open) is an error, so the caller drives the state machine.

#### `int32_t kimix_graphdb_tx_begin(kimix_gdb_session *session);`
Opens the session's writable transaction.
- Wraps: `kimix_gdb_tx_begin()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: `KIMIX_GDB_ERR_TRANSACTION` (48) when one is already open (one transaction per session); `KIMIX_GDB_ERR_ARGUMENT` for a NULL `session`.

#### `int32_t kimix_graphdb_tx_commit(kimix_gdb_session *session);`
Closes the transaction, keeping its changes (persisting when `persist_on_commit` was set).
- Wraps: `kimix_gdb_tx_commit()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: `KIMIX_GDB_ERR_TRANSACTION` (48) with no open transaction.

#### `int32_t kimix_graphdb_tx_abort(kimix_gdb_session *session);`
Closes the transaction, undoing everything it touched in reverse order.
- Wraps: `kimix_gdb_tx_abort()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: `KIMIX_GDB_ERR_TRANSACTION` with no open transaction.

#### `int32_t kimix_graphdb_tx_begin_collective(kimix_gdb_session *session);`
Opens the READ-ONLY collective scope (GDI's batched read).
- Wraps: `kimix_gdb_tx_begin_collective()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: `KIMIX_GDB_ERR_TRANSACTION` when a transaction is already open.

#### `int32_t kimix_graphdb_tx_close_collective(kimix_gdb_session *session, uint8_t commit);`
Closes the collective scope (`commit != 0` commits, 0 aborts).
- Wraps: `kimix_gdb_tx_close_collective()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: `KIMIX_GDB_ERR_TRANSACTION` (48) when the open transaction is NOT a collective one.

### 9. Schema: labels and property types

The registries a GDI backend owns. Names are `(pointer, length)` UTF-8 spans (no NUL terminator required). A blank name is `KIMIX_GDB_ERR_EMPTY_NAME` (17), a collision `KIMIX_GDB_ERR_NAME_EXISTS` (24) / `KIMIX_GDB_ERR_PROPERTY_TYPE_EXISTS` (36).

#### `int32_t kimix_graphdb_label_create(kimix_gdb_session *session, const char *name, size_t name_len, uint32_t *out_label);`
Registers a label and returns its id.
- Wraps: `kimix_gdb_label_create()` — a one-line forward, nothing added.
- Ownership: `*out_label` caller storage, written on success.
- Errors: `KIMIX_GDB_ERR_NAME_EXISTS` for a duplicate, `KIMIX_GDB_ERR_EMPTY_NAME` for a blank name; `KIMIX_GDB_ERR_READ_ONLY_TRANSACTION` inside a collective tx.

#### `int32_t kimix_graphdb_label_find(kimix_gdb_session *session, const char *name, size_t name_len, uint32_t *out_label, uint8_t *out_found);`
Looks a label up by name.
- Wraps: `kimix_gdb_label_find()` — a one-line forward, nothing added.
- Ownership: `*out_found` 1 on a hit (then `*out_label` is written), 0 on a miss.
- Errors: a miss is NOT an error.

#### `int32_t kimix_graphdb_label_get_all(kimix_gdb_session *session, kimix_gdb_label *items, size_t capacity, uint8_t *scratch, size_t scratch_capacity, size_t *out_count, size_t *out_scratch_bytes);`
Two-phase read of every registered label, in id order; names land in `scratch`.
- Wraps: `kimix_gdb_label_get_all()` — a one-line forward, nothing added.
- Ownership: `items` / `scratch` caller-owned; probe with both NULL.
- Errors: `KIMIX_GDB_ERR_BUFFER` when too small (sizes still reported).

#### `int32_t kimix_graphdb_label_update(kimix_gdb_session *session, uint32_t label, const char *name, size_t name_len);`
Renames a registered label.
- Wraps: `kimix_gdb_label_update()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: `KIMIX_GDB_ERR_LABEL` for an unknown id; the name-collision codes.

#### `int32_t kimix_graphdb_label_free(kimix_gdb_session *session, uint32_t label);`
Removes a label registration.
- Wraps: `kimix_gdb_label_free()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: `KIMIX_GDB_ERR_LABEL` for an unknown id.

#### `int32_t kimix_graphdb_label_name(kimix_gdb_session *session, uint32_t label, char *out, size_t capacity, size_t *out_required);`
Writes ONE label's name into the caller's `out` buffer and reports the required bytes.
- Wraps: `kimix_gdb_label_name()` — a one-line forward, nothing added.
- Ownership: `out` caller-owned; `capacity == 0` probes `*out_required` (the name is written WITHOUT a NUL).
- Errors: `KIMIX_GDB_ERR_BUFFER` when `capacity` is short; `KIMIX_GDB_ERR_LABEL` for an unknown id.

#### `int32_t kimix_graphdb_property_type_create(kimix_gdb_session *session, const char *name, size_t name_len, uint8_t container, uint8_t dtype, uint8_t size_type, uint32_t count, uint32_t *out_type);`
Registers a property type (`container` KIMIX_GDB_CONTAINER_*, `dtype` KIMIX_GDB_DTYPE_*, `size_type` KIMIX_GDB_SIZE_FIXED / _MAX / _UNLIMITED, `count` the exact length or the upper bound — an UNLIMITED array ignores it and stores 0).
- Wraps: `kimix_gdb_property_type_create()` — a one-line forward, nothing added.
- Ownership: `*out_type` caller storage.
- Errors: `KIMIX_GDB_ERR_PROPERTY_TYPE_EXISTS` for a duplicate name, `KIMIX_GDB_ERR_ARGUMENT` for an unknown size type or a `single` declaration that is not FIXED, `KIMIX_GDB_ERR_COUNT` for a FIXED/MAX count below 1.

#### `int32_t kimix_graphdb_property_type_find(kimix_gdb_session *session, const char *name, size_t name_len, uint32_t *out_type, uint8_t *out_found);`
Looks a property type up by name.
- Wraps: `kimix_gdb_property_type_find()` — a one-line forward, nothing added.
- Ownership: `*out_found` 1/0 (and `*out_type` on a hit).
- Errors: a miss is NOT an error.

#### `int32_t kimix_graphdb_property_type_get_all(kimix_gdb_session *session, kimix_gdb_property_type *items, size_t capacity, uint8_t *scratch, size_t scratch_capacity, size_t *out_count, size_t *out_scratch_bytes);`
Two-phase read of every registered property type; names in `scratch`. ABI 8: every record carries its `size_type` (an ABI-7 record reads back as FIXED, which is what it was).
- Wraps: `kimix_gdb_property_type_get_all()` — a one-line forward, nothing added.
- Ownership: `items` / `scratch` caller-owned.
- Errors: `KIMIX_GDB_ERR_BUFFER` when too small.

#### `int32_t kimix_graphdb_property_type_update(kimix_gdb_session *session, uint32_t type, const char *name, size_t name_len, uint8_t container, uint8_t dtype, uint8_t size_type, uint32_t count);`
Renames or re-declares a property type (same argument rules as `_create`). While a live value of the type exists only a RELAXATION is accepted (`fixed N -> max >= N -> unlimited`).
- Wraps: `kimix_gdb_property_type_update()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: `KIMIX_GDB_ERR_PROPERTY_TYPE` for an unknown id; the collision / blank-name codes; `KIMIX_GDB_ERR_READ_ONLY_PROPERTY_TYPE` for a narrowing or a container/dtype change while a value exists.

#### `int32_t kimix_graphdb_property_type_free(kimix_gdb_session *session, uint32_t type);`
Removes a property-type registration.
- Wraps: `kimix_gdb_property_type_free()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: `KIMIX_GDB_ERR_PROPERTY_TYPE` for an unknown id.

### 10. Constraints

Constraint handles live SESSION-side (a `Constraint` is a C++ value a C caller cannot hold): `create` takes a dense id, `add_label` / `add_property` attach one condition each, and the id feeds section 7. Freeing releases the slot.

#### `int32_t kimix_graphdb_constraint_create(kimix_gdb_session *session, uint32_t *out_constraint);`
Allocates an empty constraint and returns its id.
- Wraps: `kimix_gdb_constraint_create()` — a one-line forward, nothing added.
- Ownership: `*out_constraint` caller storage.
- Errors: `KIMIX_GDB_ERR_ARGUMENT` for a NULL `session` / `out_constraint`; `KIMIX_GDB_ERR_SIZE_LIMIT` (43) past the 256-handle session registry.

#### `int32_t kimix_graphdb_constraint_add_label(kimix_gdb_session *session, uint32_t constraint, uint32_t label, uint8_t op);`
Adds a label condition (op KIMIX_GDB_OP_*).
- Wraps: `kimix_gdb_constraint_add_label()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: `KIMIX_GDB_ERR_CONSTRAINT` (7) for an unknown id, `KIMIX_GDB_ERR_LABEL` for an unregistered label.

#### `int32_t kimix_graphdb_constraint_add_property(kimix_gdb_session *session, uint32_t constraint, uint32_t property, uint8_t op, const kimix_gdb_property *value, uint32_t count);`
Adds a property condition: `(property id, op, value, count)`.
- Wraps: `kimix_gdb_constraint_add_property()` — a one-line forward, nothing added.
- Ownership: the value is copied into the session-side condition.
- Errors: `KIMIX_GDB_ERR_CONSTRAINT` for an unknown id, `KIMIX_GDB_ERR_PROPERTY_TYPE` for an unregistered property.

#### `int32_t kimix_graphdb_constraint_free(kimix_gdb_session *session, uint32_t constraint);`
Releases the constraint slot.
- Wraps: `kimix_gdb_constraint_free()` — a one-line forward, nothing added.
- Ownership: nothing.
- Errors: `KIMIX_GDB_ERR_CONSTRAINT` for an unknown id.

### 11. Bulk

N creates in ONE transaction (a local scope when the session has none open). Per-row results land in caller arrays of `count` entries; any of them may be NULL. `continue_on_error != 0` isolates the failing row and keeps going; 0 aborts the batch at the first error, and every later row reports `KIMIX_GDB_ERR_STATE` (never attempted). The call's own status is `KIMIX_GDB_OK` when the batch ran.

#### `int32_t kimix_graphdb_vertices_create_bulk(kimix_gdb_session *session, const kimix_gdb_vertex_spec *specs, size_t count, uint8_t continue_on_error, kimix_gdb_guid *out_uids, int32_t *out_status, uint8_t *out_warning);`
N vertex creates (see section 3's per-row codes).
- Wraps: `kimix_gdb_vertices_create_bulk()` — a one-line forward, nothing added.
- Ownership: `out_uids` / `out_status` / `out_warning` are caller arrays of `count`.
- Errors: `KIMIX_GDB_ERR_READ_ONLY_TRANSACTION` (40) inside a collective tx; `KIMIX_GDB_ERR_ARGUMENT` for a NULL `specs` with `count > 0`.

#### `int32_t kimix_graphdb_edges_create_bulk(kimix_gdb_session *session, const kimix_gdb_edge_spec *specs, size_t count, uint8_t continue_on_error, kimix_gdb_guid *out_uids, int32_t *out_status);`
N edge creates, the same shape without a per-row warning (a duplicate edge is not a key collision).
- Wraps: `kimix_gdb_edges_create_bulk()` — a one-line forward, nothing added.
- Ownership: `out_uids` / `out_status` caller arrays of `count`.
- Errors: `KIMIX_GDB_ERR_READ_ONLY_TRANSACTION` inside a collective tx; `KIMIX_GDB_ERR_ARGUMENT` for a NULL `specs` with `count > 0`; `KIMIX_GDB_ERR_NON_UNIQUE_ID` per ROW (visible through `out_status`; with `continue_on_error` the batch continues).
- ABI 8: each `kimix_gdb_edge_spec` carries a `uid` (all-zero = generate). The struct is 96 B now (it is a caller-built input only — never persisted, and NOT reported by `kimix_gdb_layout_info()`, so a binding pins it itself).

---

## Lua script sandbox — `<api/ffi_lua.h>` (`kimix_lua_*`)

The sandbox runs ONE Lua chunk per call in a throw-away, budgeted `lua_State`
whose environment contains only a vetted subset of the standard library (base
minus the file/process/bytecode entry points, plus `string`, `table`, `math`,
`utf8`). A script cannot read or write a file, spawn a process, load a module,
reach debug introspection, obtain an address, exit the process, read the
environment, or allocate/run without a bound. An attempt is a **loud denial that
aborts the run**: `status == KIMIX_LUA_DENIED` and a message of the fixed shape

```
script.lua:7: DENIED: io.open — file I/O is not available in the sandbox
```

even when the script wrapped the call in its own `pcall` / `xpcall` /
`coroutine.resume`. The model behind that guarantee (five defence layers, the
capability matrix, the message prefixes, the residual risks and the rules for
extending the environment) is `src/script/README.md`; the C++ twin of everything
below is `<script/script_sandbox.h>`.

Two properties a caller should rely on:

- **Nothing reaches the process streams.** `print()`/`warn()` are captured into
  the run's output (`kimix_lua_last_output`), and Lua warnings (including an error
  inside a `__gc` finalizer) are captured too.
- **A run is reproducible.** The state is created with a fixed seed and
  `math.randomseed` is pinned, so `pairs` order and `math.random` are stable, and
  with `fresh_state_per_run = 1` (the default) no global written by one run is
  visible to the next.

**Status vocabulary.** `kimix_lua_run` returns the house `kimix_status` for the
*call* and reports the *chunk's* outcome in `result->status`:

| `kimix_lua_status_code` | Meaning |
|---|---|
| `KIMIX_LUA_OK` (0) | the chunk ran; `value_count` return values are available |
| `KIMIX_LUA_SYNTAX` | the chunk did not compile (Lua's own line-numbered message) |
| `KIMIX_LUA_RUNTIME` | an ordinary Lua error (`nil` index, bad argument, `error()`) |
| `KIMIX_LUA_DENIED` | a tripwire: a forbidden capability was called |
| `KIMIX_LUA_MEMORY` | the memory budget was exhausted |
| `KIMIX_LUA_TIMEOUT` | the wall-clock deadline or the instruction budget was exhausted |
| `KIMIX_LUA_BEHAVIOUR` | the script replaced a sandbox primitive (`pcall`, `string.format`, a tripwire…) |
| `KIMIX_LUA_CANCELLED` | `kimix_lua_cancel` was called during the run |
| `KIMIX_LUA_LIMIT` | a source / output / result cap was exceeded |
| `KIMIX_LUA_INTERNAL` | host misuse (a concurrent run) or a Lua panic — never a script error |

`KIMIX_LUA_OK` is 0, so `if (res.status) { /* the run failed */ }`. Every non-OK
code carries a non-empty message.

**Ownership and threading.** The only object this area allocates is the handle
from `kimix_lua_sandbox_create`, released by exactly one
`kimix_lua_sandbox_destroy`; every other answer is copied into caller storage, so
no pointer is ever handed back. A handle is **not** thread-safe (one Lua state per
run): a concurrent `kimix_lua_run` answers `KIMIX_LUA_INTERNAL`, and
`kimix_lua_cancel` is the only call another thread may make. One handle per worker
thread is the intended deployment.

**Two-phase buffers.** Every variable-length answer (message, output, traceback,
the violation strings, a string/JSON value) follows the same protocol: pass
`NULL` to learn the required length, then pass caller storage. A buffer that is
too small answers `KIMIX_ERR_OUT_OF_RANGE` and still reports the required length.

**The ABI generation.** `kimix_lua_abi_version()` reports the library's
`KIMIX_API_ABI_VERSION` (now **5**, after the QuickJS snapshot accessors of ABI 5); the Lua host
surface itself was introduced in ABI 3 ("What ABI 3 changed" above): five new entry points,
`kimix_lua_limits` 88 → 96 bytes with its tail fields moved, and the new 48-byte
`kimix_lua_value`. `kimix_lua_result` is still 64 bytes, but every binding must be
rebuilt all the same — `kimix_lua_limits` is what it passes to
`kimix_lua_sandbox_create`.
**The host surface.** `kimix_lua_host_bind` installs a plain C function under a Lua
name, `kimix_lua_global_set` installs a copied constant, `kimix_lua_globals_clear`
drops them all, and `kimix_lua_run_call` runs a chunk and then calls one of its
functions with arguments — so a caller drives a long-lived Lua library without
ever splicing text into the source. A host function is reached through a closure:
the script never obtains a pointer into the host, and the host never obtains the
interpreter. What may cross, in both directions, is nil / boolean / integer /
number / string / table (canonical JSON text — the same bytes in both directions,
`null` becomes nil, and duplicate object keys are refused); a function, a thread
and a userdata never cross. The budgets are per run: `max_host_calls` (10'000),
`max_host_args` (16) and `max_host_ret_values` (16), all sticky.

#### `uint32_t kimix_lua_abi_version(void)`

`KIMIX_API_ABI_VERSION` as compiled into the image; a binding asserts on it at
load time. Never fails.

#### `const char *kimix_lua_version_string(void)`

The kimix-core version string of this build ("kimix 1.2.3"). Static storage —
never free it.

#### `const char *kimix_lua_status_name(KIMIX_IN int32_t status)`

The textual name of a `KIMIX_LUA_*` code (`"ok"`, `"denied"`, …), or `"unknown"`
for a value outside the enum. Static storage; never `NULL`.

#### `kimix_lua_limits kimix_lua_default_limits(void)`

The library defaults as a value the caller can edit and pass back:
16 MiB state budget, 1 MiB source, 8 MiB single-allocation cap, 64 KiB captured
output, 256 KiB / 64 values / depth 32 for results, 10 000 host calls per run with
16 arguments and 16 results per call, a 2.000 s deadline, no instruction budget,
hook granularity 10 000, fixed `seed`/`random_seed`, `fresh_state_per_run = 1`,
`allow_coroutines = 0`, `allow_collectgarbage_count = 0`.

#### `kimix_status kimix_lua_sandbox_create(KIMIX_IN const kimix_lua_limits *limits, KIMIX_OUT kimix_lua_sandbox **out)`

Creates the one handle of this area; `NULL` limits mean the defaults. `*out` is
written only on `KIMIX_OK`; `KIMIX_ERR_INVALID_ARG` for a `NULL` `out`,
`KIMIX_ERR_OUT_OF_MEMORY` when the handle cannot be allocated. `allow_coroutines`
adds the `coroutine` library (with re-raising `resume`/`close`), and
`allow_collectgarbage_count` permits `collectgarbage("count")` — both are decided
at creation because the library mask is fixed when the state is built.

#### `kimix_status kimix_lua_sandbox_destroy(KIMIX_TRANSFER kimix_lua_sandbox *sb)`

Destroys the handle and drops the last run's result. A `NULL` handle is ignored
(the call still answers `KIMIX_OK`); a run in flight must have finished — cancel
it and join your own thread first. After this call every buffer previously
written into caller storage is still the caller's, but no accessor may be used.

#### `kimix_status kimix_lua_cancel(KIMIX_IN kimix_lua_sandbox *sb)`

Asks the in-flight run to abort: the count hook raises `KIMIX_LUA_CANCELLED` in
bounded time (one hook granularity). This is the ONLY cross-thread call of the
family; the flag is cleared automatically at the start of the next run.
`KIMIX_ERR_INVALID_ARG` for a `NULL` handle.

#### `kimix_status kimix_lua_run(KIMIX_IN kimix_lua_sandbox *sb, KIMIX_IN const char *src, KIMIX_IN size_t src_len, KIMIX_OUT kimix_lua_result *res, KIMIX_OUT char *msg_buf, KIMIX_IN size_t msg_cap)`

Compiles and runs `src` (length-based: an embedded NUL is just a byte) with the
chunk name `"script.lua"`. The source is copied before use, so the caller's buffer
may be reused or freed immediately. `res` is REQUIRED and is filled on `KIMIX_OK`
and on `KIMIX_ERR_OUT_OF_RANGE` (so a two-phase caller always learns the required
message length); `msg_buf` receives the message, NUL-terminated, truncated into
`msg_cap`. The call answers `KIMIX_OK` when the chunk ran *or* failed — inspect
`res->status` — plus `KIMIX_ERR_INVALID_ARG` (NULL `sb`/`res`) and
`KIMIX_ERR_OUT_OF_RANGE` (message buffer too small). `res->memory_peak`,
`res->instructions` and `res->seconds` describe what the run cost.

#### `kimix_status kimix_lua_run_named(KIMIX_IN kimix_lua_sandbox *sb, KIMIX_IN const char *src, KIMIX_IN size_t src_len, KIMIX_IN const char *chunk_name, KIMIX_IN size_t chunk_name_len, KIMIX_OUT kimix_lua_result *res, KIMIX_OUT char *msg_buf, KIMIX_IN size_t msg_cap)`

The same run with an explicit chunk name, which then appears in every message
(`my_tool.lua:12: DENIED: …`). Keep it short: `LUA_IDSIZE` is 60, so a longer name
is truncated *inside the message* (the full name is available through
`kimix_lua_last_violation`). A `NULL`/empty name means `"script.lua"`.

#### `kimix_status kimix_lua_last_message(KIMIX_IN kimix_lua_sandbox *sb, KIMIX_OUT char *buf, KIMIX_IN size_t cap, KIMIX_OUT size_t *out_len)`
The message of the last run — the same `"<chunk>:<line>: <PREFIX>: <api> — <detail>"`
text `kimix_lua_run` copies into `msg_buf`. It exists so a caller that ran with
`msg_buf == NULL` (phase one) can read the message without running the chunk a
second time; empty after a clean run. Two-phase like every other accessor:
`KIMIX_ERR_OUT_OF_RANGE` when `buf` is too small (with `*out_len` still filled).
#### `kimix_status kimix_lua_last_output(KIMIX_IN kimix_lua_sandbox *sb, KIMIX_OUT char *buf, KIMIX_IN size_t cap, KIMIX_OUT size_t *out_len)`

The text the last run captured from `print()`/`warn()` — the sandbox never writes
to stdout/stderr. Two-phase; `KIMIX_ERR_OUT_OF_RANGE` when `buf` is too small.

#### `kimix_status kimix_lua_last_traceback(KIMIX_IN kimix_lua_sandbox *sb, KIMIX_OUT char *buf, KIMIX_IN size_t cap, KIMIX_OUT size_t *out_len)`

The bounded traceback (≤ 4 KiB) of the last failure; empty after a clean run.

#### `kimix_status kimix_lua_last_violation(kimix_lua_sandbox *sb, char *api, size_t api_cap, size_t *api_len, char *category, size_t category_cap, size_t *category_len, char *detail, size_t detail_cap, size_t *detail_len, char *chunk, size_t chunk_cap, size_t *chunk_len)`

The violation record of the last denied run: the exact api (`"io.open"`), its
category (`"file-io"`, `"process"`, `"env"`, `"time"`, `"module"`,
`"introspection"`, `"bytecode"`, `"pointer"`, `"gc"`, `"limit"`, `"memory"`), the
human detail, and the FULL chunk name. Any buffer may be `NULL` to skip that
field; every `*_len` is written regardless, and `KIMIX_ERR_OUT_OF_RANGE` reports a
buffer that was too small.

#### `kimix_status kimix_lua_last_value(kimix_lua_sandbox *sb, size_t index, int32_t *kind, uint8_t *b, int64_t *i, double *d, char *str_buf, size_t str_cap, size_t *str_len)`

One marshalled return value of the last run. `kind` receives a
`KIMIX_LUA_VALUE_*`; booleans land in `b`, integers in `i` (and `d`), numbers in
`d`, and a `KIMIX_LUA_VALUE_STRING` / `KIMIX_LUA_VALUE_JSON` payload in `str_buf`
(two-phase, like every other buffer). `KIMIX_ERR_OUT_OF_RANGE` for an
`index >= value_count` or a too-small buffer. A table is delivered as **canonical
JSON** (minified, object keys byte-sorted) because a `Value` never carries a
pointer: functions, threads and userdata cannot cross the boundary at all — the
run answers `KIMIX_LUA_LIMIT` instead. The same text is what a caller hands BACK
(`KIMIX_LUA_VALUE_JSON` to `kimix_lua_global_set`, or a host function's result
slot), where the strict reader materialises it into a real Lua table: **a table
crosses both ways**, under the same byte / depth / string caps, with `null`
becoming nil and duplicate object keys refused.

### The host surface

**`kimix_lua_value` (48 bytes) and the two host structs.** One C value type serves
both directions; it mirrors `kimix::script::Value` field for field.

| field | type | meaning |
|---|---|---|
| `kind` | `int32_t` | one of `KIMIX_LUA_VALUE_*`: `NIL`, `BOOLEAN`, `INTEGER`, `NUMBER`, `STRING`, `JSON` |
| `_reserved` | `int32_t` | 0 |
| `integer` | `int64_t` | the payload of `INTEGER` |
| `number` | `double` | the payload of `NUMBER` |
| `boolean` | `uint8_t` | the payload of `BOOLEAN` |
| `_reserved2[7]` | `uint8_t` | 0 — the padding that keeps the pointers 8-byte aligned |
| `text`, `text_len` | `const char *`, `size_t` | the bytes of `STRING`, or the canonical JSON of `JSON`; `text_len` excludes the NUL |

`kimix_lua_host_ctx` (48 bytes on x64/arm64) is what a C host function is handed —
the library-owned invocation record, not a value:

| field | meaning |
|---|---|
| `user` | the pointer passed to `kimix_lua_host_bind`, handed back verbatim |
| `name`, `name_len` | the bound name, NUL-terminated and owned by the library (never free it, never write to it) |
| `err`, `err_cap` | library scratch, at least 512 bytes and reset before every call: write a UTF-8 failure message there and return non-zero |
| `call_index` | the 1-based ordinal of this call inside the run — the number the call budget counts |

```c
/* 0 = ok, *ret_count results written into rets (ret_cap slots are available);
 * non-zero = failed, ctx->err explains. Must not call back into the sandbox and
 * must not keep any pointer it is given. */
typedef int32_t (*kimix_lua_host_fn)(kimix_lua_host_ctx *ctx,
                                     const kimix_lua_value *args, size_t argc,
                                     kimix_lua_value *rets, size_t ret_cap,
                                     size_t *ret_count);
```

**Lifetime, stated once: every `kimix_lua_value` and every `ctx` field is valid
only for the duration of the call.** `args` / `rets` are array views the library
owns and reuses, `ctx->err` is scratch, and `ctx->name` belongs to the sandbox. A
host that needs a byte afterwards copies it. On the way in, `text_len` is
authoritative and the bytes are copied before use, so the caller's buffer needs no
NUL terminator and may be freed the moment the call returns.

**Status contract of the host surface.** Host time and script time are kept apart
deliberately: a HOST mistake (a bad name, a bad `kind`, a broken JSON text) is
refused with `KIMIX_ERR_INVALID_ARG` and installs nothing, so it can never poison a
later run; a SCRIPT-time problem is a run outcome.

| Situation | What the caller sees |
|---|---|
| `kimix_lua_host_bind`: `NULL` handle / `NULL` name / empty or over-long name (> `KIMIX_LUA_HOST_NAME_MAX`, 64) / `NULL` `fn` / a reserved name | `KIMIX_ERR_INVALID_ARG`, nothing installed |
| `kimix_lua_host_bind`: a valid name | `KIMIX_OK`; re-binding replaces both the function and `user` |
| `kimix_lua_global_set`: `NULL` handle / `NULL` name / empty name / reserved name / a `kind` outside `KIMIX_LUA_VALUE_*` / a `JSON` text that is not strict JSON (trailing garbage, comment, NaN, duplicate key, over the result/depth/string caps) | `KIMIX_ERR_INVALID_ARG`, nothing installed |
| `kimix_lua_global_set` with `value == NULL` or `kind == KIMIX_LUA_VALUE_NIL` | the global is cleared; `KIMIX_OK` |
| `kimix_lua_globals_clear` / `kimix_lua_last_host_calls` with a `NULL` handle | `KIMIX_ERR_INVALID_ARG` / `0` |
| `kimix_lua_run_call` with an empty `fn_name` | exactly `kimix_lua_run` — same chunk name, same results, same message |
| `kimix_lua_run_call` with `NULL` `args` and `argc > 0`, or an argument `kind` outside the enum | `KIMIX_ERR_INVALID_ARG`, no run happens |
| `kimix_lua_run_call` whose `fn_name` is not a function | `result->status == KIMIX_LUA_RUNTIME`, message `RUNTIME: '<name>' is a <type>, not a function` (no location: nothing script-visible is executing) |
| a host function that returns non-zero | `result->status == KIMIX_LUA_RUNTIME` — **not** sticky: `<chunk>:<line>: RUNTIME: host function '<name>' failed: <ctx->err>`, the script's own `pcall` can catch it, and the run can still end `KIMIX_LUA_OK` |
| a host function that fills a result slot with a `kind` outside `KIMIX_LUA_VALUE_*` | the same non-sticky `KIMIX_LUA_RUNTIME`, with `ctx->err` replaced by `host function returned a value kind outside KIMIX_LUA_VALUE_*` |
| `max_host_calls` / `max_host_args` / `max_host_ret_values` exceeded, or an argument or result that cannot cross (a function, a thread, a userdata, a cyclic or over-cap table, a `JSON` text that is not strict JSON at script time) | **sticky** `KIMIX_LUA_LIMIT`: the script's `pcall` cannot swallow it and the run's results are discarded |
| a host function that re-enters its own handle (`kimix_lua_run` / `_run_call` on the handle it is called from) | the INNER call answers `KIMIX_LUA_INTERNAL`; the outer run continues normally |

#### `kimix_status kimix_lua_host_bind(kimix_lua_sandbox *sb, const char *name, size_t name_len, kimix_lua_host_fn fn, void *user)`

Installs `name` into every subsequent run's environment as a host function: what
the script sees is an ordinary Lua function, a closure of the library's own
trampoline, so no pointer into the host is ever reachable from script code. `name`
is an identifier (`[A-Za-z_][A-Za-z0-9_]*`, 1..64 bytes, copied) and `user` is
handed back verbatim as `ctx->user` — the library never dereferences it.
Re-binding a name replaces the function and the user pointer. `KIMIX_OK`, or
`KIMIX_ERR_INVALID_ARG` for a `NULL` handle/name/function, an empty or over-long
name, or a name the environment itself installs (`print`, `pcall`, `io`, `_G`, … —
see "Reserved names" in `ffi_lua.h`; the authoritative list is one table in
src/script/script_env.cpp). Host time: no run happens and nothing is raised. Must
not be called concurrently with a run on the same handle.

#### `kimix_status kimix_lua_global_set(kimix_lua_sandbox *sb, const char *name, size_t name_len, const kimix_lua_value *value)`

Installs (or overwrites) one global in every subsequent run's environment. The
value is COPIED, so the caller's `text` may die immediately. A
`KIMIX_LUA_VALUE_JSON` value is carried as its canonical JSON text and
materialised into a real Lua table by the run — a caller hands over a table exactly
the way it receives one. `value == NULL` or `KIMIX_LUA_VALUE_NIL` clears that
global (it is installed as nil, which also hides a same-named primitive, so a
reserved name is still refused). `KIMIX_OK`, or `KIMIX_ERR_INVALID_ARG` for a
`NULL` handle, an empty name, a reserved name, an out-of-range `kind`, or a `JSON`
text that is not strict JSON — validated here, once, at host time, with the same
parse and the same caps the run would apply, so a broken text is refused instead
of poisoning the run that installs it. `KIMIX_LUA_HOST_NAME_MAX` does **not** apply
here: the cap exists because a host-function message is composed from a bounded
copy of the name, and a global is installed with `lua_setfield`, so a longer global
name is accepted (measured: 200 bytes answers `KIMIX_OK`). Must not be called
concurrently with a run on the same handle.

#### `kimix_status kimix_lua_globals_clear(kimix_lua_sandbox *sb)`

Drops every global installed with `kimix_lua_global_set`; host functions stay
bound (they are a different list). `KIMIX_ERR_INVALID_ARG` for a `NULL` handle.

#### `kimix_status kimix_lua_run_call(kimix_lua_sandbox *sb, const char *src, size_t src_len, const char *chunk_name, size_t chunk_name_len, const char *fn_name, size_t fn_name_len, const kimix_lua_value *args, size_t argc, kimix_lua_result *res, char *msg_buf, size_t msg_cap)`

Runs `src` and then CALLS one of its functions with arguments. The chunk's own
return values are the setup prelude and are dropped; the answer is what `fn_name`
returns. The function is looked up in the run environment (not in the
interpreter's global table), so a `local` is not visible and a global installed by
the chunk is. Everything else is `kimix_lua_run`: same chunk-name default
(`"script.lua"`), same two-phase message protocol, same `result->status`
vocabulary, same `KIMIX_OK` / `KIMIX_ERR_OUT_OF_RANGE` / `KIMIX_ERR_INVALID_ARG`
answers. An EMPTY `fn_name` behaves exactly like `kimix_lua_run`. `args` are copied
before the run starts, so a stack array is fine:

```c
kimix_lua_value arg = {0};
arg.kind = KIMIX_LUA_VALUE_INTEGER;
arg.integer = 21;
kimix_lua_result res;
char msg[512];
kimix_status st = kimix_lua_run_call(sb,
        "function twice(n) return n * 2 end", 34, /* the setup chunk */
        "math.lua", 8,                            /* its name, for messages */
        "twice", 5, &arg, 1,                      /* the call */
        &res, msg, sizeof(msg));
if (st == KIMIX_OK && res.status == KIMIX_LUA_OK) {
    /* res.value_count == 1; read it with kimix_lua_last_value(sb, 0, ...) */
}
```

#### `uint64_t kimix_lua_last_host_calls(kimix_lua_sandbox *sb)`

How many times the last run called into host code — the number the call budget
counted, i.e. what `HostCall::index` / `ctx->call_index` counted up to. A counter
rather than a `kimix_lua_result` field, so that struct stays 64 bytes. `0` on a
`NULL` handle and `0` before the first run; it never fails, and reading it does not
re-run anything (the two-phase accessors rely on that too).

---

## QuickJS sandbox — `<api/ffi_qjs.h>` (`kimix_qjs_*`)

> **IN-PROCESS TRUSTED EMBEDDING ONLY — NOT AN ISOLATION BOUNDARY.**
> This area links the vendored QuickJS interpreter into the CALLER's process
> and runs guest JavaScript on the caller's thread. It is for trusted scripts,
> tests and trusted host embedding only. It must NOT be used to execute
> model-generated or otherwise untrusted PTC (Programmatic Tool Calling) code:
> QuickJS is C code and an engine memory-safety bug would be a process
> compromise. PTC code runs in a throw-away worker process behind `src/ptc` and
> the JSON-RPC worker protocol, never through this surface. The C++ twin is
> `<qjs/qjs_sandbox.h>`; the model lives in `src/qjs/README.md`.

Every `kimix_qjs_run` creates a fresh, budgeted QuickJS runtime and a bare raw
context: no `eval` / `Function` constructors, no `SharedArrayBuffer` /
`Atomics` / `WebAssembly`, no module loader, no quickjs-libc, no timers, no
file/network/process/environment access. The script sees only the pristine
ECMAScript builtins, a captured `console.{log,info,warn,error}`, a
deterministic seeded `Math.random`, the frozen `ToolError` class and the
frozen `tools.*` namespace tree built from the callbacks bound with
`kimix_qjs_tool_bind`.

**Status vocabulary.** `kimix_qjs_run` and `kimix_qjs_typescript_prepare`
return the house `kimix_status` for the *call* and report the *outcome* in
`result->status`, one of the `KIMIX_QJS_*` codes (numerically identical to
`kimix::qjs::Status`):

| `kimix_qjs_status` | Meaning |
|---|---|
| `KIMIX_QJS_OK` (0) | the run (or prepare) succeeded |
| `KIMIX_QJS_SYNTAX` | the source did not compile as JavaScript |
| `KIMIX_QJS_TYPECHECK` | TypeScript static checking rejected the source (or no checker was supplied) |
| `KIMIX_QJS_RUNTIME` | an ordinary JS error thrown by the script (including an uncaught `ToolError`) |
| `KIMIX_QJS_MEMORY` | the memory budget was exhausted |
| `KIMIX_QJS_TIMEOUT` | the JS-time or wall-time budget was exhausted |
| `KIMIX_QJS_CANCELLED` | `kimix_qjs_sandbox_cancel` was called during the run |
| `KIMIX_QJS_LIMIT` | a source / output / result / value / host-call cap was exceeded (sticky) |
| `KIMIX_QJS_WORKER` | worker process failure (supervisor layer only; not produced in-process) |
| `KIMIX_QJS_INTERNAL` | host misuse (a concurrent run) or an engine failure — never script-reachable |

`KIMIX_QJS_OK` is 0, so `if (res.status) { /* the run failed */ }`. Every non-OK
code carries a non-empty message with the documented prefix (`SYNTAX: `,
`TYPECHECK: `, `RUNTIME: `, `MEMORY: `, `TIMEOUT: `, `CANCELLED: `, `LIMIT: `,
`WORKER: `, `INTERNAL: `).

**Published layouts (ABI 4; unchanged in ABI 5).** All four structs are
fixed-size POD, valid in C99/C11 and C++17+:

| Struct | Size (x64/arm64) | Notes |
|---|---:|---|
| `kimix_qjs_limits` | 112 | the resource contract of one sandbox |
| `kimix_qjs_stats` | 48 | memory_peak, memory_leaked, host_calls, microtasks, js_ms, wall_ms |
| `kimix_qjs_value` | 40 | kind, b, d, text, text_len |
| `kimix_qjs_result` | 120 | status, value, stats, message_len, output_len, js_len |

**Ownership and threading.** The only object this area allocates is the handle
from `kimix_qjs_sandbox_create`, released by exactly one
`kimix_qjs_sandbox_destroy`; the handle is mimalloc memory inside this image.
Every variable-length answer is copied into caller buffers, so no library
pointer has to be handed back. A handle is **not** thread-safe: a concurrent
`kimix_qjs_run` answers `KIMIX_QJS_INTERNAL` ("concurrent run on one
Sandbox"); `kimix_qjs_sandbox_cancel` is the only call another thread may make
while a run is in flight, and the flag is cleared at the start of the next run.

**Two-phase buffers and the ABI-5 snapshot (no re-run).** Failure message,
captured console output, string/JSON value and prepared JS all use the same
protocol as the rest of `kimix_api`: pass `NULL`/0 to learn the required length
(`message_len`, `output_len`, `value.text_len`, `js_len`), then pass caller
storage. A buffer that is too small answers `KIMIX_ERR_OUT_OF_RANGE` while
still reporting every required length in a fully filled `kimix_qjs_result`;
the too-small buffer is left untouched.

IMPORTANT: `kimix_qjs_run` / `kimix_qjs_typescript_prepare` EXECUTE the script
or the checker; calling either again with bigger buffers RE-EXECUTES it
(repeating tool side effects and checker calls). ABI 5 caches the most recent
run/prepare result on the handle: prefer phase one with `NULL` buffers (or
reusable caller buffers) and copy the payloads out with
`kimix_qjs_last_message` / `kimix_qjs_last_output` /
`kimix_qjs_last_value_text` / `kimix_qjs_last_js`, which NEVER re-execute.
The snapshot lives until the next run/prepare; a call rejected with
`KIMIX_ERR_INVALID_ARG` leaves it untouched; prepare clears value and output
and sets JS; a fresh handle has every snapshot field empty.

**Tools and Promises.** Each tool is bound under a dotted identifier path
(`weather.get` -> `await tools.weather.get({...})`); names are validated
strictly (each segment `[A-Za-z_$][A-Za-z0-9_$]*`, at most 8 segments / 128
bytes, no reserved JS names such as `__proto__`, `constructor`, `prototype`,
`then`; duplicates and prefix collisions such as binding both `foo` and
`foo.bar` are refused with `KIMIX_ERR_INVALID_ARG`). Every tool call in the
script returns a Promise. A v1 C callback is synchronous: it receives the tool
name and the canonical JSON of the single object argument (zero arguments
become `{}`) and writes result JSON into a library-supplied buffer sized to
`max_host_result_bytes`. Returning 0 resolves the Promise with that JSON; a
non-zero return rejects it with a catchable `ToolError` (`e.name ===
"ToolError"`, `e.code`, `e.message`, `e instanceof ToolError`, `e instanceof
Error`). Illegal argument values (undefined, function, symbol, BigInt,
NaN/Infinity, cycles, accessors, symbol keys, Date/Map/Set/RegExp/Error/class
instances, oversize arguments), exhausted call budgets (`max_host_calls` /
`max_in_flight_host_calls`), oversize results and invalid result JSON are
**sticky** violations (`KIMIX_QJS_LIMIT`) that a script's `try`/`catch` cannot
swallow. A callback must not re-enter the same sandbox (the inner run answers
`KIMIX_QJS_INTERNAL`) and must not keep any pointer it is given.

**TypeScript is a two-step explicit pipeline.** `kimix_qjs_run` executes
JavaScript ONLY and never accepts TypeScript (a TS annotation is a plain
`KIMIX_QJS_SYNTAX`). TypeScript goes through `kimix_qjs_typescript_prepare`,
which requires a non-NULL static-checker callback:

1. the shared suppression/size/UTF-8 precheck runs first (rejects `@ts-ignore`,
   `@ts-expect-error`, `@ts-nocheck` and `/// <reference ...>` directives);
2. the checker callback runs; a NULL checker or a non-zero return answers
   `KIMIX_QJS_TYPECHECK` and writes NO JavaScript;
3. only after a passing check does `strip_typescript()` erase the erasable
   TypeScript subset into the caller's buffer.

The resulting JS is then passed to `kimix_qjs_run` with the same `mode`.

#### `uint32_t kimix_qjs_abi_version(void)`

The `KIMIX_API_ABI_VERSION` the running image was compiled with (ABI 5 on this
header's generation). Never fails.

#### `const char *kimix_qjs_version_string(void)`

The kimix-core version string this image was built against (same as
`kimix_api_version_string()`). Static storage; never free it. Never fails.

#### `kimix_status kimix_qjs_limits_default(KIMIX_OUT kimix_qjs_limits *out)`

Writes the library default limits into `out`. `KIMIX_ERR_INVALID_ARG` when
`out` is NULL.

#### `const char *kimix_qjs_status_name(KIMIX_IN int32_t status)`

The textual name of a `KIMIX_QJS_*` code (`"ok"`, `"syntax"`, `"typecheck"`,
…), or `"unknown"` for a value outside the enum. Static storage; never free it.

#### `kimix_status kimix_qjs_sandbox_create(KIMIX_IN const kimix_qjs_limits *limits, KIMIX_OUT kimix_qjs_sandbox **out)`

Creates the one handle of this area. A NULL `limits` uses the defaults; `*out`
is written only on `KIMIX_OK`; release with exactly one
`kimix_qjs_sandbox_destroy`. `KIMIX_ERR_INVALID_ARG` for a NULL `out`.

#### `kimix_status kimix_qjs_sandbox_destroy(KIMIX_TRANSFER kimix_qjs_sandbox *sb)`

Releases the handle. A NULL handle is ignored (`KIMIX_OK`).

#### `kimix_status kimix_qjs_sandbox_cancel(KIMIX_IN kimix_qjs_sandbox *sb)`

Asks the in-flight run to abort — the only cross-thread call. The JS interrupt
handler and a blocked host dispatcher wait both observe it and the run ends
`KIMIX_QJS_CANCELLED`; the flag is cleared at the start of the next run.
`KIMIX_ERR_INVALID_ARG` for a NULL handle.

#### `kimix_status kimix_qjs_tool_bind(KIMIX_IN kimix_qjs_sandbox *sb, KIMIX_IN const char *name, KIMIX_IN size_t name_len, KIMIX_IN const char *params_schema_json, KIMIX_IN size_t params_schema_len, KIMIX_IN kimix_qjs_tool_fn fn, KIMIX_IN void *user)`

Binds one synchronous C callback under a dotted tool name. The name is copied
and validated with the sandbox rules; the params schema is optional metadata
bounded by the schema cap. `KIMIX_OK`, or `KIMIX_ERR_INVALID_ARG` for a NULL
handle/name/function, an invalid/empty/reserved name, a duplicate or
prefix-colliding name, or an over-long schema. Must not be called concurrently
with a run on the same handle. The callback signature is `kimix_qjs_tool_fn`:

```c
typedef int32_t (*kimix_qjs_tool_fn)(const char *name, const char *args_json, size_t args_len,
                                    char *result_buf, size_t result_cap, size_t *out_result_len,
                                    char *err_code_buf, size_t err_code_cap, char *err_msg_buf,
                                    size_t err_msg_cap, void *user);
```

`result_cap` is `limits.max_host_result_bytes`; the error buffers are
`KIMIX_QJS_TOOL_ERR_CODE_MAX` (64) and `KIMIX_QJS_TOOL_ERR_MSG_MAX` (512)
bytes. Return 0 and write strict JSON + `*out_result_len` to resolve the guest
Promise; return non-zero and write NUL-terminated `err_code_buf` /
`err_msg_buf` to reject it with a catchable `ToolError` (an empty code becomes
`"TOOL_ERROR"`).

#### `kimix_status kimix_qjs_run(KIMIX_IN kimix_qjs_sandbox *sb, KIMIX_IN const char *src, KIMIX_IN size_t src_len, KIMIX_IN const char *chunk_name, KIMIX_IN size_t chunk_name_len, KIMIX_IN int32_t mode, KIMIX_OUT kimix_qjs_result *res, KIMIX_OUT char *msg_buf, KIMIX_IN size_t msg_cap, KIMIX_OUT char *output_buf, KIMIX_IN size_t output_cap, KIMIX_OUT char *value_buf, KIMIX_IN size_t value_cap)`

Compiles and runs `src` (JavaScript ONLY — never raw TypeScript) in a fresh
runtime + context, with the bound `tools.*` tree and the fresh cancellation
flag. `mode` is `KIMIX_QJS_MODE_FUNCTION_BODY` (0: wrapped in a strict-mode
async function, returning a Promise; top-level `await`/`return` allowed) or
`KIMIX_QJS_MODE_SCRIPT` (1: global script evaluation, completion value);
`chunk_name` defaults to `"script.js"` when NULL/empty.

- Returns `KIMIX_OK` when the call itself succeeded (inspect `res->status` for
  the run outcome), `KIMIX_ERR_OUT_OF_RANGE` when a supplied buffer is too
  small (`res` is fully filled, including every required length), or
  `KIMIX_ERR_INVALID_ARG` for a NULL handle/result, a NULL `src` with non-zero
  length, a NULL `chunk_name` with non-zero length, or an invalid `mode`.
- `res->value` carries the scalar kind/b/d; for `STRING`/`JSON`,
  `res->value.text_len` is always the required byte length and
  `res->value.text` points at `value_buf` when it fits (NULL otherwise).
- `res->stats` reports `memory_peak`, `memory_leaked` (expected 0), `host_calls`,
  `microtasks`, `js_ms` (interpreter time only — waiting on a host reply is
  NOT charged) and `wall_ms`.

Example:

```c
kimix_qjs_limits limits;
kimix_qjs_limits_default(&limits);
kimix_qjs_sandbox *sb = NULL;
kimix_qjs_sandbox_create(&limits, &sb);

const char script[] = "const r = await tools.math.add({ a: 2, b: 3 }); return r.sum;";
kimix_qjs_result res;
char msg[512], value[128];
kimix_qjs_run(sb, script, sizeof(script) - 1, "script.js", 9,
              KIMIX_QJS_MODE_FUNCTION_BODY, &res, msg, sizeof(msg), NULL, 0,
              value, sizeof(value));
if (res.status == KIMIX_QJS_OK && res.value.kind == KIMIX_QJS_VALUE_NUMBER)
    printf("%g\n", res.value.d); /* 5 */
kimix_qjs_sandbox_destroy(sb);
```

#### `kimix_status kimix_qjs_typescript_prepare(KIMIX_IN kimix_qjs_sandbox *sb, KIMIX_IN const char *src, KIMIX_IN size_t src_len, KIMIX_IN const char *chunk_name, KIMIX_IN size_t chunk_name_len, KIMIX_IN int32_t mode, KIMIX_IN kimix_qjs_tscheck_fn checker, KIMIX_IN void *user, KIMIX_OUT kimix_qjs_result *res, KIMIX_OUT char *js_buf, KIMIX_IN size_t js_cap, KIMIX_OUT char *msg_buf, KIMIX_IN size_t msg_cap)`

Prepares erasable TypeScript for execution: suppression/size/UTF-8 precheck,
then the mandatory independent static-checker callback, then whitespace
erasure into `js_buf`. The resulting JavaScript can be passed to
`kimix_qjs_run` with the same `mode`.

- A NULL `checker` is fail-closed: `res->status = KIMIX_QJS_TYPECHECK` and NO
  JavaScript is written.
- A non-zero checker return answers `KIMIX_QJS_TYPECHECK` with the checker's
  diagnostic text in the message and NO JavaScript.
- A precheck rejection (for example a `// @ts-ignore` suppression directive)
  answers `KIMIX_QJS_TYPECHECK` WITHOUT invoking the checker.
- On any failure `res->js_len` is 0 and `js_buf` is left untouched.
- Returns `KIMIX_OK` when the call itself succeeded (inspect `res->status`),
  `KIMIX_ERR_OUT_OF_RANGE` when `js_buf` (on success) or `msg_buf` is too
  small (`res` is fully filled), or `KIMIX_ERR_INVALID_ARG` for a NULL
  handle/result or an invalid argument.

The checker callback is `kimix_qjs_tscheck_fn`:

```c
typedef int32_t (*kimix_qjs_tscheck_fn)(const char *source, size_t source_len,
                                        const char *chunk_name, int32_t mode,
                                        char *diag_buf, size_t diag_cap,
                                        size_t *out_diag_len, void *user);
```

`diag_buf` has capacity `KIMIX_QJS_TS_DIAG_MAX` (4096); on failure write a
NUL-terminated diagnostic text and `*out_diag_len`. Return 0 only when the
source passed type checking with zero error diagnostics.

#### `kimix_status kimix_qjs_last_message(KIMIX_IN kimix_qjs_sandbox *sb, KIMIX_OUT char *buf, KIMIX_IN size_t cap, KIMIX_OUT size_t *out_len)`

Copies the failure message of the most recent run/prepare out of the handle
snapshot WITHOUT re-executing anything. House two-phase copy: a NULL `buf`
returns `KIMIX_OK` and reports the required length (NUL excluded) in `*out_len`;
a non-NULL buffer with `cap < length + 1` answers `KIMIX_ERR_OUT_OF_RANGE` and
still reports the length; `out_len` may be NULL; a NULL handle answers
`KIMIX_ERR_INVALID_ARG`.

#### `kimix_status kimix_qjs_last_output(KIMIX_IN kimix_qjs_sandbox *sb, KIMIX_OUT char *buf, KIMIX_IN size_t cap, KIMIX_OUT size_t *out_len)`

The captured console output of the most recent run (empty after a run with no
output, and cleared by prepare). Same snapshot / two-phase contract.

#### `kimix_status kimix_qjs_last_value_text(KIMIX_IN kimix_qjs_sandbox *sb, KIMIX_OUT char *buf, KIMIX_IN size_t cap, KIMIX_OUT size_t *out_len)`

The STRING/JSON payload of the snapshot's result value (empty for every other
kind). Same snapshot / two-phase contract.

#### `kimix_status kimix_qjs_last_js(KIMIX_IN kimix_qjs_sandbox *sb, KIMIX_OUT char *buf, KIMIX_IN size_t cap, KIMIX_OUT size_t *out_len)`

The erased JavaScript of the snapshot's prepare (empty after a run or a prepare
that produced no JS). Same snapshot / two-phase contract.

---

## Quick start

## Quick start

Three complete, self-contained programs. Every call, argument order and release
below is taken from the headers, and all three were compiled and run against the
built library:

```console
# clang / gcc
clang -std=c11 -Wall -Wextra -I src ex1.c -L bin/debug -lkimix_api -o ex1
# MSVC (the headers are pure ASCII: no /utf-8 needed, it is harmless either way)
cl /nologo /utf-8 /W4 /I src ex1.c bin/debug/kimix_api.lib /Fe:ex1.exe
```

### (a) Allocate, inspect, free with `kimix_mem_*`

```c
/* ffi_mem area: one heap, one matching free. */
#include <api/kimix_api.h>   /* KIMIX_API_STATIC for a dlopen build */
#include <stdio.h>
#include <string.h>

int main(void) {
    /* Assert the ABI once, before trusting any layout. */
    if (kimix_api_abi_version() != KIMIX_API_ABI_VERSION) return 1;
    kimix_layout_info li;
    if (kimix_api_layout_info(&li) != KIMIX_OK) return 1;
    if (li.size_of_size_t != sizeof(size_t) || li.size_of_bool != 1) return 1;

    void *buf = kimix_mem_malloc(64);            /* library heap, NOT the caller's */
    if (!buf) return 1;                          /* see the MI_XMALLOC caveat */
    size_t usable = kimix_mem_usable_size(buf);  /* >= 64 */
    printf("%s: usable %zu bytes\n", kimix_api_build_info(), usable);

    /* Grow: the old block is consumed on success, kept on failure. */
    void *big = kimix_mem_realloc(buf, 4096);
    if (!big) { kimix_mem_free(buf); return 1; }

    /* A zero-filled aligned array, posix-shaped error reporting. */
    void *tab = NULL;
    if (kimix_mem_posix_memalign(&tab, 64, 128) != KIMIX_OK) { kimix_mem_free(big); return 1; }
    memset(tab, 0, kimix_mem_usable_size(tab));

    char *dup = kimix_mem_strdup("hello");       /* copy on the library heap */
    char *head = kimix_mem_strndup("hello world", 5);

    kimix_mem_free(head);
    kimix_mem_free(dup);
    kimix_mem_free(tab);                          /* aligned: plain free is fine */
    kimix_mem_free(big);
    printf("ok: %s\n", kimix_status_name(KIMIX_OK));
    return 0;
}
```

### (b) Build a `kimix_vec`, move it, destroy both

```c
/* ffi_vec area: init ... use ... destroy, exactly once each. */
#include <api/kimix_api.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    kimix_vec a, b;                    /* inline storage: stack, struct field, anywhere */
    memset(&a, 0, sizeof a);           /* raw storage: memset 0 is legal and enough */
    memset(&b, 0, sizeof b);

    if (kimix_vec_init_from(&a, "abc", 3) != KIMIX_OK) return 1;
    if (kimix_vec_append(&a, "def", 3) != KIMIX_OK) { kimix_vec_destroy(&a); return 1; }
    if (kimix_vec_push_back(&a, '!') != KIMIX_OK) { kimix_vec_destroy(&a); return 1; }

    size_t n = kimix_vec_size(&a);     /* 7 — (size_t)-1 would mean a dead placeholder */
    unsigned char *q = NULL;
    if (kimix_vec_at(&a, n - 1, &q) != KIMIX_OK) { kimix_vec_destroy(&a); return 1; }
    unsigned char last = *q;                          /* '!' */
    /* kimix_vec_data(&a) would give the same base pointer, but it is BORROWED and
       is invalidated by any resize / reserve / assign / move. */

    /* Move a into b: b must be RAW storage, a stays initialised but empty. */
    if (kimix_vec_move_init(&b, &a) != KIMIX_OK) { kimix_vec_destroy(&a); return 1; }
    if (kimix_vec_size(&a) != 0) return 1;       /* moved-from, still valid */

    char out[16];
    if (kimix_vec_read(&b, 0, out, 7) != KIMIX_OK) return 1;
    out[7] = '\0';
    printf("b holds: %s (%zu bytes, capacity %zu, last byte 0x%02x)\n",
           out, kimix_vec_size(&b), kimix_vec_capacity(&b), last);

    kimix_vec_destroy(&a);             /* both placeholders are destroyed once */
    kimix_vec_destroy(&b);

    /* The heap-handle flavour, for comparison: */
    kimix_vec *h = kimix_vec_new_from("raw", 3);
    if (h) kimix_vec_free(h);         /* free() of your own module would be UB */
    return 0;
}
```

> `kimix_vec_at` hands you a bounds-checked address, `kimix_vec_read` hands you a
> copy, and `kimix_vec_data` the raw base pointer. All three are BORROWED: any
> resize, `kimix_vec_reserve`, assignment, move or destroy invalidates them.

### (c) Parse JSON, read a nested field, build and write a modified document

```c
/* ffi_yyjson area: immutable read surface + mutable build surface. */
#include <api/kimix_api.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    const char *text = "{\"tool\":{\"name\":\"bash\",\"args\":{\"cmd\":\"ls\"}}}";

    /* 1. parse (length-based; no NUL terminator required) */
    kimix_yyjson_read_err rerr;
    kimix_yyjson_doc *doc = kimix_yyjson_read(text, strlen(text),
                                              KIMIX_YYJSON_READ_ALLOW_TRAILING_COMMAS,
                                              &rerr);
    if (!doc) {
        fprintf(stderr, "read: code %u at %zu: %s\n",
                rerr.code, rerr.position, rerr.msg ? rerr.msg : "?");
        return 1;                       /* nothing allocated: doc == NULL */
    }

    /* 2. read a nested field — every val is BORROWED from doc */
    kimix_yyjson_val *root = kimix_yyjson_doc_root(doc);
    kimix_yyjson_val *tool = kimix_yyjson_obj_get(root, "tool");
    kimix_yyjson_val *args = kimix_yyjson_obj_get(tool, "args");
    kimix_yyjson_val *cmd  = kimix_yyjson_obj_get(args, "cmd");
    const char *cmd_text = kimix_yyjson_get_str(cmd);      /* "ls" */
    size_t cmd_len = kimix_yyjson_get_len(cmd);            /* 2 */
    printf("cmd = %.*s (type %s)\n", (int)cmd_len,
           cmd_text ? cmd_text : "", kimix_yyjson_get_type_desc(cmd));

    /* 3. build a modified copy on the MUTABLE surface */
    kimix_yyjson_mut_doc *mdoc = kimix_yyjson_doc_mut_copy(doc);
    if (!mdoc) { kimix_yyjson_doc_free(doc); return 1; }
    kimix_yyjson_mut_val *mroot = kimix_yyjson_mut_doc_root(mdoc);
    kimix_yyjson_mut_val *margs = kimix_yyjson_mut_obj_get(
                        kimix_yyjson_mut_obj_get(mroot, "tool"), "args");
    /* put() replaces the pair with the same key; the key and the value are both
       copied into the document's pool, so the literals may be temporary. */
    if (!kimix_yyjson_mut_obj_put(margs,
            kimix_yyjson_mut_strcpy(mdoc, "cmd"),
            kimix_yyjson_mut_strcpy(mdoc, "ls -la"))) {
        kimix_yyjson_mut_doc_free(mdoc); kimix_yyjson_doc_free(doc); return 1;
    }
    kimix_yyjson_mut_obj_add_strcpy(mdoc, margs, "cwd", "/tmp");
    kimix_yyjson_mut_obj_add_arr(mdoc, margs, "history");   /* nested, fill later */

    /* 4. write: the string is mimalloc memory of THIS library */
    size_t out_len = 0;
    kimix_yyjson_write_err werr;
    char *out = kimix_yyjson_mut_write(mdoc, KIMIX_YYJSON_WRITE_PRETTY, &out_len, &werr);
    if (!out) {
        fprintf(stderr, "write: code %u: %s\n", werr.code, werr.msg ? werr.msg : "?");
    } else {
        fwrite(out, 1, out_len, stdout);
        kimix_yyjson_str_free(out);        /* not free(), not another module's kimix_mem_free */
    }

    /* 5. release in the reverse order of creation */
    kimix_yyjson_mut_doc_free(mdoc);
    kimix_yyjson_doc_free(doc);            /* every kimix_yyjson_val above is now dangling */
    return 0;
}
```

For the LLM-JSON case, feed the model's raw output through the repair area first
and parse the result: `kimix_repair(&vec, text, len)` → `kimix_repaired_cstr(&vec)`
(empty vector ⇒ the text was already valid) → `kimix_yyjson_read_str(...)` →
`kimix_vec_destroy(&vec)`.

---

## Feature switch / build

`kimix_api` is switched by the `kimix_enable_api` option (default `true`) declared
in the root `xmake.lua`. It uses the **file-level** mechanism rather than the
`kimix_feature_gate` rule: `src/xmake.lua` only does `includes("api")` when the
option is on, so with it off `src/api/xmake.lua` is not even read.

```console
# turn the whole area off (file-level skip: the target, its headers and
# test_kimix_api all leave the configuration)
xmake f --kimix_enable_api=false -c

# back on
xmake f --kimix_enable_api=true -c

# build just the FFI library
xmake build kimix_api            # -> bin/<mode>/kimix_api.dll (+ .lib/.exp)
                                 # -> bin/<mode>/libkimix_api.so on Linux

# run the tests that cover it, or the whole suite
xmake run test_kimix_api
xmake run test_kimix_canonical
xmake run test_ffi_lua
xmake test
```

Details worth knowing:

* The option is independent of `kimix_enable_llm` / `kimix_enable_cli` /
  `kimix_enable_runtime`: `kimix_api` depends on `kimix-core` only, and mimalloc /
  yyjson arrive through it — the target never `add_deps` a `src/ext` target
  directly.
* `kimix_api` is additionally listed in the target→feature map in
  `scripts/xmake_func.lua`, so a future target that links it is dropped with the
  same option and the switch can never leave a dangling `add_deps("kimix_api")`.
* `test_kimix_api` (`tests/unit/api/test_kimix_api.cpp`) is the Boost.UT target
  that links this library — together with `test_kimix_canonical`
  (`tests/unit/api/test_kimix_canonical.cpp`) and `test_ffi_lua`
  (`tests/unit/api/test_ffi_lua.cpp`: the Lua sandbox's published layouts, the
  mimalloc-owned handle and the whole host surface). Their registration in
  `tests/xmake.lua` repeats the same `kimix_enable_api` guard (and they also need
  `kimix_enable_tests`). `test_kimix_api` includes only the public C headers, so it
  exercises the FFI exactly like a foreign binding does: the placeholder lifecycles
  and their guard-word error paths, JSON read / build / write, repair, and the
  allocation family. If `xmake run
  test_kimix_api` says the target does not exist, one of the two options is off —
  `xmake test` then still runs everything else that is configured.
* With the option off, `xmake build kimix_api` is a silent no-op — the target is
  simply not in the configuration.
* Standalone propagates `KIMIX_CORE_STATIC` (plus `NOMINMAX` and
  `_CRT_SECURE_NO_WARNINGS` on Windows) publicly; external uses shared core.
  Linux uses `-fPIC` because static archives linked into a shared image need it.
* Full bootstrap: `python bootstrap.py` (add `--debug`, `--toolchain <name>`,
  `--test`, `--clean`, `--jobs N`); `python publish.py` packages the release
  artifacts.

---

## Index — every exported function, alphabetical


One row per exported function, sorted by name — with a known set of holes: the
`kimix_sqlite_*` family and a few later `kimix_graphdb_*` additions have no row
here yet (334 rows for the 378 declared entry points, measured). **The headers
under `src/api` are the authoritative, machine-readable list** — this table is a
search index into them, and the area column names the header (and the JSON
sub-section) the declaration lives in.

| function | area | purpose |
|---|---|---|
| `kimix_api_abi_version`                  | ABI      | The ABI version this build of the library was compiled with — the value of `KIMIX_API_ABI_VERSION`. Compare it… |
| `kimix_api_build_info`                   | ABI      | A human-readable build stamp for bug reports: platform, architecture, build mode… |
| `kimix_api_layout_info`                  | ABI      | Fills the POD `kimix_layout_info` (`abi_version`, `_reserved`, `size_of_size_t`, `size_of_pointer`… |
| `kimix_api_version_string`               | ABI      | The `kimix-core` version string this library was built against, e.g. `"kimix 1.2.3"`. NUL-terminated UTF-8. |
| `kimix_fiber_run`                        | parallel | Runs `fn(context, i)` for every `i` in `[0, job_count)` across the fiber pool, blocking until every started job has returned. |
| `kimix_fiber_worker_count`               | parallel | How many worker threads the CALLING thread can fan out over right now: the bound scheduler's worker count, else 1. |
| `kimix_graphdb_abi_version` | graphdb §1 | The `KIMIX_GDB_ABI_VERSION` the graph archive was compiled with. Assert it before trusting a mirrored layout |
| `kimix_graphdb_capabilities` | graphdb §2 | Fills `*out` (`kimix_gdb_capability`) with the honest advertisement of this backend — read once at open and translate byte-for-byte |
| `kimix_graphdb_close` | graphdb §2 | Closes and destroys the session (an open transaction is aborted first) |
| `kimix_graphdb_constraint_add_label` | graphdb §10 | Adds a label condition (op KIMIX_GDB_OP_*) |
| `kimix_graphdb_constraint_add_property` | graphdb §10 | Adds a property condition: `(property id, op, value, count)` |
| `kimix_graphdb_constraint_create` | graphdb §10 | Allocates an empty constraint and returns its id |
| `kimix_graphdb_constraint_free` | graphdb §10 | Releases the constraint slot |
| `kimix_graphdb_count_neighbors` | graphdb §7 | How many neighbours the `(constraint, orientation)` pair has |
| `kimix_graphdb_edge_create` | graphdb §6 | Connects `origin` to `target` (direction `KIMIX_GDB_EDGE_DIRECTED` / `_UNDIRECTED`) with optional labels and properties, and returns the ... |
| `kimix_graphdb_edge_endpoints` | graphdb §6 | Reads the two endpoints of one edge (GDI's `GetVerticesOfEdge`) |
| `kimix_graphdb_edge_free` | graphdb §6 | Removes one edge |
| `kimix_graphdb_edge_label_add` | graphdb §4 | Attaches one registered label to an edge |
| `kimix_graphdb_edge_label_remove` | graphdb §4 | Detaches one label from an edge |
| `kimix_graphdb_edge_labels` | graphdb §4 | Reads the edge's labels (two-phase; no key-label rule here) |
| `kimix_graphdb_edge_properties` | graphdb §5 | Two-phase read of every property of a edge: records plus a scratch buffer for the payloads |
| `kimix_graphdb_edge_properties_remove` | graphdb §5 | Removes the named properties from a edge |
| `kimix_graphdb_edge_property_add` | graphdb §5 | Add a property to a edge. Fails when the name is already carried |
| `kimix_graphdb_edge_property_set` | graphdb §5 | Set a property on a edge: requires the name to be present, then overwrites it |
| `kimix_graphdb_edge_property_types` | graphdb §5 | Two-phase read of the DECLARATION (`kimix_gdb_property_type`) of every property a edge carries; `name_offset` / `name_len` index into `sc... |
| `kimix_graphdb_edge_property_update` | graphdb §5 | Update a property on an edge: an UPSERT — insert or overwrite, never an existence error |
| `kimix_graphdb_edge_set_direction` | graphdb §6 | Flips the edge between directed and undirected |
| `kimix_graphdb_edge_set_origin` | graphdb §6 | Re-points the edge's origin (the new endpoint must be a live vertex) |
| `kimix_graphdb_edge_set_target` | graphdb §6 | Re-points the edge's target |
| `kimix_graphdb_edges_create_bulk` | graphdb §11 | N edge creates, the same shape without a per-row warning (a duplicate edge is not a key collision) |
| `kimix_graphdb_edges_of_vertex` | graphdb §7 | Paged read of the EDGE records incident to a vertex |
| `kimix_graphdb_exists_neighbor` | graphdb §7 | Whether the pair has at least one neighbour (`*out_exists` 0/1) |
| `kimix_graphdb_label_create` | graphdb §9 | Registers a label and returns its id |
| `kimix_graphdb_label_find` | graphdb §9 | Looks a label up by name |
| `kimix_graphdb_label_free` | graphdb §9 | Removes a label registration |
| `kimix_graphdb_label_get_all` | graphdb §9 | Two-phase read of every registered label, in id order; names land in `scratch` |
| `kimix_graphdb_label_name` | graphdb §9 | Writes ONE label's name into the caller's `out` buffer and reports the required bytes |
| `kimix_graphdb_label_update` | graphdb §9 | Renames a registered label |
| `kimix_graphdb_layout_info` | graphdb §1 | Fills the POD `kimix_gdb_layout` with the struct sizes of the running image (`sizeof_property`, `sizeof_vertex_key`, ...), so a binding c... |
| `kimix_graphdb_load` | graphdb §2 | Re-reads the store into the open session |
| `kimix_graphdb_neighbors_of_vertex` | graphdb §7 | The same walk returning the neighbour VERTEX uids |
| `kimix_graphdb_open` | graphdb §2 | Opens a session over `*options` (a NULL `options` uses the library defaults: auto-create schema on, unique keys enforced, parallel/self e... |
| `kimix_graphdb_persist` | graphdb §2 | Saves the store. `full != 0` rewrites every record; 0 writes exactly the dirty ones |
| `kimix_graphdb_property_type_create` | graphdb §9 | Registers a property type (`container` KIMIX_GDB_CONTAINER_*, `dtype` KIMIX_GDB_DTYPE_*, `count` the element count for an array) |
| `kimix_graphdb_property_type_find` | graphdb §9 | Looks a property type up by name |
| `kimix_graphdb_property_type_free` | graphdb §9 | Removes a property-type registration |
| `kimix_graphdb_property_type_get_all` | graphdb §9 | Two-phase read of every registered property type; names in `scratch` |
| `kimix_graphdb_property_type_update` | graphdb §9 | Renames or re-declares a property type |
| `kimix_graphdb_status_name` | graphdb §1 | The textual name of a status code (`"ok"`, `"error_vertex"`, ...) |
| `kimix_graphdb_tx_abort` | graphdb §8 | Closes the transaction, undoing everything it touched in reverse order |
| `kimix_graphdb_tx_begin` | graphdb §8 | Opens the session's writable transaction |
| `kimix_graphdb_tx_begin_collective` | graphdb §8 | Opens the READ-ONLY collective scope (GDI's batched read) |
| `kimix_graphdb_tx_close_collective` | graphdb §8 | Closes the collective scope (`commit != 0` commits, 0 aborts) |
| `kimix_graphdb_tx_commit` | graphdb §8 | Closes the transaction, keeping its changes (persisting when `persist_on_commit` was set) |
| `kimix_graphdb_version_string` | graphdb §1 | The graph-db version string (`"graph db 1.2.3"` shape), from the archive's `KIMIX_GRAPH_DB_VERSION` |
| `kimix_graphdb_vertex_create` | graphdb §3 | Creates one keyed vertex from `*spec` (label + external id key, optional extra labels / named properties / opaque content) |
| `kimix_graphdb_vertex_free` | graphdb §3 | Removes a vertex and cascades its edges away |
| `kimix_graphdb_vertex_free_guarded` | graphdb §3 | The guarded delete: refuses while the vertex still carries any edge |
| `kimix_graphdb_vertex_get_or_create` | graphdb §3 | The MERGE shape: an existing key is adopted, never an error |
| `kimix_graphdb_vertex_label_add` | graphdb §4 | Attaches one registered label to a vertex |
| `kimix_graphdb_vertex_label_remove` | graphdb §4 | Detaches one label (the key label is not removable through this call) |
| `kimix_graphdb_vertex_labels` | graphdb §4 | Reads the vertex's labels. The FIRST entry is the key label (GDI's `GetLabelsOfVertex` order) |
| `kimix_graphdb_vertex_properties` | graphdb §5 | Two-phase read of every property of a vertex: records plus a scratch buffer for the payloads |
| `kimix_graphdb_vertex_properties_remove` | graphdb §5 | Removes the named properties from a vertex |
| `kimix_graphdb_vertex_property_add` | graphdb §5 | Add a property to a vertex. Fails when the name is already carried |
| `kimix_graphdb_vertex_property_set` | graphdb §5 | Set a property on a vertex: requires the name to be present, then overwrites it |
| `kimix_graphdb_vertex_property_types` | graphdb §5 | Two-phase read of the DECLARATION (`kimix_gdb_property_type`) of every property a vertex carries; `name_offset` / `name_len` index into `... |
| `kimix_graphdb_vertex_property_update` | graphdb §5 | Update a property on a vertex: an UPSERT — insert or overwrite, never an existence error |
| `kimix_graphdb_vertex_translate` | graphdb §3 | Resolves the `(label, external_id)` key to a uid |
| `kimix_graphdb_vertices_create_bulk` | graphdb §11 | N vertex creates (see section 3's per-row codes) |
| `kimix_json_is_valid`                    | repair   | "Would `kimix_repair()` return an empty result for these bytes because they need no repair?"… |
| `kimix_json_is_valid_str`                | repair   | The NUL-terminated spelling of the same probe; the length is `strlen(nul_terminated_json)`. |
| `kimix_map_allocated_count`              | map      | The bytes this map owns on the library heap: the object + the dense entry array at its reserved capacity + the bucket index. |
| `kimix_map_clear`                        | map      | Removes every entry; keeps the reserved capacity and the bucket array, so the accounting does not drop. |
| `kimix_map_contains`                     | map      | Whether `key` is present (neutral value `false` for a NULL handle). |
| `kimix_map_entry_at`                     | map      | The entry at dense index `index` — the container's own storage order, i.e. insertion order until something is removed. |
| `kimix_map_free`                         | map      | Destroys the map and returns the object plus both arrays to the library heap. NULL is ignored. |
| `kimix_map_get`                          | map      | Looks `key` up: a hit writes `*out_value` and returns true, a miss writes nothing and returns false. |
| `kimix_map_new`                          | map      | Creates an empty map on the library heap (only the object; both arrays come with the first growth). NULL on allocation failure. |
| `kimix_map_remove`                       | map      | Removes `key` when present and reports whether an entry was erased; reorders the dense walk. |
| `kimix_map_reserve`                      | map      | Reserves room for `count` entries; only ever grows, so a smaller request is a successful no-op. |
| `kimix_map_set`                          | map      | Insert-or-overwrite: a new key is appended (insertion order), an existing one is overwritten in place and keeps its index. |
| `kimix_map_size`                         | map      | The number of entries (0 for a NULL or empty map). |
| `kimix_lua_abi_version` | lua §0 | `KIMIX_API_ABI_VERSION` of the running image; assert on it at load time. |
| `kimix_lua_cancel` | lua §3 | Asks the in-flight run to abort (the only cross-thread call); the hook raises `KIMIX_LUA_CANCELLED`. |
| `kimix_lua_default_limits` | lua §2 | The library's default resource contract as an editable value. |
| `kimix_lua_global_set` | lua §6 | Installs a COPIED constant as a run global (JSON = a real Lua table); `NULL`/nil clears it. |
| `kimix_lua_globals_clear` | lua §6 | Drops every global installed with `kimix_lua_global_set`; host functions stay bound. |
| `kimix_lua_host_bind` | lua §6 | Installs a plain C function as a Lua global: no `lua_State`, budgeted, reserved names refused. |
| `kimix_lua_last_host_calls` | lua §6 | How many times the last run called into host code (a counter, so `kimix_lua_result` stays 64 bytes). |
| `kimix_lua_last_message` | lua §5 | The message of the last run, readable without re-running the chunk (two-phase). |
| `kimix_lua_last_output` | lua §5 | The `print()`/`warn()` text the last run captured (two-phase). |
| `kimix_lua_last_traceback` | lua §5 | The bounded traceback of the last failure (two-phase). |
| `kimix_lua_last_value` | lua §5 | One marshalled return value of the last run (string/JSON payload two-phase). |
| `kimix_lua_last_violation` | lua §5 | The api / category / detail / chunk of the last denied run (each field two-phase). |
| `kimix_lua_run` | lua §4 | Compiles and runs a chunk in the sandbox; the outcome is reported in `result->status`. |
| `kimix_lua_run_call` | lua §6 | Runs a chunk and then calls one of its functions with arguments; an empty name is exactly `kimix_lua_run`. |
| `kimix_lua_run_named` | lua §4 | The same run with an explicit chunk name for the messages. |
| `kimix_lua_sandbox_create` | lua §3 | Creates the one handle of this area from a `kimix_lua_limits`. |
| `kimix_lua_sandbox_destroy` | lua §3 | Releases the handle (and the last run's result). |
| `kimix_lua_status_name` | lua §0 | The textual name of a `KIMIX_LUA_*` code. |
| `kimix_lua_version_string` | lua §0 | The kimix-core version string of this build. |
| `kimix_mem_calloc`                       | mem      | Allocates a zero-filled array of `count` elements of `size` bytes. |
| `kimix_mem_calloc_aligned`               | mem      | Allocates an aligned, zero-filled array of `count` elements of `size` bytes. |
| `kimix_mem_collect`                      | mem      | Asks mimalloc to return cached/abandoned memory to the OS now. |
| `kimix_mem_compare`                      | mem      | Lexicographic byte comparison of `a` and `b` over `n` bytes (`-1` / `0` / `+1`). |
| `kimix_mem_copy`                         | mem      | Copies `n` bytes from `src` to `dst` (disjoint ranges; `n == 0` accepts any pointer). |
| `kimix_mem_count_byte`                   | mem      | The number of occurrences of `byte` within the first `n` bytes of `p`. |
| `kimix_mem_equals`                       | mem      | True when all `n` bytes are equal — the `kimix_mem_compare(a, b, n) == 0` case spelled out. |
| `kimix_mem_expand`                       | mem      | Tries to resize in place; never copies and never silently falls back to a new block. |
| `kimix_mem_find_byte`                    | mem      | Offset of the first occurrence of `byte` within the first `n` bytes of `p`, or `(size_t)-1`. |
| `kimix_mem_free`                         | mem      | Releases a block back to the library heap. |
| `kimix_mem_free_aligned`                 | mem      | Frees an aligned block, passing the alignment it was allocated with. |
| `kimix_mem_free_size`                    | mem      | Frees a block, passing the size originally requested. |
| `kimix_mem_good_size`                    | mem      | The block size mimalloc would hand out for `size` (rounded up to a size class). |
| `kimix_mem_is_redirected`                | mem      | True when mimalloc has taken over the process-wide allocator, i.e. the host's libc `malloc`/`free`… |
| `kimix_mem_malloc`                       | mem      | Allocates `size` uninitialised bytes. |
| `kimix_mem_malloc_aligned`               | mem      | Allocates `size` bytes at an address that satisfies `alignment`. |
| `kimix_mem_malloc_aligned_at`            | mem      | Allocates an offset-aligned block whose address `a` satisfies `a % alignment == offset % alignment`. |
| `kimix_mem_move`                         | mem      | Copies `n` bytes from `src` to `dst`, overlap-safe in either direction. |
| `kimix_mem_posix_memalign`               | mem      | `posix_memalign` with this library's error vocabulary. |
| `kimix_mem_realloc`                      | mem      | Re-sizes a block, possibly moving it. |
| `kimix_mem_realloc_aligned`              | mem      | Re-sizes an aligned block, keeping the same alignment. |
| `kimix_mem_recalloc`                     | mem      | The calloc-shaped `rezalloc`: resize the array to `newcount` elements of `size` bytes, zeroing the grown tail. |
| `kimix_mem_rezalloc`                     | mem      | Like `kimix_mem_realloc`, but the newly exposed tail bytes are zeroed. |
| `kimix_mem_set`                          | mem      | Sets `n` bytes at `dst` to `(unsigned char)byte`. |
| `kimix_mem_strdup`                       | mem      | Copies a NUL-terminated UTF-8 string onto the library heap. |
| `kimix_mem_strndup`                      | mem      | Copies at most `n` bytes of `s` and always NUL-terminates the copy. |
| `kimix_mem_swap`                         | mem      | Exchanges the `n` bytes at `a` and `b` in place, element by element (disjoint; `a == b` is a no-op). |
| `kimix_mem_thread_done`                  | mem      | Releases the calling thread's heap registration. |
| `kimix_mem_thread_init`                  | mem      | Registers a mimalloc heap for the calling thread. |
| `kimix_mem_usable_size`                  | mem      | The real usable size of a block — the number of bytes that may be written to `p` (always >= the requested size). |
| `kimix_mem_version`                      | mem      | The mimalloc version number this library was built with, encoding `major * 10000 + minor * 100 + patch`… |
| `kimix_mem_version_string`               | mem      | The same version as text: `major.minor.patch` without leading zeros (`"3.5.2"` for `30502`). |
| `kimix_mem_zalloc`                       | mem      | Allocates `size` bytes filled with zero. |
| `kimix_mem_zalloc_aligned`               | mem      | Allocates `size` zero-filled bytes at an aligned address. |
| `kimix_mem_zero`                         | mem      | Zeros `n` bytes at `dst` — the common `kimix_mem_set(dst, 0, n)` case spelled out. |
| `kimix_qjs_abi_version` | qjs §3 | `KIMIX_API_ABI_VERSION` of the running image; assert on it at load time. |
| `kimix_qjs_last_js` | qjs §8 | The erased JavaScript of the last prepare snapshot (two-phase, no re-check). |
| `kimix_qjs_last_message` | qjs §8 | The failure message of the last run/prepare snapshot (two-phase, no re-run). |
| `kimix_qjs_last_output` | qjs §8 | The captured console output of the last run snapshot (two-phase, no re-run). |
| `kimix_qjs_last_value_text` | qjs §8 | The STRING/JSON payload of the last run snapshot value (two-phase, no re-run). |
| `kimix_qjs_limits_default` | qjs §3 | Writes the default `kimix_qjs_limits` (112 bytes) into the caller's struct. |
| `kimix_qjs_run` | qjs §6 | Compiles and runs JavaScript (function_body or script) in a fresh budgeted QuickJS runtime; outcome in `result->status`. |
| `kimix_qjs_sandbox_cancel` | qjs §4 | Asks the in-flight run to abort (the only cross-thread call); ends `KIMIX_QJS_CANCELLED`. |
| `kimix_qjs_sandbox_create` | qjs §4 | Creates the one handle of this area from a `kimix_qjs_limits` (NULL = defaults). |
| `kimix_qjs_sandbox_destroy` | qjs §4 | Releases the sandbox handle (NULL is a no-op). |
| `kimix_qjs_status_name` | qjs §3 | The textual name of a `KIMIX_QJS_*` code ("ok", "syntax", ...). |
| `kimix_qjs_tool_bind` | qjs §5 | Binds one synchronous C callback under a validated dotted tool path (frozen `tools.*`). |
| `kimix_qjs_typescript_prepare` | qjs §7 | Mandatory checker callback + precheck + erasure: TypeScript -> caller-buffer JavaScript; no checker means `KIMIX_QJS_TYPECHECK`. |
| `kimix_qjs_version_string` | qjs §3 | The kimix-core version string of this build (static storage). |
| `kimix_repair`                           | repair   | Repairs `[json, json + len)` and MOVES the result into the raw storage of `out`. |
| `kimix_repair_assign`                    | repair   | Same as `kimix_repair()`, but ASSIGNs into a placeholder that already holds a live vector… |
| `kimix_repair_new`                       | repair   | Heap convenience for bindings that prefer a pointer over embedding a placeholder… |
| `kimix_repair_str`                       | repair   | The NUL-terminated spelling of `kimix_repair()`; the input length is `strlen(nul_terminated_json)`. |
| `kimix_repaired_cstr`                    | repair   | The same text as a NUL-terminated C string — a non-empty result already ends with `'\0'` inside its buffer… |
| `kimix_repaired_view`                    | repair   | The repaired text WITHOUT its trailing `'\0'` — the first `size() - 1` bytes of `result`. |
| `kimix_status_name`                      | ABI      | The textual name of a status code (`"KIMIX_OK"`, `"KIMIX_ERR_OUT_OF_MEMORY"`, …). |
| `kimix_vec_abi_align`                    | vec      | The fixed alignment a caller must give the placeholder (`KIMIX_VEC_ALIGN`, 16). |
| `kimix_vec_abi_bytes`                    | vec      | The fixed inline-storage size a caller must reserve (`KIMIX_VEC_BYTES`, 64). |
| `kimix_vec_append`                       | vec      | Appends the bytes `[data, data + len)` at the end. |
| `kimix_vec_append_utf16`                 | vec      | Decodes UTF-16 code units (BMP + surrogate pairs) and appends their UTF-8 encoding; an unpaired surrogate rejects the whole call and changes nothing. |
| `kimix_vec_assign`                       | vec      | `dst = *src` — a deep copy. |
| `kimix_vec_assign_bytes`                 | vec      | Replaces the content with the bytes `[data, data + len)`. |
| `kimix_vec_at`                           | vec      | Bounds-checked element address: `*out == &data()[index]`. |
| `kimix_vec_capacity`                     | vec      | The allocated capacity in bytes. |
| `kimix_vec_clear`                        | vec      | `v.clear()` — size becomes 0, capacity is kept. |
| `kimix_vec_copy_init`                    | vec      | Constructs `dst` (raw storage) as a deep **copy** of the live vector `src`. |
| `kimix_vec_data`                         | vec      | The pointer to the contiguous bytes. |
| `kimix_vec_default_init`                 | vec      | Constructs an EMPTY vector in `v`. |
| `kimix_vec_destroy`                      | vec      | Destroys the vector in `v` and releases its buffer to the library heap. |
| `kimix_vec_empty`                        | vec      | True when `size() == 0`. |
| `kimix_vec_equals`                       | vec      | Element-wise equality of two vectors (size and content). |
| `kimix_vec_erase`                        | vec      | Removes the byte range `[index, index + len)`. |
| `kimix_vec_free`                         | vec      | Destroys the vector and releases the placeholder storage. |
| `kimix_vec_init_from`                    | vec      | Constructs `v` as a copy of the bytes `[data, data + len)`. |
| `kimix_vec_inner_align`                  | vec      | `alignof` of that C++ object. |
| `kimix_vec_inner_bytes`                  | vec      | `sizeof` of the C++ `kimix::vector<std::byte>` the library actually constructs inside the storage. |
| `kimix_vec_insert`                       | vec      | Inserts the bytes `[data, data + len)` **before** `index`. |
| `kimix_vec_is_initialized`               | vec      | True when `v` currently holds a live C++ vector (initialised and not yet destroyed). |
| `kimix_vec_move_assign`                  | vec      | `dst = std::move(*src)`. |
| `kimix_vec_move_init`                    | vec      | Constructs `dst` (raw storage) by **moving** the live vector `src`. |
| `kimix_vec_new`                          | vec      | Allocates one placeholder on the library heap and default-constructs an empty vector in it. |
| `kimix_vec_new_from`                     | vec      | Same, but initialised with the bytes `[data, data + len)`. |
| `kimix_vec_pop_back`                     | vec      | `v.pop_back()` — remove the last byte. |
| `kimix_vec_push_back`                    | vec      | `v.push_back(b)` — append one byte. |
| `kimix_vec_read`                         | vec      | Copies `len` bytes **out of** the vector starting at `offset`. |
| `kimix_vec_reserve`                      | vec      | `v.reserve(n)` — capacity only, size unchanged; may reallocate. |
| `kimix_vec_resize`                       | vec      | `v.resize(n)` — grows with zero bytes or shrinks. |
| `kimix_vec_resize_fill`                  | vec      | `v.resize(n, fill)` — grows with `fill` bytes instead of zeros. |
| `kimix_vec_shrink_to_fit`                | vec      | `v.shrink_to_fit()` — release unused capacity. |
| `kimix_vec_size`                         | vec      | The number of bytes stored (0 for an empty vector). |
| `kimix_vec_swap`                         | vec      | Swaps the two vectors' buffers in O(1). |
| `kimix_vec_write`                        | vec      | Copies `len` bytes **into** the vector starting at `offset` — it never grows the vector. |
| `kimix_yyjson_arr_get`                   | json §4  | The element at `idx`. |
| `kimix_yyjson_arr_get_first`             | json §4  | The first element. |
| `kimix_yyjson_arr_get_last`              | json §4  | The last element. |
| `kimix_yyjson_arr_size`                  | json §4  | The number of elements. |
| `kimix_yyjson_doc_free`                  | json §1  | Releases a document and every value it owns. |
| `kimix_yyjson_doc_mut_copy`              | json §1  | Deep-copies an immutable document into a mutable one. |
| `kimix_yyjson_doc_read_size`             | json §1  | The number of input bytes the document was read from. |
| `kimix_yyjson_doc_root`                  | json §1  | The root value of a parsed document. |
| `kimix_yyjson_doc_val_count`             | json §1  | The number of values stored in the document. |
| `kimix_yyjson_equals_str`                | json §3  | Is the value a string equal to the NUL-terminated `str`? |
| `kimix_yyjson_equals_strn`               | json §3  | Is the value a string equal to the `str` / `len` bytes (no terminator required)? |
| `kimix_yyjson_get_bool`                  | json §3  | The value as true/false. |
| `kimix_yyjson_get_int`                   | json §3  | The value as an integer truncated to 32 bits. |
| `kimix_yyjson_get_len`                   | json §3  | The byte length of a string, raw or container value. |
| `kimix_yyjson_get_num`                   | json §3  | Any number as a double (uint, sint and real are all converted). |
| `kimix_yyjson_get_raw`                   | json §3  | The literal text of a `KIMIX_YYJSON_TYPE_RAW` value. |
| `kimix_yyjson_get_real`                  | json §3  | The value as a double, only when it really is a real. |
| `kimix_yyjson_get_sint`                  | json §3  | The value as a signed integer. |
| `kimix_yyjson_get_str`                   | json §3  | The string content as NUL-terminated UTF-8. |
| `kimix_yyjson_get_type`                  | json §2  | The value's type as one of the `KIMIX_YYJSON_TYPE_*` macros (the 3 type bits of the tag). |
| `kimix_yyjson_get_type_desc`             | json §2  | A static description: `"raw"`, `"null"`, `"string"`, `"array"`, `"object"`, `"true"`, `"false"`, `"uint"`… |
| `kimix_yyjson_get_uint`                  | json §3  | The value as an unsigned integer. |
| `kimix_yyjson_is_arr`                    | json §2  | True for an array. |
| `kimix_yyjson_is_bool`                   | json §2  | True for either bool. |
| `kimix_yyjson_is_ctn`                    | json §2  | True for a container: array or object. |
| `kimix_yyjson_is_false`                  | json §2  | True for the `false` literal (the other bool subtype test). |
| `kimix_yyjson_is_int`                    | json §2  | True for uint **or** sint — the fork's integer test. |
| `kimix_yyjson_is_null`                   | json §2  | True for the `null` literal. |
| `kimix_yyjson_is_num`                    | json §2  | True for any number subtype (uint, sint or real). |
| `kimix_yyjson_is_obj`                    | json §2  | True for an object. |
| `kimix_yyjson_is_raw`                    | json §2  | True for a `KIMIX_YYJSON_TYPE_RAW` value (a number kept as its text). |
| `kimix_yyjson_is_real`                   | json §2  | True for a floating-point number. |
| `kimix_yyjson_is_sint`                   | json §2  | True for a negative integer stored as `int64_t`. |
| `kimix_yyjson_is_str`                    | json §2  | True for a string. |
| `kimix_yyjson_is_true`                   | json §2  | True for the `true` literal (a bool subtype test). |
| `kimix_yyjson_is_uint`                   | json §2  | True for a non-negative integer stored as `uint64_t`. |
| `kimix_yyjson_mut_arr`                   | json §8  | Creates an EMPTY array, ready for section 10. |
| `kimix_yyjson_mut_arr_add_arr`           | json §10 | Appends a NEW empty array and returns it, so a nested container can be filled without a create-then-append pair. |
| `kimix_yyjson_mut_arr_add_bool`          | json §10 | Creates a bool from `val` and appends it. |
| `kimix_yyjson_mut_arr_add_null`          | json §10 | Creates a `null` and appends it. |
| `kimix_yyjson_mut_arr_add_obj`           | json §10 | Appends a NEW empty object under `arr` and returns it. |
| `kimix_yyjson_mut_arr_add_real`          | json §10 | Creates a real and appends it. |
| `kimix_yyjson_mut_arr_add_sint`          | json §10 | Creates a signed integer and appends it. |
| `kimix_yyjson_mut_arr_add_str`           | json §10 | Appends a string **without copying it**. |
| `kimix_yyjson_mut_arr_add_strcpy`        | json §10 | Appends a string and COPIES it into the document's string pool. |
| `kimix_yyjson_mut_arr_add_strn`          | json §10 | Appends a string of an explicit byte length, still without copying. |
| `kimix_yyjson_mut_arr_add_uint`          | json §10 | Creates an unsigned integer and appends it. |
| `kimix_yyjson_mut_arr_add_val`           | json §10 | Appends an existing value. |
| `kimix_yyjson_mut_arr_append`            | json §10 | Appends `val` at the end of the array. |
| `kimix_yyjson_mut_arr_clear`             | json §10 | Drops all elements of the array. |
| `kimix_yyjson_mut_arr_get`               | json §9  | The element at `idx` of a mutable array. |
| `kimix_yyjson_mut_arr_get_first`         | json §9  | The first element of a mutable array. |
| `kimix_yyjson_mut_arr_get_last`          | json §9  | The last element of a mutable array. |
| `kimix_yyjson_mut_arr_insert`            | json §10 | Inserts `val` at position `idx`. |
| `kimix_yyjson_mut_arr_prepend`           | json §10 | Inserts `val` at the front of the array. |
| `kimix_yyjson_mut_arr_remove`            | json §10 | Takes the element at `idx` out of the array. |
| `kimix_yyjson_mut_arr_remove_first`      | json §10 | Removes and returns the first element. |
| `kimix_yyjson_mut_arr_remove_last`       | json §10 | Removes and returns the last element. |
| `kimix_yyjson_mut_arr_replace`           | json §10 | Puts `val` at `idx` and returns the element it displaced. |
| `kimix_yyjson_mut_arr_size`              | json §9  | The number of elements of a mutable array. |
| `kimix_yyjson_mut_bool`                  | json §8  | Creates `true` or `false` from a 1-byte `bool`. |
| `kimix_yyjson_mut_doc_free`              | json §7  | Releases a mutable document and all of its values. |
| `kimix_yyjson_mut_doc_imut_copy`         | json §7  | Deep-copies a mutable document into a new immutable one — the usual last step before using the section 2–6… |
| `kimix_yyjson_mut_doc_mut_copy`          | json §7  | Deep-copies a mutable document into a new mutable one. |
| `kimix_yyjson_mut_doc_new`               | json §7  | Creates an empty mutable document (no root yet). |
| `kimix_yyjson_mut_doc_root`              | json §7  | The root value of a mutable document. |
| `kimix_yyjson_mut_doc_set_root`          | json §7  | Sets — or with a NULL `root` clears — the document's root. |
| `kimix_yyjson_mut_equals_str`            | json §9  | Is the value a string equal to the NUL-terminated `str`? |
| `kimix_yyjson_mut_equals_strn`           | json §9  | Is the value a string equal to the `str` / `len` bytes? |
| `kimix_yyjson_mut_false`                 | json §8  | Creates the `false` literal. |
| `kimix_yyjson_mut_get_bool`              | json §9  | The value as true/false. |
| `kimix_yyjson_mut_get_int`               | json §9  | The value truncated to 32 bits. |
| `kimix_yyjson_mut_get_len`               | json §9  | The byte length of a string, raw or container value. |
| `kimix_yyjson_mut_get_num`               | json §9  | Any number as a double. |
| `kimix_yyjson_mut_get_raw`               | json §9  | The literal text of a raw value. |
| `kimix_yyjson_mut_get_real`              | json §9  | The value as a double, only for a real. |
| `kimix_yyjson_mut_get_sint`              | json §9  | The value as a signed integer. |
| `kimix_yyjson_mut_get_str`               | json §9  | The string content. |
| `kimix_yyjson_mut_get_type`              | json §9  | The value's type as a `KIMIX_YYJSON_TYPE_*` macro. |
| `kimix_yyjson_mut_get_type_desc`         | json §9  | A static description string of the type. |
| `kimix_yyjson_mut_get_uint`              | json §9  | The value as an unsigned integer. |
| `kimix_yyjson_mut_int`                   | json §8  | The signed integer creator taking a wide argument. |
| `kimix_yyjson_mut_is_arr`                | json §9  | True for an array. |
| `kimix_yyjson_mut_is_bool`               | json §9  | True for either bool. |
| `kimix_yyjson_mut_is_ctn`                | json §9  | True for a container (array or object). |
| `kimix_yyjson_mut_is_false`              | json §9  | True for the `false` literal. |
| `kimix_yyjson_mut_is_int`                | json §9  | True for uint **or** sint. |
| `kimix_yyjson_mut_is_null`               | json §9  | True for `null`. |
| `kimix_yyjson_mut_is_num`                | json §9  | True for any number subtype. |
| `kimix_yyjson_mut_is_obj`                | json §9  | True for an object. |
| `kimix_yyjson_mut_is_raw`                | json §9  | True for a raw value. |
| `kimix_yyjson_mut_is_real`               | json §9  | True for a real. |
| `kimix_yyjson_mut_is_sint`               | json §9  | True for a sint-subtype number. |
| `kimix_yyjson_mut_is_str`                | json §9  | True for a string. |
| `kimix_yyjson_mut_is_true`               | json §9  | True for the `true` literal. |
| `kimix_yyjson_mut_is_uint`               | json §9  | True for a uint-subtype number. |
| `kimix_yyjson_mut_null`                  | json §8  | Creates a `null` value. |
| `kimix_yyjson_mut_obj`                   | json §8  | Creates an EMPTY object, ready for section 11. |
| `kimix_yyjson_mut_obj_add`               | json §11 | Appends a key-value pair **without de-duplicating**. |
| `kimix_yyjson_mut_obj_add_arr`           | json §11 | Adds a NEW empty array under `key` and returns it. |
| `kimix_yyjson_mut_obj_add_bool`          | json §11 | Adds a freshly created bool pair. |
| `kimix_yyjson_mut_obj_add_null`          | json §11 | Adds a freshly created `null` pair under `key`. |
| `kimix_yyjson_mut_obj_add_obj`           | json §11 | Adds a NEW empty object under `key` and returns it. |
| `kimix_yyjson_mut_obj_add_real`          | json §11 | Adds a real pair. |
| `kimix_yyjson_mut_obj_add_sint`          | json §11 | Adds a signed integer pair. |
| `kimix_yyjson_mut_obj_add_str`           | json §11 | Adds a string pair with the value bytes NOT copied. |
| `kimix_yyjson_mut_obj_add_strcpy`        | json §11 | Adds a string pair, COPYING the value into the document's pool. |
| `kimix_yyjson_mut_obj_add_strn`          | json §11 | The same with an explicit value length, still no copy. |
| `kimix_yyjson_mut_obj_add_uint`          | json §11 | Adds an unsigned integer pair. |
| `kimix_yyjson_mut_obj_add_val`           | json §11 | Attaches an existing value under `key`. |
| `kimix_yyjson_mut_obj_clear`             | json §11 | Drops all pairs of the object. |
| `kimix_yyjson_mut_obj_get`               | json §9  | The value under the NUL-terminated `key` in a mutable object. |
| `kimix_yyjson_mut_obj_getn`              | json §9  | The value under the exact key `key` / `key_len` (no NUL terminator required). |
| `kimix_yyjson_mut_obj_put`               | json §11 | Sets a key-value pair, removing every existing pair with the same key first. |
| `kimix_yyjson_mut_obj_remove`            | json §11 | Removes every pair with the NUL-terminated `key` and returns the FIRST value removed. |
| `kimix_yyjson_mut_obj_remove_keyn`       | json §11 | The same with an explicit key length (no NUL terminator required). |
| `kimix_yyjson_mut_obj_rename_key`        | json §11 | Renames an existing key in place: the pair keeps its position, only the key's text changes. |
| `kimix_yyjson_mut_obj_size`              | json §9  | The number of pairs of a mutable object. |
| `kimix_yyjson_mut_raw`                   | json §8  | Creates a raw value: `str` is emitted verbatim as JSON text. |
| `kimix_yyjson_mut_real`                  | json §8  | Creates a floating-point value. |
| `kimix_yyjson_mut_sint`                  | json §8  | Creates a signed integer value. |
| `kimix_yyjson_mut_str`                   | json §8  | Creates a string value that **references** `str`: the pointer and its `strlen` are stored, nothing is copied. |
| `kimix_yyjson_mut_strcpy`                | json §8  | Creates a string value and COPIES the text into the document's string pool. |
| `kimix_yyjson_mut_strn`                  | json §8  | The no-copy form with an explicit byte length. |
| `kimix_yyjson_mut_strncpy`               | json §8  | The copying form with an explicit byte length (no NUL terminator required). |
| `kimix_yyjson_mut_true`                  | json §8  | Creates the `true` literal. |
| `kimix_yyjson_mut_uint`                  | json §8  | Creates an unsigned integer value. |
| `kimix_yyjson_mut_val_write`             | json §12 | Serialises one value of a mutable document. |
| `kimix_yyjson_mut_write`                 | json §12 | Serialises a mutable document into a freshly allocated string. |
| `kimix_yyjson_mut_write_buf`             | json §12 | The allocation-free variant into the caller's buffer. |
| `kimix_yyjson_obj_get`                   | json §5  | The value stored under the NUL-terminated `key`. |
| `kimix_yyjson_obj_getn`                  | json §5  | The value stored under the exact key `key` / `key_len` (no NUL terminator required). |
| `kimix_yyjson_obj_size`                  | json §5  | The number of key-value pairs. |
| `kimix_yyjson_read`                      | json §1  | Parses JSON into a new immutable document. |
| `kimix_yyjson_read_str`                  | json §1  | The NUL-terminated spelling: the input length is `strlen(str)`. |
| `kimix_yyjson_str_free`                  | json §6  | Releases a string returned by `kimix_yyjson_write()`, `kimix_yyjson_val_write()`… |
| `kimix_yyjson_val_write`                 | json §6  | Serialises ONE value of an immutable document. |
| `kimix_yyjson_version`                   | json §0  | The yyjson version the library was built against, as a hex number. |
| `kimix_yyjson_write`                     | json §6  | Serialises a whole document into a freshly allocated, NUL-terminated UTF-8 string. |
| `kimix_yyjson_write_buf`                 | json §6  | Serialises a document into the caller's own buffer: no allocation at all, nothing to free. |

Total: **378 functions**, as measured from the `src/api/*.h` declarations and the built `kimix_api.dll` export table (both list the same 378 `kimix_*` names) — ABI 5, `kimix_mem_*` 35, `kimix_vec_*` 36, `kimix_map_*` 11, `kimix_fiber_*` 2, `kimix_yyjson_*` 140, repair 8, canonical 2, sqlite 33, graphdb 73, lua 19, qjs 14, plus the 5 `kimix_api`/`kimix_status` queries. The `kimix_lua_*` family is 19 (14 before the host surface, +5 in ABI 3), the `kimix_qjs_*` family is 14 (8 new in ABI 4, +2 version queries and +4 snapshot accessors in ABI 5), and the read/write family is gone with xNVMe. Any of these is a valid Ctrl-F target for the section above.
