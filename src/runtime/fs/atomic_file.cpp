/*
 * atomic_file.cpp — lock-free atomic whole-file I/O kernels
 * (kimix::runtime::fs). See atomic_file.h for the algorithm contract.
 */

#include <runtime/fs/atomic_file.h>
#include <runtime/fs/atomic_file_internal.h>
#include <runtime/fs/path_util.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <thread>

#if defined(KIMIX_PLATFORM_WINDOWS)
#ifndef NOMINMAX
#define NOMINMAX 1
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN 1
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace src_runtime_fs_atomic_file {

using namespace kimix::runtime::fs;

constexpr uint32_t kReplaceAttempts = 5u;
constexpr uint32_t kReplaceBaseDelayMs = 20u;
constexpr uint32_t kTempNameAttempts = 100u;
constexpr size_t kReadChunk = 64u * 1024u;

uint32_t short_write_error_code() noexcept {
#if defined(KIMIX_PLATFORM_WINDOWS)
    return 29u; // ERROR_WRITE_FAULT
#else
    return static_cast<uint32_t>(EIO);
#endif
}

fs_result short_write_error() noexcept {
    return make_error(fs_status::io_error, short_write_error_code(), "short write");
}

uint32_t current_process_id() noexcept {
#if defined(KIMIX_PLATFORM_WINDOWS)
    return static_cast<uint32_t>(::GetCurrentProcessId());
#else
    return static_cast<uint32_t>(::getpid());
#endif
}

uint64_t next_temp_counter() noexcept {
    static std::atomic<uint64_t> counter{0};
    return counter.fetch_add(1u, std::memory_order_relaxed) + 1u;
}

// --- real OS replace ---------------------------------------------------------

bool real_rename(void * /*ctx*/, const kimix::filesystem::path &from,
                 const kimix::filesystem::path &to, uint32_t *native_error) noexcept {
#if defined(KIMIX_PLATFORM_WINDOWS)
    if (::MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING) != 0) {
        return true;
    }
    if (native_error != nullptr) {
        *native_error = static_cast<uint32_t>(::GetLastError());
    }
    return false;
#else
    if (::rename(from.c_str(), to.c_str()) == 0) {
        return true;
    }
    if (native_error != nullptr) {
        *native_error = static_cast<uint32_t>(errno);
    }
    return false;
#endif
}

void real_sleep_ms(void * /*ctx*/, uint32_t milliseconds) noexcept {
    std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
}

void remove_temp_best_effort(const kimix::filesystem::path &temp) noexcept {
#if defined(KIMIX_PLATFORM_WINDOWS)
    (void)::DeleteFileW(temp.c_str());
#else
    (void)::unlink(temp.c_str());
#endif
}

// --- temp file creation ------------------------------------------------------

struct temp_open_result {
    bool ok = false;
    uint32_t native_error = 0;
    fs_status status = fs_status::ok;
    kimix::filesystem::path temp_path;
#if defined(KIMIX_PLATFORM_WINDOWS)
    HANDLE handle = INVALID_HANDLE_VALUE;
#else
    int fd = -1;
#endif
};

void close_temp_handle(temp_open_result &t) noexcept {
#if defined(KIMIX_PLATFORM_WINDOWS)
    if (t.handle != INVALID_HANDLE_VALUE) {
        (void)::CloseHandle(t.handle);
        t.handle = INVALID_HANDLE_VALUE;
    }
#else
    if (t.fd >= 0) {
        (void)::close(t.fd);
        t.fd = -1;
    }
#endif
}

bool build_temp_path(const kimix::filesystem::path &parent,
                     const kimix::string &filename_utf8, unsigned attempt,
                     kimix::filesystem::path &out) {
    kimix::string name;
    name.reserve(filename_utf8.size() + 40u);
    name += '.';
    name += filename_utf8;
    name += '.';
    name += std::to_string(current_process_id());
    name += '.';
    name += std::to_string(next_temp_counter());
    if (attempt > 0) {
        name += '.';
        name += std::to_string(attempt);
    }
    name += ".tmp";
    kimix::filesystem::path name_path;
    if (!path_from_utf8_or_narrow(view_of(name), name_path)) {
        return false;
    }
    out = parent / name_path;
    return true;
}

