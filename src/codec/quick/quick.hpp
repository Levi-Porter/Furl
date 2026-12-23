// The quick codec: LZ77 with static entropy coding, for the fastest level.
//
// Blocks stand alone. A block is cut into segments of 256 KB. The matches of a segment are found first, then
// everything is counted and coded with Huffman codes that hold for the segment. Codes for literals depend on
// the byte before, which matters most where bytes stand for whole words.
#pragma once

#include "core/base.hpp"

namespace furl::quick {

inline constexpr usize kMaxBlock = usize{1} << 20;

// Working memory of encode() and decode(). Keep it for the next block.
struct Workspace {
    Buffer<u32> finder;  // where strings were last seen
    Buffer<u8> parts;    // literals, tokens and so on of a segment
    Buffer<u16> pairs;   // how often a byte follows another one
    Buffer<u16> tables;  // for decoding
};

// Worst case size of encode() output for n input bytes.
[[nodiscard]] constexpr usize bound(usize n) noexcept {
    return n + n / 16 + 4096;
}

// Codes in[0, n), n <= kMaxBlock, into out (at least bound(n) bytes). `in` must be readable kSlack bytes past
// its end. Returns the size, or 0 when the block does not shrink.
usize encode(const u8* in, usize n, u8* out, Workspace& ws);

// Restores exactly n bytes and writes nothing past them; `in` must be readable kSlack bytes past its end.
// False when the input is damaged.
[[nodiscard]] bool decode(const u8* in, usize in_size, u8* out, usize n, Workspace& ws);

}  // namespace furl::quick
