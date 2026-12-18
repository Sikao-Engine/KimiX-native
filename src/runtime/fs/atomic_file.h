/*
 * atomic_file.h — lock-free atomic whole-file I/O kernels
 * (kimix::runtime::fs).
 *
 * Leaf kernels never lock internally; callers acquire keyed_lock_guard /
 * keyed_multi_lock_guard (native tools) or hold the Python keyed_lock (the
 * runtime_py.fs binding never locks).
 *
 * atomic_write_bytes:
 *   1. Resolve path (UTF-8 first, narrow fallback). Empty/invalid -> invalid_input.
 *   2. Create a unique temp sibling `.name.<pid>.<n>.tmp` in the target
 *      directory (create-new; bounded 100 retries on exists); missing parent
 *      is not created (callers create parents explicitly) -> not_found.
 *   3. preserve_mode and target exists: copy st_mode & 0o7777 onto the temp
 *      (POSIX chmod; Windows read-only attribute); errors suppressed.
 *   4. Write all bytes (short writes / EINTR handled), close; no fsync.
 *   5. Replace target (POSIX rename / Windows MoveFileExW with
 *      MOVEFILE_REPLACE_EXISTING) with the Python retry policy: 5 attempts,
 *      20 ms base delay doubling, retrying only sharing violations
 *      (Win32 5/32/33; errno EACCES/EPERM/EBUSY).
 *   6. On every failure path the temp file is removed; the target stays
 *      old-or-new and is never partially written.
 *
 * atomic_append_bytes: lock-free read-current-disk-bytes + concat + atomic
 * write with preserve_mode=true. A missing target is treated as empty; the
 * bytes appended are only the new payload (never duplicates old content).
 *
 * read_file_bytes / file_size: status-first (not_found / is_directory /
 * permission_denied / io_error) then wide-safe OS I/O.
 */
#pragma once

#include <core/kimix_core.h>
#include <runtime/fs/fs_types.h>

namespace kimix {
namespace runtime {
namespace fs {

struct read_file_result {
    fs_result result;
    kimix::vector<std::byte> data;

    [[nodiscard]] bool ok() const noexcept { return result.ok(); }
};

struct file_size_result {
    fs_result result;
    uint64_t size = 0;

    [[nodiscard]] bool ok() const noexcept { return result.ok(); }
};

// --- atomic write (UTF-8 path string) ---------------------------------------

KIMIX_RUNTIME_API fs_result atomic_write_bytes(kimix::string_view path_utf8,
                                               kimix::span<const std::byte> data,
                                               bool preserve_mode = true) noexcept;

KIMIX_RUNTIME_API fs_result atomic_write_bytes(kimix::string_view path_utf8,
                                               kimix::string_view data,
                                               bool preserve_mode = true) noexcept;

// --- filesystem::path variants (wide-safe on Windows) -----------------------
// Distinct names (not overloads): a same-named path overload would be
// ambiguous against the string_view form for every string argument, because
// filesystem::path has an implicit constructor from string-like sources.

KIMIX_RUNTIME_API fs_result atomic_write_bytes_path(const kimix::filesystem::path &path,
                                                    kimix::span<const std::byte> data,
                                                    bool preserve_mode = true) noexcept;

// --- append -----------------------------------------------------------------

KIMIX_RUNTIME_API fs_result atomic_append_bytes(kimix::string_view path_utf8,
                                                kimix::span<const std::byte> data) noexcept;

KIMIX_RUNTIME_API fs_result atomic_append_bytes(kimix::string_view path_utf8,
                                                kimix::string_view data) noexcept;

KIMIX_RUNTIME_API fs_result atomic_append_bytes_path(const kimix::filesystem::path &path,
                                                     kimix::span<const std::byte> data) noexcept;

// --- read -------------------------------------------------------------------

KIMIX_RUNTIME_API read_file_result read_file_bytes(kimix::string_view path_utf8) noexcept;
KIMIX_RUNTIME_API read_file_result read_file_bytes_path(const kimix::filesystem::path &path) noexcept;

// --- size -------------------------------------------------------------------

KIMIX_RUNTIME_API file_size_result file_size(kimix::string_view path_utf8) noexcept;
KIMIX_RUNTIME_API file_size_result file_size_path(const kimix::filesystem::path &path) noexcept;

} // namespace fs
} // namespace runtime
} // namespace kimix
