/*
 * keyed_lock.cpp — process-wide native keyed lock registry.
 *
 * Internal state guarded by one mutex; per-key entry holds held/owner/waiters
 * and waits on one condition variable. Release notifies one waiter; the entry
 * is erased when no holder and no waiter remain.
 */

#include <runtime/fs/keyed_lock.h>
#include <runtime/fs/fs_types.h>

#include <algorithm>
#include <cassert>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace src_runtime_fs_keyed_lock {

struct lock_entry {
    bool held = false;
    std::thread::id owner{};
    uint32_t waiters = 0;
};

class keyed_lock_registry {
public:
    // Acquires `key`; returns false on same-thread re-acquire (sets
    // *reentrant). Blocks otherwise until the key is owned.
    bool acquire(kimix::string_view key, bool *reentrant) noexcept {
        const std::thread::id me = std::this_thread::get_id();
        kimix::string k(key.data(), key.size());
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            auto it = entries_.find(k);
            if (it == entries_.end()) {
                lock_entry entry;
                entry.held = true;
                entry.owner = me;
                entries_.emplace(k, entry);
                return true;
            }
            if (it->second.held) {
                if (it->second.owner == me) {
                    if (reentrant != nullptr) {
                        *reentrant = true;
                    }
                    return false;
                }
                ++it->second.waiters;
                cv_.wait(lock);
                // The map may have been rehashed while we waited (other keys
                // inserted); re-find by key instead of keeping a reference.
                auto after = entries_.find(k);
                if (after != entries_.end() && after->second.waiters > 0) {
                    --after->second.waiters;
                }
                continue;
            }
            it->second.held = true;
            it->second.owner = me;
            return true;
        }
    }

    void release(kimix::string_view key) noexcept {
        kimix::string k(key.data(), key.size());
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = entries_.find(k);
        if (it == entries_.end()) {
            return;
        }
        it->second.held = false;
        it->second.owner = std::thread::id{};
        if (it->second.waiters == 0) {
            entries_.erase(it);
        } else {
            cv_.notify_one();
        }
    }

    size_t size() noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return entries_.size();
    }

    void reset() noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        entries_.clear();
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    kimix::unordered_map<kimix::string, lock_entry, kimix::string_hash> entries_;
};

keyed_lock_registry &registry() noexcept {
    static keyed_lock_registry instance;
    return instance;
}

bool g_reentrant_probe = false;

bool registry_acquire(kimix::string_view key, bool *reentrant) noexcept {
    return registry().acquire(key, reentrant);
}

void registry_release(kimix::string_view key) noexcept {
    registry().release(key);
}

} // namespace src_runtime_fs_keyed_lock
using namespace src_runtime_fs_keyed_lock;

namespace kimix {
namespace runtime {
namespace fs {

keyed_lock_guard::keyed_lock_guard(kimix::string_view key) noexcept {
    (void)acquire(key);
}

keyed_lock_guard::~keyed_lock_guard() noexcept {
    release();
}

keyed_lock_guard::keyed_lock_guard(keyed_lock_guard &&other) noexcept
    : key_(static_cast<kimix::string &&>(other.key_)),
      owned_(other.owned_),
      reentrant_error_(other.reentrant_error_) {
    other.owned_ = false;
    other.reentrant_error_ = false;
    other.key_.clear();
}

keyed_lock_guard &keyed_lock_guard::operator=(keyed_lock_guard &&other) noexcept {
    if (this != &other) {
        release();
        key_ = static_cast<kimix::string &&>(other.key_);
        owned_ = other.owned_;
        reentrant_error_ = other.reentrant_error_;
        other.owned_ = false;
        other.reentrant_error_ = false;
        other.key_.clear();
    }
    return *this;
}

bool keyed_lock_guard::acquire(kimix::string_view key) noexcept {
    if (owned_) {
        release();
    }
    reentrant_error_ = false;
    key_ = kimix::string(key.data(), key.size());
    bool reentrant = false;
    const bool ok = registry_acquire(view_of(key_), &reentrant);
    if (ok) {
        owned_ = true;
        return true;
    }
    reentrant_error_ = reentrant;
    key_.clear();
    if (reentrant) {
#ifndef NDEBUG
        if (!g_reentrant_probe) {
            assert(false && "keyed_lock_guard: same-thread re-entrant acquisition");
        }
#endif
    }
    return false;
}

void keyed_lock_guard::release() noexcept {
    if (owned_) {
        registry_release(view_of(key_));
        owned_ = false;
    }
    key_.clear();
}

keyed_multi_lock_guard::keyed_multi_lock_guard(
    kimix::span<const kimix::string_view> keys) noexcept {
    kimix::vector<kimix::string> copy;
    copy.reserve(keys.size());
    for (const kimix::string_view k : keys) {
        copy.emplace_back(k.data(), k.size());
    }
    acquire_sorted(copy);
}

keyed_multi_lock_guard::keyed_multi_lock_guard(
    kimix::span<const kimix::string> keys) noexcept {
    acquire_sorted(keys);
}

void keyed_multi_lock_guard::acquire_sorted(
    kimix::span<const kimix::string> keys) noexcept {
    keys_.assign(keys.begin(), keys.end());
    std::sort(keys_.begin(), keys_.end());
    keys_.erase(std::unique(keys_.begin(), keys_.end()), keys_.end());
    acquired_count_ = 0;
    reentrant_error_ = false;
    for (const kimix::string &k : keys_) {
        bool reentrant = false;
        if (!registry_acquire(view_of(k), &reentrant)) {
            if (reentrant) {
                reentrant_error_ = true;
#ifndef NDEBUG
                if (!g_reentrant_probe) {
                    assert(false && "keyed_multi_lock_guard: same-thread re-entrant acquisition");
                }
#endif
            }
            // Release already-acquired keys in reverse order.
            while (acquired_count_ > 0) {
                --acquired_count_;
                registry_release(view_of(keys_[acquired_count_]));
            }
            return;
        }
        ++acquired_count_;
    }
}

keyed_multi_lock_guard::~keyed_multi_lock_guard() noexcept {
    while (acquired_count_ > 0) {
        --acquired_count_;
        registry_release(view_of(keys_[acquired_count_]));
    }
}

size_t keyed_lock_registry_size_for_tests() noexcept {
    return registry().size();
}

void keyed_lock_registry_reset_for_tests() noexcept {
    registry().reset();
}

void keyed_lock_set_reentrant_probe_for_tests(bool enabled) noexcept {
    g_reentrant_probe = enabled;
}

} // namespace fs
} // namespace runtime
} // namespace kimix
