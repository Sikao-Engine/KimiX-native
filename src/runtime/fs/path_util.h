/*
 * path_util.h — path conversion and OS error classification helpers for
 * kimix::runtime::fs.
 *
 * Path conversion never uses the throwing filesystem::path narrow
 * constructors: tool arguments are UTF-8, legacy callers pass ACP/narrow
 * bytes, and both conversions are done through the no-throw kimix helpers.
 * path_to_utf8() is the inverse used for keys and messages that round-trip to
 * Python: on Windows it converts the native wide string with
 * WideCharToMultiByte(CP_UTF8, ...), never kimix::to_string(path) (which goes
 * through the ANSI code page and loses non-ACP Unicode).
 *
 * is_sharing_violation() implements the Python reference classification
 * (kimi_cli.utils.io._is_sharing_violation): Win32 5/32/33 on Windows, and
 * errno EACCES/EPERM/EBUSY.
 */
#pragma once

#include <core/kimix_core.h>

namespace kimix {
namespace runtime {
namespace fs {

// UTF-8 first, then narrow/ACP fallback (same convention as existing tool
// code). Returns false and clears `out` when neither conversion succeeds.
KIMIX_RUNTIME_API bool path_from_utf8_or_narrow(kimix::string_view text,
                                                kimix::filesystem::path &out) noexcept;

// UTF-8 encoding of a filesystem path (wide-safe on Windows).
KIMIX_RUNTIME_API kimix::string path_to_utf8(const kimix::filesystem::path &path) noexcept;

// True when the path's native string contains an embedded NUL. Win32 file
// APIs take NUL-terminated strings, so an embedded NUL would silently truncate
// to a different path; kernels reject such paths as invalid_input.
KIMIX_RUNTIME_API bool has_embedded_nul(const kimix::filesystem::path &path) noexcept;

// Drop trailing path separators except on a root path (drive root / POSIX
// root), matching os.path.realpath and pathlib normalization of spellings
// such as "file.txt/" or "dir/" before an atomic replace.
KIMIX_RUNTIME_API kimix::filesystem::path
strip_trailing_separators(const kimix::filesystem::path &path) noexcept;

// True when the native error looks like a transient Windows sharing violation
// (Win32 5/32/33) or the POSIX errno set (EACCES/EPERM/EBUSY).
KIMIX_RUNTIME_API bool is_sharing_violation(uint32_t native_error) noexcept;

} // namespace fs
} // namespace runtime
} // namespace kimix
