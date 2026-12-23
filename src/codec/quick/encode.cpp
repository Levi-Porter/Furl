#include "codec/quick/lists.hpp"
#include "codec/quick/search.hpp"

namespace furl::quick {
namespace {

inline constexpr u32 kFinderBits = 15;

// ---- what a segment is taken apart to
// ---------------------------------------------------------------------------

struct Parts {
    u8* literals;
    u16* places;
    u8* tokens;
    u8* classes;
    u8* more_literals;  // rests of long lengths
    u8* more_length;
    u8* bits;  // of the distances
    usize literal_count = 0, token_count = 0, class_count = 0;
    u64 held = 0;  // bits that do not fill a byte yet
    u32 held_bits = 0;

    FURL_INLINE void add_literals(const u8* from, usize n) noexcept {
        u8* const to = literals + literal_count;
        u16* const place = places + literal_count;
        usize i = 0;
        do {
            _mm_storeu_si128(reinterpret_cast<__m128i*>(to + i),
                             _mm_loadu_si128(reinterpret_cast<const __m128i*>(from + i)));
            store256(place + i, _mm256_set1_epi16(kInside));
            i += 16;
        } while (i < n);
        place[0] = kBreak;
        literal_count += n;
    }
    static FURL_INLINE void add_rest(u8*& to, u32 rest) noexcept {
        if FURL_LIKELY (rest < kLongRest) {
            *to++ = static_cast<u8>(rest);
        } else {
            *to = kLongRest;
            store(to + 1, rest);
            to += 4;
        }
    }
    FURL_INLINE void add(const u8* from, u32 n, u32 length, u32 distance, u32 source) noexcept {
        add_literals(from, n);
        const TokenGroup& g = kGroups[source];
        const u32 l = std::min<u32>(n, g.literals - 1u),
                  m = std::min<u32>(length - g.shortest, g.lengths - 1u);
        tokens[token_count++] = static_cast<u8>(g.first + m * g.literals + l);
        if (l == g.literals - 1u) add_rest(more_literals, n - l);
        if (m == g.lengths - 1u) add_rest(more_length, length - g.shortest - m);
        if (source == kNew) {
            const u32 c = distance_class(distance);
            classes[class_count++] = static_cast<u8>(c);
            held |= static_cast<u64>((distance - kDistances[c].base) >> 2) << held_bits;
            held_bits += kDistances[c].bits;
            store(bits, held);
            bits += held_bits >> 3;
            held >>= held_bits & ~7u;
            held_bits &= 7;
        }
    }
};

void put_number(u8*& out, usize v) noexcept {
    for (; v >= 128; v >>= 7) *out++ = static_cast<u8>(v | 128);
    *out++ = static_cast<u8>(v);
}

}  // namespace

usize encode(const u8* in, usize n, u8* out, Workspace& ws) {
    if (n < 64 || n > kMaxBlock) return 0;
    ws.finder.resize(Finder<kFinderBits>::kEntries);
    // a sequence covers at least two bytes and has at most 18 bits of a distance
    constexpr usize kLiterals = kSegment + kSlack, kMost = kSegment / 2 + kSlack;
    ws.parts.resize(3 * kLiterals + 7 * kMost);
    Finder<kFinderBits> f(in, ws.finder.data());
    u8* to = out;
    for (usize begin = 0; begin < n; begin += kSegment) {
        const usize end = std::min(n, begin + kSegment);
        u8* const places = ws.parts.data();
        u8* const literals = places + 2 * kLiterals;
        u8* const tokens = literals + kLiterals;
        u8* const classes = tokens + kMost;
        u8* const more_literals = classes + kMost;
        u8* const more_length = more_literals + kMost;
        u8* const bits = more_length + kMost;
        Parts p{literals, reinterpret_cast<u16*>(places), tokens, classes, more_literals, more_length, bits};
        search(f, begin, end, p);
        const usize literal_rests = static_cast<usize>(p.more_literals - more_literals);
        const usize length_rests = static_cast<usize>(p.more_length - more_length);
        const usize bits_size = static_cast<usize>(p.bits - bits) + (p.held_bits ? 1 : 0);
        const usize listed = p.token_count + p.literal_count + p.class_count + literal_rests + length_rests;
        if (static_cast<usize>(to - out) + list_space(listed) + bits_size + 32 > bound(n)) return 0;
        put_number(to, p.token_count);
        put_number(to, p.literal_count);
        put_number(to, p.class_count);
        put_number(to, literal_rests);
        put_number(to, length_rests);
        put_number(to, bits_size);
        to += encode_list(tokens, p.token_count, nullptr, kTokenContexts, to, ws);
        to += encode_list(more_literals, literal_rests, nullptr, 1, to, ws);
        to += encode_list(more_length, length_rests, nullptr, 1, to, ws);
        to += encode_list(literals, p.literal_count, p.places, kMaxContexts, to, ws);
        to += encode_list(classes, p.class_count, nullptr, 1, to, ws);
        std::memcpy(to, bits, bits_size);
        to += bits_size;
    }
    const usize size = static_cast<usize>(to - out);
    return size < n ? size : 0;
}

}  // namespace furl::quick
