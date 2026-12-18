/*
 * binary_file_stream.h — kimix::BinaryFileStream for reading binary files.
 *
 * kimix::BinaryFileStream:
 *   Opens a file by path (const kimix::string&) or from an existing FILE*.
 *   Default-constructed streams are not open.
 *
 *   Methods:
 *     length()       — total file size in bytes
 *     position()     — current read position (0 at start); legacy long form
 *     pos()          — current read position as size_t
 *     read(span)     — read into a std::span<byte>, returns bytes read
 *     read(ptr, sz)  — read into a raw buffer, returns bytes read
 *     read_at(off, …)— positional read without moving pos(),
 *                      thread-safe on a platform-reader-backed (path-opened) stream
 *     read_all()     — read entire file into kimix::vector<byte>
 *     set_pos(pos)   — seek to a position
 *     close()        — close the file, resetting length to 0
 *     is_open()      — true if a file is open (alias: valid())
 *
 *   Move semantics: moving transfers ownership; the moved-from stream
 *   becomes closed.
 *
 *   Opening a non-existent file leaves the stream in a closed state
 *   (is_open() == false).
 *
 *   Path-opened streams use the platform positional reader
 *   (platform::ConcurrentFileReader) when available: it opens the file once,
 *   gets its length with one metadata call, applies the requested OS access
 *   hint, and serves seek-free positional reads. If the platform open fails,
 *   construction falls back to the in-core C `FILE*` path. In both cases the
 *   handle is created and consumed inside kimix-core, so a stream handed to
 *   another module never carries a foreign descriptor.
 *
 *   `read()` and `set_pos()` update a shared sequential cursor and are NOT safe
 *   for concurrent use on one object. `read_at()` is lock-free and thread-safe
 *   when the stream is backed by the platform reader (normal path construction).
 *   A FILE*-backed stream (explicit FILE* construction or platform-open fallback)
 *   is not synchronized for concurrent use; give each thread its own stream in
 *   that case.
 *
 *   When wrapping an existing FILE* (BinaryFileStream(FILE*)), the handle
 *   must have been opened by the same module/CRT that will read and close it;
 *   prefer the path constructor.
 *
 * Example:
 *   kimix::BinaryFileStream bfs("data.bin");
 *   if (!bfs) { /* handle error *\/ }
 *   auto data = bfs.read_all();
 *   bfs.close();
 */
#pragma once

#include "dll_export.h"
#include "platform.h"
#include "stl/string.h"
#include "stl/vector.h"
#include "basic_traits.h"

#include <cstddef>
#include <cstdio>
#include <span>

namespace kimix {

namespace detail {

#if defined(KIMIX_PLATFORM_WINDOWS) || defined(_WIN32) || defined(_WIN64)
#define KIMIX_FSEEK _fseeki64
#define KIMIX_FTELL _ftelli64
#else
#define KIMIX_FSEEK fseeko
#define KIMIX_FTELL ftello
#endif

/// Byte length of an open C file stream, or 0 on failure.
///
/// Inlined on purpose instead of exported from kimix-core: a `FILE*` - plus the
/// file descriptor behind it - only means something inside the CRT instance that
/// created it, so a module that opens a stream and another module asking for its
/// length must not swap descriptors. Inline keeps the operations in the caller's
/// own runtime, i.e. in the module that opened the file.
[[nodiscard]] inline size_t get_c_file_length(::FILE *file) noexcept {
    if (file == nullptr) { return 0u; }
    if (KIMIX_FSEEK(file, 0, SEEK_END) != 0) { return 0u; }
    const auto length = KIMIX_FTELL(file);
    static_cast<void>(KIMIX_FSEEK(file, 0, SEEK_SET));
    return length < 0 ? 0u : static_cast<size_t>(length);
}

#undef KIMIX_FSEEK
#undef KIMIX_FTELL

} // namespace detail

/// Read-only binary stream.
///
/// Path-opened streams use the platform positional reader
/// (`platform::ConcurrentFileReader`) when available; otherwise, and when
/// constructed from an explicit `FILE*`, they fall back to the C stdio stream.
/// See the file header for the threading contract of `read_at()`.
class KIMIX_CORE_API BinaryFileStream {
private:
    ::FILE *_file{nullptr};
    platform::ConcurrentFileReader *_reader{nullptr};
    size_t _length{0u};
    size_t _pos{0u};

public:
    BinaryFileStream() noexcept = default;
    /// Wraps an already-open stream; probes its length with 64-bit seek/tell and
    /// rewinds it to offset 0.
    explicit BinaryFileStream(::FILE *file) noexcept;
    /// Wraps an already-open stream with a known byte length. The FILE* and the
    /// length must come from the SAME module/CRT that will read and close it.
    explicit BinaryFileStream(::FILE *file, size_t length) noexcept;
    explicit BinaryFileStream(const string &path) noexcept;
    /// Path constructor with an explicit OS access-pattern hint
    /// (Default / Sequential / Random). `path` keeps the native-narrow encoding
    /// of `std::fopen` (ANSI code page on Windows, raw bytes on POSIX).
    explicit BinaryFileStream(const string &path,
                              platform::ConcurrentFileReadHint hint) noexcept;
    ~BinaryFileStream() noexcept;
    BinaryFileStream(BinaryFileStream &&another) noexcept;
    BinaryFileStream &operator=(BinaryFileStream &&rhs) noexcept;
    BinaryFileStream(const BinaryFileStream &) noexcept = delete;
    BinaryFileStream &operator=(const BinaryFileStream &) noexcept = delete;

    [[nodiscard]] bool is_open() const noexcept { return _reader != nullptr || _file != nullptr; }
    [[nodiscard]] bool valid() const noexcept { return is_open(); }
    [[nodiscard]] explicit operator bool() const noexcept { return is_open(); }
    [[nodiscard]] size_t length() const noexcept { return _length; }
    [[nodiscard]] size_t pos() const noexcept { return _pos; }
    /// Legacy 32-bit `long` position accessor; prefer pos().
    [[nodiscard]] long position() const noexcept { return static_cast<long>(_pos); }
    size_t read(std::span<byte> buffer) noexcept;
    size_t read(std::span<std::byte> buffer) noexcept {
        return read(buffer.data(), buffer.size());
    }
    size_t read(void *buffer, size_t size) noexcept;
    /// Reads up to `dst.size()` bytes at `offset` without changing `pos()`.
    /// Safe for concurrent calls on a platform-backed path-opened stream; on a
    /// FILE*-backed stream this falls back to seek+fread and is NOT synchronized
    /// (single-thread use only). No-op when invalid, `offset >= length()`, or
    /// `dst` is empty.
    void read_at(size_t offset, std::span<byte> dst) noexcept;
    void read_at(size_t offset, std::span<std::byte> dst) noexcept {
        read_at(offset, dst.data(), dst.size());
    }
    void read_at(size_t offset, void *dst, size_t size) noexcept;
    vector<byte> read_all();
    void set_pos(size_t pos) noexcept;
    void close() noexcept;
};

} // namespace kimix
