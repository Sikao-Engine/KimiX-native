/*
 * apply_ops.h — sorted per-file copy/delete batch primitives for native
 * workspace apply (kimix::runtime::fs).
 *
 * copy_file_atomic: read source bytes with read_file_bytes; optionally create
 * the destination parent directory (create_directories, matching Python
 * _copy_file_atomic's dst.parent.mkdir(parents=True, exist_ok=True)); publish
 * with atomic_write_bytes(dst, bytes, preserve_mode=true). No lock inside
 * (caller owns the lock or uses apply_copy_delete_batch).
 *
 * remove_file_if_exists: not_found -> ok; directory/non-empty errors -> io_error
 * (caller decides whether to ignore).
 *
 * apply_copy_delete_batch: builds (canonical dst key, kind, index) work items,
 * sorts deterministically by (key, index), and for each item acquires a single
 * keyed_lock_guard around the copy/delete so concurrent writers to the same
 * destination serialize. Errors are best-effort and do not abort the remaining
 * items (matching the existing workflow_tool apply behavior).
 */
#pragma once

#include <core/kimix_core.h>
#include <runtime/fs/fs_types.h>

namespace kimix {
namespace runtime {
namespace fs {

enum class apply_op_kind : uint8_t {
    copy = 0,
    remove = 1,
};

struct apply_op {
    kimix::string src; // copy source (unused for remove)
    kimix::string dst; // destination target
    apply_op_kind kind = apply_op_kind::copy;
};

KIMIX_RUNTIME_API fs_result copy_file_atomic(kimix::string_view src_utf8,
                                             kimix::string_view dst_utf8,
                                             bool create_dest_parent = true) noexcept;

KIMIX_RUNTIME_API fs_result copy_file_atomic_path(const kimix::filesystem::path &src,
                                                  const kimix::filesystem::path &dst,
                                                  bool create_dest_parent = true) noexcept;

KIMIX_RUNTIME_API fs_result remove_file_if_exists(kimix::string_view path_utf8) noexcept;
KIMIX_RUNTIME_API fs_result remove_file_if_exists_path(const kimix::filesystem::path &path) noexcept;

KIMIX_RUNTIME_API fs_result apply_copy_delete_batch(kimix::span<const apply_op> ops) noexcept;

} // namespace fs
} // namespace runtime
} // namespace kimix
