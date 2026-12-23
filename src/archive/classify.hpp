// Tells what kind of data something is, to pick the way it is compressed.
#pragma once

#include "archive/index.hpp"
#include "codec/bwt/bwt.hpp"
#include "codec/lz/lz.hpp"
#include "codec/quick/quick.hpp"
#include "codec/runs/run_coder.hpp"
#include "codec/samples/samples.hpp"
#include "codec/text/words.hpp"

namespace furl::archive {

inline constexpr usize kCell = 64 * 1024;  // unit of the first look

enum class Look : u8 {
    prose,   // written for people, possibly with some markup
    text,    // source code, logs, numbers written out, dense markup
    binary,  // anything else that can be compressed
    random,  // already compressed or encrypted
};

[[nodiscard]] constexpr bool is_text(Look l) noexcept {
    return l <= Look::text;
}

struct Impression {
    Look look = Look::text;
    // All byte values are about equally frequent: most of it is packed already, if not all.
    bool dense = false;
    bool wide = false;  // text that is in UTF-16, or some of it
};
// First look at up to a few hundred kilobytes, or samples of them, readable kSlack bytes past their end, from
// byte statistics.
[[nodiscard]] Impression look_at(std::span<const ByteSpan> samples);
[[nodiscard]] inline Impression look_at(ByteSpan data) {
    return look_at({&data, 1});
}
// Counts the words of a sample of text, at most text::WordCounter::kMost bytes, readable kSlack bytes past
// their end.
void count_words(ByteSpan sample, Look look, bool wide, text::WordCounter& words);

struct FilePart;

// First look at all of a group. Stretches are looked at one by one, in any order and from any thread, best
// while their bytes are still in the cache from being read.
class Survey {
  public:
    static constexpr usize kStretch = usize{1} << 20;
    static constexpr usize kSample = 8 * 1024;  // an eighth of a cell
    static_assert(kSample <= text::WordCounter::kMost);

    struct Cell {
        u64 offset;  // in the group; cells do not cross borders of stretches
        u32 size;
        Look look = Look::text;
        bool dense = false;
        bool wide = false;
    };
    // Cells end where files do, unless files are tiny. A quick survey takes samples, more of them in small
    // groups.
    Survey(std::span<const FilePart> files, u64 raw_size, bool quick);
    void look(const u8* raw, usize stretch);

    [[nodiscard]] std::span<const Cell> cells() const noexcept { return cells_; }
    // Those that begin in a stretch.
    [[nodiscard]] std::pair<u32, u32> cells_of(usize stretch) const noexcept {
        return {first_[stretch], first_[stretch + 1]};
    }
    // Calls f(offset in the group, size) for the samples of a cell, at most kSample bytes at a time. They
    // are not in the same place in every cell, so that some of them meet when a long stretch repeats another
    // one.
    template <class F>
    void each_sample(u32 number, F&& f) const {
        const Cell& c = cells_[number];
        const u32 parts = (c.size + kSample - 1) / kSample;
        for (u32 k = (number * 0x9E3779B1u >> 29) % std::min(every_, parts); k < parts; k += every_)
            f(c.offset + k * kSample, static_cast<usize>(std::min<u64>(kSample, c.size - k * kSample)));
    }
    // One of so many samples of a cell is looked at: 1, 4 or 8.
    [[nodiscard]] u32 every() const noexcept { return every_; }

  private:
    std::vector<Cell> cells_;
    std::vector<u32> first_;  // of every stretch
    u32 every_ = 1;
};

// What a sample of binary data shrinks to in the different ways.
struct Trial {
    u64 raw = 0, sorted = 0, matched = 0;
    u64 predicted = 0;      // as numbers; equal to raw when that was not tried
    bool hopeless = false;  // not worth packing in any way
    // LZ gains more from the full window than sorting does from full blocks, so it wins near-ties. Next to
    // machine code it always does: programs are full of tables that repeat each other in ways a sample does
    // not show.
    [[nodiscard]] Lane verdict(bool next_to_code) const noexcept {
        if (predicted * 100 < std::min(sorted, matched) * 98) return Lane::samples;
        return !next_to_code && sorted * 100 < matched * 97 ? Lane::table : Lane::code;
    }
};
// Sorting needs a good part of a hundred kilobytes to show what it can do; pictures and sound are known
// sooner.
inline constexpr usize kTrial = 128 * 1024, kShapeTrial = 40 * 1024;

struct TrialSpace {
    bwt::Workspace sort;
    runs::Workspace runs;
    lz::Workspace lz;
    samples::Workspace samples;
    quick::Workspace quick;
    Buffer<u8> sample, sorted, out;
};
// Tries `most` bytes from the middle of `data`. `shape` is null unless the data looks like numbers. `effort`:
// with which LZ will work if it is chosen.
[[nodiscard]] Trial try_middle(ByteSpan data, usize most, const samples::Shape* shape, lz::Effort effort,
                               TrialSpace& space);
// Single ways, for those who are in a hurry. How many bytes the data takes then, at most as many as there
// are: sorted, as numbers, or with the quick search for matches; for data that is `packed` already the quick
// codec shows whether anything can be gained.
[[nodiscard]] u64 try_sorting(ByteSpan data, TrialSpace& space);
[[nodiscard]] u64 try_numbers(ByteSpan data, const samples::Shape& shape, TrialSpace& space);
[[nodiscard]] u64 try_matches(ByteSpan data, bool packed, TrialSpace& space);

}  // namespace furl::archive
