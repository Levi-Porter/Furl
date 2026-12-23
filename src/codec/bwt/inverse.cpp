#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <memory>
#include <new>
#include <utility>

#include "bwt.hpp"
#include "simd.hpp"

// Number the rows 1 to n (row 0 belongs to the sentinel). Row r starts with some character of the text, and
// the suffix one further on has row next(r). Both follow from the transform alone: its k-th 'x' belongs to
// the k-th row that starts with 'x'. Decoding a piece is then a walk from row to row, and since every step
// may miss the cache, a thread walks through several pieces by turns.
//
// There are three kinds of tables:
//  - Plain: next(r) and the character of row r in 32 bits. Quick to build, one access per byte.
//  - Pairs: next(next(r)) and the second character; the first one follows from r, because rows are sorted by
//    it. One access per two bytes, but it takes much longer to build. For threads that work on a block each.
//  - Packed: like the plain one in half the space, but slower to build. For threads that share the work on
//    a large block, when a plain table would not fit the cache they have in common.
namespace furl::bwt {
namespace {

using namespace detail;

void count_bytes(const u8* p, std::size_t n, u32* counts) {
    // Four tables, so that runs of equal bytes do not serialise on one counter.
    alignas(64) u32 c[4][256] = {};
    std::size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        const u64 w = load<u64>(p + i);
        for (unsigned k = 0; k < 8; ++k) ++c[k % 4][w >> (8 * k) & 255];
    }
    for (; i < n; ++i) ++c[0][p[i]];
    for (u32 s = 0; s < 256; ++s) counts[s] = c[0][s] + c[1][s] + c[2][s] + c[3][s];
}

struct Pieces {
    std::size_t size;  // of all but the last
    u32 count;         // of those that are not empty
    std::size_t last;  // size of the last one