temp_open_result create_temp_sibling(const kimix::filesystem::path &parent,
                                     const kimix::string &filename_utf8) noexcept {
    temp_open_result out;
    uint32_t last_error = 0;
    for (unsigned attempt = 0; attempt < kTempNameAttempts; ++attempt) {
        kimix::filesystem::path temp;
        if (!build_temp_path(parent, filename_utf8, attempt, temp)) {
            out.status = fs_status::invalid_input;
            out.native_error = 0;
            return out;
        }
#if defined(KIMIX_PLATFORM_WINDOWS)
        HANDLE h = ::CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr,
                                 CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            out.ok = true;
            out.temp_path = static_cast<kimix::filesystem::path &&>(temp);
            out.handle = h;
            return out;
        }
        last_error = static_cast<uint32_t>(::GetLastError());
        if (last_error == 80u || last_error == 183u) { // EXISTS / ALREADY_EXISTS
            continue;
        }
#else
        const int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
                              static_cast<mode_t>(0600));
        if (fd >= 0) {
            out.ok = true;
            out.temp_path = static_cast<kimix::filesystem::path &&>(temp);
            out.fd = fd;
            return out;
        }
        last_error = static_cast<uint32_t>(errno);
        if (last_error == static_cast<uint32_t>(EEXIST)) {
            continue;
        }
#endif
        out.status = classify_os_error(last_error);
        out.native_error = last_error;
        return out;
    }
    out.status = fs_status::already_exists;
    out.native_error = last_error;
    return out;
}

void preserve_target_mode(const kimix::filesystem::path &target,
                          const temp_open_result &t) noexcept {
#if defined(KIMIX_PLATFORM_WINDOWS)
    const DWORD target_attrs = ::GetFileAttributesW(target.c_str());
    if (target_attrs == INVALID_FILE_ATTRIBUTES) {
        return;
    }
    const DWORD temp_attrs = ::GetFileAttributesW(t.temp_path.c_str());
    if (temp_attrs == INVALID_FILE_ATTRIBUTES) {
        return;
    }
    DWORD next = temp_attrs;
    if ((target_attrs & FILE_ATTRIBUTE_READONLY) != 0) {
        next |= FILE_ATTRIBUTE_READONLY;
    } else {
        next &= ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY);
    }
    (void)::SetFileAttributesW(t.temp_path.c_str(), next);
#else
    struct stat st;
    if (::stat(target.c_str(), &st) != 0) {
        return;
    }
    (void)::fchmod(t.fd, static_cast<mode_t>(st.st_mode & 07777));
#endif
}

// Writes all bytes to the open temp handle. Returns ok on success.
fs_result write_temp_data(temp_open_result &t, kimix::span<const std::byte> data,
                          const detail::atomic_write_ops *ops) noexcept {
    if (ops != nullptr && ops->write != nullptr) {
        uint32_t err = 0;
        const int64_t written = ops->write(ops->ctx, data.data(), data.size(), &err);
        if (written < 0) {
            return make_error(err != 0 ? classify_os_error(err) : fs_status::io_error,
                              err, "write failed");
        }
        if (static_cast<size_t>(written) != data.size()) {
            return short_write_error();
        }
        return make_ok();
    }
    size_t offset = 0;
    while (offset < data.size()) {
#if defined(KIMIX_PLATFORM_WINDOWS)
        const size_t remaining = data.size() - offset;
        const DWORD chunk = static_cast<DWORD>(
            remaining > 0x40000000u ? 0x40000000u : remaining);
        DWORD written = 0;
        if (::WriteFile(t.handle, data.data() + offset, chunk, &written, nullptr) == 0) {
            const uint32_t err = static_cast<uint32_t>(::GetLastError());
            return make_error(classify_os_error(err), err, "write failed");
        }
        if (written == 0) {
            return short_write_error();
        }
        offset += static_cast<size_t>(written);
#else
        const ssize_t n = ::write(t.fd, data.data() + offset, data.size() - offset);
        if (n < 0) {
            const uint32_t err = static_cast<uint32_t>(errno);
            if (err == static_cast<uint32_t>(EINTR)) {
                continue;
            }
            return make_error(classify_os_error(err), err, "write failed");
        }
        if (n == 0) {
            return short_write_error();
        }
        offset += static_cast<size_t>(n);
#endif
    }
    return make_ok();
}

// Closes the temp file, returning ok on success (a close error is a failure).
fs_result close_temp_file(temp_open_result &t) noexcept {
#if defined(KIMIX_PLATFORM_WINDOWS)
    if (t.handle == INVALID_HANDLE_VALUE) {
        return make_ok();
    }
    const HANDLE h = t.handle;
    t.handle = INVALID_HANDLE_VALUE;
    if (::CloseHandle(h) == 0) {
        const uint32_t err = static_cast<uint32_t>(::GetLastError());
        return make_error(classify_os_error(err), err, "close failed");
    }
    return make_ok();
#else
    if (t.fd < 0) {
        return make_ok();
    }
    const int fd = t.fd;
    t.fd = -1;
    if (::close(fd) != 0) {
        const uint32_t err = static_cast<uint32_t>(errno);
        return make_error(classify_os_error(err), err, "close failed");
    }
    return make_ok();
#endif
}

