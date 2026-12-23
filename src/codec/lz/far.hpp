// Finds distant repeats: for places in a block, the latest earlier place with the same bytes (eight; six and
// twelve if effort is no object), in an earlier block or farther back in the same one than the block's own
// search remembers. Works on the whole stream at once by sorting sampled hashes, so no block needs to index
// what came before it.
#pragma once

#include <vector>

#include "codec/lz/lz.hpp"
#include "core/pool.hpp"

namespace furl::lz {

class FarIndex {
  public:
    // `borders` holds the start of every block and the end of the last one. The stream must be readable
    // kSlack bytes past its end. More effort means more samples: shorter repeats are found, at the price of
    // memory traffic.
    FarIndex(ByteSpan stream, std::span<const usize> borders, Effort effort, Pool& pool, Priority priority);

    // What was found for a block, sorted by position. The result lives in `room` (Workspace has one for it).
    // May be called from any thread.
    [[nodiscard]] std::span<const FarMatch> matches(usize block, Buffer<FarMatch>& room) const;

    // What one part of the search found, block after block.
    struct Finds {
        const FarMatch* matches;
        const u32* first;  // number of the first match of every block, and the end
    };

  private:
    std::vector<Finds> finds_;
    std::vector<usize> ends_;  // of every kind of search in finds_
    std::vector<Buffer<u8>> memory_;
};

// The same with all lists at once. Takes more memory and time than asking for them when they are needed.
void find_far(ByteSpan stream, std::span<const usize> borders, Pool& pool, Priority priority,
              std::vector<std::vector<FarMatch>>& lists);

}  // namespace furl::lz