    Pieces(std::size_t n, unsigned lanes)
        : size(piece_size(n, lanes)),
          count(static_cast<u32>((n + size - 1) / size)),
          last(n - (count - 1) * size) {}
};

bool plausible(std::size_t n, const u32* starts, unsigned lanes) {
    if (n > kMaxBlock || lanes < 1 || lanes > kMaxLanes) return false;
    for (u32 k = 0; n && k < Pieces(n, lanes).count; ++k) {
        if (starts[k] - 1 >= n) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// The transform in parts
// ---------------------------------------------------------------------------------------------
// So that several threads can fill a table. Part p enters the rows whose next row, less 1, is in [p, p + 1) *
// size. Their characters follow each other in the transform; part 0 begins with the last character of the
// text, which has no next row.

using Counts = u32[256];

struct Parts {
    u32 n = 0, size = 1, count = 0;
    u32 text_row = 0;  // row of the whole text, less 1; nobody's next row
    // [part][c]: first row, less 1, of the c's that come from a part; behind the last part, the end of all
    // c's.
    Counts* rows = nullptr;

    Parts() = default;
    Parts(u32 all, u32 part_size, u32 primary)
        : n(all), size(part_size), count((n + size - 1) / size), text_row(primary - 1) {}
    [[nodiscard]] std::size_t bytes() const { return (count + 1) * sizeof(Counts); }
    [[nodiscard]] u32 begin_in_transform(u32 part) const {
        const u32 next = std::min(n, part * size);
        return part ? next + (next <= text_row) : 0;
    }
};

void count_part(const Parts& parts, const u8* bwt, u32 part) {
    const u32 begin = parts.begin_in_transform(part);
    count_bytes(bwt + begin, parts.begin_in_transform(part + 1) - begin, parts.rows[part]);
}
// Makes rows of the counts.
void add_up(const Parts& parts) {
    Counts sum = {};
    for (u32 p = 0; p < parts.count; ++p) {
        for (u32 c = 0; c < 256; ++c) sum[c] += parts.rows[p][c];
    }
    for (u32 c = 0, before = 0; c < 256; ++c) before += std::exchange(sum[c], before);
    for (u32 p = 0; p < parts.count; ++p) {
        for (u32 c = 0; c < 256; ++c) {
            const u32 count = parts.rows[p][c];
            parts.rows[p][c] = sum[c];
            sum[c] += count;
        }
    }
    std::copy_n(sum, 256, parts.rows[parts.count]);
}

// ---------------------------------------------------------------------------------------------
// Plain table
// ---------------------------------------------------------------------------------------------
// An entry holds the next row, less 1, in its high 24 bits and the character in the low ones. Whatever the
// bytes are, next() is a permutation, so every index computed here stays in range.

// Enters bwt[j, end). left[c] is the row, less 1, for the next occurrence of c; its next row is j - less.
void enter_shifted(const u8* bwt, u32 j, u32 end, u32 less, u32* left, u32* step) {
    const __m256i up = _mm256_slli_epi32(_mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7), 8);
    alignas(32) u32 at[8], entry[8];
    for (; j + 8 <= end; j += 8) {
        const u64 v = load<u64>(bwt + j);
        if (v == 0x0101010101010101 * u64{static_cast<u8>(v)}) {  // a run goes to consecutive rows
            const u32 c = static_cast<u8>(v), r = left[c];
            left[c] = r + 8;
            const __m256i base = _mm256_set1_epi32(static_cast<int>((j - less) << 8 | c));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(step + r), _mm256_add_epi32(base, up));
            continue;
        }
        // The rows of all eight first: a store whose address depends on a counter just read would hold up the
        // reading of the next counter.
        for (unsigned i = 0; i < 8; ++i) {
            const u32 c = static_cast<u8>(v >> (8 * i)), r = left[c];
            left[c] = r + 1;
            at[i] = r;
        }
        const __m256i c = _mm256_cvtepu8_epi32(_mm_cvtsi64_si128(static_cast<i64>(v)));
        const __m256i next = _mm256_add_epi32(_mm256_set1_epi32(static_cast<int>((j - less) << 8)), up);
        _mm256_store_si256(reinterpret_cast<__m256i*>(entry), _mm256_or_si256(c, next));
        for (unsigned i = 0; i < 8; ++i) step[at[i]] = entry[i];
    }
    for (; j < end; ++j) step[left[bwt[j]]++] = (j - less) << 8 | bwt[j];
}
// The same for any stretch of the transform.
void enter(const u8* bwt, u32 begin, u32 end, u32 text_row, u32* left, u32* step) {
    if (begin == 0) {
        // The last character of the text. Nothing follows, and valid data never goes on from here.
        step[left[bwt[0]]++] = bwt[0];
        begin = 1;
    }
    // The rows after that of the whole text are one off, since the transform leaves out its sentinel.
    enter_shifted(bwt, begin, std::min(end, text_row + 1), 1, left, step);
    enter_shifted(bwt, std::max(begin, text_row + 1), end, 0, left, step);
}

struct PlainTable {
    u32* step;
    [[nodiscard]] static u32 place(u32 row) { return row; }
    // Returns the character of the row at a place and goes on to the next row.
    FURL_INLINE u8 follow(u32& at) const {
        const u32 e = step[at];
        at = e >> 8;
        // Waiting for this in the next turn would fill the reorder buffer long before the accesses of the
        // other pieces are under way.
        prefetch(step + at);
        return static_cast<u8>(e);
    }
};

// ---------------------------------------------------------------------------------------------
// Packed table
// ---------------------------------------------------------------------------------------------
// Rows with the same character have growing next rows, mostly close to each other. So 30 rows share a line of
// 64 bytes with a common base, and each needs only 16 bits. Rows go by their place in the table, counted in
// units of 16 bits; that saves the walk a division.
//
//   30 x 16 bits   place of the next row, less head >> 7
//   head, 32 bits  character | base << 7, where the base is a multiple of 32
//             or   256 | number << 9: the next rows and characters are in this block of `side`, because the
//                  next rows lie too far apart or the rows have several characters

constexpr u32 kLineRows = 30, kLinePlaces = 32;
constexpr u32 kPartRows = 2048 * kLineRows;  // all their places agree but for the low 16 bits
constexpr u32 kSideFlag = 256;

FURL_INLINE u32 place_of(u32 row) {
    return row + row / kLineRows * 2;
}
FURL_INLINE u32 row_of(u32 place) {
    return place - place / kLinePlaces * 2;
}

struct PackedTable {
    u16* places = nullptr;  // the lines
    u32* side = nullptr;    // blocks of 32: next row << 8 | character

