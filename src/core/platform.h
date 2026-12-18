#pragma once

#include "dll_export.h"
#include "stl/filesystem.h"
#include "stl/string.h"
#include "stl/vector.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace kimix {

// ---------------------------------------------------------------------------
// Platform detection
// ---------------------------------------------------------------------------

#if defined(_WIN32) || defined(_WIN64)
    #ifndef KIMIX_PLATFORM_WINDOWS
        #define KIMIX_PLATFORM_WINDOWS
    #endif
#elif defined(__APPLE__)
    #ifndef KIMIX_PLATFORM_APPLE
        #define KIMIX_PLATFORM_APPLE
    #endif
    #ifndef KIMIX_PLATFORM_UNIX
        #define KIMIX_PLATFORM_UNIX
    #endif
#elif defined(__linux__) || defined(__unix__) || defined(__FreeBSD__) || defined(__OpenBSD__)
    #ifndef KIMIX_PLATFORM_UNIX
        #define KIMIX_PLATFORM_UNIX
    #endif
#endif

// ---------------------------------------------------------------------------
// Aligned memory allocation (platform-specific)
// ---------------------------------------------------------------------------

KIMIX_CORE_API void* aligned_alloc(size_t alignment, size_t size) noexcept;
KIMIX_CORE_API void aligned_free(void* ptr) noexcept;
KIMIX_CORE_API size_t pagesize() noexcept;

// ---------------------------------------------------------------------------
// Dynamic module loading
// ---------------------------------------------------------------------------

KIMIX_CORE_API void* dynamic_module_load(const filesystem::path& path) noexcept;
KIMIX_CORE_API void dynamic_module_destroy(void* handle) noexcept;
KIMIX_CORE_API void* dynamic_module_find_symbol(void* handle, const char* name) noexcept;
KIMIX_CORE_API string dynamic_module_name(string_view name) noexcept;

// ---------------------------------------------------------------------------
// Stack trace
// ---------------------------------------------------------------------------

struct TraceItem {
    string module;
    uint64_t address;
    string symbol;
    size_t offset;
};

KIMIX_CORE_API vector<TraceItem> backtrace();

// ---------------------------------------------------------------------------
// System information
// ---------------------------------------------------------------------------

KIMIX_CORE_API string cpu_name() noexcept;
KIMIX_CORE_API string current_executable_path() noexcept;
KIMIX_CORE_API char env_separator() noexcept;

// ---------------------------------------------------------------------------
// Debug break
// ---------------------------------------------------------------------------

inline void debug_break() {
#if defined(KIMIX_PLATFORM_WINDOWS)
    __debugbreak();
#elif defined(__has_builtin)
    #if __has_builtin(__builtin_debugtrap)
    __builtin_debugtrap();
    #else
    __builtin_trap();
    #endif
#else
    __builtin_trap();
#endif
}

