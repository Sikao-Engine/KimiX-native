/*
 * atomic_file_internal.h — deterministic test seam for the atomic-file
 * kernel (unit tests only; production callers use atomic_file.h).
 *
 * The replace retry loop and the whole atomic-write pipeline accept plain
 * function-pointer callbacks (+ void *ctx): no RTTI, no virtual dispatch.
 * Unit tests use them to simulate transient sharing violations, exhaustion,
 * non-transient errors and short writes without real Windows file locks.
 */
#pragma once

#include <core/kimix_core.h>
#include <runtime/fs/fs_types.h>

namespace kimix {
namespace runtime {
namespace fs {
namespace detail {

struct atomic_replace_ops {
    // Returns true on success; on failure sets *native_error.
    bool (*rename)(void *ctx, const kimix::filesystem::path &from,
                   const kimix::filesystem::path &to,
                   uint32_t *native_error) noexcept = nullptr;
    // Sleeps `milliseconds`; nullptr uses the real clock sleep.
    void (*sleep_ms)(void *ctx, uint32_t milliseconds) noexcept = nullptr;
    void *ctx = nullptr;
};

// os.replace-equivalent with the Python retry policy: `attempts` attempts,
// `base_delay_ms` doubling after each failed retry, only sharing violations
// retried. `ops == nullptr` (or ops->rename == nullptr) uses the real OS
// rename + real sleep.
KIMIX_RUNTIME_API fs_result replace_with_retry(
    const kimix::filesystem::path &from, const kimix::filesystem::path &to,
    const atomic_replace_ops *ops, uint32_t attempts, uint32_t base_delay_ms,
    uint32_t *out_attempts_used = nullptr) noexcept;

struct atomic_write_ops {
    bool (*rename)(void *ctx, const kimix::filesystem::path &from,
                   const kimix::filesystem::path &to,
                   uint32_t *native_error) noexcept = nullptr;
    void (*sleep_ms)(void *ctx, uint32_t milliseconds) noexcept = nullptr;
    // Optional write seam: when non-null it replaces the real file write.
    // Returns the number of bytes written (>= 0) or -1 with *native_error
    // set. A short count (>= 0 but != size) is reported as a short write.
    int64_t (*write)(void *ctx, const std::byte *data, size_t size,
                     uint32_t *native_error) noexcept = nullptr;
    void *ctx = nullptr;
};

// Full atomic-write pipeline with injectable replace/sleep/write callbacks.
// `ops == nullptr` runs the production path (real OS operations).
KIMIX_RUNTIME_API fs_result atomic_write_bytes_with_ops(
    const kimix::filesystem::path &target, kimix::span<const std::byte> data,
    bool preserve_mode, const atomic_write_ops *ops,
    uint32_t *out_attempts_used = nullptr) noexcept;

} // namespace detail
} // namespace fs
} // namespace runtime
} // namespace kimix