    [[nodiscard]] static u32 lines(u32 n) { return (n + kLineRows - 1) / kLineRows; }
    // For one character, the next rows of different lines do not overlap. Hence few of them can span 65504
    // places or more; and there are fewer than 256 lines with several characters.
    [[nodiscard]] static u32 side_blocks(u32 n) {
        return std::min(lines(n), 256 * ((n + kPartRows - 1) / kPartRows + 2) + 257);
    }
    [[nodiscard]] static std::size_t bytes(u32 n) {
        return std::size_t{lines(n)} * 64 + std::size_t{side_blocks(n)} * 128;
    }
    void put_at(std::byte* memory, u32 n) {  // aligned to 64 bytes
        places = reinterpret_cast<u16*>(memory);
        side = reinterpret_cast<u32*>(places + std::size_t{lines(n)} * kLinePlaces);
    }

    [[nodiscard]] static u32 place(u32 row) { return place_of(row); }
    FURL_INLINE u8 follow(u32& at) const {
        const u32 head = load<u32>(places + (at | (kLinePlaces - 1)) - 1);
        u32 next = (head >> 7) + places[at], c = head;
        if (head & kSideFlag) [[unlikely]] {
            c = side[std::size_t{head >> 9} * 32 + at % kLinePlaces];
            next = place_of(c >> 8);
        }
        at = next;
        prefetch(places + next);
        return static_cast<u8>(c);
    }
};

// Places, from that of the first row of a line, of eight rows beginning with the q-th of the line.
constexpr auto kEightPlaces = [] {
    std::array<std::array<u16, 8>, kLineRows> a{};
    for (u32 q = 0; q < kLineRows; ++q) {
        for (u32 i = 0; i < 8; ++i) a[q][i] = static_cast<u16>(q + i + (q + i >= kLineRows ? 2 : 0));
    }
    return a;
}();
// Enters the low bits of the places of next rows [next, end), whose characters are bwt[next, end). left[c] is
// the row, less 1, for the next occurrence of c.
void enter_places(const u8* bwt, u32 next, u32 end, u32 part_begin, u32* left, u16* places) {
    if (next >= end) return;
    u32 q = (next - part_begin) % kLineRows, line = (next - part_begin) / kLineRows * kLinePlaces;
    alignas(16) u16 entry[8];
    u32 at[8];
    for (; next + 8 <= end; next += 8) {
        const u64 v = load<u64>(bwt + next);
        const __m128i e =
            _mm_add_epi16(_mm_set1_epi16(static_cast<short>(line)),
                          _mm_loadu_si128(reinterpret_cast<const __m128i*>(kEightPlaces[q].data())));
        if ((q += 8) >= kLineRows) {
            q -= kLineRows;
            line += kLinePlaces;
        }
        const u32 c = static_cast<u8>(v), first = place_of(left[c]);
        if (v == 0x0101010101010101 * u64{c} && first % kLinePlaces + 8 <= kLineRows) {  // a run
            left[c] += 8;
            _mm_storeu_si128(reinterpret_cast<__m128i*>(places + first), e);
            continue;
        }
        // Equal characters are often close together, and each has to wait for the counter of the one before.
        // So the counters are rows; computing the places does not hold up the next character.
        for (unsigned i = 0; i < 8; ++i) at[i] = place_of(left[static_cast<u8>(v >> (8 * i))]++);
        _mm_store_si128(reinterpret_cast<__m128i*>(entry), e);
        for (unsigned i = 0; i < 8; ++i) places[at[i]] = entry[i];
    }
    for (; next < end; ++next)
        places[place_of(left[bwt[next]]++)] = static_cast<u16>(place_of(next - part_begin));
}
void enter_part(const Parts& parts, u32 part, const u8* bwt, const PackedTable& t) {
    Counts left;
    std::copy_n(parts.rows[part], 256, left);
    const u32 begin = part * kPartRows, end = std::min(parts.n, begin + kPartRows);
    if (part == 0) t.places[place_of(left[bwt[0]]++)] = 0;  // valid data never goes on from here
    enter_places(bwt + 1, begin, std::min(end, parts.text_row), begin, left, t.places);
    enter_places(bwt, std::max(begin, parts.text_row + 1), end, begin, left, t.places);
}
void enter_part(const Parts& parts, u32 part, const u8* bwt, const PlainTable& t) {
    enter(bwt, parts.begin_in_transform(part), parts.begin_in_transform(part + 1), parts.text_row,
          parts.rows[part], t.step);
}

// Completes lines [line, end), which hold the low bits of the places of the next rows.
void pack_lines(const Parts& parts, const PackedTable& t, u32 line, u32 end, std::atomic<u32>& side_used) {
    const auto set_head = [&](u32 k, u32 head) {
        std::memcpy(t.places + std::size_t{k} * kLinePlaces + kLineRows, &head, sizeof head);
    };
    const auto low_bits = [&](u32 row) { return u32{t.places[place_of(row)]}; };
    const auto take_side_block = [&](u32 k) {
        const u32 number = side_used.fetch_add(1, std::memory_order_relaxed);
#ifdef FURL_BWT_CHECKS
        if (number >= PackedTable::side_blocks(parts.n)) std::abort();
#endif
        set_head(k, number << 9 | kSideFlag);
        return t.side + std::size_t{number} * 32;
    };
    // The part of the transform that the character of a row comes from tells the high bits.
    const auto part_of = [&](u32 row, u32 c) {
        u32 low = 0, high = parts.count;
        while (high - low > 1) {
            const u32 middle = (low + high) / 2;
            (parts.rows[middle][c] <= row ? low : high) = middle;
        }
        return low;
    };
    const Counts& ends = parts.rows[parts.count];
    for (u32 c = 0; line < end;) {
        const u32 begin = line * kLineRows;
        while (ends[c] <= begin) ++c;
        const u32 pure = std::min(end, ends[c] / kLineRows);  // lines before this one hold nothing but c's
        if (line >= pure) {
            u32* const to = take_side_block(line++);
            for (u32 row = begin, x = c; row < std::min(parts.n, begin + kLineRows); ++row) {
                while (ends[x] <= row) ++x;
                to[row - begin] = row_of(part_of(row, x) << 16 | low_bits(row)) << 8 | x;
            }
            continue;
        }
        for (u32 p = part_of(begin, c); line < pure; ++line) {
            const u32 row = line * kLineRows;
            while (parts.rows[p + 1][c] <= row) ++p;
            u32 last_part = p;
            while (parts.rows[last_part + 1][c] < row + kLineRows) ++last_part;
            u16* const at = t.places + std::size_t{line} * kLinePlaces;
            const u32 first = p << 16 | at[0], last = last_part << 16 | at[kLineRows - 1];
            const u32 head = ((first - (c >> 7)) & ~31u) << 7 | c;
            if (first >= c >> 7 && last - (head >> 7) < 65536) [[likely]] {
                const __m256i base = _mm256_set1_epi16(static_cast<short>(head >> 7));
                for (u32 k = 0; k < kLinePlaces; k += 16) {
                    __m256i* const v = reinterpret_cast<__m256i*>(at + k);
                    _mm256_storeu_si256(v, _mm256_sub_epi16(_mm256_loadu_si256(v), base));
                }
                set_head(line, head);
            } else {
                u32* const to = take_side_block(line);
                for (u32 k = 0, q = p; k < kLineRows; ++k) {
                    while (parts.rows[q + 1][c] <= row + k) ++q;
                    to[k] = row_of(q << 16 | at[k]) << 8 | c;
                }
            }
            p = last_part;
        }
    }
}

// ---------------------------------------------------------------------------------------------
// The walk through these tables
// ---------------------------------------------------------------------------------------------

// Decodes bytes [from, to) of W pieces by turns. out[k] is the begin of a piece, at[k] the place it goes on
// from.
template <u32 W, class Table>
void walk(const Table table, u32 (&at)[W], u8* const (&out)[W], std::size_t from, std::size_t to) {
    // The output is far from the caches of this core, so it gets eight bytes at a time. They are read back
    // one round after they were collected: right away, that would have to wait until the last ones have left
    // the store queue.
    alignas(64) u8 bytes[2][W][8];
    std::size_t i = from;
    u32 round = 0;
    const auto write = [&](const u8(&done)[W][8]) {
        for (u32 k = 0; k < W; ++k) std::memcpy(out[k] + i - 8, done[k], 8);
    };
    for (; i + 8 <= to; i += 8, ++round) {
        u8(&now)[W][8] = bytes[round % 2];
        for (u32 turn = 0; turn < 8; ++turn) {
            for (u32 k = 0; k < W; ++k) now[k][turn] = table.follow(at[k]);
        }
        if (round) write(bytes[(round + 1) % 2]);
    }
    if (round) write(bytes[(round + 1) % 2]);
    for (; i < to; ++i) {
        for (u32 k = 0; k < W; ++k) out[k][i] = table.follow(at[k]);
    }
}
// Decodes pieces [first, last), at most W. Every step waits for a cache far away, so a few pieces take as
// long as many by turns. The first piece fills the gaps: decoding it more than once costs next to nothing.
template <u32 W, class Table>
void decode_group(const Table& table, const u32* starts, const Pieces& pieces, u32 first, u32 last,
                  u8* text) {
    u32 at[W];
    u8* out[W];
    for (u32 k = 0; k < W; ++k) {
        const u32 piece = first + k < last ? first + k : first;
        at[k] = Table::place(starts[piece] - 1);
        out[k] = text + piece * pieces.size;
    }
    const bool short_one = last == pieces.count;
    walk(table, at, out, 0, short_one ? pieces.last : pieces.size);
    if (short_one && last - first > 1) {
        at[last - 1 - first] = at[0];
        out[last - 1 - first] = out[0];
        walk(table, at, out, pieces.last, pieces.size);
    }
}
template <class Table>
void decode_pieces(const Table& table, const u32* starts, const Pieces& pieces, u32 first, u32 last,
                   u8* text) {
    for (; last - first > 16; first += 16) decode_group<16>(table, starts, pieces, first, first + 16, text);
    const u32 count = last - first;
    if (count > 8)
        decode_group<16>(table, starts, pieces, first, last, text);
    else if (count > 4)
        decode_group<8>(table, starts, pieces, first, last, text);
    else if (count > 1)
        decode_group<4>(table, starts, pieces, first, last, text);
    else
        decode_group<1>(table, starts, pieces, first, last, text);
}

// ---------------------------------------------------------------------------------------------
// Table of pairs
// ---------------------------------------------------------------------------------------------

constexpr u32 kNextMask = 0xFFFFFF;  // low 24 bits: next row, less 1; high 8 bits: a character

struct alignas(64) PairTables {
    u32 rows_before[257];         // number of rows (without row 0) starting with a smaller character
    u32 left[256];                // row that the next occurrence of a character belongs to
    alignas(64) u32 pair[65536];  // next free entry for the pair (x, y), at [x << 8 | y]
    alignas(64) u8 first[8192];   // first character of row (g << shift) + 1
    unsigned shift;
};

void build_pairs(const u8* bwt, u32 n, u32 primary, PairTables& t, u32* step) {
    count_bytes(bwt, n, t.rows_before);
    u32 sum = 0;
    for (u32 c = 0; c < 256; ++c) {
        sum += std::exchange(t.rows_before[c], sum);
        t.left[c] = t.rows_before[c] + 1;
    }
    t.rows_before[256] = sum;

    // Pair counts: the rows starting with y hold in the last column the characters x that precede it.
    std::memset(t.pair, 0, sizeof t.pair);
    for (u32 y = 0; y < 256; ++y) {
        const u32 begin = t.rows_before[y] + 1, end = t.rows_before[y + 1] + 1;
        for (u32 r = begin; r < std::min(end, primary); ++r) ++t.pair[u32{bwt[r]} << 8 | y];
        for (u32 r = std::max(begin, primary + 1); r < end; ++r) ++t.pair[u32{bwt[r - 1]} << 8 | y];
    }
    // Turn them into positions. The last text character x is followed by the sentinel, so its row comes first
    // among those starting with x; nothing is decoded from it but that one character.
    for (u32 x = 0; x < 256; ++x) {
        u32 at = t.rows_before[x];
        if (x == bwt[0]) step[at++] = 0;
        for (u32 y = 0; y < 256; ++y) at += std::exchange(t.pair[x << 8 | y], at);
    }

    // In batches, for the same reason as in enter().
    constexpr u32 kBatch = 128;
    alignas(64) u32 pair[kBatch], at[kBatch];
    const auto place = [&](u32 j, u32 end, u32 less) {
        while (j < end) {
            const u32 count = std::min(kBatch, end - j);
            u32 k = 0;
            for (u32 i = 0; i < count; ++i) {
                const u32 y = bwt[j + i], r = t.left[y];
                t.left[y] = r + 1;
                // The text begins in row `primary`: no character to the left, no entry.
                pair[i] = r == primary ? ~0u : u32{bwt[r - (r > primary)]} << 8 | y;
            }
            for (; k < count; ++k) {
                if (pair[k] == ~0u) [[unlikely]] {
                    at[k] = n;  // spare entry behind the table
                    pair[k] = 0;
                    continue;
                }
                at[k] = t.pair[pair[k]]++;
                prefetch_write(step + at[k]);
            }
            for (u32 i = 0; i < count; ++i) step[at[i]] = pair[i] << 24 | (j + i - less);
            j += count;
        }
    };
    {  // the first one is followed by the sentinel; its value is never used by valid data
        const u32 y = bwt[0], r = t.left[y]++;
        if (r != primary) step[t.pair[u32{bwt[r - (r > primary)]} << 8 | y]++] = y << 24;
    }
    place(1, primary, 1);
    place(std::max(primary, 1u), n, 0);

    t.shift = 0;
    while ((n - 1) >> t.shift >= std::size(t.first)) ++t.shift;
    u32 x = 0;
    for (u32 g = 0; g <= (n - 1) >> t.shift; ++g) {
        while (g << t.shift >= t.rows_before[x + 1]) ++x;
        t.first[g] = static_cast<u8>(x);
    }
}

FURL_INLINE u32 first_of(const PairTables& t, u32 row) {
    u32 x = t.first[row >> t.shift];
    while (row >= t.rows_before[x + 1]) [[unlikely]]
        ++x;
    return x;
}

// Decodes `pairs` pairs for each of W pieces by turns.
template <u32 W>
void walk_pairs(const PairTables& t, const u32* step, u32* rows, u8* out, std::size_t piece,
                std::size_t pairs) {
    for (std::size_t i = 0; i < pairs; ++i) {
        for (u32 k = 0; k < W; ++k) {
            const u32 r = rows[k], e = step[r];
            rows[k] = e & kNextMask;
            prefetch(step + rows[k]);
            const u16 xy = static_cast<u16>(first_of(t, r) | e >> 24 << 8);
            std::memcpy(out + k * piece + 2 * i, &xy, 2);
        }
    }
}
void walk_pairs(const PairTables& t, const u32* step, u32* rows, u32 count, u8* out, std::size_t piece,
                std::size_t pairs) {
    const auto by = [&]<u32 W>(std::integral_constant<u32, W>) {
        for (; count >= W; count -= W, rows += W, out += W * piece)
            walk_pairs<W>(t, step, rows, out, piece, pairs);
    };
    by(std::integral_constant<u32, 32>{});
    by(std::integral_constant<u32, 16>{});
    by(std::integral_constant<u32, 4>{});
    by(std::integral_constant<u32, 1>{});
}
void decode_pairs(const PairTables& t, const u32* step, const u32* starts, const Pieces& pieces, u8* text) {
    u32 rows[kMaxLanes];
    for (u32 k = 0; k < pieces.count; ++k) rows[k] = starts[k] - 1;
    const std::size_t common = pieces.last / 2;
    walk_pairs(t, step, rows, pieces.count, text, pieces.size, common);
    u8* const end = text + (pieces.count - 1) * pieces.size + pieces.last;
    if (pieces.last % 2) end[-1] = static_cast<u8>(first_of(t, rows[pieces.count - 1]));
    walk_pairs(t, step, rows, pieces.count - 1, text + 2 * common, pieces.size, pieces.size / 2 - common);
}

// Up to this size one thread is better off with a plain table.
constexpr std::size_t kPlainLimit = std::size_t{3} << 18;

}  // namespace

