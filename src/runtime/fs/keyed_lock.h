/*
 * keyed_lock.h — process-wide native keyed lock registry for native
 * kimi::builtin_tools native_io tools.
 *
 * NOT exposed to Python: Python tools keep kimi_cli.utils.keyed_lock as their
 * sole authority and call unlocked native leaf kernels while holding it; the
 * native C++ tools coordinate through this registry. A process must not mix
 * both authorities on the same path concurrently (documented assumption).
 *
 * Contract:
 *   - Blocking wait, no timeout/cancellation in C++ (synchronous tools).
 *   - Non-reentrant: requesting a key the calling thread already owns never
 *     deadlocks — the guard records reentrant_error and does not acquire.
 *     Debug builds assert (unless a test probe enabled the hook).
 *   - keyed_multi_lock_guard sorts keys by byte order, deduplicates, acquires
 *     ascending and releases in reverse order (no deadlock across lock
 *     orders, matching Python keyed_locks sorted/dedup order).
 *   - Registry entries are erased when nobody holds or waits for them, so
 *     one-shot paths do not grow unbounded state.
 */
#pragma once

#include <core/kimix_core.h>

namespace kimix {
namespace runtime {
namespace fs {

class keyed_lock_guard {
public:
    keyed_lock_guard() noexcept = default;
    explicit keyed_lock_guard(kimix::string_view key) noexcept;
    ~keyed_lock_guard() noexcept;

    keyed_lock_guard(const keyed_lock_guard &) = delete;
    keyed_lock_guard &operator=(const keyed_lock_guard &) = delete;
    keyed_lock_guard(keyed_lock_guard &&other) noexcept;
    keyed_lock_guard &operator=(keyed_lock_guard &&other) noexcept;

    // Acquire the lock for `key`. Returns true when owned. On a same-thread
    // re-acquire returns false without blocking and sets reentrant_error().
    bool acquire(kimix::string_view key) noexcept;
    void release() noexcept;

    [[nodiscard]] bool acquired() const noexcept { return owned_; }
    [[nodiscard]] bool reentrant_error() const noexcept { return reentrant_error_; }
    [[nodiscard]] const kimix::string &key() const noexcept { return key_; }

private:
    kimix::string key_;
    bool owned_ = false;
    bool reentrant_error_ = false;
};

class keyed_multi_lock_guard {
public:
    explicit keyed_multi_lock_guard(kimix::span<const kimix::string_view> keys) noexcept;
    explicit keyed_multi_lock_guard(kimix::span<const kimix::string> keys) noexcept;
    ~keyed_multi_lock_guard() noexcept;

    keyed_multi_lock_guard(const keyed_multi_lock_guard &) = delete;
    keyed_multi_lock_guard &operator=(const keyed_multi_lock_guard &) = delete;

    [[nodiscard]] bool acquired() const noexcept {
        return acquired_count_ == keys_.size();
    }
    [[nodiscard]] bool reentrant_error() const noexcept { return reentrant_error_; }
    [[nodiscard]] size_t acquired_count() const noexcept { return acquired_count_; }
    [[nodiscard]] const kimix::vector<kimix::string> &keys() const noexcept { return keys_; }

private:
    void acquire_sorted(kimix::span<const kimix::string> keys) noexcept;

    kimix::vector<kimix::string> keys_;
    size_t acquired_count_ = 0;
    bool reentrant_error_ = false;
};

// Test hooks (not used by production callers).
KIMIX_RUNTIME_API size_t keyed_lock_registry_size_for_tests() noexcept;
KIMIX_RUNTIME_API void keyed_lock_registry_reset_for_tests() noexcept;
// Enables/disables the debug-build assert on reentrant acquisition so the
// reentrancy test can exercise the error path in debug builds too.
KIMIX_RUNTIME_API void keyed_lock_set_reentrant_probe_for_tests(bool enabled) noexcept;

} // namespace fs
} // namespace runtime
} // namespace kimix
