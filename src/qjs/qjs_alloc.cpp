/*
 * qjs_alloc.cpp -- the budgeted JSMallocFunctions backed by the kimix gateway.
 *
 * See qjs_alloc.h for the layout and the invariants.  Every function here is
 * noexcept (C callback shape): failures are reported by returning nullptr and
 * latching `oom_sticky`, never by throwing.
 *
 * QuickJS-ng v0.19.0 calls the table as:
 *   js_calloc(opaque, count, size)
 *   js_malloc(opaque, size)
 *   js_free(opaque, ptr)
 *   js_realloc(opaque, ptr, size)
 *   js_malloc_usable_size(ptr)            // NOTE: no opaque argument
 * `opaque` is the value passed to JS_NewRuntime2 (we pass &AllocState).  All
 * pointers handed to js_free / js_realloc / js_malloc_usable_size are the USER
 * pointers returned by js_malloc / js_calloc (i.e. header + 16) -- including
 * the very first allocation, the JSRuntime block itself.
 */
#include <cstring>

#include <core/memory.h>

#include <qjs/qjs_alloc.h>

namespace kimix::qjs::detail {

namespace src_qjs_qjs_alloc {

/* 16-byte header prepended to every gateway block.  The block base is
 * 16-byte aligned (we use the aligned gateway calls), so the user pointer
 * (base + 16) is 16-byte aligned too -- enough for any C++ type QuickJS
 * stores. */
struct AllocBlockHeader {
    size_t size;     /* exact logical size requested by QuickJS */
    uint64_t magic;  /* cookie to catch a mismatched pointer in debug builds */
};

static_assert(sizeof(AllocBlockHeader) == kAllocHeaderSize, "allocator header must be 16 bytes");
static_assert(alignof(AllocBlockHeader) <= kAllocAlignment, "allocator header alignment");

constexpr uint64_t kAllocMagicLive = 0x4B4D58514A533031ull; /* "KMXQJS01" */
constexpr uint64_t kAllocMagicDead = 0xDEAD424C4F434B00ull;

AllocBlockHeader *header_from_user(void *user) noexcept {
    return reinterpret_cast<AllocBlockHeader *>(user) - 1;
}

const AllocBlockHeader *header_from_user(const void *user) noexcept {
    return reinterpret_cast<const AllocBlockHeader *>(user) - 1;
}

/* Check `state.live + add <= state.limit` without overflow.  Assumes the
 * invariant `state.live <= state.limit` (maintained by every path here). */
bool budget_allows(const AllocState *state, size_t add) noexcept {
    if (state->live > state->limit) {
        return false;
    }
    return add <= state->limit - state->live;
}

void latch_oom(AllocState *state) noexcept {
    if (state != nullptr) {
        state->oom_sticky = true;
        ++state->fail_count;
    }
}

void *alloc_user_block(AllocState *state, size_t size, bool zeroed) noexcept {
    if (state == nullptr) {
        return nullptr;
    }
    if (!budget_allows(state, size)) {
        latch_oom(state);
        return nullptr;
    }
    if (size > SIZE_MAX - kAllocHeaderSize) {
        latch_oom(state);
        return nullptr;
    }
    const size_t total = kAllocHeaderSize + size;
    void *base = zeroed ? kimix::allocate_zeroed_aligned(total, kAllocAlignment)
                        : kimix::allocate_aligned(total, kAllocAlignment);
    if (base == nullptr) {
        latch_oom(state);
        return nullptr;
    }
    AllocBlockHeader *header = static_cast<AllocBlockHeader *>(base);
    header->size = size;
    header->magic = kAllocMagicLive;
    state->live += size;
    if (state->live > state->peak) {
        state->peak = state->live;
    }
    ++state->alloc_count;
    return header + 1;
}

void have_user_block(AllocState *state, void *user) noexcept {
    AllocBlockHeader *header = header_from_user(user);
    const size_t size = header->size;
    header->magic = kAllocMagicDead;
    if (state != nullptr) {
        if (size <= state->live) {
            state->live -= size;
        } else {
            state->live = 0; /* corrupt accounting must not underflow */
        }
        ++state->free_count;
    }
    kimix::deallocate_aligned(header, kAllocAlignment);
}

/* ---- JSMallocFunctions trampolines ------------------------------------ */

void *qjs_malloc_trampoline(void *opaque, size_t size) noexcept {
    return alloc_user_block(static_cast<AllocState *>(opaque), size, false);
}

void *qjs_calloc_trampoline(void *opaque, size_t count, size_t size) noexcept {
    AllocState *state = static_cast<AllocState *>(opaque);
    if (state == nullptr) {
        return nullptr;
    }
    /* overflow-safe count * size */
    if (size != 0 && count > SIZE_MAX / size) {
        latch_oom(state);
        return nullptr;
    }
    const size_t total = count * size;
    /* memzero already happens in allocate_zeroed_aligned; the header is
     * overwritten right after. */
    return alloc_user_block(state, total, true);
}

void qjs_free_trampoline(void *opaque, void *ptr) noexcept {
    if (ptr == nullptr) {
        return;
    }
    have_user_block(static_cast<AllocState *>(opaque), ptr);
}

void *qjs_realloc_trampoline(void *opaque, void *ptr, size_t size) noexcept {
    AllocState *state = static_cast<AllocState *>(opaque);
    if (state == nullptr) {
        return nullptr;
    }
    if (ptr == nullptr) {
        return alloc_user_block(state, size, false);
    }
    if (size == 0) {
        have_user_block(state, ptr);
        return nullptr;
    }
    AllocBlockHeader *old_header = header_from_user(ptr);
    const size_t old_size = old_header->size;
    if (size > old_size) {
        const size_t delta = size - old_size;
        if (!budget_allows(state, delta)) {
            latch_oom(state);
            return nullptr;
        }
    }
    if (size > SIZE_MAX - kAllocHeaderSize) {
        latch_oom(state);
        return nullptr;
    }
    const size_t new_total = kAllocHeaderSize + size;
    void *new_base = kimix::reallocate_aligned(old_header, new_total, kAllocAlignment);
    if (new_base == nullptr) {
        /* mimalloc leaves the old block intact on failure */
        latch_oom(state);
        return nullptr;
    }
    AllocBlockHeader *new_header = static_cast<AllocBlockHeader *>(new_base);
    new_header->size = size;
    new_header->magic = kAllocMagicLive;
    if (size >= old_size) {
        state->live += size - old_size;
    } else {
        state->live -= old_size - size;
    }
    if (state->live > state->peak) {
        state->peak = state->live;
    }
    return new_header + 1;
}

size_t qjs_malloc_usable_size_trampoline(const void *ptr) noexcept {
    if (ptr == nullptr) {
        return 0;
    }
    return header_from_user(ptr)->size;
}

const JSMallocFunctions kAllocFunctions = {
    &qjs_calloc_trampoline,
    &qjs_malloc_trampoline,
    &qjs_free_trampoline,
    &qjs_realloc_trampoline,
    &qjs_malloc_usable_size_trampoline,
};

} // namespace src_qjs_qjs_alloc
using namespace src_qjs_qjs_alloc;

void alloc_state_init(AllocState &state, size_t limit) noexcept {
    state.limit = limit;
    state.live = 0;
    state.peak = 0;
    state.oom_sticky = false;
    state.alloc_count = 0;
    state.free_count = 0;
    state.fail_count = 0;
}

const JSMallocFunctions &alloc_functions() noexcept {
    return kAllocFunctions;
}

} // namespace kimix::qjs::detail
