// LZ77 with context-mixed literals, for programs, tokenised text and other data full of repeats.
//
// Data is cut into blocks of about a megabyte that are coded independently, so blocks can be encoded and
// entropy decoded in parallel. Matches may nevertheless reach back to the start of the whole stream:
//
//   Phase 1 (any order)   decode() restores a block except for bytes copied from before the block. Those
//                         read as zero for now, also as context for the literals, which the encoder imitates.
//   Phase 2 (in order)    resolve() repeats the copies of the block once everything before it is complete.
#pragma once

#include <span>
#include <vector>

#include "codec/cdf.hpp"

namespace furl::lz {

inline constexpr usize kMaxBlock = usize{1} << 22;
inline constexpr u32 kMaxDistance = (1u << 30) - 1;

// A repeat of earlier data that the block's own search may miss, found by a global one (far.hpp). A list of
// them is sorted by position.
struct FarMatch {
    u32 at;        // position in the block
    u32 distance;  // from there; may reach before the block
};
// The parser follows a FarMatch backwards for so many bytes: at least that much of the stream must precede
// its source.
inline constexpr u32 kHintReach = 32;

struct Sequence {
    u32 literals;  // coded before the match
    u32 length;    // 0 only for the last one of a block
    u32 distance;
};

// quick: the search of the quick codec, only within a block and without far matches; for blocks up to
// quick::kMaxBlock
enum class Effort : u8 { quick, fast, normal, thorough };

// Working memory of encode() and decode(), sized by the block. Keep it for the next one.
struct Workspace {
    Buffer<Coded> coded;
    Buffer<u8> stream;
    Buffer<u8> models;
    Buffer<u8> known;    // the block as the decoder sees it in phase 1
    Buffer<u32> lit_at;  // the literals of a segment: position, place for their symbols, expected byte
    Buffer<u16> lit_event;
    Buffer<u8> lit_expected;
    Buffer<FarMatch> hints;  // for FarIndex::matches()
    std::vector<Sequence> sequences;
    Buffer<u32> tables;         // of the match finder
    Buffer<u8> search;          // for the cheapest way through the block, or what the quick search finds
    Buffer<u32> pairs;          // how often a byte follows another one
    Buffer<u8> literal_prices;  // what it costs to code it then
};

// Worst case size of encode() output for n input bytes.
[[nodiscard]] constexpr usize bound(usize n) noexcept {
    return n + n / 4 + 1024;
}

// Encodes stream[begin, end). Everything before `begin` may be referenced; the stream must be readable kSlack
// bytes past `end`. Returns the size, or 0 when the block does not shrink enough to fit bound().
usize encode(const u8* stream, usize begin, usize end, std::span<const FarMatch> far, Effort effort, u8* out,
             Workspace& ws);

// Phase 1: restores block[0, n) apart from bytes copied from before the block and lists all copies in
// `copies`. `before` is how much of the stream precedes the block. Writes nothing past the block.
// `needs_resolve` tells whether phase 2 has anything to do.
[[nodiscard]] bool decode(const u8* in, usize in_size, u8* block, usize n, u64 before,
                          std::vector<Sequence>& copies, bool& needs_resolve, Workspace& ws);

// Phase 2: completes the block in place; block - distance must be complete for every copy.
void resolve(u8* block, usize n, std::span<const Sequence> copies) noexcept;

}  // namespace furl::lz
