#include "codec/text/lzp.hpp"

#include <array>

namespace furl::text {
namespace {

inline constexpr u32 kHashBits = 16;
inline constexpr usize kFirst = 8;                    // positions before this have no context
inline constexpr u32 kShort = 200;                    // lengths up to here take one byte
inline constexpr u32 kLongest = (54u << 12) + 4095u;  // largest codable excess over the minimum

// Place in the table for the six bytes before p; p - 8 must be readable.
FURL_INLINE u32 context(const u8* p) noexcept {
    return static_cast<u32>(((load<u64>(p - 8) >> 16) * 0x9E3779B97F4A7C15ull) >> (64 - kHashBits));
}

// Bit k is set when position p + k is considered, k < 8. Reads [p - 8, p + 8).
FURL_INLINE u32 considered(const u8* p) noexcept {
    // the four bytes before each of the eight positions, and the four before those
    const __m256i spread = _mm256_setr_epi8(0, 1, 2, 3, 1, 2, 3, 4, 2, 3, 4, 5, 3, 4, 5, 6, 4, 5, 6, 7, 5, 6,
                                            7, 8, 6, 7, 8, 9, 7, 8, 9, 10);
    const __m256i last = _mm256_shuffle_epi8(_mm256_broadcastsi128_si256(load<__m128i>(p - 4)), spread);
    const __m256i before = _mm256_shuffle_epi8(_mm256_broadcastsi128_si256(load<__m128i>(p - 8)), spread);
    const __m256i mixed = _mm256_mullo_epi32(last, _mm256_set1_epi32(static_cast<i32>(0x9E3779B1u)));
    const __m256i chosen = _mm256_cmpeq_epi32(_mm256_srli_epi32(mixed, 30), _mm256_setzero_si256());
    const __m256i periodic = _mm256_cmpeq_epi32(last, before);
    return static_cast<u32>(_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_or_si256(chosen, periodic))));
}

FURL_INLINE usize common(const u8* a, const u8* b, const u8* b_end) noexcept {
    const u8* s = b;
    while (b + 32 <= b_end) {
        const u32 ne =
            ~static_cast<u32>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(load<__m256i>(a), load<__m256i>(b))));
        if (ne) return static_cast<usize>(b - s) + static_cast<usize>(std::countr_zero(ne));
        a += 32;
        b += 32;
    }
    while (b < b_end && *a == *b) ++a, ++b;
    return static_cast<usize>(b - s);
}

u32* cleared_table(LzpWorkspace& ws) {
    ws.table.resize(usize{1} << kHashBits);
    std::memset(ws.table.data(), 0, ws.table.size() * sizeof(u32));
    return ws.table.data();
}

// Least frequent byte, and whether it occurs at all.
std::pair<u8, bool> rarest(const u8* in, usize n) noexcept {
    std::array<std::array<u32, 256>, 4> h{};
    usize i = 0;
    for (; i + 8 <= n; i += 8) {
        const u64 v = load<u64>(in + i);
        ++h[0][v & 255];
        ++h[1][v >> 8 & 255];
        ++h[2][v >> 16 & 255];
        ++h[3][v >> 24 & 255];
        ++h[0][v >> 32 & 255];
        ++h[1][v >> 40 & 255];
        ++h[2][v >> 48 & 255];
        ++h[3][v >> 56];
    }
    for (; i < n; ++i) ++h[0][in[i]];
    u32 best = 0, count = ~0u;
    for (u32 c = 0; c < 256; ++c) {
        const u32 k = h[0][c] + h[1][c] + h[2][c] + h[3][c];
        if (k < count) {
            count = k;
            best = c;
        }
    }
    return {static_cast<u8>(best), count != 0};
}

FURL_INLINE void copy_wide(u8* to, const u8* from, usize n) noexcept {
    for (usize k = 0; k < n; k += 32) store(to + k, load<__m256i>(from + k));
}

}  // namespace

