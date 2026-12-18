/*
 * path_key.cpp — canonical `file:` lock keys (kimi_cli/tools/concurrency.py
 * semantics) for kimix::runtime::fs.
 */

#include <runtime/fs/path_key.h>
#include <runtime/fs/path_util.h>

#include <algorithm>
#include <climits>
#include <system_error>

#if defined(KIMIX_PLATFORM_WINDOWS)
#ifndef NOMINMAX
#define NOMINMAX 1
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN 1
#endif
#include <windows.h>
#endif

namespace src_runtime_fs_path_key {

// os.path.realpath strips trailing separators except on a root path; the
// shared helper also normalizes write/read targets spelled with a trailing
// separator (e.g. "file.txt/" matching pathlib).
#if defined(KIMIX_PLATFORM_WINDOWS)
// Windows normcase: replace '/' with '\' and lowercase with the invariant
// locale (os.path.normcase + str.lower parity for the common cases).
kimix::string normcase_windows(const kimix::filesystem::path &path) {
    std::wstring wide = path.native();
    for (wchar_t &ch : wide) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    if (!wide.empty() && wide.size() <= static_cast<size_t>(INT_MAX)) {
        const int len = static_cast<int>(wide.size());
        const int needed = ::LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE,
                                           wide.data(), len, nullptr, 0, nullptr,
                                           nullptr, 0);
        if (needed > 0 && needed <= INT_MAX) {
            std::wstring lower(static_cast<size_t>(needed), L'\0');
            const int written = ::LCMapStringEx(LOCALE_NAME_INVARIANT,
                                                LCMAP_LOWERCASE, wide.data(), len,
                                                lower.data(), needed, nullptr,
                                                nullptr, 0);
            if (written > 0) {
                lower.resize(static_cast<size_t>(written));
                wide = std::move(lower);
            }
        }
    }
    return kimix::runtime::fs::path_to_utf8(kimix::filesystem::path(wide));
}

