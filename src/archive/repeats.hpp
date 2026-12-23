// Finds long stretches of a group that repeat earlier ones, whatever they contain and however far apart they
// are: other versions of a file, the same picture in several documents, copied folders. They are taken out
// before anything else looks at the data, which saves space and time.
//
// Sampling is separate because it is cheapest while the data is still in the cache from being read.
#pragma once

#include <array>
#include <vector>

#include "archive/index.hpp"
#include "core/pool.hpp"

namespace furl::archive {

inline constexpr u64 kShortestCopy = 512;

class Survey;

class RepeatFinder {
  public:
    // Data is sampled in stretches of kStretch bytes, each once, in any order and by any thread.
    static constexpr usize kStretch = usize{1} << 20;

    explicit RepeatFinder(usize raw_size)
        : size_(raw_size), stretches_((raw_size + kStretch - 1) / kStretch) {}

    [[nodiscard]] usize stretch_count() const noexcept { return stretches_.size(); }
    // Samples stretch `index`. raw[0, end of stretch) is only read inside the stretch, but the last few bytes
    // of it are left out unless the following ones are there as well (`more` bytes are valid behind it).
    void sample(const u8* raw, usize index, usize more);

    struct Repeats {
        // Sorted by target. Targets do not overlap, and every source ends before its target begins.
        std::vector<Copy> copies;
        // Repeats that are left to the lanes, because these make more of them; also sorted by target.
        std::vector<Copy> left;
    };
    // All stretches must have been sampled.
    [[nodiscard]] Repeats find(ByteSpan raw, const Survey& survey, Pool& pool);

  private:
    struct Sample {
        u32 hash;
        u32 at;
    };
    static constexpr u32 kPartitionBits = 6, kPartitions = 1u << kPartitionBits;
    struct Stretch {
        std::vector<Sample> samples;  // grouped by the top bits of the hash
        std::array<u32, kPartitions + 1> bounds{};
    };
    usize size_;
    std::vector<Stretch> stretches_;
};

}  // namespace furl::archive
