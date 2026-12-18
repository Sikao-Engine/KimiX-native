/*
 * temp_store.cpp — process-wide temp id allocation helpers.
 */

#include <runtime/fs/temp_store.h>

#include <mutex>

namespace kimix {
namespace runtime {
namespace fs {

temp_store &temp_store::process() noexcept {
    static temp_store instance;
    return instance;
}

uint64_t temp_store::next_id() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    ++next_;
    return next_;
}

uint64_t temp_store::allocate_keyed(kimix::string_view key) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    kimix::string k(key.data(), key.size());
    auto it = keyed_.find(k);
    if (it != keyed_.end()) {
        return it->second;
    }
    const uint64_t id = ++next_;
    keyed_.emplace(static_cast<kimix::string &&>(k), id);
    return id;
}

void temp_store::reset_for_tests() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    next_ = 0;
    keyed_.clear();
}

} // namespace fs
} // namespace runtime
} // namespace kimix
