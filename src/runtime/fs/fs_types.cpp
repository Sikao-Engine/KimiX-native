/*
 * fs_types.cpp — shared result/status helpers for kimix::runtime::fs.
 */

#include <runtime/fs/fs_types.h>

#include <cerrno>

namespace kimix {
namespace runtime {
namespace fs {

fs_result make_ok() noexcept {
    fs_result r;
    r.status = fs_status::ok;
    r.native_error = 0;
    return r;
}

fs_result make_error(fs_status status, uint32_t native_error,
                     kimix::string message) noexcept {
    fs_result r;
    r.status = status;
    r.native_error = native_error;
    r.message = static_cast<kimix::string &&>(message);
    return r;
}

const char *fs_status_name(fs_status status) noexcept {
    switch (status) {
        case fs_status::ok: return "ok";
        case fs_status::not_found: return "not_found";
        case fs_status::permission_denied: return "permission_denied";
        case fs_status::is_directory: return "is_directory";
        case fs_status::not_a_directory: return "not_a_directory";
        case fs_status::already_exists: return "already_exists";
        case fs_status::invalid_input: return "invalid_input";
        case fs_status::unsupported: return "unsupported";
        case fs_status::io_error: return "io_error";
        case fs_status::reentrant_error: return "reentrant_error";
    }
    return "unknown";
}

fs_status classify_os_error(uint32_t native_error) noexcept {
#if defined(KIMIX_PLATFORM_WINDOWS)
    switch (native_error) {
        case 2u:   // ERROR_FILE_NOT_FOUND
        case 3u:   // ERROR_PATH_NOT_FOUND
            return fs_status::not_found;
        case 5u:   // ERROR_ACCESS_DENIED
        case 32u:  // ERROR_SHARING_VIOLATION
        case 33u:  // ERROR_LOCK_VIOLATION
            return fs_status::permission_denied;
        case 80u:  // ERROR_FILE_EXISTS
        case 183u: // ERROR_ALREADY_EXISTS
            return fs_status::already_exists;
        case 267u: // ERROR_DIRECTORY
            return fs_status::not_a_directory;
        default:
            return fs_status::io_error;
    }
#else
    switch (native_error) {
        case ENOENT:
            return fs_status::not_found;
        case EACCES:
        case EPERM:
            return fs_status::permission_denied;
        case EISDIR:
            return fs_status::is_directory;
        case ENOTDIR:
            return fs_status::not_a_directory;
        case EEXIST:
            return fs_status::already_exists;
        default:
            return fs_status::io_error;
    }
#endif
}

} // namespace fs
} // namespace runtime
} // namespace kimix
