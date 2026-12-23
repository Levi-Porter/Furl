#include "codec/quick/lists.hpp"

namespace furl::quick {
namespace {

// An entry of a decoding table: length of the code (4 bits), the byte (8), and which table comes next (3),
// which makes twice its offset in bytes.
static_assert(kTableSize * sizeof(u16) == 0x1000 / 2);

inline constexpr usize kStreamSizes = 3 * kStreams;

// ---- codes
// ------------------------------------------------------------------------------------------------------

// Lengths of the best prefix code with at most `most` bits; 0 for bytes that do not occur, 1 if only one
// does.
void make_lengths(const u32* count, u32 most, u8* length) noexcept {
    u32 order[256], n = 0;
    for (u32 s = 0; s < 256; ++s)
        if (count[s]) order[n++] = count[s] << 8 | s;
    std::memset(length, 0, 256);
    if (n < 2) {
        if (n) length[order[0] & 255] = 1;
        return;
    }
    std::sort(order, order + n);
    // Joins the two lightest nodes until one is left. Joined nodes come in ascending order by themselves.
    u32 weight[512], up[512];
    for (u32 i = 0; i < n; ++i) weight[i] = order[i] >> 8;
    u32 leaf = 0, node = n, last = n;
    const auto lightest = [&] {
        return leaf < n && (node == last || weight[leaf] <= weight[node]) ? leaf++ : node++;
    };
    for (; last < 2 * n - 1; ++last) {
        const u32 a = lightest(), b = lightest();
        weight[last] = weight[a] + weight[b];
        up[a] = up[b] = last;
    }
    u32 depth[512], codes[33] = {};
    depth[last - 1] = 0;
    for (u32 i = last - 1; i-- > 0;) {
        depth[i] = depth[up[i]] + 1;
        if (i < n) ++codes[std::min(depth[i], most)];
    }
    // Too long ones were cut to `most`, which takes more room than there is; longer codes for others make up
    // for it.
    u32 used = 0;
    for (u32 l = 1; l <= most; ++l) used += codes[l] << (most - l);
    for (; used > 1u << most; --used) {
        --codes[most];
        u32 l = most - 1;
        while (!codes[l]) --l;
        --codes[l];
        codes[l + 1] += 2;
    }
    u32 i = 0;
    for (u32 l = most; l > 0; --l)
        for (u32 k = 0; k < codes[l]; ++k) length[order[i++] & 255] = static_cast<u8>(l);
}

struct Code {
    u16 bits;
    u16 length;
};

// Shorter codes come first, equally long ones in the order of their bytes.
void make_codes(const u8* length, u32 most, Code* code) noexcept {
    u32 count[16] = {}, next[17] = {};
    for (u32 s = 0; s < 256; ++s) ++count[length[s]];
    count[0] = 0;
    for (u32 l = 1; l <= most; ++l) next[l + 1] = (next[l] + count[l]) << 1;
    for (u32 s = 0; s < 256; ++s) code[s] = {static_cast<u16>(length[s] ? next[length[s]]++ : 0), length[s]};
}

// ---- small bit streams for the description of the codes
// ---------------------------------------------------------

struct BitWriter {
    u8* out;
    u64 bits = 0;
    u32 count = 0;
    FURL_INLINE void put(u32 v, u32 n) noexcept {
        bits |= static_cast<u64>(v) << count;
        count += n;
        store(out, bits);
        out += count >> 3;
        bits >>= count & ~7u;
        count &= 7;
    }
    u8* finish() noexcept { return out + (count ? 1 : 0); }
};

struct BitReader {
    const u8* in;
    const u8* end;
    usize at = 0;  // in bits
    [[nodiscard]] FURL_INLINE u32 peek(u32 n) const noexcept {
        const u8* p = in + (at >> 3);
        return p < end ? load<u32>(p) >> (at & 7) & ((1u << n) - 1) : 0;
    }
    FURL_INLINE u32 get(u32 n) noexcept {
        const u32 v = peek(n);
        at += n;
        return v;
    }
    // Null when more was read than there was.
    [[nodiscard]] const u8* finish() const noexcept {
        return (at + 7) / 8 <= static_cast<usize>(end - in) ? in + (at + 7) / 8 : nullptr;
    }
};

[[nodiscard]] constexpr u32 bits_for(u32 contexts) noexcept {
    return contexts > 4 ? 3 : contexts > 2 ? 2 : contexts - 1;
}

inline constexpr u32 kLengthBits = 7;  // longest code for a code length

[[nodiscard]] u32 reversed(u32 v, u32 n) noexcept {
    u32 r = 0;
    for (u32 i = 0; i < n; ++i) r |= (v >> i & 1) << (n - 1 - i);
    return r;
}

struct Codes {
    u32 contexts = 1;
    u8 next[256] = {};  // context after each byte
    u8 length[kMaxContexts][256];
};

u8* write_codes(const Codes& c, u8* out) noexcept {
    u8 seen[256] = {};
    for (u32 k = 0; k < c.contexts; ++k)
        for (u32 s = 0; s < 256; ++s) seen[s] |= c.length[k][s];
    u32 used[256], n = 0, groups = 0, members[16] = {};
    for (u32 s = 0; s < 256; ++s)
        if (seen[s]) {
            used[n++] = s;
            groups |= 1u << (s >> 4);
            members[s >> 4] |= 1u << (s & 15);
        }
    BitWriter w{out};
    w.put(groups, 16);
    for (u32 g = 0; g < 16; ++g)
        if (members[g]) w.put(members[g], 16);
    if (const u32 b = bits_for(c.contexts))
        for (u32 i = 0; i < n; ++i) w.put(c.next[used[i]], b);
    // the lengths have a code themselves
    u32 count[256] = {};
    for (u32 k = 0; k < c.contexts; ++k)
        for (u32 i = 0; i < n; ++i) ++count[c.length[k][used[i]]];
    u8 length[256];
    Code code[256];
    make_lengths(count, kLengthBits, length);
    make_codes(length, kLengthBits, code);
    for (u32 l = 0; l <= kMaxBits; ++l) w.put(length[l], 3);
    for (u32 l = 0; l <= kMaxBits; ++l)
        code[l].bits = static_cast<u16>(reversed(code[l].bits, code[l].length));
    for (u32 k = 0; k < c.contexts; ++k)
        for (u32 i = 0; i < n; ++i) w.put(code[c.length[k][used[i]]].bits, code[c.length[k][used[i]]].length);
    return w.finish();
}

// Fills a table for decoding. `order` lists the bytes in use. False unless the codes fit together exactly.
bool fill_table(const u8* length, const u8* order, u32 n, const u16* entries, u16* table) noexcept {
    u32 count[16] = {};
    for (u32 i = 0; i < n; ++i) ++count[length[i]];
    u32 room = 0, at[16] = {};
    for (u32 l = 1, k = 0; l <= kMaxBits; ++l) {
        at[l] = k;
        k += count[l];
        room += count[l] << (kMaxBits - l);
    }
    u8 sorted[256];
    for (u32 i = 0; i < n; ++i)
        if (length[i]) sorted[at[length[i]]++] = order[i];
    if (room != kTableSize) {
        // a byte that is always the same needs no bits, a context that never occurs no table
        if (count[0] + count[1] != n || count[1] > 1) return false;
        const u16 e = count[1] ? entries[sorted[0]] : 0;
        for (u32 i = 0; i < kTableSize; ++i) table[i] = e;
        return true;
    }
    u16* t = table;
    for (u32 l = 1, k = 0; l <= kMaxBits; ++l)
        for (const u32 stop = k + count[l], run = 1u << (kMaxBits - l); k < stop; ++k, t += run) {
            const __m256i e = _mm256_set1_epi16(static_cast<short>(entries[sorted[k]] | l));
            for (u32 i = 0; i < run; i += 16) _mm256_storeu_si256(reinterpret_cast<__m256i*>(t + i), e);
        }
    return true;
}

const u8* read_codes(const u8* in, const u8* end, u32 contexts, u16* tables) noexcept {
    BitReader r{in, end};
    u8 used[256];
    u32 n = 0;
    for (u32 groups = r.get(16), g = 0; g < 16; ++g)
        if (groups >> g & 1)
            for (u32 members = r.get(16), i = 0; i < 16; ++i)
                if (members >> i & 1) used[n++] = static_cast<u8>(g << 4 | i);
    u16 entries[256];
    const u32 b = bits_for(contexts);
    for (u32 i = 0; i < n; ++i) {
        const u32 next = r.get(b);
        if (next >= contexts) return nullptr;
        entries[used[i]] = static_cast<u16>(used[i] << 4 | next << 12);
    }
    // the code of the lengths
    u8 lengths[16];
    u32 room = 0, count[8] = {}, first[9] = {};
    for (u32 l = 0; l <= kMaxBits; ++l) {
        lengths[l] = static_cast<u8>(r.get(3));
        if (lengths[l]) room += 1u << (kLengthBits - lengths[l]);
        ++count[lengths[l]];
    }
    if (room != 1u << kLengthBits && !(count[1] == 1 && count[0] == kMaxBits)) return nullptr;
    count[0] = 0;
    for (u32 l = 1; l <= kLengthBits; ++l) first[l + 1] = (first[l] + count[l]) << 1;
    u8 quick[1 << kLengthBits] = {};
    for (u32 l = 0; l <= kMaxBits; ++l)
        if (const u32 k = lengths[l])
            for (u32 i = reversed(first[k]++, k); i < 1u << kLengthBits; i += 1u << k)
                quick[i] = static_cast<u8>(l << 4 | k);
    for (u32 k = 0; k < contexts; ++k) {
        u8 length[256];
        for (u32 i = 0; i < n; ++i) {
            const u8 q = quick[r.peek(kLengthBits)];
            r.at += q & 15;
            length[i] = q >> 4;
        }
        if (!fill_table(length, used, n, entries, tables + k * kTableSize)) return nullptr;
    }
    return r.finish();
}

// ---- which bytes share a code
// -----------------------------------------------------------------------------------

inline constexpr u32 kRows = 257;  // one per byte before, one for breaks

// log2(x) * 256 for 0 < x < 2^24. The conversion to floating point is exact for these and does most of the
// work: the exponent is the whole part, the mantissa nearly the fraction.
[[nodiscard]] FURL_INLINE __m256i logs(__m256i x) noexcept {
    const __m256i v = _mm256_sub_epi32(_mm256_srli_epi32(_mm256_castps_si256(_mm256_cvtepi32_ps(x)), 15),
                                       _mm256_set1_epi32(127 << 8));
    const __m256i m = _mm256_and_si256(v, _mm256_set1_epi32(255));
    const __m256i bend = _mm256_mullo_epi16(m, _mm256_sub_epi32(_mm256_set1_epi32(256), m));
    return _mm256_add_epi32(v, _mm256_mulhi_epu16(bend, _mm256_set1_epi32(88)));
}

[[nodiscard]] FURL_INLINE u32 sum_of(__m256i v) noexcept {
    const __m128i a = _mm_add_epi32(_mm256_castsi256_si128(v), _mm256_extracti128_si256(v, 1));
    const __m128i b = _mm_add_epi32(a, _mm_shuffle_epi32(a, 0x4e));
    return static_cast<u32>(_mm_cvtsi128_si32(_mm_add_epi32(b, _mm_shuffle_epi32(b, 0xb1))));
}

struct Prices {
    alignas(32) i16 of[256];
};

// Cost of each byte with a code made for these counts, in 1/256 bits.
void set_prices(const u32* count, Prices& price) noexcept {
    __m256i total = _mm256_setzero_si256();
    for (u32 s = 0; s < 256; s += 8) total = _mm256_add_epi32(total, load256(count + s));
    // bytes that did not occur count as a quarter
    const __m256i all = logs(_mm256_set1_epi32(static_cast<i32>(4 * sum_of(total) + 256))),
                  one = _mm256_set1_epi32(1);
    const auto cost = [&](u32 s) {
        return _mm256_sub_epi32(all, logs(_mm256_or_si256(_mm256_slli_epi32(load256(count + s), 2), one)));
    };
    for (u32 s = 0; s < 256; s += 16)
        store256(price.of + s, _mm256_permute4x64_epi64(_mm256_packs_epi32(cost(s), cost(s + 8)), 0xd8));
}

[[nodiscard]] FURL_INLINE u32 row_cost(const u16* row, const Prices& price) noexcept {
    __m256i sum = _mm256_setzero_si256();
    const __m256i most = _mm256_set1_epi16(32767);
    for (u32 s = 0; s < 256; s += 16)
        sum = _mm256_add_epi32(
            sum, _mm256_madd_epi16(_mm256_min_epu16(load256(row + s), most), load256(price.of + s)));
    return sum_of(sum) >> 4;
}

FURL_INLINE void add_row(const u16* row, u32* sum) noexcept {
    for (u32 s = 0; s < 256; s += 8) {
        const __m256i v = _mm256_cvtepu16_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(row + s)));
        store256(sum + s, _mm256_add_epi32(v, load256(sum + s)));
    }
}

