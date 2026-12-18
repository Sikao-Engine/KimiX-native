#include <core/binary_file_stream.h>
#include <core/platform.h>

#include <algorithm>
#include <cstdio>

namespace kimix {

namespace src_core_binary_file_stream {

#if defined(KIMIX_PLATFORM_WINDOWS) || defined(_WIN32) || defined(_WIN64)
#define KIMIX_BFS_FSEEK _fseeki64
#else
#define KIMIX_BFS_FSEEK fseeko
#endif

[[nodiscard]] bool seek_file(::FILE *file, uint64_t offset) noexcept {
    return KIMIX_BFS_FSEEK(file, static_cast<int64_t>(offset), SEEK_SET) == 0;
}

#undef KIMIX_BFS_FSEEK

} // namespace src_core_binary_file_stream
using namespace src_core_binary_file_stream;

BinaryFileStream::BinaryFileStream(::FILE *file) noexcept
    : _file{file} {
    if (_file != nullptr) {
        _length = detail::get_c_file_length(_file);
        _pos = 0u;
    }
}

BinaryFileStream::BinaryFileStream(::FILE *file, size_t length) noexcept
    : _file{file},
      _length{length} {
    if (_file != nullptr) {
        static_cast<void>(seek_file(_file, 0u));
    }
}

BinaryFileStream::BinaryFileStream(const string &path) noexcept
    : BinaryFileStream{path, platform::ConcurrentFileReadHint::Default} {}

BinaryFileStream::BinaryFileStream(const string &path,
                                   platform::ConcurrentFileReadHint hint) noexcept {
    uint64_t size_bytes = 0u;
    _reader = platform::concurrent_file_reader_open_narrow(
        string_view{path.data(), path.size()}, hint, 0u, &size_bytes);
    if (_reader != nullptr) {
        _length = static_cast<size_t>(size_bytes);
        _pos = 0u;
        return;
    }
    _file = std::fopen(path.c_str(), "rb");
    if (_file != nullptr) {
        _length = detail::get_c_file_length(_file);
        _pos = 0u;
    }
}

BinaryFileStream::~BinaryFileStream() noexcept { close(); }

BinaryFileStream::BinaryFileStream(BinaryFileStream &&another) noexcept
    : _file{another._file},
      _reader{another._reader},
      _length{another._length},
      _pos{another._pos} {
    another._file = nullptr;
    another._reader = nullptr;
    another._length = 0u;
    another._pos = 0u;
}

BinaryFileStream &BinaryFileStream::operator=(BinaryFileStream &&rhs) noexcept {
    if (&rhs != this) [[likely]] {
        close();
        _file = rhs._file;
        _reader = rhs._reader;
        _length = rhs._length;
        _pos = rhs._pos;
        rhs._file = nullptr;
        rhs._reader = nullptr;
        rhs._length = 0u;
        rhs._pos = 0u;
    }
    return *this;
}

size_t BinaryFileStream::read(std::span<byte> buffer) noexcept {
    return read(buffer.data(), buffer.size());
}

size_t BinaryFileStream::read(void *buffer, size_t size) noexcept {
    if (!is_open() || buffer == nullptr || size == 0u || _pos >= _length) {
        return 0u;
    }
    const auto to_read = std::min(size, _length - _pos);
    if (_reader != nullptr) {
        uint32_t native_error = 0u;
        if (!platform::concurrent_file_reader_read(
                _reader, static_cast<uint64_t>(_pos), buffer, to_read, &native_error)) {
            return 0u;
        }
        _pos += to_read;
        return to_read;
    }
    const auto got = std::fread(buffer, 1, to_read, _file);
    _pos += got;
    return got;
}

void BinaryFileStream::read_at(size_t offset, std::span<byte> dst) noexcept {
    read_at(offset, dst.data(), dst.size());
}

void BinaryFileStream::read_at(size_t offset, void *dst, size_t size) noexcept {
    if (!is_open() || dst == nullptr || size == 0u || offset >= _length) {
        return;
    }
    const auto to_read = std::min(size, _length - offset);
    if (_reader != nullptr) {
        uint32_t native_error = 0u;
        static_cast<void>(platform::concurrent_file_reader_read(
            _reader, static_cast<uint64_t>(offset), dst, to_read, &native_error));
        return;
    }
    // FILE*-backed fallback: this seeks the shared C stream and restores the
    // sequential cursor, so it is NOT safe for concurrent use on one stream.
    const auto saved_pos = _pos;
    if (seek_file(_file, static_cast<uint64_t>(offset))) {
        static_cast<void>(std::fread(dst, 1, to_read, _file));
    }
    static_cast<void>(seek_file(_file, static_cast<uint64_t>(saved_pos)));
}

vector<byte> BinaryFileStream::read_all() {
    if (!is_open() || _length == 0u) {
        return {};
    }
    vector<byte> data(_length);
    size_t got = 0u;
    if (_reader != nullptr) {
        uint32_t native_error = 0u;
        if (!platform::concurrent_file_reader_read(
                _reader, 0u, data.data(), _length, &native_error)) {
            return {};
        }
        got = _length;
    } else {
        if (!seek_file(_file, 0u)) {
            return {};
        }
        got = std::fread(data.data(), 1, _length, _file);
    }
    data.resize(got);
    _pos = got;
    return data;
}

void BinaryFileStream::set_pos(size_t pos) noexcept {
    if (pos > _length) {
        pos = _length;
    }
    if (_reader != nullptr) {
        _pos = pos;
        return;
    }
    if (_file == nullptr) {
        return;
    }
    if (seek_file(_file, static_cast<uint64_t>(pos))) {
        _pos = pos;
    }
}

void BinaryFileStream::close() noexcept {
    if (_reader != nullptr) [[likely]] {
        platform::concurrent_file_reader_destroy(_reader);
        _reader = nullptr;
    }
    if (_file != nullptr) {
        std::fclose(_file);
        _file = nullptr;
    }
    _length = 0u;
    _pos = 0u;
}

} // namespace kimix
