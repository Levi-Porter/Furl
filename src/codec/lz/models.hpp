// The adaptive models of the LZ lane and the arithmetic that encoder and decoder share.
//
// All contexts are small on purpose. A block leaves some hundred thousand literals and sequences that a match
// finder could not deal with; large contexts would spend them on learning. Small ones also keep every model
// in the L1 or L2 cache, need no hashing, and make starting a block cheap.
#pragma once

#include <array>

#include "codec/lz/lz.hpp"

namespace furl::lz {

// rANS states: one per kind of symbol, so that the symbols of a sequence overlap in the processor.
enum : u32 { kHigh = 0, kLow = 1, kTokenA = 2, kTokenB = 3, kStates = 4 };

// A literal is coded as two nibbles, each predicted from three sides. "Expected" is the byte that the last
// match would go on with, "above" the one a stride earlier; every segment names the stride that suits it.
struct LiteralModels {
    Cdf16 expected_high[4 * 16];  // place in the literal run (up to 3), expected high nibble
    Cdf16 expected_low[2 *
                       64];  // first of the run or not; expected low nibble, or the high one if that differs
    Cdf16 before_high[256];  // previous byte
    Cdf16 before_low[16 * 16];  // high nibble, high nibble of the previous byte
    Cdf16 above_high[4 * 16];   // alignment, high nibble above
    Cdf16 above_low[4 * 32];    // alignment; low nibble above, or the high one if that differs
};

// Every symbol of a sequence has two models, whose average counts.
struct TokenModels {
    Cdf16 head_length[16 * 8];    // literals (up to 3) and kind of match: last length, last run
    Cdf16 head_kind[8 * 4];       //   last kind, alignment
    Cdf16 run_length[8 * 4];      // three literals and more: last length, kind
    Cdf16 run_run[8 * 4];         //   last run, alignment
    Cdf16 older[1];               // third or fourth last distance
    Cdf16 len_length[4 * 8 * 4];  // match length: kind, last length, alignment
    Cdf16 len_run[4 * 8 * 4];     //   kind, run, alignment
    Cdf16 slot_class[8];          // distance, coarse: length class
    Cdf16 slot_length[32];        //   length
    Cdf16 fine_slot[16];          // distance, finer: coarse part
    Cdf16 fine_class[16 * 8];     //   coarse part, length class
    Cdf16 align_class[8];         // lowest four bits of the distance: length class
    Cdf16 align_place[8];         //   position in the block, modulo eight
    Cdf16 rest[4 * 4];            // short remainders: how many bits, alignment
    Cdf16 more[3];  // logarithm of what exceeds a table: run, length of a new match, of a repeat
};

// Lane 0 of a model is always zero here, and the lane behind the last one belongs to the next model. That
// makes the lower border of symbol 0 come out right without special care; `guard` stands behind the very last
// model.
struct Models {
    LiteralModels lit;
    TokenModels tok;
    Cdf16 guard;
};

// Small numbers get a class of their own, large ones share: 0, 1, 2, 3-4, 5-8, 9-16, 17-32, more.
[[nodiscard]] FURL_INLINE u32 size_class(u32 v) noexcept {
    return v < 3 ? v : v > 32 ? 7 : 2 + log2_floor(v - 1);
}
// The same with single steps up to 8: 9-16, 17-32, more.
[[nodiscard]] FURL_INLINE u32 length_step(u32 v) noexcept {
    return v < 9 ? v : v > 32 ? 11 : 6 + log2_floor(v - 1);
}
[[nodiscard]] FURL_INLINE u32 length_class(u32 len) noexcept {
    return std::min(len, 6u) - 2;
}

// Distances are coded as a slot (logarithm and one more bit), its next two bits, raw bits and four low bits.
struct Slot {
    u32 slot, extra_bits;
};
[[nodiscard]] FURL_INLINE Slot slot_of(u32 d) noexcept {  // d = distance - 1
    if (d < 4) return {d, 0};
    const u32 g = log2_floor(d);
    return {2 * g + (d >> (g - 1) & 1), g - 1};
}

// ---- learning
// --------------------------------------------------------------------------------------------------

// A model moves a part of the way to the symbol that came: v = v * (1 - rate) + target * rate. The second
// product comes from a table.
struct alignas(64) MoveTable {
    static constexpr u32 kRates = 4;  // 1/16, 1/32, 1/64, 1/128
    u16 step[kRates][16][16];
    constexpr MoveTable() : step{} {
        for (u32 r = 0; r < kRates; ++r)
            for (u32 s = 0; s < 16; ++s)
                for (u32 i = 0; i < 16; ++i) step[r][s][i] = static_cast<u16>(i > s ? 32767 >> (4 + r) : 0);
    }
};
inline constexpr MoveTable kMove{};

class Mover {
  public:
    explicit FURL_INLINE Mover(u32 rate) noexcept
        : keep_(_mm256_set1_epi16(static_cast<i16>(65536 - (4096 >> rate)))), step_(kMove.step[rate]) {}
    FURL_INLINE void operator()(Cdf16& m, u32 s) const noexcept {
        m.set(_mm256_add_epi16(_mm256_mulhi_epu16(m.vec(), keep_),
                               _mm256_load_si256(reinterpret_cast<const __m256i*>(step_[s]))));
    }

