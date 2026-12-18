// Test for src/runtime/fs kernels (kimix::runtime::fs).
// This test covers:
// - canonical path keys (base resolution, case/slash variants, symlinks, UTF-8)
// - file_lock_keys sort/dedup
// - native keyed lock registry (mutual exclusion, multi-lock order, reentrancy,
//   RAII release, registry cleanup)
// - atomic write/append/read/size (create/overwrite/binary/empty/mode cleanup,
//   injected replace retry/exhaustion/short-write seams, append semantics)
// - copy/delete/apply batch primitives
// - temp_store id allocation

#include "ut/ut.hpp"
#include <runtime/fs/atomic_file.h>
#include <runtime/fs/atomic_file_internal.h>
#include <runtime/fs/apply_ops.h>
#include <runtime/fs/fs_types.h>
#include <runtime/fs/keyed_lock.h>
#include <runtime/fs/path_key.h>
#include <runtime/fs/path_util.h>
#include <runtime/fs/temp_store.h>
#include <core/kimix_core.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include <algorithm>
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

using namespace boost::ut;
using namespace boost::ut::literals;

namespace tests_unit_native_test_fs {

namespace fs = kimix::runtime::fs;
using kimix::filesystem::path;

constexpr uint32_t kSharingError =
#if defined(KIMIX_PLATFORM_WINDOWS)
    32u; // ERROR_SHARING_VIOLATION
#else
    13u; // EACCES
#endif

constexpr uint32_t kNonTransientError =
#if defined(KIMIX_PLATFORM_WINDOWS)
    31u; // ERROR_GEN_FAILURE
#else
    5u; // EIO
#endif

inline path make_temp_dir(const char *tag) {
    static std::atomic<uint64_t> counter{0};
    const uint64_t n = counter.fetch_add(1u) + 1u;
    const uint64_t stamp = static_cast<uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    std::error_code ec;
    path base = kimix::filesystem::temp_directory_path(ec);
    if (ec || base.empty()) {
        base = path(".");
    }
    path dir = base / (std::string("kimix_fs_") + tag + "_" + std::to_string(stamp) +
                       "_" + std::to_string(n));
    kimix::filesystem::remove_all(dir, ec);
    ec.clear();
    kimix::filesystem::create_directories(dir, ec);
    return dir;
}

struct temp_dir {
    path dir;
    explicit temp_dir(const char *tag) : dir(make_temp_dir(tag)) {}
    ~temp_dir() {
        std::error_code ec;
        kimix::filesystem::remove_all(dir, ec);
    }
    temp_dir(const temp_dir &) = delete;
    temp_dir &operator=(const temp_dir &) = delete;
};

struct cwd_guard {
    path old;
    explicit cwd_guard(const path &next) : old(kimix::filesystem::current_path()) {
        kimix::filesystem::current_path(next);
    }
    ~cwd_guard() {
        std::error_code ec;
        kimix::filesystem::current_path(old, ec);
    }
    cwd_guard(const cwd_guard &) = delete;
    cwd_guard &operator=(const cwd_guard &) = delete;
};

inline void put_file(const path &p, const std::string &content) {
    std::error_code ec;
    if (!p.parent_path().empty()) {
        kimix::filesystem::create_directories(p.parent_path(), ec);
    }
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!content.empty()) {
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
}

inline std::string get_file(const path &p) {
    std::ifstream in(p, std::ios::binary);
    std::string out((std::istreambuf_iterator<char>(in)),
                    std::istreambuf_iterator<char>());
    return out;
}

inline std::string kernel_bytes_to_string(const fs::read_file_result &r) {
    return std::string(reinterpret_cast<const char *>(r.data.data()), r.data.size());
}

inline kimix::span<const std::byte> as_bytes(const std::string &s) {
    return kimix::span<const std::byte>(
        reinterpret_cast<const std::byte *>(s.data()), s.size());
}

inline fs::fs_result write_path(const path &p, kimix::span<const std::byte> data,
                                 bool preserve_mode = true) {
    const kimix::string utf8 = fs::path_to_utf8(p);
    return fs::atomic_write_bytes(fs::view_of(utf8), data, preserve_mode);
}

inline fs::fs_result append_path(const path &p, kimix::span<const std::byte> data) {
    const kimix::string utf8 = fs::path_to_utf8(p);
    return fs::atomic_append_bytes(fs::view_of(utf8), data);
}

inline std::string kstr(const kimix::string &s) {
    return std::string(s.data(), s.size());
}

inline kimix::string kstrv(const std::string &s) {
    return kimix::string(s.data(), s.size());
}

inline int count_tmp_files(const path &dir) {
    int n = 0;
    std::error_code ec;
    for (auto it = kimix::filesystem::directory_iterator(dir, ec);
         !ec && it != kimix::filesystem::directory_iterator(); it.increment(ec)) {
        const kimix::string name = fs::path_to_utf8(it->path().filename());
        if (name.size() >= 4 && name.compare(name.size() - 4, 4, ".tmp") == 0) {
            ++n;
        }
    }
    return n;
}

inline int count_entries(const path &dir) {
    int n = 0;
    std::error_code ec;
    for (auto it = kimix::filesystem::directory_iterator(dir, ec);
         !ec && it != kimix::filesystem::directory_iterator(); it.increment(ec)) {
        ++n;
    }
    return n;
}

inline void put_file_utf8(const path &dir, const char *utf8_name,
                          const std::string &content) {
    path p;
    const bool ok = fs::path_from_utf8_or_narrow(utf8_name, p);
    if (ok) {
        put_file(dir / p, content);
    }
}

template <typename Fn>
inline bool run_with_timeout(Fn &&fn, int timeout_ms) {
    std::atomic<bool> done{false};
    std::thread t([&] {
        fn();
        done.store(true, std::memory_order_release);
    });
    constexpr int step = 5;
    for (int waited = 0; waited <= timeout_ms; waited += step) {
        if (done.load(std::memory_order_acquire)) {
            t.join();
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(step));
    }
    if (done.load(std::memory_order_acquire)) {
        t.join();
        return true;
    }
    t.detach();
    return false;
}

inline bool os_rename_now(const path &from, const path &to) {
#if defined(KIMIX_PLATFORM_WINDOWS)
    return ::MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
#else
    return ::rename(from.c_str(), to.c_str()) == 0;
#endif
}

struct rename_probe {
    int calls = 0;
    int fail_first = 0;
    bool always_fail = false;
    uint32_t error = kSharingError;
    std::vector<uint32_t> sleeps;
};

inline bool probe_rename(void *ctx, const path &from, const path &to,
                         uint32_t *native_error) noexcept {
    auto *p = static_cast<rename_probe *>(ctx);
    ++p->calls;
    if (p->always_fail || p->calls <= p->fail_first) {
        if (native_error != nullptr) {
            *native_error = p->error;
        }
        return false;
    }
    const bool ok = os_rename_now(from, to);
    if (!ok && native_error != nullptr) {
#if defined(KIMIX_PLATFORM_WINDOWS)
        *native_error = static_cast<uint32_t>(::GetLastError());
#else
        *native_error = static_cast<uint32_t>(errno);
#endif
    }
    return ok;
}

inline void probe_sleep(void *ctx, uint32_t milliseconds) noexcept {
    auto *p = static_cast<rename_probe *>(ctx);
    p->sleeps.push_back(milliseconds);
}

struct write_probe {
    int mode = 0; // 0 = full write, 1 = short write, 2 = error
    uint32_t error = 0;
    int calls = 0;
};

inline int64_t probe_write(void *ctx, const std::byte * /*data*/, size_t size,
                           uint32_t *native_error) noexcept {
    auto *p = static_cast<write_probe *>(ctx);
    ++p->calls;
    if (p->mode == 2) {
        if (native_error != nullptr) {
            *native_error = p->error;
        }
        return -1;
    }
    if (p->mode == 1) {
        return size > 0 ? static_cast<int64_t>(size - 1) : 0;
    }
    return static_cast<int64_t>(size);
}

} // namespace tests_unit_native_test_fs
using namespace tests_unit_native_test_fs;