bool prepare_target_path(kimix::string_view path_utf8,
                         kimix::filesystem::path &out, fs_result &err) {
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

read_file_result read_error(fs_status status, uint32_t native_error,
                            const char *message) {
    read_file_result out;
    out.result.status = status;
    out.result.native_error = native_error;
    if (status != fs_status::not_found && status != fs_status::is_directory) {
        out.result.message = message;
    }
    return out;
}

} // namespace src_runtime_fs_atomic_file
using namespace src_runtime_fs_atomic_file;

namespace kimix {
namespace runtime {
namespace fs {

namespace detail {

fs_result replace_with_retry(const kimix::filesystem::path &from,
                             const kimix::filesystem::path &to,
                             const atomic_replace_ops *ops, uint32_t attempts,
                             uint32_t base_delay_ms,
                             uint32_t *out_attempts_used) noexcept {
    if (attempts == 0u) {
        attempts = 1u;
    }
    const bool injected = ops != nullptr && ops->rename != nullptr;
    uint32_t delay = base_delay_ms;
    uint32_t last_error = 0;
    uint32_t used = 0;
    for (uint32_t attempt = 1u; attempt <= attempts; ++attempt) {
        uint32_t err = 0;
        const bool ok = injected ? ops->rename(ops->ctx, from, to, &err)
                                 : real_rename(nullptr, from, to, &err);
        used = attempt;
        if (ok) {
            if (out_attempts_used != nullptr) {
                *out_attempts_used = used;
            }
            return make_ok();
        }
        last_error = err;
        if (attempt == attempts || !is_sharing_violation(err)) {
            break;
        }
        if (ops != nullptr && ops->sleep_ms != nullptr) {
            ops->sleep_ms(ops->ctx, delay);
        } else {
            real_sleep_ms(nullptr, delay);
        }
        delay *= 2u;
    }
    if (out_attempts_used != nullptr) {
        *out_attempts_used = used;
    }
    return make_error(classify_os_error(last_error), last_error,
                      "replace failed");
}

fs_result atomic_write_bytes_with_ops(const kimix::filesystem::path &raw_target,
                                      kimix::span<const std::byte> data,
                                      bool preserve_mode,
                                      const atomic_write_ops *ops,
                                      uint32_t *out_attempts_used) noexcept {
    if (raw_target.empty()) {
        return make_error(fs_status::invalid_input, 0, "empty path");
    }
    if (has_embedded_nul(raw_target)) {
        return make_error(fs_status::invalid_input, 0, "invalid path");
    }
    // pathlib strips trailing separators before publishing, so "file.txt/"
    // writes the file and "dir/" targets the directory; normalize the same way.
    const kimix::filesystem::path normalized = strip_trailing_separators(raw_target);
    const kimix::filesystem::path &target = normalized;
    const kimix::filesystem::path parent =
        target.parent_path().empty() ? kimix::filesystem::path(".")
                                     : target.parent_path();
    const kimix::string filename_utf8 = path_to_utf8(target.filename());
    if (filename_utf8.empty()) {
        return make_error(fs_status::invalid_input, 0, "invalid path");
    }

    temp_open_result temp = create_temp_sibling(parent, filename_utf8);
    if (!temp.ok) {
        return make_error(temp.status, temp.native_error,
                          temp.native_error == 0 ? "cannot create temp file" : "");
    }

    if (preserve_mode) {
        preserve_target_mode(target, temp);
    }

    fs_result wr = write_temp_data(temp, data, ops);
    if (!wr.ok()) {
        close_temp_handle(temp);
        remove_temp_best_effort(temp.temp_path);
        return wr;
    }
    fs_result cl = close_temp_file(temp);
    if (!cl.ok()) {
        remove_temp_best_effort(temp.temp_path);
        return cl;
    }

    detail::atomic_replace_ops rops;
    const detail::atomic_replace_ops *rops_ptr = nullptr;
    if (ops != nullptr && (ops->rename != nullptr || ops->sleep_ms != nullptr)) {
        rops.rename = ops->rename;
        rops.sleep_ms = ops->sleep_ms;
        rops.ctx = ops->ctx;
        rops_ptr = &rops;
    }
    fs_result rr = replace_with_retry(temp.temp_path, target, rops_ptr,
                                      kReplaceAttempts, kReplaceBaseDelayMs,
                                      out_attempts_used);
    if (!rr.ok()) {
        remove_temp_best_effort(temp.temp_path);
        return rr;
    }
    return make_ok();
}

} // namespace detail

// --- public string overloads ------------------------------------------------

fs_result atomic_write_bytes(kimix::string_view path_utf8,
                             kimix::span<const std::byte> data,
                             bool preserve_mode) noexcept {
    kimix::filesystem::path target;
    fs_result err = make_ok();
    if (!prepare_target_path(path_utf8, target, err)) {
        return err;
    }
    return detail::atomic_write_bytes_with_ops(target, data, preserve_mode,
                                               nullptr, nullptr);
}

fs_result atomic_write_bytes(kimix::string_view path_utf8,
                             kimix::string_view data,
                             bool preserve_mode) noexcept {
    return atomic_write_bytes(
        path_utf8,
        kimix::span<const std::byte>(reinterpret_cast<const std::byte *>(data.data()),
                                     data.size()),
        preserve_mode);
}

fs_result atomic_write_bytes_path(const kimix::filesystem::path &path,
                                  kimix::span<const std::byte> data,
                                  bool preserve_mode) noexcept {
    if (path.empty()) {
        return make_error(fs_status::invalid_input, 0, "empty path");
    }
    return detail::atomic_write_bytes_with_ops(path, data, preserve_mode, nullptr,
                                               nullptr);
}

// --- read -------------------------------------------------------------------

read_file_result read_file_bytes_path(const kimix::filesystem::path &raw_path) noexcept {
    if (raw_path.empty()) {
        return read_error(fs_status::invalid_input, 0, "empty path");
    }
    if (has_embedded_nul(raw_path)) {
        return read_error(fs_status::invalid_input, 0, "invalid path");
    }
    const kimix::filesystem::path normalized = strip_trailing_separators(raw_path);
    const kimix::filesystem::path &path = normalized;
#if defined(KIMIX_PLATFORM_WINDOWS)
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) == 0) {
        const uint32_t err = static_cast<uint32_t>(::GetLastError());
        return read_error(classify_os_error(err), err, "status failed");
    }
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return read_error(fs_status::is_directory, 0, "is a directory");
    }
    HANDLE h = ::CreateFileW(path.c_str(), GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const uint32_t err = static_cast<uint32_t>(::GetLastError());
        return read_error(classify_os_error(err), err, "open failed");
    }
    read_file_result out;
    const uint64_t hint = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) |
                          static_cast<uint64_t>(fad.nFileSizeLow);
    if (hint > 0u && hint <= static_cast<uint64_t>(SIZE_MAX)) {
        out.data.reserve(static_cast<size_t>(hint));
    }
    for (;;) {
        const size_t old_size = out.data.size();
        out.data.resize(old_size + kReadChunk);
        DWORD got = 0;
        if (::ReadFile(h, out.data.data() + old_size, static_cast<DWORD>(kReadChunk),
                       &got, nullptr) == 0) {
            const uint32_t err = static_cast<uint32_t>(::GetLastError());
            (void)::CloseHandle(h);
            return read_error(classify_os_error(err), err, "read failed");
        }
        out.data.resize(old_size + static_cast<size_t>(got));
        if (got == 0u) {
            break;
        }
    }
    if (::CloseHandle(h) == 0) {
        const uint32_t err = static_cast<uint32_t>(::GetLastError());
        return read_error(classify_os_error(err), err, "close failed");
    }
    return out;
