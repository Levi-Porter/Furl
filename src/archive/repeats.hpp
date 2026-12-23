// Finds long stretches of a group that repeat earlier ones, whatever they contain and however far apart they
// are: other versions of a file, the same picture in several documents, copied folders. They are taken out
// before anything else looks at the data, which saves space and time.
//
// Sampling is separate because it is cheapest while the data is still in the cache from being read.
#pragma once

#include <algorithm>
#include <array>
#include <span>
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
    // Samples stretch `index`, or as much of it as there are windows, which follow each other.
    struct Window {
        const u8* bytes;
        u64 at;  // in the group
        usize size;
    };
    // `sparse`: a quarter of the usual samples, enough for repeats of a hundred kilobytes and more.
    void sample(usize index, std::span<const Window> windows, bool sparse = false);
    void sample(const u8* raw, usize index) {
        const u64 at = u64{index} * kStretch;
        const Window all{raw + at, at, static_cast<usize>(std::min<u64>(size_ - at, kStretch))};
        sample(index, {&all, 1});
    }

    struct Repeats {
        // Sorted by target. Targets do not overlap, and every source ends before its target begins.
        std::vector<Copy> copies;
        // Repeats that are left to the lanes, because these make more of them; also sorted by target.
        std::vector<Copy> left;
    };
    // Repeats of text are left in as long as a block for sorting sees both, up to `reach`. Farther away they
    // are taken out from `shortest` on.
    struct OfText {
        u64 reach, shortest;
    };
    static constexpr OfText kSmallBlocks{u64{2} << 20, kShortestCopy};
    // The thorough way has larger blocks, and LZ, which sees all of the text there. It finds repeats itself
    // and has less to write down for them.
    static constexpr OfText kOneStream{u64{8} << 20, 2048};
    // All stretches must have been sampled.
    [[nodiscard]] Repeats find(ByteSpan raw, const Survey& survey, const OfText& text, Pool& pool);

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