struct Groups {
    u32 count = 1;
    u8 of[kRows] = {};
    alignas(32) u32 bytes[kMaxContexts][256];
};

// Finds groups of rows with similar contents (k-means). The more frequent rows decide, the others join in the
// end.
void find_groups(const u16* pairs, u32 most, Groups& g) noexcept {
    constexpr u32 kLeaders = 64;
    constexpr int kRounds = 2;
    const auto row = [&](u32 r) { return pairs + (r << 8); };
    u32 order[kRows], n = 0;
    for (u32 r = 0; r < kRows; ++r) {
        __m256i sum = _mm256_setzero_si256();
        for (u32 s = 0; s < 256; s += 16) {
            const __m256i v = load256(row(r) + s);
            sum = _mm256_add_epi32(sum, _mm256_add_epi32(_mm256_and_si256(v, _mm256_set1_epi32(0xffff)),
                                                         _mm256_srli_epi32(v, 16)));
        }
        if (const u32 t = sum_of(sum)) order[n++] = t << 9 | r;
    }
    std::sort(order, order + n, std::greater<>{});
    for (u32 i = 0; i < n; ++i) order[i] &= 511;
    const u32 leaders = std::min(n, kLeaders);

    Prices price[kMaxContexts];
    const auto price_of_row = [&](u32 r, Prices& p) {
        alignas(32) u32 count[256] = {};
        add_row(row(r), count);
        set_prices(count, p);
    };
    u32 alone[kLeaders],
        best[kLeaders];  // what a row costs with a code of its own, and with the best of the present ones
    for (u32 i = 0; i < leaders; ++i) {
        price_of_row(order[i], price[0]);
        alone[i] = row_cost(row(order[i]), price[0]);
        best[i] = ~0u;
    }
    // Start with the most frequent row, then always add the one that loses most in the present groups.
    u32 k = 0;
    for (u32 next = 0, loss = 1; k < most && loss; ++k) {
        price_of_row(order[next], price[k]);
        loss = 0;
        for (u32 i = 0; i < leaders; ++i) {
            if (const u32 cost = row_cost(row(order[i]), price[k]); cost < best[i]) {
                best[i] = cost;
                g.of[order[i]] = static_cast<u8>(k);
            }
            if (best[i] > alone[i] + loss) {
                loss = best[i] - alone[i];
                next = i;
            }
        }
    }
    const auto join_best = [&](u32 r) {
        u32 least = ~0u;
        for (u32 c = 0; c < k; ++c)
            if (const u32 cost = row_cost(row(r), price[c]); cost < least) {
                least = cost;
                g.of[r] = static_cast<u8>(c);
            }
    };
    for (int round = 0;; ++round) {
        std::memset(g.bytes, 0, sizeof g.bytes);
        for (u32 i = 0; i < leaders; ++i) add_row(row(order[i]), g.bytes[g.of[order[i]]]);
        for (u32 c = 0; c < k; ++c) set_prices(g.bytes[c], price[c]);
        if (round == kRounds) break;
        for (u32 i = 0; i < leaders; ++i) join_best(order[i]);
    }
    for (u32 i = leaders; i < n; ++i) {
        join_best(order[i]);
        add_row(row(order[i]), g.bytes[g.of[order[i]]]);
    }
    g.count = k;
}

