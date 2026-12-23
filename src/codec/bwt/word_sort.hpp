// Vectorised quicksort for 64-bit words, with bitonic networks for up to 64 of them as the base case.
//
// Words must lie in [2^61, 2^62). Read as doubles these are positive normal numbers in the same order, so
// AVX2's one-instruction double min and max do what it lacks for 64-bit integers. Tuned for a few hundred
// to a few thousand unique words.
#pragma once

#include <algorithm>
#include <utility>

#include "simd.hpp"

namespace furl::bwt::detail {

inline constexpr u64 kWordBase = u64{1} << 61;
inline constexpr u64 kWordMax = (u64{1} << 62) - 1;

namespace sorting {

using V = __m256d;

FURL_INLINE V get(const u64* p) {
    return _mm256_loadu_pd(reinterpret_cast<const double*>(p));
}
FURL_INLINE void put(u64* p, V v) {
    _mm256_storeu_pd(reinterpret_cast<double*>(p), v);
}
FURL_INLINE void order(V& a, V& b) {
    const V low = _mm256_min_pd(a, b);
    b = _mm256_max_pd(a, b);
    a = low;
}
FURL_INLINE V swap_pairs(V v) {
    return _mm256_permute_pd(v, 0b0101);
}  // 1 0 3 2
FURL_INLINE V reverse(V v) {
    return swap_pairs(_mm256_permute2f128_pd(v, v, 0x01));
}  // 3 2 1 0

// Sorts each of the four columns of R rows (networks checked with the 0-1 principle).
template <unsigned R>
FURL_INLINE void sort_columns(V* v) {
    const auto stage = [v](auto... pair) FURL_LAMBDA { (order(v[pair / 16], v[pair % 16]), ...); };
    if constexpr (R == 4) {
        stage(0x01, 0x23, 0x02, 0x13, 0x12);
    } else if constexpr (R == 8) {
        stage(0x02, 0x13, 0x46, 0x57, 0x04, 0x15, 0x26, 0x37, 0x01, 0x23, 0x45, 0x67, 0x24, 0x35, 0x14, 0x36,
              0x12, 0x34, 0x56);
    } else {  // Green's network, 60 exchanges
        stage(0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF, 0x02, 0x13, 0x46, 0x57, 0x8A, 0x9B, 0xCE, 0xDF);
        stage(0x04, 0x15, 0x26, 0x37, 0x8C, 0x9D, 0xAE, 0xBF, 0x08, 0x19, 0x2A, 0x3B, 0x4C, 0x5D, 0x6E, 0x7F);
        stage(0x5A, 0x69, 0x3C, 0xDE, 0x48, 0x12, 0x7B, 0x14, 0x7D, 0x28, 0xBE, 0x24, 0x56, 0x9A, 0xBD, 0x38,
              0x7C);
        stage(0x68, 0xAC, 0x35, 0x79, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0x67, 0x89);
    }
}

// Exchanges row i with the mirrored row of its block, for blocks of R, R / 2, ... rows.
template <unsigned R, bool kWholeRow>
FURL_INLINE void mirror_stages(V* v) {
    for (unsigned block = R; block > 1; block /= 2) {
        for (unsigned at = 0; at < R; at += block) {
            for (unsigned i = 0; i < block / 2; ++i) {
                V& a = v[at + i];
                V& b = v[at + block - 1 - i];
                V m = kWholeRow ? reverse(b) : swap_pairs(b);
                order(a, m);
                b = m;
            }
        }
    }
}

// Sorts R rows of four into row-major order.
template <unsigned R>
FURL_INLINE void sort_rows(V* v) {
    sort_columns<R>(v);
    // Merge columns 0 with 1 and 2 with 3.
    mirror_stages<R, false>(v);
    for (unsigned i = 0; i < R; i += 2) {
        V p = _mm256_unpacklo_pd(v[i], v[i + 1]), q = _mm256_unpackhi_pd(v[i], v[i + 1]);
        order(p, q);
        v[i] = _mm256_unpacklo_pd(p, q);
        v[i + 1] = _mm256_unpackhi_pd(p, q);
    }
    // Merge the two halves. The mirrored exchanges leave the upper pair of each row swapped.
    mirror_stages<R, true>(v);
    for (unsigned i = 0; i < R; i += 2) {
        V x = _mm256_permute2f128_pd(v[i], v[i + 1], 0x20);
        V y = swap_pairs(_mm256_permute2f128_pd(v[i], v[i + 1], 0x31));
        order(x, y);
        V p = _mm256_unpacklo_pd(x, y), q = _mm256_unpackhi_pd(x, y);
        order(p, q);
        x = _mm256_unpacklo_pd(p, q);
        y = _mm256_unpackhi_pd(p, q);
        v[i] = _mm256_permute2f128_pd(x, y, 0x20);
        v[i + 1] = _mm256_permute2f128_pd(x, y, 0x31);
    }
}

// fill.m + 64 - n is 0 for the first n words and kWordMax for those behind.
struct alignas(64) FillTable {
    u64 m[128];
    constexpr FillTable() : m{} {
        for (int i = 64; i < 128; ++i) m[i] = kWordMax;
    }
};
inline constexpr FillTable kFill;

// Sorts p[0, n), n <= 4 R, into q[0, n). Reads up to 64 words from both; words behind q[n - 1] keep their
// values. p == q is fine.
template <unsigned R>
FURL_NOINLINE void sort_block(const u64* p, u32 n, u64* q) {
    V v[R];
    const u64* const fill = kFill.m + 64 - n;
    for (unsigned i = 0; i < R; ++i) v[i] = _mm256_or_pd(get(p + 4 * i), get(fill + 4 * i));
    sort_rows<R>(v);
    // The padding goes over what lies behind: put that back. (Masked stores are very slow on AMD.)
    constexpr unsigned kKeep = R == 4 ? 4 : R / 2;
    V keep[kKeep];
    for (unsigned i = 0; i < kKeep; ++i) keep[i] = get(q + n + 4 * i);
    for (unsigned i = 0; i < R; ++i) put(q + 4 * i, v[i]);
    for (unsigned i = 0; i < kKeep; ++i) put(q + n + 4 * i, keep[i]);
}

struct alignas(64) PartitionTable {
    u32 lanes[16][8];
    constexpr PartitionTable() : lanes{} {
        for (unsigned m = 0; m < 16; ++m) {  // bit i set: word i goes to the right
            unsigned at = 0;
            for (unsigned right = 0; right < 2; ++right) {
                for (unsigned i = 0; i < 4; ++i) {
                    if ((m >> i & 1) != right) continue;
                    lanes[m][2 * at] = 2 * i;
                    lanes[m][2 * at + 1] = 2 * i + 1;
                    ++at;
                }
            }
        }
    }
};
inline constexpr PartitionTable kPartition;

// Moves p[0, n) to q[0, n), words <= pivot first, and returns their number. n >= 8.
FURL_INLINE u32 partition(const u64* p, u32 n, u64 pivot, u64* q) {
    const V pivots = _mm256_castsi256_pd(_mm256_set1_epi64x(static_cast<i64>(pivot)));
    u64* left = q;
    u64* right = q + n - 4;
    const auto move = [&](const u64* from) FURL_LAMBDA {
        const V v = get(from);
        const u32 above = static_cast<u32>(_mm256_movemask_pd(_mm256_cmp_pd(v, pivots, _CMP_GT_OQ)));
        const __m256i w = _mm256_permutevar8x32_epi32(
            _mm256_castpd_si256(v),
            _mm256_load_si256(reinterpret_cast<const __m256i*>(kPartition.lanes[above])));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(left), w);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(right), w);
        const std::size_t k = static_cast<std::size_t>(std::popcount(above));
        right -= k;
        left += 4 - k;
    };
    // The last 4 to 7 words are held back so that the two write fronts never cross.
    const u64* const end = p + ((n - 4) & ~3u);
    if ((n - 4) & 4) {
        move(p);
        p += 4;
    }
    for (; p != end; p += 8) {
        move(p);
        move(p + 4);
    }
    right += 3;
    for (u32 i = 0; i < 4 + n % 4; ++i) {
        const u64 w = p[i];
        const bool above = w > pivot;
        *left = w;
        *right = w;
        left += !above;
        right -= above;
    }
    return static_cast<u32>(left - q);
}

}  // namespace sorting

