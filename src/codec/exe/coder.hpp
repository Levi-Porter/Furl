// Adaptive coding of 4-bit symbols: rANS driven by 16-way cumulative tables that are searched, mixed and
// updated with single AVX2 instructions.
//
// All field models are written once, as templates over a port: SymbolSink records symbols (the encoder),
// SymbolSource decodes them. Both adapt the tables in exactly the same way. Models work on a copy of the
// port, so that its state can stay in registers.
#pragma once

#include <algorithm>
#include <array>
#include <vector>

#include "bits.hpp"

namespace furl::exe::detail {

inline constexpr unsigned kProbBits = 15;
inline constexpr u32 kProbOne = 1u << kProbBits;
inline constexpr u32 kStateMin = 1u << 16;  // rANS state lives in [2^16, 2^32), refilled 16 bits at a time

namespace tables {

struct alignas(32) Lanes {
    std::array<u16, 16> v;
    [[nodiscard]] FURL_INLINE __m256i get() const noexcept {
        return _mm256_load_si256(reinterpret_cast<const __m256i*>(v.data()));
    }
};

// Where a table moves when symbol s was seen. Every symbol keeps at least kFloor / 32768, so all frequencies
// stay positive (rounding in the update never closes a gap completely). The gauge moves towards 65535.
inline constexpr unsigned kFloor = 2;
alignas(64) inline constexpr std::array<Lanes, 16> kTarget = [] {
    std::array<Lanes, 16> t{};
    for (unsigned s = 0; s < 16; ++s) {
        for (unsigned i = 0; i < 15; ++i) {
            t[s].v[i] = static_cast<u16>(i < s ? (i + 1) * kFloor : kProbOne - (15 - i) * kFloor);
        }
        t[s].v[15] = 0xFFFF;
    }
    return t;
}();

// Learning rate by gauge. A table starts as a plain average of the n symbols seen so far, with rate
// 1 / (n + 1.5), which leaves the gauge (n + 0.5) / 0.5 times closer to its end; later the rate is constant.
template <unsigned Limit>
alignas(64) inline constexpr std::array<u16, 64> kRate = [] {
    std::array<u16, 64> r{};
    for (unsigned i = 0; i < 64; ++i) {
        const unsigned left = 2 * (64 - i) - 1;  // in 1/128 of the way, middle of the step
        const unsigned rate = kProbOne * left / (64 + left);
        r[i] = static_cast<u16>(i == 63 || rate < kProbOne / Limit ? kProbOne / Limit : rate);
    }
    return r;
}();

inline constexpr Lanes kFlat = [] {
    Lanes n{};
    for (unsigned i = 0; i < 16; ++i) n.v[i] = static_cast<u16>((i + 1) * 2048);
    return n;
}();
inline constexpr Lanes kKeep = {{0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF,
                                 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0x8000}};

}  // namespace tables

// Cumulative distribution over 16 symbols: lane i < 15 holds P(symbol <= i) in 1/32768. The last one would
// always be 32768. Its top bit is set, which makes it negative as a signed number; the search relies on that.
// The other bits are a gauge: they grow with every symbol seen and control the learning rate.
struct Nibble {
    tables::Lanes lanes;

    void reset() noexcept { lanes = tables::kFlat; }
    [[nodiscard]] FURL_INLINE __m256i get() const noexcept { return lanes.get(); }
    template <unsigned Limit>
    FURL_INLINE void learn(unsigned symbol) noexcept {
        const u16 rate = tables::kRate<Limit>[lanes.v[15] >> 9 & 63];
        const __m256i now = lanes.get();
        const __m256i step = _mm256_mulhrs_epi16(_mm256_sub_epi16(tables::kTarget[symbol].get(), now),
                                                 _mm256_set1_epi16(static_cast<short>(rate)));
        _mm256_store_si256(reinterpret_cast<__m256i*>(lanes.v.data()), _mm256_add_epi16(now, step));
    }
};

#ifdef FURL_EXE_TRAIN  // hook for bench/exe/exe_train.cpp, which makes the starting tables
void note_symbol(const Nibble* table, unsigned symbol);
#endif

// A group of N adaptive tables. About `Limit` symbols are averaged before old ones start to fade.
template <std::size_t N, unsigned Limit = 60>
class NibbleSet {
  public:
    [[nodiscard]] FURL_INLINE __m256i get(std::size_t i) const noexcept { return table_[i].get(); }
    FURL_INLINE void learn(std::size_t i, unsigned symbol) noexcept {
#ifdef FURL_EXE_TRAIN
        note_symbol(&table_[i], symbol);
#endif
        table_[i].template learn<Limit>(symbol);
    }

