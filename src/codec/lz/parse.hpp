// What the parsers share: units of price and a few primitives.
#pragma once

#include <array>

#include "codec/lz/lz.hpp"

namespace furl::lz {

// Prices are in 1/16 bit.
inline constexpr u32 kBit = 16;

// log2(x) * 16 for x >= 1, good to about 1/16 bit.
[[nodiscard]] FURL_INLINE constexpr u32 log2_16(u32 x) noexcept {
    const u32 zeros = static_cast<u32>(std::countl_zero(x));
    static constexpr auto kFraction = [] {
        std::array<u8, 64> t{};
        for (int i = 0; i < 64; ++i) {
            // log2(1 + i/64) by repeated squaring
            double v = 1.0 + i / 64.0, r = 0, bit = 0.5;
            for (int k = 0; k < 12; ++k) {
                v *= v;
                if (v >= 2) {
                    v /= 2;
                    r += bit;
                }
                bit /= 2;
            }
            t[static_cast<usize>(i)] = static_cast<u8>(r * 16 + 0.5);
        }
        return t;
    }();
    return (31 - zeros) * 16 + kFraction[x << zeros >> 25 & 63];
}

// How many bytes from b on, but not beyond b_end, equal those from a on.
[[nodiscard]] FURL_INLINE u32 common_length(const u8* a, const u8* b, const u8* b_end) noexcept {
    const u8* const s = b;
    if FURL_LIKELY (b_end - b >= 8) {
        const u64 x = load<u64>(a) ^ load<u64>(b);
        if FURL_LIKELY (x) return static_cast<u32>(std::countr_zero(x)) >> 3;
        a += 8;
        b += 8;
    }
    while (b_end - b >= 32) {
        const u32 ne = ~static_cast<u32>(
            _mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a)),
                                                   _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b)))));
        if (ne) return static_cast<u32>(b - s) + static_cast<u32>(std::countr_zero(ne));
        a += 32;
        b += 32;
    }
    while (b < b_end && *a == *b) ++a, ++b;
    return static_cast<u32>(b - s);
}

// Takes the sequences of a block as they are decided.
class SequenceSink {
  public:
    virtual void take(std::span<const Sequence> sequences) noexcept = 0;

  protected:
    ~SequenceSink() = default;
};

// Splits [base, base + n) into literals and matches. `before` bytes precede it. Returns the number of
// literals after the last match. ws.literal_prices holds what every byte would cost as a literal after every
// other one, in 1/16 bit, by the two bytes as they lie in memory: the parser makes a first estimate, the sink
// may improve on it. passes(effort) says how often this should be done for the best result; only the last
// pass counts.
[[nodiscard]] u32 parse(const u8* base, u32 n, usize before, std::span<const FarMatch> hints, Effort effort,
                        u32 pass, SequenceSink& sink, Workspace& ws);
[[nodiscard]] constexpr u32 passes(Effort effort) noexcept {
    return effort == Effort::thorough ? 2 : 1;
}

// The parts of it.
void estimate_literal_prices(const u8* p, u32 n, Workspace& ws);
[[nodiscard]] u32 parse_optimal(const u8* base, u32 n, usize before, std::span<const FarMatch> hints,
                                Effort effort, u32 pass, SequenceSink& sink, Workspace& ws);

}  // namespace furl::lz
