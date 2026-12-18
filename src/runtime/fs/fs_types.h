/*
 * fs_types.h — shared status/result types for the kimix::runtime::fs kernels.
 *
 * Domain: native file-I/O and locking kernels (src/runtime/fs/):
 *   - path_util.h      path conversion (UTF-8/narrow <-> filesystem::path) and
 *                      OS error classification helpers
 *   - path_key.h       canonical `file:` lock keys + sorted multi-key helper
 *   - keyed_lock.h     process-wide native keyed lock registry (native tools)
 *   - atomic_file.h    lock-free atomic whole-file write/append/read/size
 *   - apply_ops.h      sorted per-file copy/delete batch primitives
 *   - temp_store.h     minimal process-wide temp id allocation helpers
 *
 * Kernels are exception-free, RTTI-free and unity-build safe (no anonymous
 * namespaces). Failures are reported through `fs_result`; `native_error` is the
 * source of truth for Python exception mapping (GetLastError() on Windows,
 * errno on POSIX). Tool callers map status/native_error onto their existing
 * message strings — never replace tool messages with fs_result.message.
 *
 * Build topology: runtime/fs/*.cpp is compiled into kimix-llm (built-in tools
 * link it) and listed in kimix-runtime's remove_files(...) so there is no
 * duplicate definition.
 */
#pragma once

#include <core/kimix_core.h>

namespace kimix {
namespace runtime {
namespace fs {

enum class fs_status : uint32_t {
    ok = 0,
    not_found,
    permission_denied,
    is_directory,
    not_a_directory,
    already_exists,
    invalid_input,
    unsupported,
    io_error,
    reentrant_error,
};

struct fs_result {
    fs_status status = fs_status::ok;
    // Native OS error code (GetLastError() on Windows, errno on POSIX) when
    // the failure came from an OS call; 0 for kernel-synthesized failures.
    uint32_t native_error = 0;
    // Human-readable fallback text (diagnostics only; callers use their own
    // tool-authored strings).
    kimix::string message;

    [[nodiscard]] bool ok() const noexcept { return status == fs_status::ok; }
    explicit operator bool() const noexcept { return ok(); }
};

// Explicit kimix::string -> kimix::string_view helper (no implicit conversion
// exists for the mimalloc-backed string in C++20).
[[nodiscard]] inline kimix::string_view view_of(const kimix::string &s) noexcept {
    return kimix::string_view(s.data(), s.size());
}

KIMIX_RUNTIME_API fs_result make_ok() noexcept;
KIMIX_RUNTIME_API fs_result make_error(fs_status status, uint32_t native_error,
                                       kimix::string message) noexcept;

// Stable name of a status (diagnostics/tests).
KIMIX_RUNTIME_API const char *fs_status_name(fs_status status) noexcept;

// Classify a native OS error code (Win32 error on Windows, errno on POSIX)
// into the portable fs_status used by the Python exception mapping table.
KIMIX_RUNTIME_API fs_status classify_os_error(uint32_t native_error) noexcept;

} // namespace fs
} // namespace runtime
} // namespace kimix
