#include "codec/quick/lists.hpp"

namespace furl::quick {
namespace {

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

// ---- finding matches
// --------------------------------------------------------------------------------------------

inline constexpr u32 kFinderBits =
    15;  // entries in the table, which has to fit the L2 cache together with much else
inline constexpr u32 kBatch = 2048;  // positions looked up at a time, a multiple of 8
inline constexpr u32 kTail =
    32;  // no match begins so close to the end of a segment, so nothing behind it is compared
// Nothing refers to the first bytes of a block. This allows reading eight bytes before a match and its
// source, also when they begin a little earlier than where they were found.
inline constexpr u32 kFirstPlace = 16;

// An entry holds a position and, above it, more bits of the hash. They tell without a look at the old string
// whether it is worth one.
inline constexpr u32 kPlaceBits = 20, kPlaceMask = (1u << kPlaceBits) - 1;
static_assert(kMaxBlock <= usize{1} << kPlaceBits);

// Looks up where the strings at a batch of positions occurred last. This looks at all positions, also those
// inside of matches, but does it so evenly that it costs less than finding out which ones could be left out.
struct Finder {
    const u8* in = nullptr;
    u32* table = nullptr;
    u32 last[3] = {1, 4, 8};
    alignas(32) u32 from[kBatch + 64];          // the most recent place with the same five bytes, or any
    alignas(8) u8 found[kBatch / 8 + 16] = {};  // one bit for each position: whether there is one

    // Hashes of the five bytes from each of eight positions on.
    [[nodiscard]] static FURL_INLINE __m256i hash8(const u8* p) noexcept {
        const auto words = [](const u8* q) FURL_INLINE_LAMBDA {
            const __m256i spread = _mm256_setr_epi8(0, 1, 2, 3, 1, 2, 3, 4, 2, 3, 4, 5, 3, 4, 5, 6,  //
                                                    4, 5, 6, 7, 5, 6, 7, 8, 6, 7, 8, 9, 7, 8, 9, 10);
            return _mm256_shuffle_epi8(
                _mm256_broadcastsi128_si256(_mm_loadu_si128(reinterpret_cast<const __m128i*>(q))), spread);
        };
        const auto times = [](__m256i v, u32 by) FURL_INLINE_LAMBDA {
            return _mm256_mullo_epi32(v, _mm256_set1_epi32(static_cast<i32>(by)));
        };
        const __m256i four = times(words(p), 2654435761u);
        const __m256i fifth = times(_mm256_and_si256(words(p + 4), _mm256_set1_epi32(0xff)), 2246822519u);
        return _mm256_add_epi32(_mm256_xor_si256(four, _mm256_srli_epi32(four, 15)), fifth);
    }
    [[nodiscard]] static FURL_INLINE __m256i entry_of(__m256i hash, __m256i place) noexcept {
        const __m256i tag = _mm256_andnot_si256(_mm256_set1_epi32(static_cast<i32>(kPlaceMask)),
                                                _mm256_slli_epi32(hash, kFinderBits));
        return _mm256_or_si256(tag, place);
    }

    void look_up(u32 begin, u32 end) noexcept {
        for (u32 at = begin; at < end; at += 8) {
            const __m256i h = hash8(in + at);
            const __m256i place = _mm256_add_epi32(_mm256_set1_epi32(static_cast<i32>(at)),
                                                   _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7));
            alignas(32) u32 index[8], fresh[8];
            store256(index, _mm256_srli_epi32(h, 32 - kFinderBits));
            store256(fresh, entry_of(h, place));
            for (u32 k = 0; k < 8; ++k) {
                u32& x = table[index[k]];
                from[at - begin + k] = x;
                x = fresh[k];
            }
        }
        // A second pass, because reading several fresh small values as one big one is slow.
        for (u32 at = begin; at < end; at += 8) {
            // with the same tag only the place is left
            const __m256i x = _mm256_xor_si256(load256(from + (at - begin)),
                                               entry_of(hash8(in + at), _mm256_setzero_si256()));
            const __m256i good =
                _mm256_andnot_si256(_mm256_cmpgt_epi32(x, _mm256_set1_epi32(static_cast<i32>(kPlaceMask))),
                                    _mm256_cmpgt_epi32(x, _mm256_set1_epi32(kFirstPlace - 1)));
            store256(from + (at - begin),
                     _mm256_max_epi32(_mm256_and_si256(x, good), _mm256_set1_epi32(kFirstPlace)));
            found[(at - begin) / 8] = static_cast<u8>(_mm256_movemask_ps(_mm256_castsi256_ps(good)));
        }
        store<u64>(found + (end - begin + 7) / 8, 0);
    }
};

// One bit for each of 32 bytes that are the same in a and b.
[[nodiscard]] FURL_INLINE u32 same_bytes(const u8* a, const u8* b) noexcept {
    return static_cast<u32>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(load256(a), load256(b))));
}
// How many bytes from bit k on are the same.
[[nodiscard]] FURL_INLINE u32 run_from(u32 same, u32 k) noexcept {
    return static_cast<u32>(std::countr_zero(~(u64{same} >> k)));
}