// One code instead of several where these do not save enough to pay for their description.
void merge_if_cheaper(Groups& g) noexcept {
    alignas(32) u32 all[256] = {};
    const auto cost = [](const u32* count) {
        Prices p;
        set_prices(count, p);
        u64 sum = 0;
        for (u32 s = 0; s < 256; ++s) sum += static_cast<u64>(count[s]) * static_cast<u32>(p.of[s]);
        return sum;
    };
    u64 apart = 0;
    for (u32 c = 0; c < g.count; ++c) {
        for (u32 s = 0; s < 256; ++s) all[s] += g.bytes[c][s];
        apart += cost(g.bytes[c]);
    }
    const u64 used = 256 - static_cast<u64>(std::count(std::begin(all), std::end(all), 0u));
    constexpr u32 kDescription = 3 * 256;  // of a byte in one more code
    if (apart + (g.count - 1) * used * kDescription < cost(all)) return;
    g.count = 1;
    std::memset(g.of, 0, sizeof g.of);
    std::memcpy(g.bytes[0], all, sizeof all);
}

// ---- coding
// -----------------------------------------------------------------------------------------------------

struct Slice {
    usize begin, end;
};
[[nodiscard]] FURL_INLINE Slice slice(usize n, u32 stream) noexcept {
    const usize each = (n + kStreams - 1) / kStreams;
    return {std::min(n, stream * each), std::min(n, (stream + 1) * each)};
}

