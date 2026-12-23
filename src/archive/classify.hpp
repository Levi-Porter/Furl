// Tells what kind of data something is, to pick the way it is compressed.
#pragma once

#include "archive/index.hpp"
#include "codec/bwt/bwt.hpp"
#include "codec/lz/lz.hpp"
#include "codec/runs/run_coder.hpp"
#include "codec/samples/samples.hpp"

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
// First look at up to a few hundred kilobytes, readable kSlack bytes past their end, from byte statistics.
[[nodiscard]] Impression look_at(ByteSpan data);

struct FilePart;

// First look at all of a group. Stretches are looked at one by one, in any order and from any thread, best
// while their bytes are still in the cache from being read.
class Survey {
  public:
    static constexpr usize kStretch = usize{1} << 20;

    struct Cell {
        u64 offset;  // in the group; cells do not cross borders of stretches
        u32 size;
        Look look = Look::text;
        bool dense = false;
        bool wide = false;
    };
    // Cells end where files do, unless files are tiny.
    Survey(std::span<const FilePart> files, u64 raw_size);
    void look(const u8* raw, usize stretch);

    [[nodiscard]] std::span<const Cell> cells() const noexcept { return cells_; }

  private:
    std::vector<Cell> cells_;
    std::vector<u32> first_;  // of every stretch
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
inline constexpr usize kTrial = 40 * 1024;

struct TrialSpace {
    bwt::Workspace sort;
    runs::Workspace runs;
    lz::Workspace lz;
    samples::Workspace samples;
    Buffer<u8> sample, sorted, out;
};
// Tries `most` bytes from the middle of `data`. `shape` is null unless the data looks like numbers. `effort`:
// with which LZ will work if it is chosen.
[[nodiscard]] Trial try_middle(ByteSpan data, usize most, const samples::Shape* shape, lz::Effort effort,
                               TrialSpace& space);

}  // namespace furl::archive