// How many bytes of a and b agree, up to `most`; `n` are known to.
[[nodiscard]] FURL_INLINE u32 extend(const u8* a, const u8* b, u32 n, u32 most) noexcept {
    while (n < most) {
        const u32 more = run_from(same_bytes(a + n, b + n), 0);
        n += more;
        if (more < 32) break;
    }
    return std::min(n, most);
}

// About how many bits a byte costs that is not part of a match: the entropy of a sample, within limits that
// have turned out well.
[[nodiscard]] u32 price_of_bytes(const u8* p, usize n) noexcept {
    constexpr u32 kSampleBits = 12, kLeast = 3, kMost = 6;
    const usize step = n >> kSampleBits;
    if (step == 0) return kMost;
    u32 count[256] = {}, sum = 0;
    for (usize i = 0; i < usize{1} << kSampleBits; ++i) ++count[p[i * step]];
    for (const u32 c : count) {
        // log2(c) * 256: the leading bit, the bits after it, and a correction of their straight line
        const u32 whole = log2_floor(c), part = (c << (16 - whole) & 0xffff) >> 8;
        sum += c * (kSampleBits * 256 - (whole << 8 | part) - (part * (256 - part) * 88 >> 16));
    }
    return std::clamp(((sum >> kSampleBits) + 128) >> 8, kLeast, kMost);
}