// Writes list[begin, end) from back to front and ends it with a one bit.
template <bool Contexts, bool Places>
u8* write_stream(const u8* list, const u16* places, usize begin, usize end, const u16* after,
                 const Code* code, u8* out) noexcept {
    u64 bits = 0;
    u32 count = 0;
    const auto put = [&](Code c) FURL_INLINE_LAMBDA {
        bits |= static_cast<u64>(c.bits) << count;
        count += c.length;
    };
    const auto flush = [&]() FURL_INLINE_LAMBDA {
        store(out, bits);
        out += count >> 3;
        bits >>= count & ~7u;
        count &= 7;
    };
    const auto code_of = [&](usize i) FURL_INLINE_LAMBDA {
        u32 context = 0;
        if constexpr (Contexts) context = after[list[i - 1]] & (Places ? places[i] : u32{kInside});
        return code[context >> 4 | list[i]];
    };
    if (end > begin) {
        usize i = end - 1;
        for (; i >= begin + 5; i -= 5) {
            put(code_of(i));
            put(code_of(i - 1));
            put(code_of(i - 2));
            put(code_of(i - 3));
            put(code_of(i - 4));
            flush();
        }
        for (; i > begin; --i) {
            put(code_of(i));
            flush();
        }
        put(code[list[begin]]);  // the first one of a stream has nothing before it
    }
    put({1, 1});
    flush();
    return out + (count ? 1 : 0);
}