usize lzp_encode(const u8* in, usize n, u32 min_length, u8* out, LzpWorkspace& ws, bool if_promising) {
    const auto [esc, escape_needed] = rarest(in, n);
    u8* o = out;
    *o++ = esc;
    *o++ = static_cast<u8>(min_length / 8);
    const auto literals = [&](usize from, usize to) FURL_INLINE_LAMBDA {
        if FURL_LIKELY (!escape_needed) {
            copy_wide(o, in + from, to - from);
            o += to - from;
            return;
        }
        for (; from < to; ++from) {
            *o++ = in[from];
            if FURL_UNLIKELY (in[from] == esc) *o++ = 0;
        }
    };
    u32* const table = cleared_table(ws);
    const u8* const end = in + n;
    usize written = 0;  // everything before is in the output, and no match may start before
    usize saved = 0;
    const usize probe = if_promising ? kFirst + n / 64 * 8 : ~usize{0};
    for (usize base = kFirst; base < n; base += 8) {
        if FURL_UNLIKELY (base == probe && saved < base / 64) return n;
        for (u32 m = considered(in + base); m; m &= m - 1) {
            const usize i = base + static_cast<usize>(std::countr_zero(m));
            if FURL_UNLIKELY (i >= n) break;
            u32& slot = table[context(in + i)];
            const u32 cand = slot;
            slot = static_cast<u32>(i);
            if (i < written || cand == 0) continue;
            const u32 eq = static_cast<u32>(
                _mm256_movemask_epi8(_mm256_cmpeq_epi8(load<__m256i>(in + i), load<__m256i>(in + cand))));
            if FURL_LIKELY (eq != ~0u || i + min_length > n) continue;
            const usize len =
                std::min<usize>(32 + common(in + cand + 32, in + i + 32, end), min_length + kLongest);
            if (len < min_length || i + len > n) continue;
            literals(written, i);
            const u32 x = static_cast<u32>(len) - min_length;
            *o++ = esc;
            if (x < kShort) {
                *o++ = static_cast<u8>(1 + x);
            } else {
                *o++ = static_cast<u8>(1 + kShort + (x >> 12));
                *o++ = static_cast<u8>(x >> 6 & 63);
                *o++ = static_cast<u8>(x & 63);
            }
            written = i + len;
            saved += len;
        }
    }
    if (written < n) literals(written, n);
    return static_cast<usize>(o - out);
}

usize lzp_decode(const u8* in, usize n, u8* out, usize capacity, LzpWorkspace& ws) {
    if (n < 2) return SIZE_MAX;
    const u8 esc = in[0];
    const u32 min_length = in[1] * 8u;
    if (min_length < kLzpShortest) return SIZE_MAX;
    const u8* p = in + 2;
    const u8* const end = in + n;
    usize o = 0;
    u32* const table = cleared_table(ws);
    const __m256i esc32 = _mm256_set1_epi8(static_cast<char>(esc));

    // Enters the considered positions before `limit` that are not in the table yet. Whether a position is
    // considered depends only on the bytes before it, which are all there by then.
    usize next = kFirst;
    const auto enter_until = [&](usize limit) FURL_INLINE_LAMBDA {
        for (; next + 8 <= limit; next += 8)
            for (u32 m = considered(out + next); m; m &= m - 1) {
                const usize i = next + static_cast<usize>(std::countr_zero(m));
                table[context(out + i)] = static_cast<u32>(i);
            }
        if (next < limit) {
            const u32 m = considered(out + next) & ((1u << (limit - next)) - 1);
            for (u32 k = m; k; k &= k - 1) {
                const usize i = next + static_cast<usize>(std::countr_zero(k));
                table[context(out + i)] = static_cast<u32>(i);
            }
            next = limit;
        }
    };

    while (p < end) {
        // literal run up to the next escape
        while (true) {
            const __m256i v = load<__m256i>(p);
            const u32 hit = static_cast<u32>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, esc32)));
            usize take = hit ? static_cast<usize>(std::countr_zero(hit)) : 32;
            take = std::min(take, static_cast<usize>(end - p));
            if FURL_UNLIKELY (take > capacity - o) return SIZE_MAX;
            store(out + o, v);
            o += take;
            p += take;
            if (hit || p >= end) break;
        }
        if (p >= end) break;
        ++p;  // the escape
        if FURL_UNLIKELY (p >= end) return SIZE_MAX;
        const u32 code = *p++;
        if (code == 0) {
            if FURL_UNLIKELY (o == capacity) return SIZE_MAX;
            out[o++] = esc;
            continue;
        }
        if FURL_UNLIKELY (o < kFirst) return SIZE_MAX;
        u32 x = code - 1;
        if (x >= kShort) {
            if FURL_UNLIKELY (end - p < 2) return SIZE_MAX;
            x = (x - kShort) << 12 | (p[0] & 63u) << 6 | (p[1] & 63u);
            p += 2;
        }
        const usize len = min_length + x;
        if FURL_UNLIKELY (len > capacity - o) return SIZE_MAX;
        enter_until(o);
        u32& slot = table[context(out + o)];
        const usize from = slot;
        slot = static_cast<u32>(o);
        next = o + 1;
        if FURL_UNLIKELY (from == 0 || from >= o) return SIZE_MAX;
        // the source may overlap the destination, then the copy has to proceed in steps of the distance
        if FURL_LIKELY (o - from >= 32) {
            copy_wide(out + o, out + from, len);
        } else {
            for (usize k = 0; k < len; ++k) out[o + k] = out[from + k];
        }
        o += len;
    }
    return o;
}

}  // namespace furl::text
