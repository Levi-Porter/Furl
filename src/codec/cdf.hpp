// Adaptive 16-symbol models and the rANS coder that codes with them.
//
// A model is sixteen 16-bit cumulative probabilities, one AVX2 register. Decoding compares all of them at
// once, updating moves all of them at once, and several models are mixed by adding weighted registers, so a
// prediction from many contexts costs a handful of instructions per 4-bit symbol.
#pragma once

#include "core/base.hpp"

namespace furl {

inline constexpr int kProbBits = 15;
inline constexpr u32 kProbOne = 1u << kProbBits;

// c[i] = P(symbol < i) * 32768 for i = 1..15. Lane 0 would always be 0; it is used as a gauge of how much the
// model has seen instead (it drifts from 0 towards 32767 with every update) and is masked out when mixing.
struct alignas(32) Cdf16 {
    u16 c[16];

    void reset() noexcept {
        for (int i = 0; i < 16; ++i) c[i] = static_cast<u16>(i * 2048);
    }
    [[nodiscard]] FURL_INLINE __m256i vec() const noexcept {
        return _mm256_load_si256(reinterpret_cast<const __m256i*>(c));
    }
    FURL_INLINE void set(__m256i v) noexcept { _mm256_store_si256(reinterpret_cast<__m256i*>(c), v); }
};

// Models for one byte coded as two nibbles.
struct CdfByte {
    Cdf16 high;
    Cdf16 low[16];
};

template <class T>
void reset_models(T& t) noexcept {
    static_assert(sizeof(T) % sizeof(Cdf16) == 0);
    auto* m = reinterpret_cast<Cdf16*>(&t);
    for (usize i = 0; i < sizeof(T) / sizeof(Cdf16); ++i) m[i].reset();
}

// Smallest probability any symbol can get after mixing, in 1/32768.
inline constexpr u32 kFloor = 16;
// Weights of a mix must sum to this, which leaves exactly the room the floor needs.
inline constexpr u32 kWeightSum = 65536 - 2 * 16 * kFloor;

namespace detail {
struct alignas(32) StepTable {
    u16 t[16][16];
    constexpr StepTable() : t{} {
        for (int s = 0; s < 16; ++s)
            for (int i = 0; i < 16; ++i) t[s][i] = (i > s || i == 0) ? 32767 : 0;
    }
};
inline constexpr StepTable kStep{};  // where a model drifts to after seeing symbol s

struct alignas(32) RampTable {
    u16 add[16];
    u16 mask[16];
    constexpr RampTable() : add{}, mask{} {
        for (int i = 0; i < 16; ++i) {
            add[i] = static_cast<u16>(i * kFloor);
            mask[i] = i ? 0xffff : 0;
        }
    }
};
inline constexpr RampTable kRamp{};

// Adaptation shift by gauge / 1024: quick first steps, then the model's own steady rate.
struct RateTable {
    u8 t[32];
    constexpr explicit RateTable(int steady) : t{} {
        for (int i = 0; i < 32; ++i) {
            const int r = i < 8 ? 1 : i < 22 ? 2 : i < 26 ? 3 : i < 29 ? 4 : i < 30 ? 5 : 7;
            t[i] = static_cast<u8>(r < steady ? r : steady);
        }
    }
};
template <int Steady>
inline constexpr RateTable kRate{Steady};
}  // namespace detail

[[nodiscard]] FURL_INLINE __m256i step(u32 s) noexcept {
    return _mm256_load_si256(reinterpret_cast<const __m256i*>(detail::kStep.t[s]));
}
// Adds the probability floor and clears lane 0.
[[nodiscard]] FURL_INLINE __m256i with_floor(__m256i v) noexcept {
    v = _mm256_add_epi16(v, _mm256_load_si256(reinterpret_cast<const __m256i*>(detail::kRamp.add)));
    return _mm256_and_si256(v, _mm256_load_si256(reinterpret_cast<const __m256i*>(detail::kRamp.mask)));
}
// Constant adaptation rate.
template <int Rate>
FURL_INLINE void adapt(Cdf16& m, u32 s) noexcept {
    const __m256i v = m.vec();
    m.set(_mm256_add_epi16(v, _mm256_srai_epi16(_mm256_sub_epi16(step(s), v), Rate)));
}
// Fast start, then `Steady`.
template <int Steady>
FURL_INLINE void adapt_warm(Cdf16& m, u32 s) noexcept {
    const __m256i v = m.vec();
    const __m128i r = _mm_cvtsi32_si128(detail::kRate<Steady>.t[m.c[0] >> 10]);
    m.set(_mm256_add_epi16(v, _mm256_sra_epi16(_mm256_sub_epi16(step(s), v), r)));
}

// ---- mixing
// ---------------------------------------------------------------------------------------------------

// Weights of up to four models, learned from which of them predicts best.
//
// The update is one step of expectation maximisation for a mixture: every weight moves towards the share its
// model had in the probability of the symbol that came. Weights therefore stay positive and keep their sum
// without any clamping. Single precision IEEE operations are exactly specified, so encoder and decoder agree
// on any machine.
template <int N>
class Weights {
    static_assert(N >= 2 && N <= 4);

