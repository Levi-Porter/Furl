// Finds out how unknown data stores its samples.
#include <array>
#include <cmath>

#include "codec/samples/samples.hpp"

namespace furl::samples {
namespace {

inline constexpr usize kWindow = 1024;  // bytes looked at in one place
inline constexpr usize kPlaces = 6;
inline constexpr float kLaplace =
    2.44f;  // bits a value takes when errors spread like exp(-|x|), beyond log2 of their mean

[[nodiscard]] FURL_INLINE u64 sum_u32(__m256i v) noexcept {
    alignas(32) u32 x[8];
    _mm256_store_si256(reinterpret_cast<__m256i*>(x), v);
    u64 s = 0;
    for (u32 y : x) s += y;
    return s;
}

// Estimated bits per byte when every sample is predicted by the one `back` bytes before it. Differences wrap
// around, so signs do not matter. Averages over short stretches, because the coder adapts to them as well.
template <int Width, bool Big>
[[nodiscard]] float cost(const u8* p, usize back) noexcept {
    const __m256i swap = _mm256_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14, 1, 0, 3, 2, 5,
                                          4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14);
    float bits = 0;
    constexpr usize kStretch = 64;
    for (usize at = 0; at < kWindow; at += kStretch) {
        u64 sum = 0;
        for (usize i = at; i < at + kStretch; i += 32) {
            __m256i a = load<__m256i>(p + i), b = load<__m256i>(p + i - back);
            if constexpr (Width == 1) {
                const __m256i d = _mm256_abs_epi8(_mm256_sub_epi8(a, b));
                sum += sum_u32(_mm256_sad_epu8(d, _mm256_setzero_si256()));
            } else {
                if constexpr (Big) {
                    a = _mm256_shuffle_epi8(a, swap);
                    b = _mm256_shuffle_epi8(b, swap);
                }
                const __m256i d = _mm256_abs_epi16(_mm256_sub_epi16(a, b));
                sum += sum_u32(_mm256_add_epi32(_mm256_and_si256(d, _mm256_set1_epi32(0xffff)),
                                                _mm256_srli_epi32(d, 16)));
            }
        }
        bits += std::log2(static_cast<float>(sum) * Width / kStretch + 0.35f) + kLaplace;
    }
    return std::max(bits, 0.0f) / (static_cast<float>(kWindow) / kStretch) / Width;
}

[[nodiscard]] FURL_INLINE i32 value_at(const u8* p, const Shape& s) noexcept {
    if (s.width == 1) return *p;
    return s.big ? p[0] << 8 | p[1] : load<u16>(p);
}

// Which is smoother, taking values as numbers from zero up or as two's complement?
[[nodiscard]] bool looks_signed(const u8* data, std::span<const usize> places, const Shape& s) noexcept {
    const i32 middle = s.width == 1 ? 0x80 : 0x8000;
    const usize back = usize{s.width} * s.channels;
    u64 plain = 0, folded = 0;
    for (usize at : places)
        for (usize i = 0; i < kWindow; i += s.width) {
            const i32 a = value_at(data + at + i, s), b = value_at(data + at + i - back, s);
            plain += static_cast<u32>(std::abs(a - b));
            folded += static_cast<u32>(std::abs((a ^ middle) - (b ^ middle)));
        }
    return folded < plain;
}

// Average log2 of the error when a sample is predicted from the last ones alone, or with the help of a row
// above.
[[nodiscard]] float error_bits(const u8* data, std::span<const usize> places, const Shape& s,
                               u32 row) noexcept {
    const std::ptrdiff_t frame = s.width * s.channels, up = static_cast<std::ptrdiff_t>(row) * frame;
    const i32 flip = !s.negative ? 0 : s.width == 1 ? 0x80 : 0x8000;
    float bits = 0;
    int parts = 0;
    for (usize place : places) {
        const u8* const p = data + place + s.skip;
        constexpr std::ptrdiff_t kPart = 128;
        for (std::ptrdiff_t at = 0; at + kPart <= static_cast<std::ptrdiff_t>(kWindow);
             at += kPart, ++parts) {
            u64 a = 0, b = 0;
            for (std::ptrdiff_t i = at; i < at + kPart; i += s.width) {
                const auto v = [&](std::ptrdiff_t back) { return value_at(p + i - back, s) ^ flip; };
                const i32 x = v(0), w = v(frame);
                if (row) {
                    const i32 n = v(up);
                    a += static_cast<u32>(std::abs(2 * x - w - n));
                    b += static_cast<u32>(std::abs(x - w - n + v(up + frame)));
                } else {
                    a += static_cast<u32>(std::abs(2 * x - 2 * w));
                    b += static_cast<u32>(std::abs(x - 2 * w + v(2 * frame)));
                }
            }
            bits += std::log2(static_cast<float>(std::min(a, 2 * b)) + 1.0f);
        }
    }
    return bits / static_cast<float>(parts);
}

// The distance to the row above, in samples per channel; 0 when there is none that helps.
[[nodiscard]] u32 find_row(const u8* data, usize size, std::span<const usize> all_places,
                           const Shape& s) noexcept {
    const usize frame = usize{s.width} * s.channels;
    const usize most = std::min<usize>({kMaxRow, size / 3 / frame, (usize{64} << 10) / frame});
    if (most < 2 * kMinRow) return 0;
    constexpr usize kLook = 256;
    std::array<const u8*, 4> spots;
    for (usize k = 0; k < spots.size(); ++k) {
        const usize at = most * frame + 64 + (size - most * frame - 64 - kLook - 64) * k / spots.size();
        spots[k] = data + s.skip % frame + at / frame * frame;
    }
    const __m256i swap = _mm256_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14, 1, 0, 3, 2, 5,
                                          4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14);
    const auto difference = [&](usize back) noexcept {
        __m256i sum = _mm256_setzero_si256();
        for (const u8* p : spots)
            for (usize i = 0; i < kLook; i += 32) {
                __m256i a = load<__m256i>(p + i), b = load<__m256i>(p + i - back);
                if (s.width == 1) {
                    sum = _mm256_add_epi32(
                        sum, _mm256_sad_epu8(_mm256_abs_epi8(_mm256_sub_epi8(a, b)), _mm256_setzero_si256()));
                    continue;
                }
                if (s.big) {
                    a = _mm256_shuffle_epi8(a, swap);
                    b = _mm256_shuffle_epi8(b, swap);
                }
                const __m256i d = _mm256_abs_epi16(_mm256_sub_epi16(a, b));
                sum = _mm256_add_epi32(sum, _mm256_add_epi32(_mm256_and_si256(d, _mm256_set1_epi32(0xffff)),
                                                             _mm256_srli_epi32(d, 16)));
            }
        return sum_u32(sum);
    };
    u64 best = ~u64{0};
    u32 best_row = 0;
    for (usize r = kMinRow; r <= most; ++r) {
        const u64 d = difference(r * frame);
        // the rows further up look similar, too: a longer distance has to be clearly better
        if (d + d / 64 < best) {
            best = d;
            best_row = static_cast<u32>(r);
        }
    }
    // Anything that varies has some best distance; a row is one that improves the prediction. Noise can also
    // make a neighbour of the right distance look best.
    std::array<usize, kPlaces> places;
    usize n = 0;
    for (usize p : all_places)
        if (p > (best_row + 4) * frame) places[n++] = p;
    if (n == 0) return 0;
    const std::span<const usize> where(places.data(), n);
    float bits = error_bits(data, where, s, 0) - 0.04f;
    u32 row = 0;
    for (u32 r = std::max(best_row, kMinRow + 2) - 2; r <= best_row + 2; ++r) {
        const float b = error_bits(data, where, s, r);
        if (b < bits) {
            bits = b;
            row = r;
        }
    }
    return row;
}

}  // namespace

