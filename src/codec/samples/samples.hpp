// Codec for rows of numbers that change smoothly: sound, uncompressed pictures, measurements.
//
// Every sample is predicted from its neighbours by a small linear filter that tunes itself while it runs.
// What remains, the prediction error, is coded with models chosen by how large the errors nearby were. This
// is far denser than looking for repeated bytes, which noise destroys, and quicker than sorting.
#pragma once

#include "codec/cdf.hpp"
#include "core/base.hpp"

namespace furl::samples {

inline constexpr usize kMaxBlock = usize{1} << 26;
inline constexpr u32 kMaxChannels = 8;
inline constexpr u32 kMinRow = 32, kMaxRow = 1u << 16;

struct Shape {
    u8 width = 2;           // bytes per sample, 1 or 2
    bool big = false;       // most significant byte first
    bool negative = false;  // two's complement
    u8 channels = 1;        // samples of all channels take turns
    u32 row = 0;            // pictures: samples per channel in a row. 0 for sound and other series
    u32 skip = 0;           // bytes before the first sample

    [[nodiscard]] bool valid() const noexcept {
        return (width == 1 || width == 2) && channels >= 1 && channels <= kMaxChannels &&
               (row == 0 || (row >= kMinRow && row <= kMaxRow)) && skip < 64;
    }
    friend bool operator==(const Shape&, const Shape&) = default;
};

// Looks for samples in a piece of unknown data: how they are stored, where they begin, and how long a row is
// if it is a picture. False when it does not look like samples at all. Takes little time for most other data.
[[nodiscard]] bool guess(ByteSpan data, Shape& shape) noexcept;

struct Workspace {
    Buffer<float> values;  // recent samples, channel by channel
    Buffer<u16> errors;    // sizes of their prediction errors
    Buffer<Coded> coded;
    Buffer<u8> stream;
    Buffer<Cdf16> models;
};

// Worst case size of encode() output for n input bytes.
[[nodiscard]] constexpr usize bound(usize n) noexcept {
    return n + n / 2 + 4096;
}

// Codes data[0, n) into out (at least bound(n) bytes) and returns the number of bytes used, or 0 when the
// result would not fit the bound.
usize encode(const u8* data, usize n, const Shape& shape, u8* out, Workspace& ws);

// Restores exactly n bytes and writes nothing past them; `in` must be readable kSlack bytes past its end.
// False when the input is damaged.
[[nodiscard]] bool decode(const u8* in, usize in_size, u8* out, usize n, const Shape& shape, Workspace& ws);

}  // namespace furl::samples
