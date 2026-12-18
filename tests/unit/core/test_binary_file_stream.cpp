// Test for binary_file_stream.h (kimix::BinaryFileStream).
// This test covers:
// - Construct from path (with and without an access-pattern hint)
// - Construct from FILE* (fallback path)
// - length(), position(), pos()
// - read() reads correct data
// - read_at(): positional reads, bounds/EOF clamping, cursor invariance
// - set_pos() seeks correctly
// - close()
// - move constructor/assignment and self-move
// - Concurrent read_at() from multiple threads on one path-opened stream
// - Empty-file and missing-file behavior

#include "ut/ut.hpp"
#include <core/kimix_core.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32) || defined(_WIN64)
#include <process.h>
#else
#include <unistd.h>
#endif

using namespace boost::ut;
using namespace boost::ut::literals;

namespace test_binary_file_stream_detail {

inline uint8_t pattern_byte(uint64_t seed, uint64_t offset) noexcept {
    uint64_t x = offset + seed * 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return static_cast<uint8_t>((x ^ (x >> 31)) >> 24);
}

inline bool verify_pattern(uint64_t seed, uint64_t offset,
                           const kimix::byte *data, size_t size) noexcept {
    for (size_t i = 0u; i < size; ++i) {
        if (static_cast<uint8_t>(data[i]) != pattern_byte(seed, offset + i)) {
            return false;
        }
    }
    return true;
}

struct TempFile {
    std::string path;

    explicit TempFile(const char *name) {
        static std::atomic<uint64_t> sequence{0u};
#if defined(_WIN32) || defined(_WIN64)
        const auto pid = static_cast<uint64_t>(::_getpid());
#else
        const auto pid = static_cast<uint64_t>(::getpid());
#endif
        path = std::string{"test_binary_stream_"} + name + "_" + std::to_string(pid) + "_" +
               std::to_string(sequence.fetch_add(1u, std::memory_order_relaxed)) + ".bin";
        std::remove(path.c_str());
    }

    ~TempFile() noexcept { std::remove(path.c_str()); }

    TempFile(const TempFile &) = delete;
    TempFile &operator=(const TempFile &) = delete;
};

inline bool write_pattern_file(const std::string &path, size_t size, uint64_t seed) noexcept {
    FILE *file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) { return false; }
    std::vector<uint8_t> buffer(64u * 1024u);
    size_t written = 0u;
    bool ok = true;
    while (written < size) {
        const auto chunk = std::min(buffer.size(), size - written);
        for (size_t i = 0u; i < chunk; ++i) {
            buffer[i] = pattern_byte(seed, static_cast<uint64_t>(written + i));
        }
        if (std::fwrite(buffer.data(), 1u, chunk, file) != chunk) {
            ok = false;
            break;
        }
        written += chunk;
    }
    if (std::fclose(file) != 0) { ok = false; }
    if (!ok) { std::remove(path.c_str()); }
    return ok;
}

} // namespace test_binary_file_stream_detail

using namespace test_binary_file_stream_detail;

// Helper: create a temporary file with known content
static kimix::string create_temp_file() {
    kimix::string path = "test_binary_stream_temp.bin";
    FILE* f = fopen(path.c_str(), "wb");
    if (f) {
        const char data[] = "Hello World! Binary file stream test.";
        fwrite(data, 1, sizeof(data), f);
        fclose(f);
    }
    return path;
}

static void remove_temp_file(const kimix::string& path) {
    std::remove(path.c_str());
}