#else
    struct stat st;
    if (::stat(path.c_str(), &st) != 0) {
        const uint32_t err = static_cast<uint32_t>(errno);
        return read_error(classify_os_error(err), err, "status failed");
    }
    if (S_ISDIR(st.st_mode)) {
        return read_error(fs_status::is_directory, 0, "is a directory");
    }
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        const uint32_t err = static_cast<uint32_t>(errno);
        return read_error(classify_os_error(err), err, "open failed");
    }
    read_file_result out;
    if (st.st_size > 0) {
        out.data.reserve(static_cast<size_t>(st.st_size));
    }
    for (;;) {
        const size_t old_size = out.data.size();
        out.data.resize(old_size + kReadChunk);
        const ssize_t n = ::read(fd, out.data.data() + old_size, kReadChunk);
        if (n < 0) {
            const uint32_t err = static_cast<uint32_t>(errno);
            if (err == static_cast<uint32_t>(EINTR)) {
                out.data.resize(old_size);
                continue;
            }
            (void)::close(fd);
            return read_error(classify_os_error(err), err, "read failed");
        }
        out.data.resize(old_size + static_cast<size_t>(n));
        if (n == 0) {
            break;
        }
    }
    if (::close(fd) != 0) {
        const uint32_t err = static_cast<uint32_t>(errno);
        return read_error(classify_os_error(err), err, "close failed");
    }
    return out;
