// What encoder and decoder of the quick codec share.
#pragma once

#include <array>

#include "core/base.hpp"

namespace furl::quick {

inline constexpr usize kSegment = usize{1} << 18;

FURL_INLINE __m256i load256(const void* p) noexcept {
    return _mm256_loadu_si256(static_cast<const __m256i*>(p));
}
FURL_INLINE void store256(void* p, __m256i v) noexcept {
    _mm256_storeu_si256(static_cast<__m256i*>(p), v);
}

// ---- sequences
// --------------------------------------------------------------------------------------------------
//
// A segment is a list of sequences: some literals, then a copy of earlier data. One byte, the token, holds
// both lengths if they are short, and where the distance comes from: a new one or one of the last three.

enum Source : u8 { kNew, kLast, kSecond, kThird };

inline constexpr u32 kMinMatch = 3;   // with a new distance
inline constexpr u32 kMinRepeat = 2;  // with an old one

struct Token {
    u8 literals;
    u8 length;
    u8 source;
    u8 more;  // 1: more literals, 2: longer; the rests are in lists of their own
};

// Tokens by source: how many literals and lengths have a code of their own; the last of each means "more".
struct TokenGroup {
    u8 first, literals, lengths, shortest;
};
inline constexpr TokenGroup kGroups[4] = {
    {0, 8, 16, kMinMatch}, {128, 8, 8, kMinRepeat}, {192, 4, 8, kMinRepeat}, {224, 4, 8, kMinRepeat}};

inline constexpr std::array<Token, 256> kTokens = [] {
    std::array<Token, 256> t{};
    for (u32 s = 0; s < 4; ++s) {
        const TokenGroup& g = kGroups[s];
        for (u32 l = 0; l < g.literals; ++l)
            for (u32 m = 0; m < g.lengths; ++m)
                t[g.first + m * g.literals + l] = {
                    static_cast<u8>(l), static_cast<u8>(g.shortest + m), static_cast<u8>(s),
                    static_cast<u8>((l + 1 == g.literals ? 1 : 0) | (m + 1 == g.lengths ? 2 : 0))};
    }
    return t;
}();

// Rests of lengths take one byte. This value means that three more follow with the real one.
inline constexpr u32 kLongRest = 255;

// Distances: the lowest two bits and the number of bits above them make a class, the bits below the top one
// follow as they are. Distances in tables and programs are often multiples of four.
struct Distance {
    u32 base;
    u32 bits;
};
inline constexpr u32 kDistanceClasses = 4 + 18 * 4;
[[nodiscard]] FURL_INLINE u32 distance_class(u32 d) noexcept {
    const u32 high = d >> 2;
    return high ? 4 + log2_floor(high) * 4 + (d & 3) : d;
}
inline constexpr std::array<Distance, 256> kDistances = [] {
    std::array<Distance, 256> t{};  // base 0, an impossible distance, for classes that do not exist
    for (u32 c = 0; c < kDistanceClasses; ++c)
        t[c] = c < 4 ? Distance{c, 0} : Distance{4u << ((c - 4) / 4) | (c & 3), (c - 4) / 4};
    return t;
}();

// ---- lists of bytes
// ---------------------------------------------------------------------------------------------

inline constexpr u32 kMaxBits = 10;  // longest code
inline constexpr u32 kTableSize = 1u << kMaxBits;
inline constexpr u32 kMaxContexts = 8, kTokenContexts = 4;
inline constexpr u32 kStreams = 4;

enum ListMode : u8 { kPlain, kConstant, kCoded };  // kCoded + number of contexts - 1

}  // namespace furl::quick