// Counts how often a byte follows another one.
template <bool Places>
void count_pairs(const u8* list, const u16* places, usize n, u16* pairs) noexcept {
    const auto add = [&](u32 row, u8 byte) FURL_INLINE_LAMBDA {
        u16& x = pairs[row << 8 | byte];
        x = static_cast<u16>(x + (x != 0xffff));
    };
    for (u32 s = 0; s < kStreams; ++s) {
        const Slice part = slice(n, s);
        if (part.begin == part.end) continue;
        add(256, list[part.begin]);
        for (usize i = part.begin + 1; i < part.end; ++i) {
            u32 row = list[i - 1];
            if constexpr (Places)
                row = ((row - 256) & static_cast<u32>(-static_cast<i32>(places[i] >> 14))) + 256;
            add(row, list[i]);
        }
    }
}

}  // namespace

usize encode_list(const u8* list, usize n, const u16* places, u32 contexts, u8* out, Workspace& ws) {
    const auto plain = [&] {
        out[0] = kPlain;
        std::memcpy(out + 1, list, n);
        return n + 1;
    };
    if (n < 64) return plain();
    contexts =
        static_cast<u32>(std::min<usize>(contexts, 1 + n / 2048));  // each one has to pay for its description
    Groups g;
    if (contexts > 1) {
        ws.pairs.resize(kRows * 256);
        u16* const pairs = ws.pairs.data();
        std::memset(pairs, 0, ws.pairs.size() * sizeof(u16));
        places ? count_pairs<true>(list, places, n, pairs) : count_pairs<false>(list, places, n, pairs);
        find_groups(pairs, contexts, g);
        merge_if_cheaper(g);
        // breaks have the first code
        if (const u8 b = g.of[256]) {
            for (u8& x : g.of) x = x == b ? 0 : x == 0 ? b : x;
            std::swap(g.bytes[0], g.bytes[b]);
        }
    } else {
        std::memset(g.bytes[0], 0, sizeof g.bytes[0]);
        for (usize i = 0; i < n; ++i) ++g.bytes[0][list[i]];
    }
    if (g.count == 1 && std::ranges::count(g.bytes[0], 0u) == 255) {
        out[0] = kConstant;
        out[1] = list[0];
        return 2;
    }
    Codes c;
    c.contexts = g.count;
    std::memcpy(c.next, g.of, 256);
    Code code[kMaxContexts][256];
    usize bits = 0;
    for (u32 k = 0; k < g.count; ++k) {
        make_lengths(g.bytes[k], kMaxBits, c.length[k]);
        make_codes(c.length[k], kMaxBits, code[k]);
        u32 used = 0;
        for (u32 s = 0; s < 256; ++s) {
            bits += static_cast<usize>(g.bytes[k][s]) * code[k][s].length;
            used += code[k][s].length != 0;
        }
        if (used == 1)  // nothing to tell apart
            for (Code& x : code[k]) x = {0, 0};
    }
    out[0] = static_cast<u8>(kCoded + g.count - 1);
    u8* const sizes = write_codes(c, out + 1);
    if (static_cast<usize>(sizes - out) + kStreamSizes + bits / 8 + kStreams >= n) return plain();
    u8* to = sizes + kStreamSizes;
    u16 after[256];
    for (u32 b = 0; b < 256; ++b) after[b] = static_cast<u16>(g.of[b] << 12);
    for (u32 s = 0; s < kStreams; ++s) {
        const Slice part = slice(n, s);
        u8* const end =
            g.count == 1 ? write_stream<false, false>(list, places, part.begin, part.end, after, code[0], to)
            : places     ? write_stream<true, true>(list, places, part.begin, part.end, after, code[0], to)
                         : write_stream<true, false>(list, places, part.begin, part.end, after, code[0], to);
        const usize size = static_cast<usize>(end - to);
        for (u32 b = 0; b < 3; ++b) sizes[3 * s + b] = static_cast<u8>(size >> (8 * b));
        to = end;
    }
    return static_cast<usize>(to - out);
}