int main(int argc, char *argv[]) {
    boost::ut::detail::cfg::parse_arg_with_fallback(
        argc, const_cast<const char **>(argv));

    "bfs_construct_from_path"_test = [] {
        auto path = create_temp_file();
        kimix::BinaryFileStream bfs(path);
        expect(bfs.is_open()) << "should be open after construction from path";
        bfs.close();
        remove_temp_file(path);
    };

    "bfs_length"_test = [] {
        auto path = create_temp_file();
        kimix::BinaryFileStream bfs(path);
        expect(bfs.length() > 0_u) << "file should have non-zero length";
        expect(eq(bfs.length(), sizeof("Hello World! Binary file stream test.")));
        bfs.close();
        remove_temp_file(path);
    };

    "bfs_position"_test = [] {
        auto path = create_temp_file();
        kimix::BinaryFileStream bfs(path);
        expect(eq(bfs.position(), 0_l)) << "initial position should be 0";
        bfs.close();
        remove_temp_file(path);
    };

    "bfs_read_correct_data"_test = [] {
        auto path = create_temp_file();
        kimix::BinaryFileStream bfs(path);

        char buffer[64] = {};
        size_t read = bfs.read(buffer, sizeof(buffer));
        expect(read > 0_u) << "should read some bytes";
        expect(std::strcmp(buffer, "Hello World! Binary file stream test.") == 0)
            << "read data should match written data";
        bfs.close();
        remove_temp_file(path);
    };

    "bfs_read_partial"_test = [] {
        auto path = create_temp_file();
        kimix::BinaryFileStream bfs(path);

        char buffer[6] = {};
        size_t read = bfs.read(buffer, 5);
        expect(eq(read, 5_u));
        expect(std::strcmp(buffer, "Hello") == 0);

        bfs.close();
        remove_temp_file(path);
    };

    "bfs_set_pos_seek"_test = [] {
        auto path = create_temp_file();
        kimix::BinaryFileStream bfs(path);

        bfs.set_pos(6);
        expect(eq(bfs.position(), 6_l)) << "position should be 6 after set_pos(6)";

        char buffer[7] = {};
        bfs.read(buffer, 6);
        expect(std::strcmp(buffer, "World!") == 0) << "should read from position 6";

        bfs.close();
        remove_temp_file(path);
    };

    "bfs_read_all"_test = [] {
        auto path = create_temp_file();
        kimix::BinaryFileStream bfs(path);

        auto data = bfs.read_all();
        expect(eq(data.size(), sizeof("Hello World! Binary file stream test.")));
        expect(std::memcmp(data.data(), "Hello World! Binary file stream test.", data.size()) == 0);

        bfs.close();
        remove_temp_file(path);
    };

    "bfs_close"_test = [] {
        auto path = create_temp_file();
        kimix::BinaryFileStream bfs(path);
        expect(bfs.is_open());

        bfs.close();
        expect(!bfs.is_open()) << "should not be open after close";
        expect(eq(bfs.length(), 0_u)) << "length should be 0 after close";
        remove_temp_file(path);
    };

    "bfs_default_construction"_test = [] {
        kimix::BinaryFileStream bfs;
        expect(!bfs.is_open());
        expect(eq(bfs.length(), 0_u));
    };

    "bfs_move_constructor"_test = [] {
        auto path = create_temp_file();
        kimix::BinaryFileStream bfs1(path);
        size_t len = bfs1.length();

        kimix::BinaryFileStream bfs2(std::move(bfs1));
        expect(bfs2.is_open());
        expect(eq(bfs2.length(), len));
        expect(!bfs1.is_open()) << "moved-from stream should not be open";

        bfs2.close();
        remove_temp_file(path);
    };

    "bfs_non_existent_file"_test = [] {
        kimix::BinaryFileStream bfs("__nonexistent_file_test__.bin");
        expect(!bfs.is_open()) << "non-existent file should not open";
    };

    "bfs_positional_read_at_and_cursor_invariance"_test = [] {
        constexpr size_t kFileBytes = 512u * 1024u + 37u;
        constexpr uint64_t kSeed = 7u;
        TempFile temp{"config"};
        expect(write_pattern_file(temp.path, kFileBytes, kSeed))
            << "failed to create deterministic pattern file";

        kimix::BinaryFileStream stream{kimix::string{temp.path.c_str()}};
        expect(stream.is_open());
        expect(stream.valid());
        expect(stream.length() == kFileBytes);
        expect(stream.pos() == 0u);
        expect(stream.position() == 0);

        std::vector<kimix::byte> buffer(65536u);
        stream.set_pos(1234u);
        const auto saved_pos = stream.pos();
        stream.read_at(0u, std::span<kimix::byte>{buffer.data(), 4096u});
        expect(stream.pos() == saved_pos);
        expect(verify_pattern(kSeed, 0u, buffer.data(), 4096u));
        stream.read_at(12345u, std::span<kimix::byte>{buffer.data(), 7777u});
        expect(verify_pattern(kSeed, 12345u, buffer.data(), 7777u));
        expect(stream.pos() == saved_pos);

        // EOF clamps to remaining bytes and leaves the tail untouched.
        const size_t tail_bytes = 10u;
        const auto tail_offset = kFileBytes - tail_bytes;
        std::fill(buffer.begin(), buffer.begin() + 64, static_cast<kimix::byte>(0xCD));
        stream.read_at(tail_offset, std::span<kimix::byte>{buffer.data(), 64u});
        expect(verify_pattern(kSeed, tail_offset, buffer.data(), tail_bytes));
        bool tail_untouched = true;
        for (size_t i = tail_bytes; i < 64u; ++i) {
            if (static_cast<uint8_t>(buffer[i]) != 0xCDu) { tail_untouched = false; }
        }
        expect(tail_untouched);

        // At/past EOF and zero-length reads are no-ops.
        std::fill(buffer.begin(), buffer.begin() + 16, static_cast<kimix::byte>(0x5A));
        stream.read_at(kFileBytes, std::span<kimix::byte>{buffer.data(), 16u});
        stream.read_at(kFileBytes + 100u, std::span<kimix::byte>{buffer.data(), 16u});
        stream.read_at(0u, std::span<kimix::byte>{});
        expect(static_cast<uint8_t>(buffer[0]) == 0x5Au);

        // Sequential read after read_at still follows pos().
        stream.set_pos(1000u);
        stream.read_at(0u, std::span<kimix::byte>{buffer.data(), 128u});
        expect(stream.pos() == 1000u);
        stream.read(std::span<kimix::byte>{buffer.data(), 256u});
        expect(stream.pos() == 1256u);
        expect(verify_pattern(kSeed, 1000u, buffer.data(), 256u));

        // Reading at EOF is a no-op and does not move pos().
        stream.set_pos(kFileBytes);
        expect(stream.read(buffer.data(), 16u) == 0u);
        expect(stream.pos() == kFileBytes);

        stream.close();
        expect(!stream.is_open());
        expect(stream.length() == 0u && stream.pos() == 0u);
    };

    "bfs_move_transfers_reader"_test = [] {
        constexpr size_t kFileBytes = 256u * 1024u + 11u;
        constexpr uint64_t kSeed = 9u;
        TempFile temp{"move"};
        expect(write_pattern_file(temp.path, kFileBytes, kSeed));

        kimix::BinaryFileStream stream{kimix::string{temp.path.c_str()}};
        stream.set_pos(4096u);
        std::vector<kimix::byte> buffer(128u);
        kimix::BinaryFileStream moved{std::move(stream)};
        expect(!stream.is_open());
        expect(stream.length() == 0u && stream.pos() == 0u);
        expect(moved.is_open() && moved.length() == kFileBytes && moved.pos() == 4096u);
        moved.read(std::span<kimix::byte>{buffer.data(), 128u});
        expect(moved.pos() == 4224u);
        expect(verify_pattern(kSeed, 4096u, buffer.data(), 128u));
        moved.read_at(8192u, std::span<kimix::byte>{buffer.data(), 128u});
        expect(moved.pos() == 4224u);
        expect(verify_pattern(kSeed, 8192u, buffer.data(), 128u));

        kimix::BinaryFileStream other{kimix::string{temp.path.c_str()}};
        other.set_pos(320u);
        other = std::move(moved);
        expect(!moved.is_open());
        expect(moved.length() == 0u && moved.pos() == 0u);
        expect(other.is_open() && other.length() == kFileBytes && other.pos() == 4224u);
        other.set_pos(16384u);
        other.read(std::span<kimix::byte>{buffer.data(), 64u});
        expect(other.pos() == 16448u);
        expect(verify_pattern(kSeed, 16384u, buffer.data(), 64u));

        // Self-move stays usable.
        other = std::move(other);
        expect(other.is_open());
        other.read_at(0u, std::span<kimix::byte>{buffer.data(), 64u});
        expect(verify_pattern(kSeed, 0u, buffer.data(), 64u));

        // Closed streams are safely no-op.
        other.close();
        expect(!other.is_open());
        expect(other.length() == 0u && other.pos() == 0u);
        std::fill(buffer.begin(), buffer.begin() + 16, static_cast<kimix::byte>(0xEE));
        other.read(buffer.data(), 16u);
        other.read_at(0u, buffer.data(), 16u);
        other.set_pos(0u);
        expect(static_cast<uint8_t>(buffer[0]) == 0xEEu);
    };

    "bfs_hints_empty_and_missing"_test = [] {
        constexpr size_t kFileBytes = 64u * 1024u;
        constexpr uint64_t kSeed = 11u;
        TempFile temp{"hints"};
        expect(write_pattern_file(temp.path, kFileBytes, kSeed));
        for (auto hint : {kimix::platform::ConcurrentFileReadHint::Default,
                          kimix::platform::ConcurrentFileReadHint::Sequential,
                          kimix::platform::ConcurrentFileReadHint::Random}) {
            kimix::BinaryFileStream hinted{kimix::string{temp.path.c_str()}, hint};
            expect(hinted.is_open());
            expect(hinted.length() == kFileBytes);
            std::vector<kimix::byte> buffer(100u);
            hinted.set_pos(kFileBytes / 2u);
            hinted.read(std::span<kimix::byte>{buffer.data(), buffer.size()});
            expect(verify_pattern(kSeed, kFileBytes / 2u, buffer.data(), buffer.size()));
        }

        TempFile empty{"empty"};
        expect(write_pattern_file(empty.path, 0u, 0u));
        kimix::BinaryFileStream empty_stream{kimix::string{empty.path.c_str()}};
        expect(empty_stream.is_open());
        expect(empty_stream.length() == 0u);
        expect(empty_stream.pos() == 0u);
        kimix::byte dummy{0x22};
        expect(empty_stream.read(&dummy, 1u) == 0u);
        empty_stream.read_at(0u, &dummy, 1u);
        empty_stream.set_pos(0u);
        expect(empty_stream.pos() == 0u);

        TempFile missing{"missing"};
        kimix::BinaryFileStream missing_stream{kimix::string{missing.path.c_str()}};
        expect(!missing_stream.is_open());
        expect(!missing_stream.valid());
        expect(missing_stream.length() == 0u && missing_stream.pos() == 0u);
        expect(missing_stream.read(&dummy, 1u) == 0u);
        missing_stream.read_at(0u, &dummy, 1u);
        missing_stream.set_pos(0u);
        expect(missing_stream.pos() == 0u);
    };

    "bfs_file_pointer_fallback"_test = [] {
        constexpr size_t kFileBytes = 128u * 1024u + 5u;
        constexpr uint64_t kSeed = 13u;
        TempFile temp{"fileptr"};
        expect(write_pattern_file(temp.path, kFileBytes, kSeed));

        FILE *file = std::fopen(temp.path.c_str(), "rb");
        expect(file != nullptr);
        if (file != nullptr) {
            const auto length = kimix::detail::get_c_file_length(file);
            expect(length == kFileBytes);
            kimix::BinaryFileStream stream{file, length};
            expect(stream.is_open() && stream.length() == kFileBytes);
            std::vector<kimix::byte> buffer(512u);
            stream.set_pos(100u);
            stream.read_at(20000u, std::span<kimix::byte>{buffer.data(), buffer.size()});
            expect(stream.pos() == 100u);
            expect(verify_pattern(kSeed, 20000u, buffer.data(), buffer.size()));
            stream.read(std::span<kimix::byte>{buffer.data(), 128u});
            expect(stream.pos() == 228u);
            expect(verify_pattern(kSeed, 100u, buffer.data(), 128u));
            stream.close();
            expect(!stream.is_open());
        }

        // Single-argument FILE* constructor probes the length and rewinds.
        FILE *file2 = std::fopen(temp.path.c_str(), "rb");
        expect(file2 != nullptr);
        if (file2 != nullptr) {
            kimix::BinaryFileStream stream{file2};
            expect(stream.is_open() && stream.length() == kFileBytes);
            stream.close();
        }
    };

    "bfs_concurrent_read_at"_test = [] {
        constexpr size_t kFileBytes = 2u * 1024u * 1024u + 37u;
        constexpr uint64_t kSeed = 17u;
        TempFile temp{"concurrent"};
        expect(write_pattern_file(temp.path, kFileBytes, kSeed));

        kimix::BinaryFileStream shared{kimix::string{temp.path.c_str()}};
        expect(shared.is_open());
        constexpr unsigned kThreads = 8u;
        constexpr unsigned kOpsPerThread = 64u;
        const size_t sizes[] = {1u, 37u, 4096u, 65536u};
        std::atomic<size_t> failures{0u};
        std::vector<std::thread> threads;
        threads.reserve(kThreads);
        for (unsigned t = 0u; t < kThreads; ++t) {
            threads.emplace_back([&, t] {
                std::vector<kimix::byte> local(65536u);
                uint64_t state = 0x9e3779b97f4a7c15ull +
                                 static_cast<uint64_t>(t) * 0xbf58476d1ce4e5b9ull;
                for (unsigned i = 0u; i < kOpsPerThread; ++i) {
                    state = state * 6364136223846793005ull + 1442695040888963407ull;
                    const auto size = sizes[i & 3u];
                    const auto offset =
                        static_cast<size_t>((state >> 8u) % (kFileBytes - size + 1u));
                    shared.read_at(offset, std::span<kimix::byte>{local.data(), size});
                    if (!verify_pattern(kSeed, offset, local.data(), size)) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
            });
        }
        for (auto &thread : threads) { thread.join(); }
        expect(failures.load() == 0u) << "concurrent read_at failed verification";
        expect(shared.pos() == 0u);
    };

    // DefaultBinaryIO exercises the kimix::platform::path_from_narrow() /
    // path_to_narrow() conversions (core/platform.h) on every call: cache
    // dir + name -> path -> narrow path -> fopen. Verify the full write/read
    // round-trip through those helpers.
    // NOTE: names are opened directly under the cache dir (flat); the cache
    // dir itself is created, but not sub-directories of the leaf.
    "binary_io_shader_cache_roundtrip"_test = [] {
        const char *cache_dir = "test_binary_io_temp_cache";
        kimix::DefaultBinaryIO io{cache_dir};
        const kimix::string payload{"shader-cache-payload-123"};
        kimix::vector<kimix::byte> bytes(
            reinterpret_cast<const kimix::byte *>(payload.data()),
            reinterpret_cast<const kimix::byte *>(payload.data()) + payload.size());
        expect(io.write_shader_cache("cache.bin", bytes));
        kimix::vector<kimix::byte> read_back;
        expect(io.read_shader_cache("cache.bin", read_back));
        expect(eq(read_back.size(), bytes.size()));
        if (read_back.size() == bytes.size()) {
            expect(std::memcmp(read_back.data(), bytes.data(), bytes.size()) == 0);
        }
        std::error_code ec;
        kimix::filesystem::remove_all(cache_dir, ec);
    };

    "binary_io_shader_source_roundtrip"_test = [] {
        const char *cache_dir = "test_binary_io_temp_cache_src";
        kimix::DefaultBinaryIO io{cache_dir};
        const kimix::string source{"void main() { /* shader source */ }"};
        expect(io.write_shader_source("shader.glsl", source));
        kimix::string read_back;
        expect(io.read_shader_source("shader.glsl", read_back));
        expect(read_back == source);
        std::error_code ec;
        kimix::filesystem::remove_all(cache_dir, ec);
    };

}