bool guess(ByteSpan data, Shape& shape) noexcept {
    constexpr usize kMargin = 64;
    if (data.size() < usize{32} << 10) return false;
    std::array<usize, kPlaces> places;
    for (usize k = 0; k < kPlaces; ++k)
        places[k] =
            (kMargin + (data.size() - kWindow - 2 * kMargin) * (2 * k + 1) / (2 * kPlaces)) & ~usize{63};

    // what plain statistics of single bytes would give
    std::array<u32, 256> count{};
    for (usize at : places)
        for (usize i = 0; i < kWindow; ++i) ++count[data[at + i]];
    constexpr float kAll = kPlaces * kWindow;
    float entropy = 0;
    for (u32 c : count)
        if (c) entropy -= static_cast<float>(c) / kAll * std::log2(static_cast<float>(c) / kAll);

    float best = 1e9f;
    const auto offer = [&](float bits, u8 width, bool big, u8 channels, u32 skip) {
        if (bits >= best) return;
        best = bits;
        shape = Shape{width, big, false, channels, 0, skip};
    };
    for (u8 channels = 1; channels <= 4; ++channels) {
        float one = 0, two[2][2]{};
        for (usize at : places) {
            const u8* const p = data.data() + at;
            one += cost<1, false>(p, channels);
            for (usize phase = 0; phase < 2; ++phase) {
                two[0][phase] += cost<2, false>(p + phase, usize{2} * channels);
                two[1][phase] += cost<2, true>(p + phase, usize{2} * channels);
            }
        }
        // fewer channels are the simpler explanation
        const float handicap = 1.0f + 0.01f * static_cast<float>(channels);
        offer(one / kPlaces * handicap, 1, false, channels, 0);
        for (u32 big = 0; big < 2; ++big)
            for (u32 phase = 0; phase < 2; ++phase)
                offer(two[big][phase] / kPlaces * handicap, 2, big != 0, channels, phase);
    }
    if (best > entropy * 0.8f) return false;
    shape.negative = looks_signed(data.data(), places, shape);
    shape.row = find_row(data.data(), data.size(), places, shape);
    return true;
}

}  // namespace furl::samples