int main(int argc, char *argv[]) {
    boost::ut::detail::cfg::parse_arg_with_fallback(
        argc, const_cast<const char **>(argv));

    // ------------------------------------------------------------------
    // Path keys
    // ------------------------------------------------------------------

    "path_key_relative_vs_absolute"_test = [] {
        temp_dir td("path_key_relabs");
        put_file(td.dir / "rel.txt", "x");
        const path abs = td.dir / "rel.txt";
        const kimix::string expected = fs::canonical_key(fs::path_to_utf8(abs));
        expect(expected.rfind("file:", 0) == 0);
        const kimix::string via_base = fs::canonical_key("rel.txt", fs::path_to_utf8(td.dir));
        expect(eq(expected, via_base));
        // Relative path with no base resolves against cwd.
        cwd_guard guard(td.dir);
        const kimix::string via_cwd = fs::canonical_key("rel.txt");
        expect(eq(expected, via_cwd));
    };

    "path_key_relative_base_resolves_against_cwd"_test = [] {
        temp_dir td("path_key_base");
        put_file(td.dir / "sub" / "x.txt", "x");
        cwd_guard guard(td.dir);
        const kimix::string expected =
            fs::canonical_key(fs::path_to_utf8(td.dir / "sub" / "x.txt"));
        const kimix::string via_rel_base = fs::canonical_key("x.txt", "sub");
        expect(eq(expected, via_rel_base));
    };

    "path_key_case_and_slash_variants"_test = [] {
        temp_dir td("path_key_case");
        put_file(td.dir / "CaseFile.txt", "x");
        const path abs = kimix::filesystem::weakly_canonical(td.dir / "CaseFile.txt");
        const kimix::string base_key = fs::canonical_key(fs::path_to_utf8(abs));
#if defined(KIMIX_PLATFORM_WINDOWS)
        std::wstring wide = abs.native();
        std::wstring upper = wide;
        for (wchar_t &c : upper) {
            if (c >= L'a' && c <= L'z') {
                c = static_cast<wchar_t>(c - L'a' + L'A');
            }
        }
        std::wstring forward = wide;
        for (wchar_t &c : forward) {
            if (c == L'\\') {
                c = L'/';
            }
        }
        expect(eq(base_key, fs::canonical_key(fs::path_to_utf8(path(upper)))));
        expect(eq(base_key, fs::canonical_key(fs::path_to_utf8(path(forward)))));
#else
        // POSIX: no case folding.
        const kimix::string upper_key = fs::canonical_key("/tmp/KimixFsCaseTest");
        const kimix::string lower_key = fs::canonical_key("/tmp/kimixfscasetest");
        expect(upper_key != lower_key);
#endif
    };

    "path_key_empty_resolves_to_cwd"_test = [] {
        temp_dir td("path_key_empty");
        cwd_guard guard(td.dir);
        const kimix::string empty_key = fs::canonical_key("");
        const kimix::string cwd_key = fs::canonical_key(fs::path_to_utf8(td.dir));
        expect(eq(empty_key, cwd_key));
    };

    "path_key_trailing_separators_normalized"_test = [] {
        temp_dir td("path_key_trailing");
        put_file(td.dir / "file.txt", "x");
        const kimix::string base = fs::path_to_utf8(td.dir);
        const kimix::string base_key = fs::canonical_key(base);
        // Existing directory spelled with a trailing separator equals the bare
        // directory key (matching Python os.path.realpath).
        expect(eq(base_key, fs::canonical_key(kstrv(kstr(base) + "/"))));
        // Empty and "." relative to a base normalize to the base itself.
        expect(eq(base_key, fs::canonical_key("", base)));
        expect(eq(base_key, fs::canonical_key(".", base)));
        expect(eq(base_key, fs::canonical_key("./", base)));
        // Missing leaves keep the same key with or without a trailing slash.
        const std::string missing = kstr(fs::path_to_utf8(td.dir / "missing.txt"));
        const kimix::string missing_key = fs::canonical_key(kstrv(missing));
        expect(eq(missing_key, fs::canonical_key(kstrv(missing + "/"))));
        // Missing base + empty/dot path also normalize without a trailing
        // separator (GetFinalPathNameByHandleW cannot resolve it).
        cwd_guard guard(td.dir);
        expect(eq(fs::canonical_key("x.txt", "nope"),
                 fs::canonical_key("nope/x.txt")));
        expect(eq(fs::canonical_key("", "nope"), fs::canonical_key("nope")));
        expect(eq(fs::canonical_key(".", "nope"), fs::canonical_key("nope")));
#if defined(KIMIX_PLATFORM_WINDOWS)
        expect(eq(base_key, fs::canonical_key(kstrv(kstr(base) + "\\"))));
        expect(eq(missing_key, fs::canonical_key(kstrv(missing + "\\"))));
        expect(eq(fs::canonical_key("", "nope"), fs::canonical_key(".", "nope")));
#endif
    };

    "trailing_separator_write_read_normalized"_test = [] {
        temp_dir td("trailing_write");
        const path target = td.dir / "slash.txt";
        kimix::string with_slash = fs::path_to_utf8(target);
        with_slash += "/";
        expect(fs::atomic_write_bytes(fs::view_of(with_slash), as_bytes("abc"), true).ok());
        expect(get_file(target) == "abc");
        expect(fs::atomic_append_bytes(fs::view_of(with_slash), as_bytes("def")).ok());
        expect(get_file(target) == "abcdef");
        const fs::read_file_result r = fs::read_file_bytes(fs::view_of(with_slash));
        expect(r.ok());
        expect(kernel_bytes_to_string(r) == "abcdef");
        const fs::file_size_result sz = fs::file_size(fs::view_of(with_slash));
        expect(sz.ok());
        expect(sz.size == 6u);
        expect(count_tmp_files(td.dir) == 0);
    };

    "path_key_symlink_resolution"_test = [] {
        temp_dir td("path_key_link");
        put_file(td.dir / "target.txt", "x");
        put_file(td.dir / "realdir" / "inner.txt", "y");
        std::error_code ec;
        const path link = td.dir / "link.txt";
        kimix::filesystem::create_symlink(td.dir / "target.txt", link, ec);
        if (!ec) {
            const kimix::string target_key =
                fs::canonical_key(fs::path_to_utf8(td.dir / "target.txt"));
            const kimix::string link_key = fs::canonical_key(fs::path_to_utf8(link));
            expect(eq(target_key, link_key));
        }
        std::error_code ec2;
        const path dir_link = td.dir / "dirlink";
        kimix::filesystem::create_directory_symlink(td.dir / "realdir", dir_link, ec2);
        if (!ec2) {
            const kimix::string real_missing = fs::canonical_key(
                fs::path_to_utf8(td.dir / "realdir" / "missing.txt"));
            const kimix::string link_missing = fs::canonical_key(
                fs::path_to_utf8(dir_link / "missing.txt"));
            expect(eq(real_missing, link_missing));
        }
    };

    "path_key_file_lock_keys_sorted_dedup"_test = [] {
        temp_dir td("path_key_multi");
        const std::string base = kstr(fs::path_to_utf8(td.dir));
        const kimix::string_view views[4] = {"b.txt", "a.txt", "a.txt", "c.txt"};
        const kimix::vector<kimix::string> keys =
            fs::file_lock_keys(kimix::span<const kimix::string_view>(views, 4), base);
        expect(keys.size() == 3u);
        if (keys.size() == 3u) {
            expect(keys[0] < keys[1]);
            expect(keys[1] < keys[2]);
            expect(keys[0] == fs::canonical_key("a.txt", base));
            expect(keys[1] == fs::canonical_key("b.txt", base));
            expect(keys[2] == fs::canonical_key("c.txt", base));
        }
        // Two-path VFS-style input: distinct logical/physical paths stay distinct.
        const std::string logical = kstr(fs::path_to_utf8(td.dir / "logical.txt"));
        const std::string physical = kstr(fs::path_to_utf8(td.dir / "physical.txt"));
        const kimix::string_view two[2] = {kimix::string_view(logical), kimix::string_view(physical)};
        const kimix::vector<kimix::string> vfs = fs::file_lock_keys(
            kimix::span<const kimix::string_view>(two, 2), {});
        expect(vfs.size() == 2u);
    };

    "path_util_utf8_round_trip"_test = [] {
        temp_dir td("path_util_utf8");
        const char *utf8_name = "caf\xC3\xA9_\xE6\xB5\x8B\xE8\xAF\x95.txt";
        put_file_utf8(td.dir, utf8_name, "hello");
        path p;
        expect(fs::path_from_utf8_or_narrow(utf8_name, p));
        const kimix::string utf8 = fs::path_to_utf8(p);
        expect(std::string(utf8.data(), utf8.size()) == std::string(utf8_name));
        const kimix::string from_text = fs::canonical_key(utf8_name, fs::path_to_utf8(td.dir));
        const kimix::string from_path = fs::canonical_key_path(td.dir / p);
        expect(eq(from_text, from_path));
        fs::read_file_result r = fs::read_file_bytes_path(td.dir / p);
        expect(r.ok());
        expect(kernel_bytes_to_string(r) == "hello");
    };

    "embedded_nul_paths_rejected"_test = [] {
        temp_dir td("nul_paths");
        const path target = td.dir / "target.txt";
        put_file(target, "old");
        kimix::string bad = fs::path_to_utf8(target);
        bad += kimix::string_view("\0tail", 5);
        expect(fs::has_embedded_nul(kimix::filesystem::path(bad)));

        const fs::fs_result w =
            fs::atomic_write_bytes(fs::view_of(bad), as_bytes("new"), true);
        expect(w.status == fs::fs_status::invalid_input);
        expect(get_file(target) == "old");
        expect(count_tmp_files(td.dir) == 0);

        const fs::fs_result a = fs::atomic_append_bytes(fs::view_of(bad), as_bytes("!"));
        expect(a.status == fs::fs_status::invalid_input);
        expect(get_file(target) == "old");
        expect(count_tmp_files(td.dir) == 0);

        const fs::read_file_result r = fs::read_file_bytes(fs::view_of(bad));
        expect(r.result.status == fs::fs_status::invalid_input);
        const fs::file_size_result sz = fs::file_size(fs::view_of(bad));
        expect(sz.result.status == fs::fs_status::invalid_input);

        // Lock key keeps the full path instead of collapsing onto `target.txt`.
        const kimix::string bad_key = fs::canonical_key(fs::view_of(bad));
        const kimix::string target_key = fs::canonical_key(fs::path_to_utf8(target));
        expect(bad_key != target_key);
        const std::string bad_key_std(bad_key.data(), bad_key.size());
        expect(bad_key_std.find('\0') != std::string::npos);
    };

    "path_util_sharing_violation_classification"_test = [] {
#if defined(KIMIX_PLATFORM_WINDOWS)
        // Win32 GetLastError codes only; POSIX errno values such as 13 are
        // unrelated Win32 errors on Windows.
        expect(fs::is_sharing_violation(5u));
        expect(fs::is_sharing_violation(32u));
        expect(fs::is_sharing_violation(33u));
        expect(!fs::is_sharing_violation(13u));
        expect(!fs::is_sharing_violation(31u));
#else
        expect(fs::is_sharing_violation(static_cast<uint32_t>(EACCES)));
        expect(fs::is_sharing_violation(static_cast<uint32_t>(EPERM)));
        expect(fs::is_sharing_violation(static_cast<uint32_t>(EBUSY)));
        expect(!fs::is_sharing_violation(static_cast<uint32_t>(EIO)));
#endif
    };

    // ------------------------------------------------------------------
    // Native keyed lock
    // ------------------------------------------------------------------

    "keyed_lock_same_key_mutual_exclusion"_test = [] {
        constexpr int kThreads = 4;
        constexpr int kIterations = 1500;
        int counter = 0;
        std::atomic<bool> ok{true};
        auto worker = [&] {
            for (int i = 0; i < kIterations; ++i) {
                fs::keyed_lock_guard guard("file:test_same_key");
                if (!guard.acquired()) {
                    ok.store(false);
                    return;
                }
                const int v = counter;
                counter = v + 1;
            }
        };
        const bool finished = run_with_timeout([&] {
            std::vector<std::thread> threads;
            for (int i = 0; i < kThreads; ++i) {
                threads.emplace_back(worker);
            }
            for (auto &t : threads) {
                t.join();
            }
        }, 30000);
        expect(finished);
        expect(ok.load());
        expect(counter == kThreads * kIterations);
        expect(fs::keyed_lock_registry_size_for_tests() == 0u);
    };

    "keyed_multi_lock_deadlock_avoidance"_test = [] {
        constexpr int kThreads = 4;
        constexpr int kIterations = 800;
        int counter = 0;
        const kimix::string_view forward[2] = {"file:multi_a", "file:multi_b"};
        const kimix::string_view reverse[2] = {"file:multi_b", "file:multi_a"};
        const bool finished = run_with_timeout([&] {
            std::vector<std::thread> threads;
            for (int t = 0; t < kThreads; ++t) {
                threads.emplace_back([&, t] {
                    for (int i = 0; i < kIterations; ++i) {
                        if ((t + i) % 2 == 0) {
                            fs::keyed_multi_lock_guard guard(
                                kimix::span<const kimix::string_view>(forward, 2));
                            if (guard.acquired()) {
                                ++counter;
                            }
                        } else {
                            fs::keyed_multi_lock_guard guard(
                                kimix::span<const kimix::string_view>(reverse, 2));
                            if (guard.acquired()) {
                                ++counter;
                            }
                        }
                    }
                });
            }
            for (auto &th : threads) {
                th.join();
            }
        }, 30000);
        expect(finished);
        expect(counter == kThreads * kIterations);
    };

    "keyed_multi_lock_dedup"_test = [] {
        const kimix::string_view dup[3] = {"file:dedup_a", "file:dedup_a", "file:dedup_b"};
        fs::keyed_multi_lock_guard guard(kimix::span<const kimix::string_view>(dup, 3));
        expect(guard.acquired());
        expect(guard.acquired_count() == 2u);
        expect(guard.keys().size() == 2u);
        expect(fs::keyed_lock_registry_size_for_tests() == 2u);
    };

    "keyed_lock_raii_release_on_all_paths"_test = [] {
        auto early_return = [](bool fail) -> bool {
            fs::keyed_lock_guard guard("file:raii_path");
            if (!guard.acquired()) {
                return false;
            }
            if (fail) {
                return false; // early return must release
            }
            return true;
        };
        expect(!early_return(true));
        expect(fs::keyed_lock_registry_size_for_tests() == 0u);
        expect(early_return(false));
        expect(fs::keyed_lock_registry_size_for_tests() == 0u);
        // A second thread can acquire immediately afterwards.
        std::atomic<bool> got{false};
        const bool finished = run_with_timeout([&] {
            fs::keyed_lock_guard guard("file:raii_path");
            got.store(guard.acquired());
        }, 5000);
        expect(finished);
        expect(got.load());
        expect(fs::keyed_lock_registry_size_for_tests() == 0u);
    };

    "keyed_lock_reentrant_reports_error"_test = [] {
        fs::keyed_lock_set_reentrant_probe_for_tests(true);
        {
            fs::keyed_lock_guard outer("file:reentrant_key");
            expect(outer.acquired());
            fs::keyed_lock_guard inner("file:reentrant_key");
            expect(!inner.acquired());
            expect(inner.reentrant_error());
            expect(!outer.reentrant_error());
            expect(outer.acquired());
        }
        expect(fs::keyed_lock_registry_size_for_tests() == 0u);
        {
            fs::keyed_lock_guard again("file:reentrant_key");
            expect(again.acquired());
        }
        fs::keyed_lock_set_reentrant_probe_for_tests(false);
    };

    "keyed_lock_registry_cleanup"_test = [] {
        for (int i = 0; i < 1000; ++i) {
            const std::string key = "file:oneshot_" + std::to_string(i);
            fs::keyed_lock_guard guard(key);
            expect(guard.acquired());
        }
        expect(fs::keyed_lock_registry_size_for_tests() == 0u);
        fs::keyed_lock_registry_reset_for_tests();
        expect(fs::keyed_lock_registry_size_for_tests() == 0u);
    };

    // ------------------------------------------------------------------
    // Atomic write / append / read
    // ------------------------------------------------------------------

    "atomic_write_create_overwrite_binary_empty"_test = [] {
        temp_dir td("atomic_write_basic");
        const path target = td.dir / "file.bin";
        expect(write_path(target, as_bytes("hello")).ok());
        expect(get_file(target) == "hello");
        fs::read_file_result r = fs::read_file_bytes_path(target);
        expect(r.ok());
        expect(kernel_bytes_to_string(r) == "hello");
        fs::file_size_result sz = fs::file_size_path(target);
        expect(sz.ok());
        expect(sz.size == 5u);

        expect(write_path(target, as_bytes("world!")).ok());
        expect(get_file(target) == "world!");
        expect(count_tmp_files(td.dir) == 0);

        std::string binary;
        binary.push_back('\0');
        binary.push_back('\x01');
        binary.push_back('\xFF');
        binary.push_back('\0');
        expect(write_path(target, as_bytes(binary)).ok());
        expect(get_file(target) == binary);
        expect(fs::read_file_bytes_path(target).data.size() == binary.size());

        expect(write_path(target, as_bytes("")).ok());
        expect(get_file(target).empty());
        fs::file_size_result zero = fs::file_size_path(target);
        expect(zero.ok());
        expect(zero.size == 0u);
        expect(count_tmp_files(td.dir) == 0);
        expect(count_entries(td.dir) == 1);
    };

    "atomic_write_missing_parent_not_found"_test = [] {
        temp_dir td("atomic_write_noparent");
        const path target = td.dir / "no_such_dir" / "file.txt";
        fs::fs_result r = write_path(target, as_bytes("x"));
        expect(!r.ok());
        expect(r.status == fs::fs_status::not_found);
        expect(r.native_error != 0u);
        expect(count_tmp_files(td.dir) == 0);
    };

    "atomic_write_target_is_directory_fails_cleanly"_test = [] {
        temp_dir td("atomic_write_isdir");
        const path dir_target = td.dir / "adir";
        std::error_code ec;
        kimix::filesystem::create_directories(dir_target, ec);
        expect(!ec);
        fs::fs_result r =
            write_path(dir_target, as_bytes("data"));
        expect(!r.ok());
        expect(count_tmp_files(td.dir) == 0);
        expect(kimix::filesystem::is_directory(dir_target));
    };

    "atomic_write_invalid_empty_path"_test = [] {
        fs::fs_result r = fs::atomic_write_bytes(kimix::string_view(), as_bytes("x"));
        expect(!r.ok());
        expect(r.status == fs::fs_status::invalid_input);
        fs::read_file_result rr = fs::read_file_bytes(kimix::string_view());
        expect(!rr.ok());
        expect(rr.result.status == fs::fs_status::invalid_input);
    };

#if !defined(KIMIX_PLATFORM_WINDOWS)
    "atomic_write_preserve_mode_posix"_test = [] {
        temp_dir td("atomic_write_mode");
        const path target = td.dir / "mode.txt";
        put_file(target, "old");
        ::chmod(target.c_str(), 0640);
        fs::fs_result r = write_path(target, as_bytes("new"), true);
        expect(r.ok());
        struct stat st;
        expect(::stat(target.c_str(), &st) == 0);
        expect((st.st_mode & 07777) == 0640);
        // preserve_mode=false: temp is created 0600 and is not chmod'ed.
        fs::fs_result r2 =
            write_path(target, as_bytes("new2"), false);
        expect(r2.ok());
        struct stat st2;
        expect(::stat(target.c_str(), &st2) == 0);
        expect((st2.st_mode & 07777) == 0600);
        expect(count_tmp_files(td.dir) == 0);
    };
#endif

    "atomic_write_injected_non_transient_failure"_test = [] {
        temp_dir td("atomic_write_nontransient");
        const path target = td.dir / "keep.txt";
        put_file(target, "old");
        rename_probe probe;
        probe.always_fail = true;
        probe.error = kNonTransientError;
        fs::detail::atomic_write_ops ops;
        ops.rename = &probe_rename;
        ops.sleep_ms = &probe_sleep;
        ops.ctx = &probe;
        uint32_t used = 0;
        fs::fs_result r = fs::detail::atomic_write_bytes_with_ops(
            target, as_bytes("new"), true, &ops, &used);
        expect(!r.ok());
        expect(used == 1u);
        expect(probe.calls == 1);
        expect(probe.sleeps.empty());
        expect(get_file(target) == "old");
        expect(count_tmp_files(td.dir) == 0);
    };

    "atomic_write_injected_retry_succeeds_third"_test = [] {
        temp_dir td("atomic_write_retry_ok");
        const path target = td.dir / "retry.txt";
        put_file(target, "old");
        rename_probe probe;
        probe.fail_first = 2;
        probe.error = kSharingError;
        fs::detail::atomic_write_ops ops;
        ops.rename = &probe_rename;
        ops.sleep_ms = &probe_sleep;
        ops.ctx = &probe;
        uint32_t used = 0;
        fs::fs_result r = fs::detail::atomic_write_bytes_with_ops(
            target, as_bytes("new"), true, &ops, &used);
        expect(r.ok());
        expect(used == 3u);
        expect(probe.calls == 3);
        expect(probe.sleeps.size() == 2u);
        if (probe.sleeps.size() == 2u) {
            expect(probe.sleeps[0] == 20u);
            expect(probe.sleeps[1] == 40u);
        }
        expect(get_file(target) == "new");
        expect(count_tmp_files(td.dir) == 0);
    };

    "atomic_write_injected_exhaustion_five_attempts"_test = [] {
        temp_dir td("atomic_write_exhaust");
        const path target = td.dir / "exhaust.txt";
        put_file(target, "old");
        rename_probe probe;
        probe.always_fail = true;
        probe.error = kSharingError;
        fs::detail::atomic_write_ops ops;
        ops.rename = &probe_rename;
        ops.sleep_ms = &probe_sleep;
        ops.ctx = &probe;
        uint32_t used = 0;
        fs::fs_result r = fs::detail::atomic_write_bytes_with_ops(
            target, as_bytes("new"), true, &ops, &used);
        expect(!r.ok());
        expect(used == 5u);
        expect(probe.calls == 5);
        const std::vector<uint32_t> expected_sleeps = {20u, 40u, 80u, 160u};
        expect(probe.sleeps == expected_sleeps);
        expect(get_file(target) == "old");
        expect(count_tmp_files(td.dir) == 0);
    };

    "atomic_write_injected_short_write_cleanup"_test = [] {
        temp_dir td("atomic_write_short");
        const path target = td.dir / "short.txt";
        put_file(target, "old");
        write_probe wprobe;
        wprobe.mode = 1; // short write
        fs::detail::atomic_write_ops ops;
        ops.write = &probe_write;
        ops.ctx = &wprobe;
        uint32_t used = 0;
        fs::fs_result r = fs::detail::atomic_write_bytes_with_ops(
            target, as_bytes("newcontent"), true, &ops, &used);
        expect(!r.ok());
        expect(r.status == fs::fs_status::io_error);
        expect(wprobe.calls == 1);
        expect(get_file(target) == "old");
        expect(count_tmp_files(td.dir) == 0);

        write_probe wprobe2;
        wprobe2.mode = 2; // hard error
        wprobe2.error = kNonTransientError;
        fs::detail::atomic_write_ops ops2;
        ops2.write = &probe_write;
        ops2.ctx = &wprobe2;
        fs::fs_result r2 = fs::detail::atomic_write_bytes_with_ops(
            target, as_bytes("newcontent"), true, &ops2, &used);
        expect(!r2.ok());
        expect(r2.native_error == kNonTransientError);
        expect(get_file(target) == "old");
        expect(count_tmp_files(td.dir) == 0);
    };

    "atomic_append_existing_and_missing"_test = [] {
        temp_dir td("atomic_append");
        const path existing = td.dir / "append.txt";
        put_file(existing, "abc");
        expect(append_path(existing, as_bytes("def")).ok());
        expect(get_file(existing) == "abcdef");
        expect(append_path(existing, as_bytes("")).ok());
        expect(get_file(existing) == "abcdef");
        expect(count_tmp_files(td.dir) == 0);

        const path missing = td.dir / "created_by_append.txt";
        expect(append_path(missing, as_bytes("xyz")).ok());
        expect(get_file(missing) == "xyz");
        expect(count_tmp_files(td.dir) == 0);

#if !defined(KIMIX_PLATFORM_WINDOWS)
        ::chmod(existing.c_str(), 0644);
        expect(append_path(existing, as_bytes("g")).ok());
        struct stat st;
        expect(::stat(existing.c_str(), &st) == 0);
        expect((st.st_mode & 07777) == 0644);
#endif

        const path dir_target = td.dir / "subdir";
        std::error_code ec;
        kimix::filesystem::create_directories(dir_target, ec);
        fs::fs_result r = append_path(dir_target, as_bytes("x"));
        expect(!r.ok());
        expect(r.status == fs::fs_status::is_directory);
    };

    "atomic_read_statuses"_test = [] {
        temp_dir td("atomic_read");
        const path missing = td.dir / "missing.txt";
        fs::read_file_result rm = fs::read_file_bytes_path(missing);
        expect(!rm.ok());
        expect(rm.result.status == fs::fs_status::not_found);
        expect(rm.result.native_error != 0u);

        const path empty = td.dir / "empty.txt";
        put_file(empty, "");
        fs::read_file_result re = fs::read_file_bytes_path(empty);
        expect(re.ok());
        expect(re.data.empty());

        const path dir_path = td.dir / "adir";
        std::error_code ec;
        kimix::filesystem::create_directories(dir_path, ec);
        fs::read_file_result rd = fs::read_file_bytes_path(dir_path);
        expect(!rd.ok());
        expect(rd.result.status == fs::fs_status::is_directory);

        fs::file_size_result fsm = fs::file_size_path(missing);
        expect(!fsm.ok());
        expect(fsm.result.status == fs::fs_status::not_found);
        fs::file_size_result fsd = fs::file_size_path(dir_path);
        expect(!fsd.ok());
        expect(fsd.result.status == fs::fs_status::is_directory);
    };

    "atomic_write_utf8_wide_path"_test = [] {
        temp_dir td("atomic_write_utf8");
        const char *utf8_name = "t\xC3\xABst_\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E.txt";
        const std::string full = kstr(fs::path_to_utf8(td.dir)) + "/" + utf8_name;
        expect(fs::atomic_write_bytes(kimix::string_view(full.data(), full.size()), as_bytes("payload")).ok());
        path p;
        expect(fs::path_from_utf8_or_narrow(utf8_name, p));
        fs::read_file_result r = fs::read_file_bytes_path(td.dir / p);
        expect(r.ok());
        expect(kernel_bytes_to_string(r) == "payload");
        fs::fs_result app = fs::atomic_append_bytes(kimix::string_view(full.data(), full.size()), as_bytes("+more"));
        expect(app.ok());
        expect(get_file(td.dir / p) == "payload+more");
    };

    // ------------------------------------------------------------------
    // apply_ops
    // ------------------------------------------------------------------

    "apply_copy_creates_parent_overwrites_preserves_mode"_test = [] {
        temp_dir td("apply_copy");
        const path src = td.dir / "src.txt";
        put_file(src, "source-content");
        const path dst = td.dir / "nested" / "deep" / "dst.txt";
        fs::fs_result r = fs::copy_file_atomic_path(src, dst, true);
        expect(r.ok());
        expect(get_file(dst) == "source-content");
        expect(count_tmp_files(dst.parent_path()) == 0);

        put_file(dst, "old-dst");
#if !defined(KIMIX_PLATFORM_WINDOWS)
        ::chmod(dst.c_str(), 0640);
#endif
        fs::fs_result r2 = fs::copy_file_atomic_path(src, dst, true);
        expect(r2.ok());
        expect(get_file(dst) == "source-content");
#if !defined(KIMIX_PLATFORM_WINDOWS)
        struct stat st;
        expect(::stat(dst.c_str(), &st) == 0);
        expect((st.st_mode & 07777) == 0640);
#endif
        const path missing_src = td.dir / "nope.txt";
        fs::fs_result r3 = fs::copy_file_atomic_path(missing_src, dst, true);
        expect(!r3.ok());
        expect(r3.status == fs::fs_status::not_found);
        // Missing destination parent with create_dest_parent=false fails.
        const path dst2 = td.dir / "no_parent" / "dst.txt";
        fs::fs_result r4 = fs::copy_file_atomic_path(src, dst2, false);
        expect(!r4.ok());
        expect(r4.status == fs::fs_status::not_found);
    };

    "apply_remove_file_if_exists"_test = [] {
        temp_dir td("apply_remove");
        const path missing = td.dir / "missing.txt";
        expect(fs::remove_file_if_exists_path(missing).ok());
        const path f = td.dir / "f.txt";
        put_file(f, "x");
        expect(fs::remove_file_if_exists_path(f).ok());
        expect(!kimix::filesystem::exists(f));
        const path dir_path = td.dir / "dir";
        std::error_code ec;
        kimix::filesystem::create_directories(dir_path, ec);
        fs::fs_result r = fs::remove_file_if_exists_path(dir_path);
        expect(!r.ok());
        expect(r.status == fs::fs_status::io_error);
    };

    "apply_copy_delete_batch"_test = [] {
        temp_dir td("apply_batch");
        const path src1 = td.dir / "s1.txt";
        const path src2 = td.dir / "s2.txt";
        put_file(src1, "one");
        put_file(src2, "two");
        const path dst1 = td.dir / "out" / "d1.txt";
        const path dst2 = td.dir / "out" / "d2.txt";
        const path removed = td.dir / "out" / "gone.txt";
        put_file(removed, "bye");

        kimix::vector<fs::apply_op> ops;
        ops.push_back(fs::apply_op{kstrv(kstr(fs::path_to_utf8(src1))),
                                   kstrv(kstr(fs::path_to_utf8(dst1))),
                                   fs::apply_op_kind::copy});
        ops.push_back(fs::apply_op{kstrv(kstr(fs::path_to_utf8(src2))),
                                   kstrv(kstr(fs::path_to_utf8(dst2))),
                                   fs::apply_op_kind::copy});
        ops.push_back(fs::apply_op{kimix::string(), kstrv(kstr(fs::path_to_utf8(removed))),
                                   fs::apply_op_kind::remove});
        fs::fs_result r = fs::apply_copy_delete_batch(
            kimix::span<const fs::apply_op>(ops.data(), ops.size()));
        expect(r.ok());
        expect(get_file(dst1) == "one");
        expect(get_file(dst2) == "two");
        expect(!kimix::filesystem::exists(removed));
        expect(count_tmp_files(dst1.parent_path()) == 0);
    };

    // ------------------------------------------------------------------
    // temp_store
    // ------------------------------------------------------------------

    "temp_store_ids_unique_and_keyed"_test = [] {
        fs::temp_store &store = fs::temp_store::process();
        store.reset_for_tests();
        const uint64_t a = store.next_id();
        const uint64_t b = store.next_id();
        expect(a == 1u);
        expect(b == 2u);

        store.reset_for_tests();
        const uint64_t k1 = store.allocate_keyed("key-a");
        const uint64_t k1_again = store.allocate_keyed("key-a");
        const uint64_t k2 = store.allocate_keyed("key-b");
        expect(k1 == k1_again);
        expect(k1 != k2);
        expect(k1 == 1u);
        expect(k2 == 2u);
        store.reset_for_tests();
        expect(store.next_id() == 1u);

        // Concurrent next_id() uniqueness.
        constexpr int kThreads = 4;
        constexpr int kPerThread = 500;
        std::mutex result_mutex;
        std::set<uint64_t> ids;
        std::vector<std::thread> threads;
        store.reset_for_tests();
        for (int t = 0; t < kThreads; ++t) {
            threads.emplace_back([&] {
                std::vector<uint64_t> local;
                local.reserve(kPerThread);
                for (int i = 0; i < kPerThread; ++i) {
                    local.push_back(store.next_id());
                }
                std::lock_guard<std::mutex> lock(result_mutex);
                ids.insert(local.begin(), local.end());
            });
        }
        for (auto &th : threads) {
            th.join();
        }
        expect(ids.size() == static_cast<size_t>(kThreads * kPerThread));
        // Concurrent allocate_keyed: same key -> same id, distinct keys distinct.
        std::mutex mutex2;
        std::set<uint64_t> same_key_ids;
        std::set<uint64_t> other_ids;
        threads.clear();
        store.reset_for_tests();
        for (int t = 0; t < kThreads; ++t) {
            threads.emplace_back([&, t] {
                const uint64_t same = store.allocate_keyed("shared-key");
                const uint64_t other =
                    store.allocate_keyed(("other-key-" + std::to_string(t)).c_str());
                std::lock_guard<std::mutex> lock(mutex2);
                same_key_ids.insert(same);
                other_ids.insert(other);
            });
        }
        for (auto &th : threads) {
            th.join();
        }
        expect(same_key_ids.size() == 1u);
        expect(other_ids.size() == static_cast<size_t>(kThreads));
        store.reset_for_tests();
    };
}
