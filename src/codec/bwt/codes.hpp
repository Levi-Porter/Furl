// Order-preserving prefix codes for characters given the one before.
//
// A code string compares like the text that it stands for, but 64 bits of it cover 10 to 20 characters rather
// than 8, so that far fewer suffixes agree in their first word.
#pragma once

#include <algorithm>

#include "simd.hpp"

namespace furl::bwt::detail {

struct Codes {
    alignas(64) u32 pair[65536];  // code of a character given the one before, [before | character << 8]
    alignas(64) u32 first[256];   // code of the first character of a key

    // A code of 1 to 26 bits is stored with its length in the top six bits and the code itself left-aligned
    // below. The table has to share the L2 cache with a good deal else, so it should be small.
    static constexpr unsigned kBits = 26;
    static u32 make(u32 bits, unsigned length) { return length << kBits | bits << (kBits - length); }
    static FURL_INLINE unsigned length(u32 code) { return code >> kBits; }
    // Puts a code in front of a code string.
    static FURL_INLINE u64 prepend(u32 code, u64 string) {
        return string >> (code >> kBits) | u64{code} << (64 - kBits);
    }

    // Code string of the suffix at `p`, given the character before it, from that of the suffix one further
    // right.
    [[nodiscard]] FURL_INLINE u64 extend(const u8* p, u64 string) const {
        return prepend(pair[load<u16>(p - 1)], string);
    }
    // A key is the code string of a suffix by itself.
    [[nodiscard]] FURL_INLINE u64 key(u8 character, u64 string) const {
        return prepend(first[character], string);
    }
    [[nodiscard]] u64 lowest_key(u32 a) const { return prepend(first[a], 0); }
    // Smallest and largest key of a suffix that starts with these two characters.
    [[nodiscard]] u64 lowest_key(u32 a, u32 b) const {
        return prepend(first[a], prepend(pair[a | b << 8], 0));
    }
    [[nodiscard]] u64 highest_key(u32 a, u32 b) const {
        return prepend(first[a], prepend(pair[a | b << 8], ~u64{0}));
    }
    // The first two characters of a suffix with this key, the first one in the high byte.
    [[nodiscard]] u32 first_two(u64 key) const {
        u32 a = 0, b = 0;
        for (u32 step = 128; step; step /= 2) a += key >= lowest_key(a + step) ? step : 0;
        for (u32 step = 128; step; step /= 2) b += key >= lowest_key(a, b + step) ? step : 0;
        return a << 8 | b;
    }

    // Evenly spaced stretches of a text.
    struct Sample {
        u32 stretch, count;
        double step;
        [[nodiscard]] u32 at(u32 k) const { return static_cast<u32>(k * step); }
    };
    [[nodiscard]] static Sample sample(u32 n, u32 bytes) {
        const u32 stretch = std::min(512u, n - 1);
        const u32 count = std::max(1u, std::min(bytes, n - 1) / stretch);
        return {stretch, count, count > 1 ? static_cast<double>(n - 1 - stretch) / (count - 1) : 0.0};
    }

    // Finds good codes from a sample of the text, n >= 2. Returns their average length.
    double build(const u8* text, u32 n, u32 (&pairs)[256][256]) {
        std::memset(pairs, 0, sizeof pairs);  // [before][character]
        const Sample from = sample(n, std::max(n / 16, 65536u));
        for (u32 k = 0; k < from.count; ++k) {
            const u8* p = text + from.at(k);
            for (u32 i = 0; i < from.stretch; ++i) ++pairs[p[i]][p[i + 1]];
        }
        u32 single[256] = {};
        for (const auto& row : pairs) {
            for (u32 c = 0; c < 256; ++c) single[c] += row[c];
        }
        u32 weight[258];
        u32 below[257];  // share of characters smaller than c, in 1/1024
        weight[0] = below[0] = 0;
        u32 total = 0;
        for (u32 c = 0; c < 256; ++c) {
            weight[c + 1] = weight[c] + single[c] * 16 + 1;
            total += single[c];
        }
        for (u32 c = 0, sum = 0; c < 256; ++c) {
            sum += single[c];
            below[c + 1] = static_cast<u32>(u64{sum} * 1024 / total);
        }
        split(weight, 256, 10, [&](u32 c, u32 bits, unsigned length) { first[c] = make(bits, length); });

        const u32 unit = total > 2000000 ? 64 : 1024;
        u64 code_length = 0;
        for (u32 before = 0; before < 256; ++before) {
            const u32* const row = pairs[before];
            u32* const codes = pair + before;
            u32 seen = 0, sum = 0;
            for (u32 c = 0; c < 256; ++c) {
                seen += row[c] != 0;
                sum += row[c];
            }
            if (sum < 32) {
                for (u32 c = 0; c < 256; ++c) codes[c << 8] = first[c];
                for (u32 c = 0; c < 256; ++c) code_length += row[c] * length(codes[c << 8]);
                continue;
            }
            // One leaf per character seen here and one for each gap between them. New characters are the more
            // likely the more different ones there are.
            u32 begin[258], leaves = 0;
            const u32 novel = seen * (unit / 64);
            for (u32 c = 0; c < 256; ++leaves) {
                begin[leaves] = c;
                u32 w = row[c] * unit;
                if (row[c++] == 0) {
                    while (c < 256 && row[c] == 0) ++c;
                    w = 1;
                }
                weight[leaves + 1] = weight[leaves] + w + (novel * (below[c] - below[begin[leaves]]) >> 4);
            }
            begin[leaves] = 256;
            split(weight, leaves, 10, [&](u32 leaf, u32 bits, unsigned length) {
                const u32 c = begin[leaf], k = begin[leaf + 1] - c;
                const unsigned extra = static_cast<unsigned>(std::bit_width(k - 1));
                for (u32 i = 0; i < k; ++i) codes[(c + i) << 8] = make(bits << extra | i, length + extra);
            });
            for (u32 c = 0; c < 256; ++c) code_length += row[c] * length(codes[c << 8]);
        }
        return std::max(1.0, static_cast<double>(code_length) / total);
    }

  private:
    // Order-preserving prefix code for `leaves` >= 2 symbols with cumulated weights: split where the halves
    // weigh about the same. From depth `limit` on, split by number, which bounds the length.
    template <class Put>
    static void split(const u32* weight, u32 leaves, unsigned limit, Put put) {
        struct Range {
            u32 bits, low, high, length;
        };
        Range stack[48];
        int top = 0;
        Range r{0, 0, leaves, 0};
        for (;;) {
            while (r.high - r.low > 1) {
                u32 at;
                if (r.length < limit) {
                    // First cut in (low, high) at or above the middle, or the one before if that is closer.
                    const u32 middle = (weight[r.low] + weight[r.high] + 1) / 2;
                    at = r.low + 1;
                    for (u32 rest = r.high - 1 - at; rest;) {
                        const u32 half = (rest + 1) / 2;
                        const bool below = weight[at + half - 1] < middle;
                        at += below ? half : 0;
                        rest = below ? rest - half : half - 1;
                    }
                    if (at > r.low + 1 && middle - weight[at - 1] <= weight[at] - middle) --at;
                } else {
                    at = (r.low + r.high) / 2;
                }
                stack[top++] = {r.bits << 1 | 1, at, r.high, r.length + 1};
                r = {r.bits << 1, r.low, at, r.length + 1};
            }
            put(r.low, r.bits, r.length);
            if (top == 0) return;
            r = stack[--top];
        }
    }
};

}  // namespace furl::bwt::detail