namespace platform {

// ---------------------------------------------------------------------------
// Narrow <-> wide string conversion primitives over the ANSI code page
// (CP_ACP). Windows-only; POSIX builds keep paths as plain byte strings and
// the owning helpers below never call these.
//
// These primitives NEVER allocate: they only measure or fill caller-provided
// buffers, which makes them safe to export from kimix-core even for modules
// that link a different allocator instance (see the note on the owning
// helpers below).
//
// narrow_to_wide_acp:
//   Query:  dst == nullptr -> returns the required wchar_t capacity, or 0
//            when `text` is empty or is not representable in the ANSI code
//            page (MB_ERR_INVALID_CHARS).
//   Fill:   writes up to `capacity` wchar_t (including the null terminator
//            when it fits) and returns the number of wchar_t written.
// wide_to_narrow_acp:
//   Same contract over bytes. `strict` adds WC_ERR_INVALID_CHARS |
//   WC_NO_BEST_FIT_CHARS so an unrepresentable character fails (0 for
//   non-empty input) instead of becoming the default replacement character.
//
// For BOTH primitives: whether the returned count includes the null
// terminator varies between Windows builds (documented as included;
// observed as excluded), so callers should size the buffer with the query
// result and strip trailing nulls from the string instead of trusting the
// count.
// ---------------------------------------------------------------------------
#if defined(KIMIX_PLATFORM_WINDOWS) || defined(_WIN32) || defined(_WIN64)
[[nodiscard]] KIMIX_CORE_API size_t narrow_to_wide_acp(string_view text, wchar_t *dst, size_t capacity) noexcept;
[[nodiscard]] KIMIX_CORE_API size_t wide_to_narrow_acp(wstring_view text, char *dst, size_t capacity, bool strict) noexcept;
#endif

// Owning path <-> narrow-string conversions with the same semantics as
// kimix::path_from_narrow() and kimix::to_string(const filesystem::path&):
// the ANSI code page, never throwing (empty or undecodable input becomes an
// empty result), and path_to_narrow() degrades lossily (replacement
// characters) when the strict conversion fails.
//
// THESE HELPERS ARE INLINE ON PURPOSE. Standalone kimix-core is a static
// archive whose objects are linked into several modules (kimix-llm, kimix-cli,
// runtime_py, kimix_api, the test binaries), and each standalone module has its
// own private mimalloc instance. An owning
// std::filesystem::path / kimix::string must be allocated AND freed inside
// the same module: a core-exported factory handing such an object to another
// module transfers a block across allocator instances and can crash at
// destruction (the failure luisa-compute observed as an access violation
// inside rpmalloc's free on the CUDA backend's first shader-cache lookup,
// fixed upstream in commit d80d45d). Being inline gives every caller module
// its own copy; the allocation-free primitives above do the heavy lifting
// and are the only part that crosses the module boundary.
[[nodiscard]] inline filesystem::path path_from_narrow(string_view text) noexcept {
    filesystem::path result;
#if defined(KIMIX_PLATFORM_WINDOWS) || defined(_WIN32) || defined(_WIN64)
    if (const size_t needed = narrow_to_wide_acp(text, nullptr, 0u); needed > 1u) {
        wstring wide(needed, L'\0');
        if (narrow_to_wide_acp(text, &wide[0], needed) != 0u) {
            while (!wide.empty() && wide.back() == L'\0') { wide.pop_back(); }
            result = filesystem::path{wide};
        }
    }
#else
    // POSIX paths are plain byte strings; construction cannot fail.
    result = filesystem::path{text};
#endif
    return result;
}

[[nodiscard]] inline string path_to_narrow(const filesystem::path &path) noexcept {
#if defined(KIMIX_PLATFORM_WINDOWS) || defined(_WIN32) || defined(_WIN64)
    const std::wstring_view wide{path.native()};
    if (wide.empty()) { return {}; }
    // Strict CP_ACP first (byte-identical to path.string<char>() for every
    // representable path); lossy CP_ACP second, mirroring how the rest of
    // Windows resolves unrepresentable names.
    for (const bool strict : {true, false}) {
        if (const size_t needed = wide_to_narrow_acp(wide, nullptr, 0u, strict); needed > 1u) {
            string out(needed, '\0');
            if (wide_to_narrow_acp(wide, &out[0], needed, strict) != 0u) {
                while (!out.empty() && out.back() == '\0') { out.pop_back(); }
                return out;
            }
        }
    }
    return {};
#else
    return string{path.native()};
#endif
}

// ---------------------------------------------------------------------------
// Lock-free concurrent positional read-only file reader.
//
// On Windows, reading large files concurrently through `MapViewOfFile` incurs
// per-4 KiB working-set soft page faults contending on the process Working Set
// Lock, while sharing a single synchronous Win32 `HANDLE` serializes threads
// on `FILE_OBJECT::Lock` inside ntoskrnl. This primitive maintains a lock-free
// pool of independent kernel `FILE_OBJECT` handles lazily cloned via
// `ReOpenFile`, allowing concurrent NTFS `FastIoRead` (`FsRtlCopyRead`) calls
// with zero process working-set faults and zero RSS bloat.
//
// On POSIX, `pread()` is already positional and lock-free concurrent on a
// single file descriptor; this type wraps the fd with identical semantics.
//
// Allocator safety: always created and destroyed inside `kimix-core` via the
// exported functions below (never `delete`d by callers).
// ---------------------------------------------------------------------------
struct ConcurrentFileReader;

enum class ConcurrentFileReadHint : uint32_t {
    Default = 0u,    // Balanced OS caching (best for random/chunked reads)
    Sequential = 1u, // Sequential read-ahead hint (FILE_FLAG_SEQUENTIAL_SCAN / POSIX_FADV_SEQUENTIAL)
    Random = 2u,     // Random-access hint (FILE_FLAG_RANDOM_ACCESS / POSIX_FADV_RANDOM)
};

// Returns true on platforms where multi-handle positional reads outperform
// first-touch / working-set-constrained whole-file mmap copies for multi-page
// reads (true on Windows unless `KIMIX_WIN_CONCURRENT_FILE_READ=0`; false on
// POSIX). Callers with an existing mmap path (such as GGUF readers) can gate
// positional routing on this query for clean cross-platform behavior and easy
// single-binary A/B testing.
//
// NOTE: this is only a routing hint for callers that ALSO have an mmap path.
// It is NOT a capability query for ConcurrentFileReader: positional reads via
// ReadFile-with-OVERLAPPED / pread are usable on every supported platform, and
// direct callers (such as BinaryFileStream) must not gate on this function.
[[nodiscard]] KIMIX_CORE_API bool prefers_concurrent_positional_read() noexcept;

// Opens a read-only file for concurrent positional reads.
// - `path_utf8`: UTF-8 path (converted strictly with CP_UTF8 on Windows).
// - `hint`: OS cache-manager access pattern hint.
// - `max_concurrency`: max pooled OS handles (0 = auto, clamped to [1, 64]).
// - `out_size_bytes`: optional; receives file byte length on success.
// Returns nullptr on failure.
[[nodiscard]] KIMIX_CORE_API ConcurrentFileReader *concurrent_file_reader_open(
    string_view path_utf8,
    ConcurrentFileReadHint hint = ConcurrentFileReadHint::Default,
    uint32_t max_concurrency = 0u,
    uint64_t *out_size_bytes = nullptr) noexcept;

// Opens a read-only file from a native-narrow path without reinterpreting it
// as UTF-8:
// - Windows: ANSI code page (CP_ACP) bytes, matching std::fopen / BinaryFileStream.
//   Conversion happens inside kimix-core with no allocation crossing module
//   boundaries.
// - POSIX: raw path bytes, delegated directly to concurrent_file_reader_open().
// Empty paths and paths containing embedded NUL bytes fail closed on all
// platforms. Returns nullptr on failure.
[[nodiscard]] KIMIX_CORE_API ConcurrentFileReader *concurrent_file_reader_open_narrow(
    string_view path_narrow,
    ConcurrentFileReadHint hint = ConcurrentFileReadHint::Default,
    uint32_t max_concurrency = 0u,
    uint64_t *out_size_bytes = nullptr) noexcept;

#if defined(KIMIX_PLATFORM_WINDOWS) || defined(_WIN32) || defined(_WIN64)
// UTF-16 overload on Windows for callers that already hold a wide path
// (e.g. `kimix::filesystem::path::c_str()`).
[[nodiscard]] KIMIX_CORE_API ConcurrentFileReader *concurrent_file_reader_open_wide(
    const wchar_t *path_wide,
    ConcurrentFileReadHint hint = ConcurrentFileReadHint::Default,
    uint32_t max_concurrency = 0u,
    uint64_t *out_size_bytes = nullptr) noexcept;
#endif

// Wraps an ALREADY-OPENED read-only OS file handle WITHOUT taking ownership:
// the caller MUST destroy this reader BEFORE closing `native_handle`.
// - Windows: `native_handle` is a synchronous read-only Win32 `HANDLE`
//   (opened WITHOUT `FILE_FLAG_OVERLAPPED`).
// - POSIX: `native_handle` is `(void *)(intptr_t)fd` (fd >= 0).
// Returns nullptr if `native_handle` is null / INVALID_HANDLE_VALUE / fd < 0.
[[nodiscard]] KIMIX_CORE_API ConcurrentFileReader *concurrent_file_reader_from_native_handle(
    void *native_handle,
    ConcurrentFileReadHint hint = ConcurrentFileReadHint::Default,
    uint32_t max_concurrency = 0u) noexcept;

// Closes all reader-owned handles (never closing a borrowed `native_handle`)
// and frees the reader inside `kimix-core`. Safe on nullptr.
KIMIX_CORE_API void concurrent_file_reader_destroy(ConcurrentFileReader *reader) noexcept;

// Returns the primary OS handle (`HANDLE` on Windows, `(void *)(intptr_t)fd`
// on POSIX), or nullptr when `reader == nullptr`. Does not transfer ownership.
[[nodiscard]] KIMIX_CORE_API void *concurrent_file_reader_native_handle(
    const ConcurrentFileReader *reader) noexcept;

// Thread-safe, lock-free positional exact read of `size` bytes at `offset`
// into `dst`. Returns true iff all `size` bytes were read.
// - `size == 0` succeeds immediately without I/O (as long as `reader != nullptr`).
// - On failure, stores the native OS error code (`GetLastError()` / `errno`, or
//   `ERROR_HANDLE_EOF` on Windows / `0` on POSIX for premature EOF) into
//   `*out_native_error` when non-null.
[[nodiscard]] KIMIX_CORE_API bool concurrent_file_reader_read(
    ConcurrentFileReader *reader,
    uint64_t offset,
    void *dst,
    size_t size,
    uint32_t *out_native_error = nullptr) noexcept;

}// namespace platform

} // namespace kimix
