/*
 * path_util.cpp — path conversion and OS error classification helpers.
 */

#include <runtime/fs/path_util.h>

#include <cerrno>
#include <climits>

#if defined(KIMIX_PLATFORM_WINDOWS)
#ifndef NOMINMAX
#define NOMINMAX 1
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN 1
#endif
#include <windows.h>
#endif

namespace src_runtime_fs_path_util {

#if defined(KIMIX_PLATFORM_WINDOWS)
// WideCharToMultiByte(CP_UTF8) conversion that never throws; strict first
// (invalid UTF-16 fails) with a lossy retry so a lone surrogate in a name
// still produces a key/message instead of an empty string.
kimix::string wide_to_utf8(const std::wstring &wide) {
    if (wide.empty()) {
        return {};
    }
    if (wide.size() > static_cast<size_t>(INT_MAX)) {
        return {};
    }
    const int len = static_cast<int>(wide.size());
    for (const DWORD flags : {static_cast<DWORD>(WC_ERR_INVALID_CHARS),
                              static_cast<DWORD>(0)}) {
        const int needed = ::WideCharToMultiByte(CP_UTF8, flags, wide.data(), len,
                                                 nullptr, 0, nullptr, nullptr);
        if (needed <= 0) {
            continue;
        }
        kimix::string out(static_cast<size_t>(needed), '\0');
        if (::WideCharToMultiByte(CP_UTF8, flags, wide.data(), len, out.data(),
                                  needed, nullptr, nullptr) == needed) {
            return out;
        }
    }
    return {};
}
#endif

} // namespace src_runtime_fs_path_util
using namespace src_runtime_fs_path_util;

namespace kimix {
namespace runtime {
namespace fs {

bool path_from_utf8_or_narrow(kimix::string_view text,
                              kimix::filesystem::path &out) noexcept {
    out.clear();
    if (kimix::path_from_utf8(text, out)) {
        return true;
    }
    return kimix::path_from_narrow(text, out);
}

kimix::string path_to_utf8(const kimix::filesystem::path &path) noexcept {
#if defined(KIMIX_PLATFORM_WINDOWS)
    return wide_to_utf8(path.native());
#else
    return kimix::string(path.native());
#endif
}

bool has_embedded_nul(const kimix::filesystem::path &path) noexcept {
    const auto &native = path.native();
    return native.find(static_cast<kimix::filesystem::path::value_type>(0)) !=
           native.npos;
}

bool is_path_separator(kimix::filesystem::path::value_type ch) noexcept {
#if defined(KIMIX_PLATFORM_WINDOWS)
    return ch == L'/' || ch == L'\\';
#else
    return ch == '/';
#endif
}

kimix::filesystem::path
strip_trailing_separators(const kimix::filesystem::path &path) noexcept {
    const auto &native = path.native();
    if (native.empty()) {
        return path;
    }
    const size_t root_len = path.root_path().native().size();
    size_t end = native.size();
    while (end > root_len && is_path_separator(native[end - 1])) {
        --end;
    }
    if (end == native.size()) {
        return path;
    }
    return kimix::filesystem::path(native.substr(0, end));
}

bool is_sharing_violation(uint32_t native_error) noexcept {
#if defined(KIMIX_PLATFORM_WINDOWS)
    // Win32 error codes: ERROR_ACCESS_DENIED / ERROR_SHARING_VIOLATION /
    // ERROR_LOCK_VIOLATION. Do not reuse the POSIX errno values here: the
    // Windows native_error is a GetLastError() code, where e.g. 13 is
    // ERROR_INVALID_DATA, not EACCES.
    return native_error == 5u || native_error == 32u || native_error == 33u;
#else
    return native_error == static_cast<uint32_t>(EACCES) ||
           native_error == static_cast<uint32_t>(EPERM) ||
           native_error == static_cast<uint32_t>(EBUSY);
#endif
}

} // namespace fs
} // namespace runtime
} // namespace kimix