// ---- decoding
// ---------------------------------------------------------------------------------------------------

namespace {

struct Stream {
    const u8* begin;
    usize size;
    usize left;       // bits not used yet
    usize next, end;  // places in the list
    const u16* table;
};

[[nodiscard]] FURL_INLINE const u16* table_for(const u16* tables, u32 entry) noexcept {
    return reinterpret_cast<const u16*>(reinterpret_cast<const u8*>(tables) + (entry >> 1));
}

// Restores the rest of a stream with a check at every step. False unless it ends exactly.
template <bool Contexts, bool Places>
bool finish_stream(Stream& s, const u16* places, u8* list, const u16* tables) noexcept {
    for (; s.next < s.end; ++s.next) {
        // the next kMaxBits bits end at `left`, zeros take the place of missing ones
        const usize from = s.left > 64 ? (s.left - 57) >> 3 : 0, have = s.left - from * 8;
        const u64 v = have ? load<u64>(s.begin + from) << (64 - have) : 0;
        const u32 e = s.table[v >> (64 - kMaxBits)];
        if ((e & 15) > s.left) return false;
        s.left -= e & 15;
        list[s.next] = static_cast<u8>(e >> 4);
        if constexpr (Contexts) s.table = table_for(tables, e & (Places ? places[s.next + 1] : u32{kInside}));
    }
    return s.left == 0;
}

template <bool Contexts, bool Places>
bool decode_streams(Stream (&s)[kStreams], const u16* places, u8* list, const u16* tables) noexcept {
    static_assert(kStreams == 4 && 5 * kMaxBits + 7 < 63);
    if (std::min({s[0].size, s[1].size, s[2].size, s[3].size}) >= 8) {
        u64 bits[4];        // the next ones at the top, below the last one a mark
        const u8* from[4];  // where they come from
        const u16* table[4];
        for (u32 k = 0; k < 4; ++k) {
            from[k] = s[k].begin + s[k].size - 8;
            bits[k] = (load<u64>(from[k]) | 1) << (s[k].size * 8 - s[k].left);
            table[k] = tables;
        }
        const usize each = s[0].end, shortest = s[3].end - s[3].next;
        usize i = 0;
        while (true) {
            // five bytes take at most seven bytes of each stream
            usize rounds = (shortest - i) / 5;
            for (u32 k = 0; k < 4; ++k)
                rounds = std::min(rounds, static_cast<usize>(from[k] - s[k].begin) / 7);
            if (!rounds) break;
            for (const usize stop = i + rounds * 5; i < stop; i += 5) {
                const auto step = [&](u32 k, usize at) FURL_INLINE_LAMBDA {
                    const u32 e = table[k][bits[k] >> (64 - kMaxBits)];
                    bits[k] <<= e & 15;
                    list[at] = static_cast<u8>(e >> 4);
                    if constexpr (Contexts)
                        table[k] =
                            table_for(tables, e & (Places ? load<u32>(places + at + 1) : u32{kInside}));
                };
                const auto all = [&](usize at) FURL_INLINE_LAMBDA {
                    step(0, at);
                    step(1, at + each);
                    step(2, at + 2 * each);
                    step(3, at + 3 * each);
                };
                all(i);
                all(i + 1);
                all(i + 2);
                all(i + 3);
                all(i + 4);
                for (u32 k = 0; k < 4; ++k) {
                    const u32 used = static_cast<u32>(std::countr_zero(bits[k]));
                    from[k] -= used >> 3;
                    bits[k] = (load<u64>(from[k]) | 1) << (used & 7);
                }
            }
        }
        for (u32 k = 0; k < 4; ++k) {
            s[k].next += i;
            s[k].left = static_cast<usize>(from[k] - s[k].begin) * 8 + 64 -
                        static_cast<usize>(std::countr_zero(bits[k]));
            s[k].table = table[k];
        }
    }
    bool good = true;
    for (Stream& x : s) good &= finish_stream<Contexts, Places>(x, places, list, tables);
    return good;
}

}  // namespace