// Finds the matches of in[begin, end). At the first position where there is one it looks at the four next
// ones, too, and takes what saves most. All of this is written without branches that depend on the data where
// that is possible: a wrong guess of the processor costs as much as everything else that is done for a match.
void parse(Finder& f, usize begin, usize end, Parts& parts) noexcept {
    constexpr u32 kWindow = 28;  // positions examined at once: the comparisons show 32 bytes
    // What a match costs in bits, besides the logarithm of its distance; a later begin has to pay off as
    // well.
    constexpr i32 kNewCost = 6, kLastCost = 4, kSecondCost = 6, kLaterCost = 2, kLeastGain = 8;
    const u8* const in = f.in;
    const u32 stop = static_cast<u32>(end),
              limit = static_cast<u32>(end - std::min<usize>(end - begin, kTail));
    const u32 price = price_of_bytes(in + begin, end - begin);
    u32 done = static_cast<u32>(begin), at = std::max(done, kFirstPlace);
    u32 d0 = f.last[0], d1 = f.last[1], d2 = f.last[2];
    for (u32 batch = static_cast<u32>(begin); batch < limit; batch += kBatch) {
        const u32 batch_end = std::min(batch + kBatch, stop);
        f.look_up(batch, batch_end);
        while (at < std::min(batch_end, limit)) {
            const u8* const p = in + at;
            const u32 bit = at - batch;
            const u32 found = static_cast<u32>(load<u64>(f.found + bit / 8) >> (bit & 7));
            const u32 same0 = same_bytes(p, p - d0), same1 = same_bytes(p, p - d1);
            const auto three = [](u32 same) FURL_INLINE_LAMBDA { return same & same >> 1 & same >> 2; };
            const u32 any = (found | three(same0) | three(same1)) & ((1u << kWindow) - 1);
            if FURL_UNLIKELY (!any) {
                at += kWindow;
                continue;
            }
            const u32 first = static_cast<u32>(std::countr_zero(any));
            if FURL_UNLIKELY (at + first >= limit) {
                at = limit;  // which may lie in the next batch
                break;
            }

            // Candidates are compared as numbers. From the top: gain, length, where it begins after the first
            // position, where it was found after it, source.
            const auto candidate = [](i32 gain, u32 length, u32 start, u32 k, u32 source) FURL_INLINE_LAMBDA {
                return gain * 65536 + static_cast<i32>(length << 8 | start << 5 | k << 2 | source);
            };
            const auto fresh = [&](u32 k) FURL_INLINE_LAMBDA {
                const u8* const q = p + first;
                const u32 d = at + first + k - f.from[bit + first + k];
                const u32 same = same_bytes(q, q - d);
                // it may have begun before the position where it was found
                const u32 back = static_cast<u32>(std::countl_one(static_cast<u32>(u64{same} << (32 - k)))),
                          start = k - back;
                const u32 n = back + run_from(same, k);
                const i32 gain = static_cast<i32>(n * price - log2_floor(d) - start * kLaterCost) - kNewCost;
                return found >> (first + k) & 1 ? candidate(gain, n, start, k, kNew) : 0;
            };
            const auto old = [&](u32 same, u32 k, u32 source, i32 cost) FURL_INLINE_LAMBDA {
                const u32 n = run_from(same, first + k);
                return candidate(static_cast<i32>(n * price - k * kLaterCost) - cost, n, k, k, source);
            };
            const auto either = [&](u32 k) FURL_INLINE_LAMBDA {
                return std::max(fresh(k), old(same0, k, kLast, kLastCost));
            };
            const i32 a = std::max(either(0), either(1)), b = std::max(either(2), either(3));
            const i32 best = std::max(std::max(a, b), old(same1, 0, kSecond, kSecondCost));
            if FURL_UNLIKELY (best < kLeastGain << 16) {
                at += first + 1;
                continue;
            }
            const u32 choice = static_cast<u32>(best), source = choice & 3;
            const u32 k = first + (choice >> 2 & 7), start = first + (choice >> 5 & 7);
            u32 length = choice >> 8 & 255;
            u32 d = at + k - f.from[bit + k];
            d = source == kLast ? d0 : d;
            d = source == kSecond ? d1 : d;
            at += start;
            // the comparison ended there
            if FURL_UNLIKELY (start + length >= 32) length = extend(in + at, in + at - d, length, stop - at);
            const u64 differ = load<u64>(in + at - 8) ^ load<u64>(in + at - 8 - d);
            const u32 back = std::min(static_cast<u32>(std::countl_zero(differ)) >> 3, at - done);
            at -= back;
            length += back;
            parts.add(in + done, at - done, length, d, source);
            d2 = source == kNew ? d1 : d2;
            d1 = source == kLast ? d1 : d0;
            d0 = d;
            done = at += length;
        }
    }
    parts.add_literals(in + done, end - done);
    f.last[0] = d0;
    f.last[1] = d1;
    f.last[2] = d2;
}

void put_number(u8*& out, usize v) noexcept {
    for (; v >= 128; v >>= 7) *out++ = static_cast<u8>(v | 128);
    *out++ = static_cast<u8>(v);
}

}  // namespace

usize encode(const u8* in, usize n, u8* out, Workspace& ws) {
    if (n < 64 || n > kMaxBlock) return 0;
    ws.finder.resize(usize{1} << kFinderBits);
    std::memset(ws.finder.data(), 0, ws.finder.size() * sizeof(u32));
    // a sequence covers at least two bytes and has at most 18 bits of a distance
    constexpr usize kLiterals = kSegment + kSlack, kMost = kSegment / 2 + kSlack;
    ws.parts.resize(3 * kLiterals + 7 * kMost);
    Finder f;
    f.in = in;
    f.table = ws.finder.data();
    std::ranges::fill(f.from, kFirstPlace);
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
        parse(f, begin, end, p);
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
