#include "codec/quick/lists.hpp"

namespace furl::quick {
namespace {

// What a segment consists of, with kSlack bytes behind every list.
struct Parts {
    const u8* tokens;
    const u8* literals;
    const u8* classes;
    const u32* more_literals;
    const u32* more_length;
    const u8* bits;  // of the distances
    usize token_count, literal_count, bits_size;
};

[[nodiscard]] usize get_number(const u8*& in, const u8* end) noexcept {
    usize v = 0;
    for (u32 shift = 0; shift < 28 && in < end; shift += 7) {
        const u8 b = *in++;
        v |= static_cast<usize>(b & 127) << shift;
        if (b < 128) return v;
    }
    in = end;
    return kMaxBlock + 1;  // more than any list can have
}

// Turns a list of rests into numbers, with a zero behind them. Returns how many there are.
usize expand_rests(u8* list, usize n, u32* to) noexcept {
    store<u32>(list + n, 0);
    usize count = 0;
    for (usize i = 0; i < n; ++i) {
        u32 v = list[i];
        if FURL_UNLIKELY (v == kLongRest) {
            v = load<u32>(list + i + 1) & 0xffffff;
            i += 3;
        }
        to[count++] = v;
    }
    to[count] = 0;
    return count;
}

// Marks where runs of literals begin and checks that the numbers of all things agree.
bool find_runs(const Parts& p, usize classes, usize more_literals, usize more_length, u16* places) noexcept {
    for (usize i = 0; i < p.literal_count + 2; i += 16) store256(places + i, _mm256_set1_epi16(kInside));
    usize at = 0, fresh = 0, a = 0, b = 0;
    for (usize i = 0; i < p.token_count; ++i) {
        const Token t = kTokens[p.tokens[i]];
        if FURL_UNLIKELY (at > p.literal_count || a > more_literals) return false;
        places[at] = kBreak;
        const usize more = t.more & 1;
        at += t.literals + (p.more_literals[a] & (0 - more));
        a += more;
        b += t.more >> 1;
        fresh += t.source == kNew;
    }
    if (at > p.literal_count) return false;
    places[at] = kBreak;
    return fresh == classes && a == more_literals && b == more_length;
}

FURL_INLINE void copy16(u8* to, const u8* from) noexcept {
    _mm_storeu_si128(reinterpret_cast<__m128i*>(to), _mm_loadu_si128(reinterpret_cast<const __m128i*>(from)));
}

// How the last three distances (lanes 0 to 2) change when a sequence takes its distance from each source. A
// new one waits in lane 3.
inline constexpr auto kMoves = [] {
    constexpr u8 kLanes[4][4] = {{3, 0, 1, 3}, {0, 1, 2, 3}, {1, 0, 2, 3}, {2, 0, 1, 3}};
    std::array<std::array<u8, 16>, 4> m{};
    for (u32 s = 0; s < 4; ++s)
        for (u32 i = 0; i < 16; ++i) m[s][i] = static_cast<u8>(kLanes[s][i / 4] * 4 + i % 4);
    return m;
}();

// Restores out[begin, end) from its parts. False when a copy would come from outside or go there.
bool join(const Parts& p, u8* out, usize begin, usize end, __m128i& last) noexcept {
    u8* to = out + begin;
    u8* const stop = out + end;
    const u8 *literals = p.literals, *classes = p.classes;
    const u32 *more_literals = p.more_literals, *more_length = p.more_length;
    const usize bits_end = p.bits_size * 8;
    usize bit = 0;
    __m128i distances = last;
    for (const u8 *token = p.tokens, *const tokens_end = token + p.token_count; token < tokens_end; ++token) {
        const Token t = kTokens[*token];
        const usize more1 = t.more & 1, more2 = t.more >> 1;
        const usize n = t.literals + (*more_literals & (0 - more1)),
                    length = t.length + (*more_length & (0 - more2));
        more_literals += more1;
        more_length += more2;
        const u32 fresh = t.source == kNew;
        const Distance c = kDistances[*classes];
        classes += fresh;
        const u32 v = c.base + (_bzhi_u32(load<u32>(p.bits + (bit >> 3)) >> (bit & 7), c.bits) << 2);
        bit += c.bits & (0 - fresh);
        const __m128i move = _mm_loadu_si128(reinterpret_cast<const __m128i*>(kMoves[t.source].data()));
        distances = _mm_shuffle_epi8(_mm_insert_epi32(distances, static_cast<i32>(v), 3), move);
        const usize d = static_cast<u32>(_mm_cvtsi128_si32(distances));
        const u8* const text = literals;
        u8* const middle = to + n;
        literals += n;
        if FURL_UNLIKELY (bit > bits_end || d - 1 >= static_cast<usize>(middle - out)) return false;
        const u8* const from = middle - d;
        if FURL_LIKELY (static_cast<usize>(stop - to) >= n + length + 32) {
            copy16(to, text);
            if FURL_UNLIKELY (n > 16)
                for (usize k = 16; k < n; k += 16) copy16(to + k, text + k);
            if FURL_LIKELY (d >= 16) {
                copy16(middle, from);
                copy16(middle + 16, from + 16);
                if FURL_UNLIKELY (length > 32)
                    for (usize k = 32; k < length; k += 16) copy16(middle + k, from + k);
            } else {
                for (usize k = 0; k < length; ++k) middle[k] = from[k];
            }
        } else {
            if (n + length > static_cast<usize>(stop - to)) return false;
            std::memcpy(to, text, n);
            for (usize k = 0; k < length; ++k) middle[k] = from[k];
        }
        to = middle + length;
    }
    last = distances;
    const usize n = p.literal_count - static_cast<usize>(literals - p.literals);
    if (n != static_cast<usize>(stop - to)) return false;
    std::memcpy(to, literals, n);
    return true;
}

}  // namespace

bool decode(const u8* in, usize in_size, u8* out, usize n, Workspace& ws) {
    const u8* const in_end = in + in_size;
    if (n > kMaxBlock) return false;
    __m128i last = _mm_setr_epi32(1, 4, 8, 0);
    for (usize begin = 0; begin < n; begin += kSegment) {
        const usize end = std::min(n, begin + kSegment), size = end - begin;
        Parts p{};
        p.token_count = get_number(in, in_end);
        p.literal_count = get_number(in, in_end);
        const usize class_count = get_number(in, in_end);
        const usize literal_rests = get_number(in, in_end), length_rests = get_number(in, in_end);
        p.bits_size = get_number(in, in_end);
        // a sequence covers at least two bytes
        if (p.token_count > size / 2 || p.literal_count > size || class_count > p.token_count) return false;
        if (literal_rests > size || length_rests > size) return false;

        const usize rests = std::max(literal_rests, length_rests) + kSlack;
        ws.parts.resize(3 * p.literal_count + p.token_count + class_count + 9 * rests + 8 * kSlack);
        u16* const places = reinterpret_cast<u16*>(ws.parts.data());
        u32* const more_literals = reinterpret_cast<u32*>(places + (p.literal_count + kSlack) / 2 * 2);
        u32* const more_length = more_literals + rests;
        u8* const list = reinterpret_cast<u8*>(more_length + rests);
        u8* const tokens = list + rests;
        u8* const classes = tokens + p.token_count + kSlack;
        u8* const literals = classes + class_count + kSlack;

        if (!(in = decode_list(in, in_end, nullptr, tokens, p.token_count, ws))) return false;
        if (!(in = decode_list(in, in_end, nullptr, list, literal_rests, ws))) return false;
        const usize a = expand_rests(list, literal_rests, more_literals);
        if (!(in = decode_list(in, in_end, nullptr, list, length_rests, ws))) return false;
        const usize b = expand_rests(list, length_rests, more_length);
        p.tokens = tokens;
        p.literals = literals;
        p.classes = classes;
        p.more_literals = more_literals;
        p.more_length = more_length;
        if (!find_runs(p, class_count, a, b, places)) return false;
        if (!(in = decode_list(in, in_end, places, literals, p.literal_count, ws))) return false;
        if (!(in = decode_list(in, in_end, nullptr, classes, class_count, ws))) return false;
        classes[class_count] = 0;  // looked at after the last new distance, though not used
        if (p.bits_size > static_cast<usize>(in_end - in)) return false;
        p.bits = in;
        in += p.bits_size;
        if (!join(p, out, begin, end, last)) return false;
    }
    return in == in_end;
}

}  // namespace furl::quick
