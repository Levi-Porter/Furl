// Removes long repeats that a context hash can predict, before the block sort.
//
// At chosen positions the last six bytes select the place where the same six bytes were seen last. If at
// least `min_length` bytes agree from there, they are replaced by an escape and a length; no offset is needed
// because the decoder keeps the same table. This bounds the repeats the sorter has to deal with and shrinks
// its input.
//
// Only about every fourth position is considered, chosen by the four bytes before it, so both sides find the
// same ones and most of the data is merely skimmed. Runs and short periods are always considered.
#pragma once

#include "core/base.hpp"

namespace furl::text {

inline constexpr u32 kLzpShortest = 32;  // smallest usable min_length; multiples of 8 up to 2040

struct LzpWorkspace {
    Buffer<u32> table;
};

// Output never exceeds this (only escapes of the rarest byte expand).
[[nodiscard]] constexpr usize lzp_bound(usize n) noexcept {
    return n + n / 64 + 256;
}

// Returns the output size; two header bytes hold the escape symbol and min_length / 8. `in` must be readable
// kSlack bytes past n.
// With `if_promising` it stops and returns n when the first eighth has shown next to no repeats.
usize lzp_encode(const u8* in, usize n, u32 min_length, u8* out, LzpWorkspace& ws, bool if_promising = false);

// Restores the original into out (at most capacity bytes, kSlack more are clobbered) and returns its size,
// or SIZE_MAX when the input is damaged. `in` must be readable kSlack bytes past n.
[[nodiscard]] usize lzp_decode(const u8* in, usize n, u8* out, usize capacity, LzpWorkspace& ws);

}  // namespace furl::text
