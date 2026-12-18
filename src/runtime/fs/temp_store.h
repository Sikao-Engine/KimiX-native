/*
 * temp_store.h — minimal process-wide temp id allocation helpers
 * (kimix::runtime::fs).
 *
 * A reusable kernel only: existing native tools keep their current temp
 * path/display formats unless a byte-identical replacement is proven by the
 * existing goldens. common.py's Python temp allocator and stale-folder
 * cleanup remain Python.
 *
 *   - next_id()          : unique, monotonically increasing id (thread-safe)
 *   - allocate_keyed(key): same key -> same id, new key -> next id
 *   - reset_for_tests()  : clears keyed entries and restarts the counter
 */
#pragma once

#include <core/kimix_core.h>

#include <mutex>

namespace kimix {
namespace runtime {
namespace fs {

class temp_store {
public:
    temp_store() noexcept = default;
    temp_store(const temp_store &) = delete;
    temp_store &operator=(const temp_store &) = delete;

    // Process-wide singleton used by native tools.
    KIMIX_RUNTIME_API static temp_store &process() noexcept;

    KIMIX_RUNTIME_API uint64_t next_id() noexcept;
    KIMIX_RUNTIME_API uint64_t allocate_keyed(kimix::string_view key) noexcept;
    KIMIX_RUNTIME_API void reset_for_tests() noexcept;

private:
    std::mutex mutex_;
    uint64_t next_ = 0;
    kimix::map<kimix::string, uint64_t> keyed_;
};

} // namespace fs
} // namespace runtime
} // namespace kimix
