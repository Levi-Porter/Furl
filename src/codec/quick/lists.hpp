// Lists of bytes, coded with Huffman codes: literals, tokens, distance classes, rests of lengths.
//
// The code for a byte may depend on the byte before it in the list. There are at most eight codes, and a
// table that says which one follows which byte. A list of literals also knows where a run of literals begins:
// the byte before is not a neighbour there, so the first code is reserved for these.
//
// A list is coded as four streams of equal length that are decoded side by side. Each one is written from its
// last byte to its first and read backwards, so that a plain load brings the next bits to the top of a
// register.
#pragma once

#include "codec/quick/format.hpp"
#include "codec/quick/quick.hpp"

namespace furl::quick {

// What a byte's place in the list says about its code: kInside keeps the choice made by the byte before,
// kBreak selects the first code.
inline constexpr u16 kInside = 0x7000, kBreak = 0;

// Space encode_list() may need for n bytes. What it returns is never more than n + 1.
[[nodiscard]] constexpr usize list_space(usize n) noexcept {
    return n + 2048;
}

// `places` may be null: no breaks. Everything must be readable kSlack bytes past its end.
usize encode_list(const u8* list, usize n, const u16* places, u32 contexts, u8* out, Workspace& ws);

// Decodes n bytes to `list`, which has room for kSlack more. Returns the end of the input used, null when it
// is damaged.
const u8* decode_list(const u8* in, const u8* in_end, const u16* places, u8* list, usize n, Workspace& ws);

}  // namespace furl::quick