// Sorts p[0, n) with q[0, n) as scratch space. The result ends up in p if `home`, else in q. Both arrays go
// on for at least 64 words behind the range. These keep their values, but must be below 2^62 too: they are
// read along, and anything else might be a NaN.
inline void sort_words(u64* p, u32 n, u64* q, bool home) {
    u32 bad = 0;  // lopsided partitions in a row
    for (;;) {
        if (n <= 64) {
            u64* const to = home ? p : q;
            if (n > 32)
                sorting::sort_block<16>(p, n, to);
            else if (n > 16)
                sorting::sort_block<8>(p, n, to);
            else
                sorting::sort_block<4>(p, n, to);
            return;
        }
        u64 pivot;
        if (bad < 3) [[likely]] {
            const auto median = [](u64 a, u64 b, u64 c) {
                return std::max(std::min(a, b), std::min(std::max(a, b), c));
            };
            const u32 s = n / 8;
            pivot = median(median(p[0], p[s], p[2 * s]), median(p[3 * s], p[4 * s], p[5 * s]),
                           median(p[6 * s], p[7 * s], p[n - 1]));
        } else {  // halve the value range instead: that takes at most 61 steps
            const auto [low, high] = std::minmax_element(p, p + n);
            pivot = *low + (*high - *low) / 2;
        }
        u32 low = sorting::partition(p, n, pivot, q);
        if (low == n) [[unlikely]]
            low = sorting::partition(p, n, pivot - 1, q);  // it was the largest word
        bad = std::min(low, n - low) < n / 16 ? bad + 1 : 0;
        // Recurse into the smaller part, go on with the larger one.
        if (low < n - low) {
            sort_words(q, low, p, !home);
            p += low;
            q += low;
            n -= low;
        } else {
            sort_words(q + low, n - low, p + low, !home);
            n = low;
        }
        std::swap(p, q);
        home = !home;
    }
}

}  // namespace furl::bwt::detail