  public:
    void reset() noexcept { assign(_mm_set1_ps(1.0f / N)); }

    // w' = (1 - 1/2^Rate) w + 1/2^Rate * posterior, with a small uniform share that keeps every model alive.
    template <int Rate>
    FURL_INLINE void learn(const Cdf16* const (&m)[N], u32 s) noexcept {
        constexpr float kRate = 1.0f / (1 << Rate), kShare = 0.02f;
        // c[s] and c[s + 1] of every model in one 32-bit lane each; the borders are 0 and 32768 by definition
        __m128i x = _mm_cvtsi32_si128(load<i32>(&m[0]->c[s]));
        x = _mm_insert_epi32(x, load<i32>(&m[1]->c[s]), 1);
        if constexpr (N > 2) x = _mm_insert_epi32(x, load<i32>(&m[2]->c[s]), 2);
        if constexpr (N > 3) x = _mm_insert_epi32(x, load<i32>(&m[3]->c[s]), 3);
        const u32 keep = s == 0 ? 0xffff0000u : s == 15 ? 0x0000ffffu : 0xffffffffu;
        x = _mm_and_si128(x, _mm_set1_epi32(static_cast<i32>(keep)));
        x = _mm_or_si128(x, _mm_set1_epi32(s == 15 ? static_cast<i32>(0x80000000u) : 0));
        const __m128 p =
            _mm_cvtepi32_ps(_mm_sub_epi32(_mm_srli_epi32(x, 16), _mm_and_si128(x, _mm_set1_epi32(0xffff))));
        const __m128 share = _mm_mul_ps(f_, p);
        __m128 sum = _mm_add_ps(share, _mm_movehl_ps(share, share));
        sum = _mm_add_ss(_mm_add_ss(sum, _mm_shuffle_ps(sum, sum, 1)), _mm_set_ss(0.01f));
        const __m128 gain = _mm_div_ss(_mm_set_ss(kRate * (1.0f - kShare)), sum);
        const __m128 w = _mm_add_ps(_mm_add_ps(_mm_mul_ps(f_, _mm_set1_ps(1.0f - kRate)),
                                               _mm_mul_ps(share, _mm_shuffle_ps(gain, gain, 0))),
                                    _mm_set1_ps(kRate * kShare / N));
        assign(w);
    }
    [[nodiscard]] FURL_INLINE __m256i operator[](int i) const noexcept { return w_[i]; }

  private:
    FURL_INLINE void assign(__m128 w) noexcept {
        f_ = w;
        // truncation keeps the sum at or below kWeightSum
        const __m128i q = _mm_cvttps_epi32(_mm_mul_ps(w, _mm_set1_ps(static_cast<float>(kWeightSum - 8))));
        const __m128i narrow = _mm_packus_epi32(q, q);
        w_[0] = _mm256_broadcastw_epi16(narrow);
        w_[1] = _mm256_broadcastw_epi16(_mm_srli_si128(narrow, 2));
        if constexpr (N > 2) w_[2] = _mm256_broadcastw_epi16(_mm_srli_si128(narrow, 4));
        if constexpr (N > 3) w_[3] = _mm256_broadcastw_epi16(_mm_srli_si128(narrow, 6));
    }
    __m256i w_[N];  // ready to multiply with
    __m128 f_;
};

template <int N>
[[nodiscard]] FURL_INLINE __m256i mix(const Cdf16* const (&m)[N], const Weights<N>& w) noexcept {
    __m256i sum = _mm256_mulhi_epu16(m[0]->vec(), w[0]);
    for (int i = 1; i < N; ++i) sum = _mm256_add_epi16(sum, _mm256_mulhi_epu16(m[i]->vec(), w[i]));
    return with_floor(sum);
}
[[nodiscard]] FURL_INLINE __m256i alone(const Cdf16& m) noexcept {
    return with_floor(_mm256_mulhi_epu16(m.vec(), _mm256_set1_epi16(static_cast<i16>(kWeightSum))));
}

// ---- rANS: 32-bit states, 16-bit renormalisation, 15-bit probabilities
// ----------------------------------------
//
// Several states share one stream. Which state codes which symbol is fixed by the format of the stream, so
// the processor can work on several symbols at once.

inline constexpr u32 kRansLow = 1u << 16;

template <int States>
class RansReader {
  public:
    // The input must be readable kSlack bytes past `end`.
    [[nodiscard]] bool init(const u8* p, const u8* end) noexcept {
        if (static_cast<usize>(end - p) < 4 * States) return false;
        for (int i = 0; i < States; ++i) x_[i] = load<u32>(p + 4 * i);
        p_ = p + 4 * States;
        end_ = end;
        return true;
    }
    template <int State>
    [[nodiscard]] FURL_INLINE u32 decode(__m256i dist) noexcept {
        const u32 x = x_[State];
        const u32 v = x & (kProbOne - 1);
        const __m256i gt = _mm256_cmpgt_epi16(dist, _mm256_set1_epi16(static_cast<i16>(v)));
        const u32 s = (static_cast<u32>(_tzcnt_u32(static_cast<u32>(_mm256_movemask_epi8(gt)))) >> 1) -
                      1;  // no lane above: 32/2 - 1
        alignas(32) u16 c[18];
        _mm256_store_si256(reinterpret_cast<__m256i*>(c), dist);
        c[16] = static_cast<u16>(kProbOne);
        const u32 start = c[s];
        refill<State>((c[s + 1] - start) * (x >> kProbBits) + v - start);
        return s;
    }
    // n raw bits, n <= 15
    template <int State>
    [[nodiscard]] FURL_INLINE u32 bits(u32 n) noexcept {
        const u32 x = x_[State];
        refill<State>(x >> n);
        return x & ((1u << n) - 1);
    }
    // True once more input was used than there is. Check at least every 16 symbols: the reads stay inside the
    // slack.
    [[nodiscard]] FURL_INLINE bool overrun() const noexcept { return p_ > end_; }
    [[nodiscard]] bool finished_cleanly() const noexcept {
        bool ok = p_ == end_;
        for (u32 x : x_) ok &= x == kRansLow;
        return ok;
    }