  private:
    std::array<Nibble, N> table_;
};

FURL_INLINE __m256i average(__m256i a, __m256i b) noexcept {
    return _mm256_avg_epu16(a, b);
}

// Encoder side: keeps the interval of every symbol. rANS runs backwards, so the bytes are made at the end.
class SymbolSink {
  public:
    static constexpr bool kDecode = false;

    // A copy that models write to directly. Room for `symbols` more must have been made.
    class Cursor {
      public:
        static constexpr bool kDecode = false;
        FURL_INLINE unsigned code(__m256i cdf, unsigned symbol) noexcept {
            alignas(32) u16 bounds[32];
            bounds[15] = 0;
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(bounds + 16),
                                _mm256_and_si256(cdf, tables::kKeep.get()));
            const u32 low = bounds[15 + symbol], high = bounds[16 + symbol];
            *next_++ = low | (high - low) << 16;
            return symbol;
        }
        // 1 to 15 bits that are not worth modelling.
        FURL_INLINE u32 raw(u32 value, unsigned n) noexcept {
            *next_++ = value << (kProbBits - n) | 1u << (kProbBits - n + 16);
            return value;
        }

      private:
        friend SymbolSink;
        u32* next_;
    };

    void clear() noexcept { size_ = 0; }
    [[nodiscard]] bool empty() const noexcept { return size_ == 0; }
    [[nodiscard]] Cursor open(std::size_t symbols) {
        if (intervals_.capacity() < size_ + symbols)
            intervals_.grow(std::max(size_ + symbols, kFirstCapacity), size_);
        Cursor c;
        c.next_ = intervals_.data() + size_;
        return c;
    }
    void close(const Cursor& c) noexcept { size_ = static_cast<std::size_t>(c.next_ - intervals_.data()); }

    // The coded stream: the initial state (4 bytes), then 16-bit words. It is written downwards from `end`,
    // as the symbols are coded last to first; returns where it begins. Takes at most max_size() bytes.
    u8* finish(u8* end) const noexcept;
    [[nodiscard]] std::size_t max_size() const noexcept { return 4 + 2 * size_; }

  private:
    static constexpr std::size_t kFirstCapacity = std::size_t{1} << 17;  // enough for 1 MB of code
    Buffer<u32> intervals_;                                              // lower bound | frequency << 16
    std::size_t size_ = 0;
};

// Decoder side. Reads past the end of the stream repeat its end and are noticed by finished().
class SymbolSource {
  public:
    static constexpr bool kDecode = true;
    using Cursor = SymbolSource;

    // `data` needs two readable bytes after its end.
    [[nodiscard]] bool start(const u8* data, std::size_t size) noexcept {
        if (size < 4 || size % 2 != 0) return false;
        state_ = load<u32>(data);
        next_ = data + 4;
        end_ = data + size;
        return state_ >= kStateMin;
    }
    // True when exactly the whole stream was used. A cheap integrity check, not a checksum.
    [[nodiscard]] bool finished() const noexcept { return next_ == end_ && state_ == kStateMin; }

    [[nodiscard]] Cursor open(std::size_t) const noexcept { return *this; }
    void close(const Cursor& c) noexcept { *this = c; }

    FURL_INLINE unsigned code(__m256i cdf, unsigned = 0) noexcept {
        const u32 slot = state_ & (kProbOne - 1);
        const __m256i above = _mm256_cmpgt_epi16(cdf, _mm256_set1_epi16(static_cast<short>(slot)));
        // Lane 15 is negative and never "above"; bit 30 stands in for it.
        const u32 mask = static_cast<u32>(_mm256_movemask_epi8(above)) | 1u << 30;
        const unsigned symbol = static_cast<unsigned>(std::countr_zero(mask)) >> 1;
        alignas(32) u16 bounds[32];
        bounds[15] = 0;
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(bounds + 16),
                            _mm256_and_si256(cdf, tables::kKeep.get()));
        const u32 low = bounds[15 + symbol], high = bounds[16 + symbol];
        advance(high - low, slot - low);
        return symbol;
    }
    FURL_INLINE u32 raw(u32, unsigned n) noexcept {
        const u32 slot = state_ & (kProbOne - 1);
        const unsigned rest = kProbBits - n;
        advance(1u << rest, slot & ((1u << rest) - 1));
        return slot >> rest;
    }

  private:
    // Refilling is needed at random, so it is done with arithmetic that no compiler turns into a branch.
    FURL_INLINE void advance(u32 frequency, u32 offset) noexcept {
        const u32 x = frequency * (state_ >> kProbBits) + offset;
        const u32 refill = 0u - u32{x < kStateMin};
        state_ = x << (refill & 16) | (load<u16>(next_) & refill);
        next_ += refill & 2;
        next_ = next_ > end_ ? end_ : next_;
    }

    const u8* next_ = nullptr;
    const u8* end_ = nullptr;
    u32 state_ = 0;
};

}  // namespace furl::exe::detail
