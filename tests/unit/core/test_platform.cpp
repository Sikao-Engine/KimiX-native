// Test for core/platform.h (kimix::platform path <-> narrow-string
// conversions and the ANSI code page primitives behind them).
//
// kimix::platform::path_from_narrow() / path_to_narrow() are the inline,
// module-local counterparts of kimix::path_from_narrow() /
// kimix::to_string(const filesystem::path&): same CP_ACP semantics, same
// never-throwing contract, but the owning path/string is allocated AND freed
// inside whichever module calls them, so no block crosses a module's
// allocator boundary. These tests pin that behavior down; the heavy
// exception-avoidance cases (unrepresentable names, lone surrogates) are
// covered for the exported helpers in test_stl_filesystem.cpp and must hold
// for these inline twins as well.
#include "ut/ut.hpp"
#include <core/platform.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32) || defined(_WIN64)
#ifndef NOMINMAX
#define NOMINMAX 1
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN 1
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

using namespace boost::ut;
using namespace boost::ut::literals;

namespace test_platform_detail {

inline uint8_t expected_byte(uint64_t pos) noexcept {
    auto const word_index = static_cast<uint32_t>(pos / 4u);
    auto const word = word_index * 2654435761u + 0x9e3779b9u;
    return static_cast<uint8_t>((word >> ((pos % 4u) * 8u)) & 0xffu);
}

inline bool verify_bytes(const std::byte *data, size_t size, uint64_t offset) noexcept {
    for (size_t i = 0u; i < size; ++i) {
        if (std::to_integer<uint8_t>(data[i]) != expected_byte(offset + i)) {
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
        const auto pid = static_cast<uint64_t>(::GetCurrentProcessId());
#else
        const auto pid = static_cast<uint64_t>(::getpid());
#endif
        path = std::string{"test_platform_"} + name + "_" + std::to_string(pid) + "_" +
               std::to_string(sequence.fetch_add(1u, std::memory_order_relaxed)) + ".tmp";
        std::remove(path.c_str());
    }

    ~TempFile() noexcept { std::remove(path.c_str()); }

    TempFile(const TempFile &) = delete;
    TempFile &operator=(const TempFile &) = delete;
};

inline bool write_pattern_file(const std::string &path, size_t size) noexcept {
    FILE *file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) { return false; }
    std::vector<uint8_t> buffer(64u * 1024u);
    size_t written = 0u;
    bool ok = true;
    while (written < size) {
        const auto chunk = std::min(buffer.size(), size - written);
        for (size_t i = 0u; i < chunk; ++i) {
            buffer[i] = expected_byte(static_cast<uint64_t>(written + i));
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

inline void multithread_reader_test(kimix::platform::ConcurrentFileReader *reader,
                                    size_t file_size) {
    expect(reader != nullptr);
    if (reader == nullptr) { return; }
    constexpr size_t kThreads = 8u;
    constexpr size_t kReadsPerThread = 32u;
    const size_t sizes[] = {1u, 37u, 4096u, 32768u};
    std::atomic<size_t> failures{0u};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (size_t t = 0u; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            std::vector<std::byte> buffer(32768u);
            uint64_t state = 0x9e3779b97f4a7c15ull +
                             static_cast<uint64_t>(t) * 0xbf58476d1ce4e5b9ull;
            for (size_t i = 0u; i < kReadsPerThread; ++i) {
                state = state * 6364136223846793005ull + 1442695040888963407ull;
                const auto size = sizes[i & 3u];
                const auto offset =
                    static_cast<size_t>((state >> 8u) % (file_size - size + 1u));
                if (!kimix::platform::concurrent_file_reader_read(
                        reader, offset, buffer.data(), size) ||
                    !verify_bytes(buffer.data(), size, offset)) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto &thread : threads) { thread.join(); }
    expect(failures.load() == 0u) << "concurrent positional reads failed verification";
}

} // namespace test_platform_detail

using namespace test_platform_detail;

int main(int argc, char *argv[]) {
    boost::ut::detail::cfg::parse_arg_with_fallback(
        argc, const_cast<const char **>(argv));

    "platform_path_from_narrow_roundtrips_ascii"_test = [] {
        auto p = kimix::platform::path_from_narrow("some/dir/file.txt");
        expect(!p.empty());
        expect(kimix::platform::path_to_narrow(p) == "some/dir/file.txt");
        auto back = kimix::platform::path_from_narrow(
            kimix::platform::path_to_narrow(p));
        expect(back == p);
    };

    "platform_path_from_narrow_empty_is_empty_path"_test = [] {
        auto p = kimix::platform::path_from_narrow("");
        expect(p.empty());
    };

    "platform_path_to_narrow_empty_path_is_empty_string"_test = [] {
        expect(kimix::platform::path_to_narrow(kimix::filesystem::path()).empty());
    };

    "concurrent_file_reader_basic_and_multithread"_test = [] {
        constexpr size_t kFileBytes = 1024u * 1024u + 37u;
        TempFile temp{"cfr_basic"};
        expect(write_pattern_file(temp.path, kFileBytes))
            << "failed to create pattern test file";
        const kimix::string_view narrow{temp.path.data(), temp.path.size()};
        uint64_t size = 0u;
        auto *reader = kimix::platform::concurrent_file_reader_open_narrow(
            narrow, kimix::platform::ConcurrentFileReadHint::Default, 0u, &size);
        expect(reader != nullptr);
        if (reader == nullptr) { return; }
        expect(size == kFileBytes);
        expect(kimix::platform::concurrent_file_reader_native_handle(reader) != nullptr);

        // Zero-size reads succeed without I/O (even with a null destination).
        expect(kimix::platform::concurrent_file_reader_read(reader, 0u, nullptr, 0u));
        expect(kimix::platform::concurrent_file_reader_read(reader, kFileBytes, nullptr, 0u));

        // Null reader and invalid parameters fail closed.
        uint32_t err = 0u;
        expect(!kimix::platform::concurrent_file_reader_read(nullptr, 0u, nullptr, 0u, &err));
        expect(err != 0u);
        std::byte dummy{};
        err = 0u;
        expect(!kimix::platform::concurrent_file_reader_read(reader, 0u, nullptr, 4u, &err));
#if defined(_WIN32) || defined(_WIN64)
        expect(err == ERROR_INVALID_PARAMETER);
#else
        expect(err == EINVAL);
#endif
        err = 0u;
        expect(!kimix::platform::concurrent_file_reader_read(
            reader, UINT64_MAX - 4u, &dummy, 16u, &err));
        expect(err != 0u);

        // Past-EOF read fails closed.
        err = 0u;
        expect(!kimix::platform::concurrent_file_reader_read(
            reader, kFileBytes, &dummy, 16u, &err));
#if defined(_WIN32) || defined(_WIN64)
        expect(err == ERROR_HANDLE_EOF);
#else
        expect(err == 0u);
#endif

        std::byte buffer[4096];
        expect(kimix::platform::concurrent_file_reader_read(
            reader, 123u, buffer, sizeof(buffer)));
        expect(verify_bytes(buffer, sizeof(buffer), 123u));

        multithread_reader_test(reader, kFileBytes);
        kimix::platform::concurrent_file_reader_destroy(reader);

        // Hint values, narrow-opener fail-closed inputs and invalid UTF-8.
        for (auto hint : {kimix::platform::ConcurrentFileReadHint::Default,
                          kimix::platform::ConcurrentFileReadHint::Sequential,
                          kimix::platform::ConcurrentFileReadHint::Random}) {
            uint64_t hinted_size = 0u;
            auto *hinted = kimix::platform::concurrent_file_reader_open_narrow(
                narrow, hint, 2u, &hinted_size);
            expect(hinted != nullptr);
            if (hinted != nullptr) {
                expect(hinted_size == kFileBytes);
                std::byte first{};
                expect(kimix::platform::concurrent_file_reader_read(hinted, 0u, &first, 1u));
                expect(std::to_integer<uint8_t>(first) == expected_byte(0u));
                kimix::platform::concurrent_file_reader_destroy(hinted);
            }
        }
        expect(kimix::platform::concurrent_file_reader_open_narrow(kimix::string_view{}) == nullptr);
        constexpr char embedded_nul[] = {'a', 'b', '\0', 'c'};
        expect(kimix::platform::concurrent_file_reader_open_narrow(
                   kimix::string_view{embedded_nul, sizeof(embedded_nul)}) == nullptr);
        expect(kimix::platform::concurrent_file_reader_open_narrow(
                   kimix::string_view{"kimix_nonexistent_narrow_xyz_12345.tmp"}) == nullptr);
        expect(kimix::platform::concurrent_file_reader_open(kimix::string_view{}) == nullptr);
        expect(kimix::platform::concurrent_file_reader_open(
                   kimix::string_view{"\xff\xfe", 2u}) == nullptr);
        expect(kimix::platform::concurrent_file_reader_open(
                   kimix::string_view{"\xC3\x28", 2u}) == nullptr);
        expect(kimix::platform::concurrent_file_reader_from_native_handle(nullptr) == nullptr);
#if defined(_WIN32) || defined(_WIN64)
        expect(kimix::platform::concurrent_file_reader_from_native_handle(
                   reinterpret_cast<void *>(INVALID_HANDLE_VALUE)) == nullptr);
        expect(kimix::platform::concurrent_file_reader_open_wide(nullptr) == nullptr);
        expect(kimix::platform::concurrent_file_reader_open_wide(L"") == nullptr);
        auto wide_path = kimix::platform::path_from_narrow(narrow);
        uint64_t wide_size = 0u;
        auto *wide_reader = kimix::platform::concurrent_file_reader_open_wide(
            wide_path.c_str(), kimix::platform::ConcurrentFileReadHint::Sequential, 0u,
            &wide_size);
        expect(wide_reader != nullptr);
        if (wide_reader != nullptr) {
            expect(wide_size == kFileBytes);
            kimix::platform::concurrent_file_reader_destroy(wide_reader);
        }
#endif
    };

    "concurrent_file_reader_oversubscribed"_test = [] {
        constexpr size_t kFileBytes = 512u * 1024u;
        TempFile temp{"cfr_oversubscribed"};
        expect(write_pattern_file(temp.path, kFileBytes));
        const kimix::string_view narrow{temp.path.data(), temp.path.size()};
        uint64_t size = 0u;
        auto *small = kimix::platform::concurrent_file_reader_open_narrow(
            narrow, kimix::platform::ConcurrentFileReadHint::Random, 2u, &size);
        expect(small != nullptr);
        if (small != nullptr) {
            expect(size == kFileBytes);
            std::atomic<size_t> failures{0u};
            std::vector<std::thread> threads;
            for (size_t t = 0u; t < 8u; ++t) {
                threads.emplace_back([&, t] {
                    std::vector<std::byte> buffer(16u * 1024u);
                    for (size_t i = 0u; i < 16u; ++i) {
                        const auto offset =
                            (t * 131071u + i * 65537u) % (kFileBytes - buffer.size());
                        if (!kimix::platform::concurrent_file_reader_read(
                                small, offset, buffer.data(), buffer.size()) ||
                            !verify_bytes(buffer.data(), buffer.size(), offset)) {
                            failures.fetch_add(1u, std::memory_order_relaxed);
                        }
                    }
                });
            }
            for (auto &thread : threads) { thread.join(); }
            expect(failures.load() == 0u) << "oversubscribed concurrent reads failed";
            kimix::platform::concurrent_file_reader_destroy(small);
        }
    };

    "concurrent_file_reader_from_native_handle_and_delete"_test = [] {
        constexpr size_t kFileBytes = 128u * 1024u;
        TempFile temp{"cfr_native"};
        expect(write_pattern_file(temp.path, kFileBytes));
#if defined(_WIN32) || defined(_WIN64)
        ::SetLastError(ERROR_SUCCESS);
        HANDLE native = ::CreateFileA(
            temp.path.c_str(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        expect(native != INVALID_HANDLE_VALUE);
        if (native == INVALID_HANDLE_VALUE) { return; }
        void *native_void = native;
        auto *reader = kimix::platform::concurrent_file_reader_from_native_handle(
            native_void, kimix::platform::ConcurrentFileReadHint::Sequential, 2u);
        expect(reader != nullptr);
        if (reader != nullptr) {
            expect(kimix::platform::concurrent_file_reader_native_handle(reader) == native_void);
            multithread_reader_test(reader, kFileBytes);
            kimix::platform::concurrent_file_reader_destroy(reader);
        }
        // Borrowed native handle must still be valid after destroying the reader.
        BYTE first{};
        DWORD got = 0u;
        OVERLAPPED read_at_zero{};
        expect(::ReadFile(native, &first, 1u, &got, &read_at_zero) != FALSE);
        expect(got == 1u && first == expected_byte(0u));
        ::CloseHandle(native);
#else
        int native = ::open(temp.path.c_str(), O_RDONLY);
        expect(native >= 0);
        if (native < 0) { return; }
        void *native_void = reinterpret_cast<void *>(static_cast<intptr_t>(native));
        auto *reader = kimix::platform::concurrent_file_reader_from_native_handle(
            native_void, kimix::platform::ConcurrentFileReadHint::Sequential, 2u);
        expect(reader != nullptr);
        if (reader != nullptr) {
            expect(kimix::platform::concurrent_file_reader_native_handle(reader) == native_void);
            multithread_reader_test(reader, kFileBytes);
            kimix::platform::concurrent_file_reader_destroy(reader);
        }
        uint8_t first{};
        expect(::pread(native, &first, 1u, 0) == 1);
        expect(first == expected_byte(0u));
        ::close(native);
#endif
        // No leaked handle: the temporary file is immediately deletable.
        expect(std::remove(temp.path.c_str()) == 0);
    };

#if defined(_WIN32) || defined(_WIN64)
    // Query contract: whether the count includes the null terminator varies
    // between Windows builds (documented as included; observed as excluded),
    // so accept either - the owning helper sizes with the query result and
    // strips trailing nulls instead of trusting the count.
    "platform_narrow_to_wide_acp_query_and_fill"_test = [] {
        const kimix::string_view text{"abc"};
        const size_t needed = kimix::platform::narrow_to_wide_acp(text, nullptr, 0u);
        expect(needed == 3u || needed == 4u); // 3 chars, null terminator maybe included
        kimix::wstring wide(needed, L'\0');
        expect(kimix::platform::narrow_to_wide_acp(text, &wide[0], needed) != 0u);
        while (!wide.empty() && wide.back() == L'\0') { wide.pop_back(); }
        expect(wide == L"abc");
    };

    // Bytes the ANSI code page cannot represent must fail the conversion
    // (empty result, i.e. "does not exist") instead of throwing. 0xFF is
    // invalid in GBK (936) and in UTF-8, but a legal single byte in CP1252
    // and CP932, so only assert on the ACPs where it cannot decode.
    "platform_path_from_narrow_rejects_undecodable_bytes"_test = [] {
        if (::GetACP() == 936 || ::GetACP() == CP_UTF8) {
            auto p = kimix::platform::path_from_narrow("bad\xff");
            expect(p.empty());
        }
    };

    // 'D<U+F03A><U+F05C>proj' is a real directory name an agent run created;
    // both code points are unmapped in the GBK code page. path_to_narrow()
    // must degrade lossily to the default replacement character (unless the
    // ACP is UTF-8, which can represent every valid scalar).
    "platform_path_to_narrow_lossy_on_unconvertible_names"_test = [] {
        const kimix::filesystem::path p(std::wstring(L"D\xF03A\xF05Cproj"));
        const kimix::string s = kimix::platform::path_to_narrow(p);
        expect(!s.empty());
        if (::GetACP() != CP_UTF8) {
            expect(s == "D??proj");
        }
    };

    // Strict conversion fails on unrepresentable characters; the lossy pass
    // replaces them (WC_NO_BEST_FIT_CHARS only affects the strict flags).
    // A UTF-8 ACP is the exception: every valid scalar is representable there,
    // so U+F03A passes the strict flags too and strict and lossy agree.
    "platform_wide_to_narrow_acp_strict_vs_lossy"_test = [] {
        const std::wstring_view wide{L"a\xF03A" L"b"};
        if (::GetACP() != CP_UTF8) {
            expect(kimix::platform::wide_to_narrow_acp(wide, nullptr, 0u, true) == 0u);
        } else {
            // Strict query succeeds on a UTF-8 ACP: every valid scalar is
            // representable there, so the count is the 5 encoded UTF-8 bytes
            // (plus the null terminator on builds that include it, hence 5
            // or 6) and the fill emits 61 EF 80 BA 62 — the exact encoding
            // of "a" U+F03A "b".
            const size_t q = kimix::platform::wide_to_narrow_acp(wide, nullptr, 0u, true);
            expect(q == 5u || q == 6u);
            kimix::string out(q + 1u, '\0');
            const size_t filled = kimix::platform::wide_to_narrow_acp(wide, &out[0], out.size(), true);
            expect(filled != 0u);
            while (!out.empty() && out.back() == '\0') { out.pop_back(); }
            expect(out == "a\xEF\x80\xBA" "b") << "strict CP_UTF8 must emit the valid UTF-8 encoding of U+F03A";
            // The bytes decode back through the ACP to the original name.
            auto back = kimix::platform::path_from_narrow(out);
            expect(back.native() == std::wstring(L"a\xF03A" L"b")) << "strict UTF-8 result must round-trip";
        }
        const size_t needed = kimix::platform::wide_to_narrow_acp(wide, nullptr, 0u, false);
        expect(needed > 1u);
        kimix::string out(needed, '\0');
        expect(kimix::platform::wide_to_narrow_acp(wide, &out[0], needed, false) != 0u);
        while (!out.empty() && out.back() == '\0') { out.pop_back(); }
        expect(!out.empty());
        if (::GetACP() != CP_UTF8) {
            expect(out == "a?b");
        } else {
            // On CP_UTF8 the lossy pass has nothing to replace: same bytes as
            // the strict pass above.
            expect(out == "a\xEF\x80\xBA" "b");
        }
    };
#endif

    return 0;
}
