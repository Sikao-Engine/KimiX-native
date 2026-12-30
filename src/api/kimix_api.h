/*
 * kimix_api.h -- umbrella header of the kimix_api C FFI library (src/api).
 *
 * Include THIS header (or one individual area header) from C or C++ and link
 * against kimix_api.dll / libkimix_api.so, or resolve the symbols at run time
 * after dlopen()/LoadLibrary() (define KIMIX_API_STATIC for the second case).
 *
 *     #include <api/kimix_api.h>
 *     ...
 *     kimix_vec out;
 *     if (kimix_vec_default_init(&out) == KIMIX_OK) {
 *         kimix_vec_append(&out, "hi", 2);
 *         size_t n = kimix_vec_size(&out);        // 2
 *         kimix_vec_destroy(&out);                // mandatory
 *     }
 *
 * The areas (each one is a self-contained pair of <header, translation unit>):
 *   <api/ffi_common.h>   linkage plumbing, ABI identity, kimix_status,
 *                        version/layout queries          -> kimix_api.cpp
 *   <api/ffi_mem.h>      mimalloc allocation (one heap for the whole library)
 *                                                       -> ffi_mem.cpp
 *   <api/ffi_vec.h>      kimix::vector<std::byte> in caller-owned storage,
 *                        including the strict UTF-16 -> UTF-8 append
 *                                                       -> ffi_vec.cpp
 *   <api/ffi_map.h>      an opaque uint64 -> uint64 map over
 *                        kimix::unordered_map, with per-instance byte
 *                        accounting                     -> ffi_map.cpp
 *   <api/ffi_parallel.h> kimix::fiber: run N C-callable jobs over the worker
 *                        pool (worker count, cancel flag)
 *                                                       -> ffi_parallel.cpp
 *   <api/ffi_yyjson.h>   yyjson parse / build / write with the mimalloc
 *                        allocator baked in (no yyjson_alc in the surface)
 *                                                      -> ffi_yyjson.cpp
 *   <api/ffi_repair.h>   kimix::repair(): fix malformed LLM JSON, results
 *                        delivered into a kimix_vec     -> ffi_repair.cpp
 *   <api/ffi_canonical.h> deterministic canonical JSON (yyjson strict parse +
 *                        raw numbers, key-sorted, minified, verbatim numbers),
 *                        bytes delivered into a kimix_vec -> ffi_canonical.cpp
 *   <api/ffi_sqlite.h>   the SQLite3 database C API over the vendored
 *                        amalgamation (open/exec/prepare/bind/step/columns);
 *                        only the exec error message crosses the heap,
 *                        owned by the caller (kimix_mem_free)
 *                                                      -> ffi_sqlite.cpp
 *   <api/ffi_graphdb.h>   the kimix-graph-db C ABI re-exported one line per
 *                        entry point (the graph_c_api.h surface under house
 *                        KIMIX_FFI names); the session is the only allocated
 *                        object, released by kimix_graphdb_close
 *                                                      -> ffi_graphdb.cpp
 *   <api/ffi_lua.h>      the Lua script sandbox: opaque handle + host surface
 *                                                      -> ffi_lua.cpp
 *   <api/ffi_qjs.h>      the QuickJS sandbox (kimix-qjs): JS-only run, frozen
 *                        tools.* callbacks, explicit two-step TypeScript
 *                        prepare.  TRUSTED IN-PROCESS EMBEDDING ONLY -- not
 *                        an isolation boundary for untrusted PTC code
 *                                                      -> ffi_qjs.cpp
 *
 * Rules that apply to the whole surface (see the file headers for the details):
 *   - One heap.  Anything the library allocates is mimalloc memory owned by
 *     this library and must be released with the matching free/destroy call of
 *     this library, never with the caller's own malloc/free.
 *   - Caller-owned inline objects (kimix_vec) must be initialised exactly once
 *     and destroyed exactly once; a violation is reported as
 *     KIMIX_ERR_INVALID_STATE rather than corrupting memory.
 *   - No exceptions and no RTTI cross the boundary: every fallible call returns
 *     kimix_status and reports details through out-parameters.
 *   - Where a call returns a value instead of a status, a failure is the neutral
 *     value: NULL, 0, false, or (size_t)-1 where the header says so.
 *   - C strings are NUL-terminated UTF-8; lengths are in BYTES, never in code
 *     points.  A `char *`/`size_t` pair may be replaced by a plain NUL-terminated
 *     string where the function offers a `_str` / `_n` spelling.
 *   - Pointers returned by the library are BORROWED (valid until the owning
 *     object is freed or mutated) unless the documentation of the function says
 *     the caller takes ownership.
 *
 * The searchable index of every function, with signatures and ownership notes,
 * is docs/ffi.md.
 */
#pragma once
#ifndef KIMIX_API_KIMIX_API_H
#define KIMIX_API_KIMIX_API_H

#include <api/ffi_common.h>
#include <api/ffi_mem.h>
#include <api/ffi_vec.h>
#include <api/ffi_map.h>
#include <api/ffi_parallel.h>
#include <api/ffi_repair.h>
#include <api/ffi_canonical.h>
#include <api/ffi_sqlite.h>
#include <api/ffi_yyjson.h>
#include <api/ffi_graphdb.h>
#include <api/ffi_lua.h>
#include <api/ffi_qjs.h>

#endif /* KIMIX_API_KIMIX_API_H */