  private:
    template <int State>
    FURL_INLINE void refill(u32 x) noexcept {
        const u32 more = x << 16 | load<u16>(p_);
        const bool need = x < kRansLow;
        x_[State] = need ? more : x;
        p_ += 2 * static_cast<usize>(need);
    }
    u32 x_[States];
    const u8* p_ = nullptr;
    const u8* end_ = nullptr;
};

// Coded symbols are collected first because rANS writes back to front.
struct Coded {
    u32 v;  // start | freq << 15 | state << 30; for raw bits: value | (kRaw + count) << 15 | state << 30

    static constexpr u32 kRaw =
        0x7ff0;  // real frequencies stay below: the floor keeps 15 * kFloor for the others
};

template <int States>
class Collector {
  public:
    static_assert(States <= 4);
    void start(Coded* p) noexcept { begin_ = p_ = p; }
    template <int State>
    FURL_INLINE void put(__m256i dist, u32 s) noexcept {
        alignas(32) u16 c[18];
        _mm256_store_si256(reinterpret_cast<__m256i*>(c), dist);
        c[16] = static_cast<u16>(kProbOne);
        const u32 start = c[s];
        (p_++)->v = start | (c[s + 1] - start) << 15 | static_cast<u32>(State) << 30;
    }
    template <int State>
    FURL_INLINE void bits(u32 v, u32 n) noexcept {
        (p_++)->v = v | (Coded::kRaw + n) << 15 | static_cast<u32>(State) << 30;
    }
    [[nodiscard]] usize size() const noexcept { return static_cast<usize>(p_ - begin_); }
    [[nodiscard]] static constexpr usize worst_bytes(usize symbols) noexcept {
        return 2 * symbols + 4 * States + 2;
    }

    // Writes the stream so that it ends at `end`; returns its first byte. Starts over afterwards.
    u8* flush(u8* end) noexcept {
        u32 x[4] = {kRansLow, kRansLow, kRansLow, kRansLow};
        for (const Coded* q = p_; q != begin_;) {
            const u32 v = (--q)->v;
            const u32 f = v >> 15 & 0x7fff, start = v & 0x7fff;
            u32& state = x[v >> 30];
            u32 y = state;
            if FURL_LIKELY (f < Coded::kRaw) {
                const bool spill = y >= static_cast<u64>(f) << 17;
                store<u16>(end - 2, static_cast<u16>(y));
                end -= 2 * static_cast<usize>(spill);
                y = spill ? y >> 16 : y;
                state = y + start + (y / f) * (kProbOne - f);
            } else {
                const u32 n = f - Coded::kRaw;
                if (n && y >= 1u << (32 - n)) {
                    end -= 2;
                    store<u16>(end, static_cast<u16>(y));
                    y >>= 16;
                }
                state = y << n | start;
            }
        }
        end -= 4 * States;
        for (int i = 0; i < States; ++i) store<u32>(end + 4 * i, x[i]);
        p_ = begin_;
        return end;
    }

  private:
    Coded* begin_ = nullptr;
    Coded* p_ = nullptr;
};

}  // namespace furl