  private:
    __m256i keep_;
    const u16 (*step_)[16];
};

// Everything learns fast at the beginning of a block and slows down in steps, at the same time for all
// models.
struct Schedule {
    static constexpr u32 kSteps = 4;
    // Number of literals or sequences from which on a step applies.
    static constexpr std::array<u32, kSteps + 1> kFrom{0, 2048, 6144, 14336, ~0u};
};
[[nodiscard]] FURL_INLINE u32 expected_rate(u32 step) noexcept {
    return std::min(step, 1u);
}
[[nodiscard]] FURL_INLINE u32 literal_rate(u32 step) noexcept {
    return step;
}
[[nodiscard]] FURL_INLINE u32 token_rate(u32 step) noexcept {
    return std::min(step, 2u);
}

// ---- mixing weights of the literal models
// ----------------------------------------------------------------------
//
// One step of expectation maximisation, as in Weights in cdf.hpp: every weight moves towards the share its
// model had in the probability of the symbol that came. The two sides keep the result in different shapes:
// the decoder multiplies whole models, the encoder only the two numbers around a symbol it knows.
inline constexpr u32 kWeightEvery = 8;  // literals between two such steps

// c[s] and c[s + 1] of the models, one 32-bit lane each.
[[nodiscard]] FURL_INLINE __m128i borders(const Cdf16& a, const Cdf16& b, const Cdf16& c, u32 s) noexcept {
    return _mm_unpacklo_epi64(_mm_insert_epi32(_mm_cvtsi32_si128(load<i32>(&a.c[s])), load<i32>(&b.c[s]), 1),
                              _mm_cvtsi32_si128(load<i32>(&c.c[s])));
}
[[nodiscard]] FURL_INLINE __m128 equal_weights() noexcept {
    return _mm_setr_ps(1.0f / 3, 1.0f / 3, 1.0f / 3, 0.0f);
}

// w' = (1 - 1/16) w + 1/16 posterior, with a small uniform share that keeps every model alive.
[[nodiscard]] FURL_INLINE __m128 learned(__m128 w, __m128i x, u32 s) noexcept {
    constexpr float kRate = 1.0f / 16, kShare = 0.02f;
    __m128i high = _mm_srli_epi32(x, 16);
    if (s == 15)
        high = _mm_setr_epi32(static_cast<i32>(kProbOne), static_cast<i32>(kProbOne),
                              static_cast<i32>(kProbOne), 0);
    const __m128 p = _mm_cvtepi32_ps(_mm_sub_epi32(high, _mm_and_si128(x, _mm_set1_epi32(0xffff))));
    const __m128 share = _mm_mul_ps(w, p);
    __m128 sum = _mm_add_ps(share, _mm_movehl_ps(share, share));
    sum = _mm_add_ss(_mm_add_ss(sum, _mm_shuffle_ps(sum, sum, 1)), _mm_set_ss(0.01f));
    const __m128 gain = _mm_div_ss(_mm_set_ss(kRate * (1.0f - kShare)), sum);
    return _mm_add_ps(_mm_add_ps(_mm_mul_ps(w, _mm_set1_ps(1.0f - kRate)),
                                 _mm_mul_ps(share, _mm_shuffle_ps(gain, gain, 0))),
                      _mm_mul_ps(equal_weights(), _mm_set1_ps(kRate * kShare)));
}
// As 16-bit factors, truncated so that their sum stays at or below kWeightSum.
[[nodiscard]] FURL_INLINE __m128i factors(__m128 w) noexcept {
    const __m128i q = _mm_cvttps_epi32(_mm_mul_ps(w, _mm_set1_ps(static_cast<float>(kWeightSum - 8))));
    return _mm_packus_epi32(q, q);
}

// ---- a block is a series of segments
// ---------------------------------------------------------------------------
//
// Every segment has a rANS stream of its own:
//   size of the stream (3 bytes), number of sequences (2), literals that follow them (2), stride (1), stream
// A sequence is a literal run, the literals and a match. Runs that do not fit are continued in the next
// segment.
inline constexpr u32 kSegmentHead = 8;
inline constexpr u32 kSegmentEvents = 48 * 1024;  // symbols in a segment, at most
inline constexpr u32 kSequenceEvents = 24;        // symbols a sequence takes at most, apart from its literals
inline constexpr u32 kMaxStride = 32;

inline constexpr u32 kMinMatch = 2;

}  // namespace furl::lz
