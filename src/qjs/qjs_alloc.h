/*
 * qjs_alloc.h -- INTERNAL: the budgeted QuickJS allocator (kimix-qjs).
 *
 * QuickJS is created with JS_NewRuntime2(&alloc_functions(), &state), so every
 * interpreter allocation goes through the JSMallocFunctions table implemented
 * in qjs_alloc.cpp.  That table in turn forwards to kimix::allocate /
 * kimix::deallocate (the mimalloc gateway) and meters the exact logical bytes
 * requested by the engine.
 *
 * Every gateway block carries a 16-byte, 16-byte-aligned header holding the
 * exact requested size.  The header gives us:
 *   - an exact live/peak byte counter (and `live == 0` after teardown);
 *   - an exact `js_malloc_usable_size` answer (QuickJS calls it with the user
 *     pointer and no opaque argument -- see JSMallocFunctions);
 *   - a realloc that knows the old logical size without calling mimalloc's
 *     usable-size query;
 *   - a sticky OOM flag when `live + delta > limit` (overflow-safe), so a
 *     script that catches an out-of-memory exception cannot retry successfully.
 *
 * The budget is enforced twice: here and via JS_SetMemoryLimit(rt, limit).
 *
 * Only src/qjs translation units include this header (it includes qjs_engine.h,
 * the module's single QuickJS include boundary).
 */
#pragma once
#ifndef KIMIX_QJS_ALLOC_H
#define KIMIX_QJS_ALLOC_H

#include <cstddef>
#include <cstdint>

#include <qjs/qjs_engine.h>

namespace kimix::qjs::detail {

struct AllocState {
    size_t limit = 0;        /* max live logical bytes (Limits::max_memory_bytes) */
    size_t live = 0;         /* exact bytes currently handed out */
    size_t peak = 0;         /* high-water mark of `live` */
    bool oom_sticky = false; /* any allocation denial latched forever */
    size_t alloc_count = 0;  /* successful malloc/calloc calls */
    size_t free_count = 0;   /* js_free calls */
    size_t fail_count = 0;   /* denials (limit or gateway failure) */
};

constexpr size_t kAllocHeaderSize = 16;
constexpr size_t kAllocAlignment = 16;

/* Initialise `state` for a run with the given byte limit. */
void alloc_state_init(AllocState &state, size_t limit) noexcept;

/* The immutable QuickJS allocator vtable.  The per-run AllocState is passed as
 * the `opaque` argument to JS_NewRuntime2; js_malloc_usable_size receives no
 * opaque in QuickJS-ng v0.19.0 and reads the size from the block header. */
const JSMallocFunctions &alloc_functions() noexcept;

} // namespace kimix::qjs::detail

#endif /* KIMIX_QJS_ALLOC_H */
