/*
 * apply_ops.cpp — per-file copy/delete batch primitives (kimix::runtime::fs).
 */

#include <runtime/fs/apply_ops.h>
#include <runtime/fs/atomic_file.h>
#include <runtime/fs/keyed_lock.h>
#include <runtime/fs/path_key.h>
#include <runtime/fs/path_util.h>

#include <algorithm>
#include <cerrno>
#include <system_error>

#if defined(KIMIX_PLATFORM_WINDOWS)
#ifndef NOMINMAX
#define NOMINMAX 1
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN 1
#endif
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace src_runtime_fs_apply_ops {

using namespace kimix::runtime::fs;

#if defined(KIMIX_PLATFORM_WINDOWS)
constexpr uint32_t kDirErrorCode = 5u; // ERROR_ACCESS_DENIED on a directory target
#else
constexpr uint32_t kDirErrorCode = static_cast<uint32_t>(EISDIR);
#endif

bool prepare_path(kimix::string_view path_utf8, kimix::filesystem::path &out,
                  fs_result &err) {
    if (path_utf8.empty()) {
        err = make_error(fs_status::invalid_input, 0, "empty path");
        return false;
    }
    if (path_utf8.find('\0') != kimix::string_view::npos) {
        err = make_error(fs_status::invalid_input, 0, "invalid path");
        return false;
    }
    if (!path_from_utf8_or_narrow(path_utf8, out) || out.empty()) {
        err = make_error(fs_status::invalid_input, 0, "invalid path");
        return false;
    }
    return true;
}

struct batch_item {
    kimix::string key;
    size_t index = 0;
};

} // namespace src_runtime_fs_apply_ops
using namespace src_runtime_fs_apply_ops;

namespace kimix {
namespace runtime {
namespace fs {

fs_result copy_file_atomic_path(const kimix::filesystem::path &raw_src,
                                const kimix::filesystem::path &raw_dst,
                                bool create_dest_parent) noexcept {
    if (has_embedded_nul(raw_src) || has_embedded_nul(raw_dst)) {
        return make_error(fs_status::invalid_input, 0, "invalid path");
    }
    const kimix::filesystem::path norm_src = strip_trailing_separators(raw_src);
    const kimix::filesystem::path norm_dst = strip_trailing_separators(raw_dst);
    const kimix::filesystem::path &src = norm_src;
    const kimix::filesystem::path &dst = norm_dst;
    read_file_result read = read_file_bytes_path(src);
    if (!read.ok()) {
        return read.result;
    }
    if (create_dest_parent) {
        const kimix::filesystem::path parent = dst.parent_path();
        if (!parent.empty()) {
            std::error_code ec;
            kimix::filesystem::create_directories(parent, ec);
            if (ec) {
                const uint32_t err = static_cast<uint32_t>(ec.value());
                return make_error(classify_os_error(err), err,
                                  "cannot create destination directory");
            }
        }
    }
    return atomic_write_bytes_path(dst, read.data, true);
}

fs_result copy_file_atomic(kimix::string_view src_utf8, kimix::string_view dst_utf8,
                           bool create_dest_parent) noexcept {
    kimix::filesystem::path src;
    kimix::filesystem::path dst;
    fs_result err = make_ok();
    if (!prepare_path(src_utf8, src, err)) {
        return err;
    }
    if (!prepare_path(dst_utf8, dst, err)) {
        return err;
    }
    return copy_file_atomic_path(src, dst, create_dest_parent);
}

fs_result remove_file_if_exists_path(const kimix::filesystem::path &raw_path) noexcept {
    if (raw_path.empty()) {
        return make_error(fs_status::invalid_input, 0, "empty path");
    }
    if (has_embedded_nul(raw_path)) {
        return make_error(fs_status::invalid_input, 0, "invalid path");
    }
    const kimix::filesystem::path normalized = strip_trailing_separators(raw_path);
    const kimix::filesystem::path &path = normalized;
#if defined(KIMIX_PLATFORM_WINDOWS)
    const DWORD attrs = ::GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        const uint32_t err = static_cast<uint32_t>(::GetLastError());
        const fs_status st = classify_os_error(err);
        if (st == fs_status::not_found) {
            return make_ok();
        }
        return make_error(st, err, "status failed");
    }
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return make_error(fs_status::io_error, kDirErrorCode,
                          "path is a directory");
    }
    if (::DeleteFileW(path.c_str()) != 0) {
        return make_ok();
    }
    const uint32_t err = static_cast<uint32_t>(::GetLastError());
    const fs_status st = classify_os_error(err);
    if (st == fs_status::not_found) {
        return make_ok();
    }
    return make_error(st, err, "delete failed");
#else
    struct stat st;
    if (::stat(path.c_str(), &st) != 0) {
        const uint32_t err = static_cast<uint32_t>(errno);
        const fs_status cs = classify_os_error(err);
        if (cs == fs_status::not_found) {
            return make_ok();
        }
        return make_error(cs, err, "status failed");
    }
    if (S_ISDIR(st.st_mode)) {
        return make_error(fs_status::io_error, kDirErrorCode,
                          "path is a directory");
    }
    if (::unlink(path.c_str()) == 0) {
        return make_ok();
    }
    const uint32_t err = static_cast<uint32_t>(errno);
    const fs_status cs = classify_os_error(err);
    if (cs == fs_status::not_found) {
        return make_ok();
    }
    return make_error(cs, err, "delete failed");
#endif
}

fs_result remove_file_if_exists(kimix::string_view path_utf8) noexcept {
    kimix::filesystem::path path;
    fs_result err = make_ok();
    if (!prepare_path(path_utf8, path, err)) {
        return err;
    }
    return remove_file_if_exists_path(path);
}

fs_result apply_copy_delete_batch(kimix::span<const apply_op> ops) noexcept {
    kimix::vector<batch_item> items;
    items.reserve(ops.size());
    for (size_t i = 0; i < ops.size(); ++i) {
        const apply_op &op = ops[i];
        if (op.dst.empty()) {
            continue;
        }
        batch_item item;
        item.key = canonical_key(view_of(op.dst));
        item.index = i;
        items.push_back(static_cast<batch_item &&>(item));
    }
    std::sort(items.begin(), items.end(), [](const batch_item &a, const batch_item &b) {
        if (a.key != b.key) {
            return a.key < b.key;
        }
        return a.index < b.index;
    });

    fs_result first_error = make_ok();
    for (const batch_item &item : items) {
        const apply_op &op = ops[item.index];
        keyed_lock_guard guard(view_of(item.key));
        if (!guard.acquired()) {
            if (first_error.ok()) {
                first_error = make_error(fs_status::reentrant_error, 0,
                                         "keyed lock re-entrant");
            }
            continue;
        }
        fs_result r;
        if (op.kind == apply_op_kind::remove) {
            r = remove_file_if_exists(view_of(op.dst));
        } else {
            r = copy_file_atomic(view_of(op.src), view_of(op.dst), true);
        }
        if (!r.ok() && first_error.ok()) {
            first_error = r;
        }
    }
    return first_error;
}

} // namespace fs
} // namespace runtime
} // namespace kimix