bool inverse(const u8* bwt, std::size_t n, const u32* starts, unsigned lanes, u8* text, Workspace& ws) {
    if (!plausible(n, starts, lanes)) return false;
    if (n == 0) return true;
    const Pieces pieces(n, lanes);
    const u32 size = static_cast<u32>(n);
    if (n <= kPlainLimit) {
        u32* const step = reinterpret_cast<u32*>(ws.reserve(n * sizeof(u32)));
        Counts left;
        count_bytes(bwt, n, left);
        for (u32 sum = 0; u32& c : left) sum += std::exchange(c, sum);
        enter(bwt, 0, size, starts[0] - 1, left, step);
        decode_pieces(PlainTable{step}, starts, pieces, 0, pieces.count, text);
    } else {
        std::byte* const memory = ws.reserve(sizeof(PairTables) + (n + 1) * sizeof(u32));
        PairTables& tables = *reinterpret_cast<PairTables*>(memory);
        u32* const step = reinterpret_cast<u32*>(memory + sizeof(PairTables));
        build_pairs(bwt, size, starts[0], tables, step);
        decode_pairs(tables, step, starts, pieces, text);
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// Jobs
// ---------------------------------------------------------------------------------------------
// The work comes in phases, and each of them in small portions that threads take as they come. So a thread
// held up by another program delays the others as little as possible, and nobody waits for one that is not
// there. Only between two phases everybody has to wait for the last portion.

namespace {

constexpr int kSpins = 4000;

// Waits for a condition: spins for a moment, then sleeps on the variable.
template <class T, class Condition>
void wait_until(const std::atomic<T>& variable, Condition condition) {
    for (;;) {
        T value = variable.load(std::memory_order_acquire);
        for (int spins = 0; spins < kSpins; ++spins) {
            if (condition(value)) return;
            _mm_pause();
            value = variable.load(std::memory_order_acquire);
        }
        if (condition(value)) return;
        variable.wait(value, std::memory_order_acquire);
    }
}

class Phase {
  public:
    // Does portions, of all below `count`, until none is left to begin. Others may still be at theirs.
    template <class Work>
    void take(u32 count, Work work) {
        take(count, work, [] {});
    }
    // Whoever completes the last portion calls last().
    template <class Work, class Last>
    void take(u32 count, Work work, Last last) {
        for (u32 i; (i = next_.fetch_add(1, std::memory_order_relaxed)) < count;) {
            work(i);
            if (done_.fetch_add(1, std::memory_order_acq_rel) + 1 == count) {
                last();
                done_.store(count + 1, std::memory_order_release);
                done_.notify_all();
            }
        }
    }
    // Until all portions and last() are done.
    void wait(u32 count) const {
        wait_until(done_, [count](u32 done) { return done > count; });
    }

  private:
    alignas(64) std::atomic<u32> next_{0};
    alignas(64) std::atomic<u32> done_{0};
};

// Whether a plain table for a block of n characters would be too large for the cache that the threads share.
// As a rule two blocks are in there, since some threads begin the next one while others complete the last:
// transform, text and plain table of both take 12 n bytes. Measured with an L3 cache of 32 MB. If more of
// them share it, or others work there, smaller ones do not fit either: with 8 blocks of 1 MB, packed tables
// are three times as fast.
bool needs_packing(u32 n, bool crowded) {
#ifdef FURL_BWT_CHECKS
    static_cast<void>(crowded);
    return n % 4 != 0;  // for small ones, too, so that it gets something to do
#else
    return n > (crowded ? 1u << 19 : 5u << 19);
#endif
}

constexpr u32 kLinesPerPortion = 2048;

}  // namespace

struct InverseJob::State {
    State(const u8* bwt_, std::size_t n_, const u32* starts_, unsigned lanes_, u8* text_, Workspace& ws,
          bool crowded)
        : bwt(bwt_), starts(starts_), text(text_), lanes(lanes_), valid(plausible(n_, starts_, lanes_)) {
        if (!valid || n_ == 0) return;
        n = static_cast<u32>(n_);
        is_packed = needs_packing(n, crowded);
        parts = Parts(n, is_packed ? kPartRows : std::max(n / kMostParts + 1, kLeastPart), starts[0]);
        std::byte* const memory =
            ws.reserve(parts.bytes() + (is_packed ? PackedTable::bytes(n) : std::size_t{n} * sizeof(u32)));
        parts.rows = reinterpret_cast<Counts*>(memory);
        if (is_packed)
            packed.put_at(memory + parts.bytes(), n);
        else
            plain.step = reinterpret_cast<u32*>(memory + parts.bytes());
    }

    void build(const PlainTable& table) { enter_all(table); }
    void build(const PackedTable& table) {
        enter_all(table);
        const u32 lines = PackedTable::lines(n), portions = (lines + kLinesPerPortion - 1) / kLinesPerPortion;
        pack.take(portions, [&](u32 i) {
            const u32 first = i * kLinesPerPortion;
            pack_lines(parts, table, first, std::min(first + kLinesPerPortion, lines), side_used);
        });
        pack.wait(portions);
    }
    template <class Table>
    void enter_all(const Table& table) {
        enter_rows.take(parts.count, [&](u32 p) { enter_part(parts, p, bwt, table); });
        enter_rows.wait(parts.count);
    }
    template <class Table>
    void work(const Table& table) {
        count.take(parts.count, [&](u32 p) { count_part(parts, bwt, p); }, [&] { add_up(parts); });
        count.wait(parts.count);
        build(table);
        const Pieces pieces(n, lanes);
        // Something for everybody if there are few pieces, else as many at a time as are useful.
        const u32 together = pieces.count > 128 ? 16 : 8;
        decode.take((pieces.count + together - 1) / together, [&](u32 i) {
            const u32 first = i * together;
            decode_pieces(table, starts, pieces, first, std::min(first + together, pieces.count), text);
        });
    }

    static constexpr u32 kMostParts = 64, kLeastPart = 1u << 15;  // of the transform, for plain tables
    const u8* const bwt;
    const u32* const starts;
    u8* const text;
    const unsigned lanes;
    const bool valid;
    u32 n = 0;
    bool is_packed = false;
    Parts parts;
    PlainTable plain{nullptr};  // one or the other
    PackedTable packed;
    Phase count, enter_rows, pack, decode;
    alignas(64) std::atomic<u32> side_used{0};
};

InverseJob::InverseJob(const u8* bwt, std::size_t n, const u32* starts, unsigned lanes, u8* text,
                       Workspace& ws, bool crowded)
    : state_(std::make_unique<State>(bwt, n, starts, lanes, text, ws, crowded)) {}
InverseJob::~InverseJob() = default;
std::size_t InverseJob::memory(std::size_t n, bool crowded) noexcept {
    return n * 2 + (needs_packing(static_cast<u32>(n), crowded) ? PackedTable::bytes(static_cast<u32>(n))
                                                                : n * sizeof(u32));
}

void InverseJob::work() noexcept {
    State& s = *state_;
    if (s.n == 0) return;
    if (s.is_packed)
        s.work(s.packed);
    else
        s.work(s.plain);
}
bool InverseJob::finish() {
    work();  // in case that nobody has come
    return state_->valid;
}

}  // namespace furl::bwt
