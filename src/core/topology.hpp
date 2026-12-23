// The processors this program may use, and which of them share a last-level cache.
#pragma once

#include <vector>

#include "core/base.hpp"

namespace furl {

struct CacheGroup {
    u16 group = 0;  // Windows processor group
    u64 mask = 0;   // logical processors in it
    unsigned threads = 0;
    usize bytes = 0;  // size of the cache
};

// How many logical processors this program may use. People, and programs that keep others in check, limit
// some to a part of them.
[[nodiscard]] unsigned processor_count() noexcept;

// One entry per last-level cache, at least one. Processors outside of any L3 are left out.
[[nodiscard]] const std::vector<CacheGroup>& cache_groups();

// Keeps the calling thread on the processors of a group while it lives.
class StayNear {
  public:
    explicit StayNear(const CacheGroup& g) noexcept;
    ~StayNear();
    StayNear(const StayNear&) = delete;
    StayNear& operator=(const StayNear&) = delete;

  private:
    u64 old_mask_ = 0;
    u16 old_group_ = 0;
    bool changed_ = false;
};

}  // namespace furl