const u8* decode_list(const u8* in, const u8* in_end, const u16* places, u8* list, usize n, Workspace& ws) {
    if (in >= in_end) return nullptr;
    const u32 mode = *in++;
    if (mode == kPlain) {
        if (static_cast<usize>(in_end - in) < n) return nullptr;
        std::memcpy(list, in, n);
        return in + n;
    }
    if (mode == kConstant) {
        if (in == in_end) return nullptr;
        std::memset(list, *in, n);
        return in + 1;
    }
    const u32 contexts = mode - kCoded + 1;
    if (contexts > kMaxContexts) return nullptr;
    ws.tables.resize(kMaxContexts * kTableSize + 16);
    u16* const tables = ws.tables.data();
    in = read_codes(in, in_end, contexts, tables);
    if (!in || static_cast<usize>(in_end - in) < kStreamSizes) return nullptr;
    const u8* const sizes = in;
    in += kStreamSizes;
    Stream s[kStreams];
    for (u32 k = 0; k < kStreams; ++k) {
        const usize size = load<u32>(sizes + 3 * k) & 0xffffff;
        if (size == 0 || size > static_cast<usize>(in_end - in) || in[size - 1] == 0) return nullptr;
        const Slice part = slice(n, k);
        s[k] = {in,         size,     size * 8 - static_cast<usize>(std::countl_zero(in[size - 1])) - 1,
                part.begin, part.end, tables};
        in += size;
    }
    const bool good = contexts == 1 ? decode_streams<false, false>(s, places, list, tables)
                      : places      ? decode_streams<true, true>(s, places, list, tables)
                                    : decode_streams<true, false>(s, places, list, tables);
    return good ? in : nullptr;
}

}  // namespace furl::quick