kimix::string normcase_raw_fallback(kimix::string_view raw) {
    kimix::string k(raw);
    for (char &c : k) {
        if (c == '/') {
            c = '\\';
        } else if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return k;
}
#endif

#if defined(KIMIX_PLATFORM_WINDOWS)
// Resolve the final (long, symlink-free) path of an existing path via
// GetFinalPathNameByHandleW and strip the \\?\ prefix, matching
// os.path.realpath's final-path name.
bool final_path_windows(const kimix::filesystem::path &path,
                        kimix::filesystem::path &out) {
    HANDLE h = ::CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS,
                             nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    std::wstring buf(MAX_PATH, L'\0');
    bool ok = false;
    for (int attempt = 0; attempt < 4; ++attempt) {
        const DWORD n = ::GetFinalPathNameByHandleW(
            h, buf.data(), static_cast<DWORD>(buf.size()),
            FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (n == 0) {
            break;
        }
        if (n < buf.size()) {
            buf.resize(static_cast<size_t>(n));
            ok = true;
            break;
        }
        buf.resize(static_cast<size_t>(n) + 1u);
    }
    (void)::CloseHandle(h);
    if (!ok) {
        return false;
    }
    std::wstring result = buf;
    if (result.size() >= 4 && result.compare(0, 4, L"\\\\?\\") == 0) {
        result.erase(0, 4);
        if (result.size() >= 4 && result.compare(0, 4, L"UNC\\") == 0) {
            result = L"\\\\" + result.substr(4);
        }
    }
    out = kimix::filesystem::path(result);
    return true;
}
#endif

// Python os.path.realpath(raw, strict=False) equivalent. Never throws.
kimix::filesystem::path resolve_canonical(const kimix::filesystem::path &raw) {
    if (kimix::runtime::fs::has_embedded_nul(raw)) {
        // OS path resolution would truncate at the NUL. Python's realpath keeps
        // the full spelling (Windows resolves the cwd prefix; POSIX realpath
        // raises ValueError and canonical_file_key falls back to the raw path).
#if defined(KIMIX_PLATFORM_WINDOWS)
        kimix::filesystem::path abs = raw;
        if (!raw.is_absolute()) {
            std::error_code ec;
            const kimix::filesystem::path cwd =
                kimix::filesystem::current_path(ec);
            if (!ec && !cwd.empty()) {
                abs = cwd / raw;
            }
        }
        return kimix::runtime::fs::strip_trailing_separators(abs.lexically_normal());
#else
        return raw;
#endif
    }
    std::error_code ec;
    kimix::filesystem::path abs;
    if (raw.empty()) {
        abs = kimix::filesystem::current_path(ec);
        if (ec || abs.empty()) {
            return raw;
        }
        ec.clear();
    } else if (raw.is_absolute()) {
        abs = raw;
    } else {
        abs = kimix::filesystem::absolute(raw, ec);
        if (ec || abs.empty()) {
            abs = raw;
        }
        ec.clear();
    }
    kimix::filesystem::path canonical = kimix::filesystem::weakly_canonical(abs, ec);
    if (ec || canonical.empty()) {
        canonical = abs.lexically_normal();
    }
#if defined(KIMIX_PLATFORM_WINDOWS)
    kimix::filesystem::path final;
    if (final_path_windows(canonical, final) && !final.empty()) {
        canonical = final;
    }
#endif
    return kimix::runtime::fs::strip_trailing_separators(canonical);
}

kimix::string canonical_key_from_path(const kimix::filesystem::path &raw) {
    kimix::filesystem::path canonical = resolve_canonical(raw);
#if defined(KIMIX_PLATFORM_WINDOWS)
    kimix::string key = normcase_windows(canonical);
#else
    kimix::string key = kimix::runtime::fs::path_to_utf8(canonical);
#endif
    kimix::string out;
    out.reserve(key.size() + 5);
    out = "file:";
    out += key;
    return out;
}

} // namespace src_runtime_fs_path_key
using namespace src_runtime_fs_path_key;

namespace kimix {
namespace runtime {
namespace fs {

kimix::string canonical_key(kimix::string_view path_utf8,
                            kimix::string_view base_utf8) noexcept {
    kimix::filesystem::path raw;
    if (!path_from_utf8_or_narrow(path_utf8, raw)) {
        // Undecodable path bytes: deterministic raw key (normcase(raw)).
#if defined(KIMIX_PLATFORM_WINDOWS)
        kimix::string out = "file:";
        out += normcase_raw_fallback(path_utf8);
        return out;
#else
        kimix::string out = "file:";
        out += kimix::string(path_utf8);
        return out;
#endif
    }
    if (!base_utf8.empty() && !raw.is_absolute()) {
        kimix::filesystem::path base;
        if (path_from_utf8_or_narrow(base_utf8, base) && !base.empty()) {
            if (!base.is_absolute()) {
                std::error_code ec;
                kimix::filesystem::path abs_base = kimix::filesystem::absolute(base, ec);
                if (!ec && !abs_base.empty()) {
                    base = abs_base.lexically_normal();
                }
            }
            raw = base / raw;
        }
    }
    return src_runtime_fs_path_key::canonical_key_from_path(raw);
}

kimix::string canonical_key_path(const kimix::filesystem::path &path) noexcept {
    return src_runtime_fs_path_key::canonical_key_from_path(path);
}

kimix::string canonical_key_from_path(const kimix::filesystem::path &path) noexcept {
    return canonical_key_path(path);
}

kimix::vector<kimix::string> file_lock_keys(
    kimix::span<const kimix::string_view> paths, kimix::string_view base_utf8) noexcept {
    kimix::vector<kimix::string> keys;
    keys.reserve(paths.size());
    for (const kimix::string_view p : paths) {
        keys.push_back(canonical_key(p, base_utf8));
    }
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    return keys;
}

kimix::vector<kimix::string> file_lock_keys(
    kimix::span<const kimix::string> paths, kimix::string_view base_utf8) noexcept {
    kimix::vector<kimix::string> keys;
    keys.reserve(paths.size());
    for (const kimix::string &p : paths) {
        keys.push_back(canonical_key(view_of(p), base_utf8));
    }
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    return keys;
}

} // namespace fs
} // namespace runtime
} // namespace kimix