#endif
}

read_file_result read_file_bytes(kimix::string_view path_utf8) noexcept {
    kimix::filesystem::path path;
    fs_result err = make_ok();
    if (!prepare_target_path(path_utf8, path, err)) {
        read_file_result out;
        out.result = err;
        return out;
    }
    return read_file_bytes_path(path);
}

// --- append -----------------------------------------------------------------

fs_result atomic_append_bytes_path(const kimix::filesystem::path &raw_path,
                                   kimix::span<const std::byte> data) noexcept {
    if (raw_path.empty()) {
        return make_error(fs_status::invalid_input, 0, "empty path");
    }
    if (has_embedded_nul(raw_path)) {
        return make_error(fs_status::invalid_input, 0, "invalid path");
    }
    const kimix::filesystem::path normalized = strip_trailing_separators(raw_path);
    const kimix::filesystem::path &path = normalized;
    read_file_result existing = read_file_bytes_path(path);
    kimix::vector<std::byte> combined;
    if (existing.result.status == fs_status::not_found) {
        combined.assign(data.begin(), data.end());
    } else if (!existing.result.ok()) {
        return existing.result;
    } else {
        combined.reserve(existing.data.size() + data.size());
        combined.insert(combined.end(), existing.data.begin(), existing.data.end());
        combined.insert(combined.end(), data.begin(), data.end());
    }
    return detail::atomic_write_bytes_with_ops(path, combined, true, nullptr,
                                               nullptr);
}

fs_result atomic_append_bytes(kimix::string_view path_utf8,
                              kimix::span<const std::byte> data) noexcept {
    kimix::filesystem::path path;
    fs_result err = make_ok();
    if (!prepare_target_path(path_utf8, path, err)) {
        return err;
    }
    return atomic_append_bytes_path(path, data);
}

fs_result atomic_append_bytes(kimix::string_view path_utf8,
                              kimix::string_view data) noexcept {
    return atomic_append_bytes(
        path_utf8,
        kimix::span<const std::byte>(reinterpret_cast<const std::byte *>(data.data()),
                                     data.size()));
}

// --- file size --------------------------------------------------------------

file_size_result file_size_path(const kimix::filesystem::path &raw_path) noexcept {
    file_size_result out;
    if (raw_path.empty()) {
        out.result = make_error(fs_status::invalid_input, 0, "empty path");
        return out;
    }
    if (has_embedded_nul(raw_path)) {
        out.result = make_error(fs_status::invalid_input, 0, "invalid path");
        return out;
    }
    const kimix::filesystem::path normalized = strip_trailing_separators(raw_path);
    const kimix::filesystem::path &path = normalized;
#if defined(KIMIX_PLATFORM_WINDOWS)
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) == 0) {
        const uint32_t err = static_cast<uint32_t>(::GetLastError());
        out.result = make_error(classify_os_error(err), err, "status failed");
        return out;
    }
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        out.result = make_error(fs_status::is_directory, 0, "is a directory");
        return out;
    }
    out.size = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) |
               static_cast<uint64_t>(fad.nFileSizeLow);
    out.result = make_ok();
    return out;
#else
    struct stat st;
    if (::stat(path.c_str(), &st) != 0) {
        const uint32_t err = static_cast<uint32_t>(errno);
        out.result = make_error(classify_os_error(err), err, "status failed");
        return out;
    }
    if (S_ISDIR(st.st_mode)) {
        out.result = make_error(fs_status::is_directory, 0, "is a directory");
        return out;
    }
    out.size = st.st_size < 0 ? 0u : static_cast<uint64_t>(st.st_size);
    out.result = make_ok();
    return out;
#endif
}

file_size_result file_size(kimix::string_view path_utf8) noexcept {
    kimix::filesystem::path path;
    fs_result err = make_ok();
    if (!prepare_target_path(path_utf8, path, err)) {
        file_size_result out;
        out.result = err;
        return out;
    }
    return file_size_path(path);
}

} // namespace fs
} // namespace runtime
} // namespace kimix
