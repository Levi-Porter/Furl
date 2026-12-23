// Entropy coder for Burrows-Wheeler output.
//
// The transform groups equal bytes, so its output is coded as runs: the byte of the next run, then its
// length. Bytes are predicted by mixing how often they occurred just now, how often lately, and what followed
// the last two runs' bytes before; lengths by what is usual for that byte. The mixing weights adapt as well.
//
// The models learn quickly: cutting a block into independent parts of 1 MB costs about 0.1 %, which is how
// blocks are spread over threads.
#pragma once

#include "codec/cdf.hpp"

namespace furl::runs {

// Scratch memory, reusable between calls.
struct Workspace {
    Buffer<Coded> coded;
    Buffer<u8> stream;
    Buffer<Cdf16> models;
};

// Worst case size of encode() output for n input bytes.
[[nodiscard]] constexpr usize bound(usize n) noexcept {
    return n + n / 3 + 1024;
}

// Codes data[0, n) into out (at least bound(n) bytes) and returns the number of bytes used, or 0 when the
// result would not fit the bound (store the data then). `data` must be readable kSlack bytes past its end.
usize encode(const u8* data, usize n, u8* out, Workspace& ws);

// Restores exactly n bytes and writes nothing past them; `in` must be readable kSlack bytes past its end.
// False when the input is damaged.
[[nodiscard]] bool decode(const u8* in, usize in_size, u8* out, usize n, Workspace& ws);

}  // namespace furl::runs
