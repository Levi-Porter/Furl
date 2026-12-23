// One block of text on its way through the sort, and what the threads that work on it share.
// Part of two_stage.cpp.
#pragma once

#include <algorithm>
#include <atomic>

#include "bwt.hpp"
#include "codes.hpp"
#include "simd.hpp"
#include "two_stage.hpp"
#include "word_sort.hpp"

namespace furl::bwt::detail {

// The tests also use a build that checks the order of every bucket, and in which the limits are so low that
// code for rare situations, like buckets that are too large, runs all the time.
#ifdef FURL_BWT_CHECKS
inline constexpr bool kChecks = true;
#else
inline constexpr bool kChecks = false;
#endif

// Queue entries, one 32-bit word for a suffix:
//   top bit 0:  the characters to its left, nearest one in the lowest byte, up to and including the B*
//               suffix that ends the chain. At most four, and the fourth below 128.
//   kList:      the nearest character in the low byte, and in bits 8-29 the index in `links` of the entry
//               for the suffix one further left. For longer chains.
//   kPosition:  the position of the suffix in the text. For chains that contain the start of a piece, whose
//               row has to be noted, and for very long ones.
//   kRun:       to the left, the first character of the suffix itself is repeated some more times, as many
//               as bits 24-27 tell. Before that come the three characters in bits 0-23, or with kThenList
//               what the entry in `links` with this index says. Indented text has many such chains.
inline constexpr u32 kFlag = 0x80000000u;
inline constexpr u32 kList = kFlag;
inline constexpr u32 kPosition = 0xC0000000u;
inline constexpr u32 kPositionMask = 0xFFFFFF;
inline constexpr u32 kRun = 0xE0000000u;
inline constexpr u32 kThenList = 0x10000000u;
inline constexpr u32 kLongestRun = 15;
inline constexpr unsigned kRunShift = 24;
inline constexpr u32 kMaxLinks = 1u << 22;
inline constexpr u32 kLongestList = 1000;  // characters of a chain that does without the text

inline constexpr std::size_t kChunk = 4096;  // bytes; a page, so that the hardware prefetcher follows
inline constexpr u32 kChunkWords = kChunk / 4;
inline constexpr u32 kNone = ~u32{0};

struct Record {
    u64 key;    // 64 bits of code
    u64 value;  // character to the left, queue entry for the suffix one further left (32 bits), position (24)
};
struct DeepRecord {
    u64 key;
    u64 deeper;  // the code string from some characters further on, see Block::skip
    u64 value;
};
inline constexpr u32 kLine = 32;  // records written to memory at once
// Records are kept in blocks of 256 or 512: one or three chunks.
template <class R>
inline constexpr u32 kBlock = sizeof(R) == 16 ? 256 : 512;
template <class R>
inline constexpr u32 kBlockChunks = kBlock<R> * sizeof(R) / kChunk;

inline constexpr u32 kMaxBuckets = kChecks ? 24 : 512;
inline constexpr u32 kBucketTarget =
    kChecks ? 60 : 1500;  // suffixes per bucket, if there can be enough buckets
inline constexpr unsigned kTopBits = 11;
inline constexpr u32 kSubTable = 1u << 15;

// Words to sort: kWordBase | leading bits of the key | index of the record.
inline constexpr unsigned kIndexBits = kChecks ? 9 : 14;
inline constexpr u32 kMaxLocal = 1u << kIndexBits;  // largest bucket that is sorted in one go
inline constexpr u64 kIndexMask = kMaxLocal - 1;
inline constexpr unsigned kWordKeyBits = 61 - kIndexBits;

inline constexpr unsigned kDivideBits = 6;  // larger ones are divided by so many bits of the key

inline constexpr u32 kWindow = 1024;  // text bytes handled at once when scattering
inline constexpr u32 kMaxSkip = 24;

// Memory for records, and later for queues, which need less than the records that they replace. At most every
// second suffix is B*, typically a third. On top of that come unfinished blocks of all buckets, chunks of all
// queues, and unfinished blocks of divided buckets. The latter can be too many in strange texts: then the
// sorter gives up.
inline constexpr u32 kMaxLevel = 60;
inline constexpr u32 kFresh =
    48;  // chunks that a thread takes from the arena at once; a multiple of kBlockChunks
template <class R>
constexpr u32 chunks_for(double suffixes, u32 threads) {
    const u32 levels = kChecks ? kMaxLevel + 1 : 6;
    return static_cast<u32>(suffixes * sizeof(R) / kChunk) +
           (threads * kMaxBuckets + (levels << kDivideBits)) * kBlockChunks<R> + 2 * 256 +
           (threads + 1) * kFresh;
}
inline constexpr double kUsualShare = 0.36;  // of B* suffixes; there is always room for so many deep records
constexpr u32 chunk_count(std::size_t n, u32 threads) {
    const auto size = static_cast<double>(n);
    return std::max(chunks_for<Record>(size / 2, threads),
                    chunks_for<DeepRecord>(size * (kChecks ? 0.5 : kUsualShare), threads));
}
constexpr u32 link_limit(std::size_t n) {
    return static_cast<u32>(std::min<std::size_t>(n / 4, kMaxLinks - 256));
}

// Thrown when a text takes too much effort or memory: very repetitive ones, which other algorithms handle
// better.
struct GaveUp {};
[[noreturn]] FURL_NOINLINE inline void give_up() {
    throw GaveUp{};
}

struct Block {
    Block(const u8* text, std::size_t n, u8* out, u32* starts, unsigned lanes, std::byte* arena, u32 threads)
        : text(text),
          n(static_cast<u32>(n)),
          rows(out),
          starts(starts),
          pieces(piece_size(n, lanes)),
          piece(static_cast<u32>(piece_size(n, lanes))),
          arena(arena),
          chunks(chunk_count(n, threads)),
          next(reinterpret_cast<u32*>(arena + std::size_t{chunks} * kChunk)),
          links(next + chunks),
          budget(i64{4} * static_cast<i64>(n)) {}
    static std::size_t arena_size(std::size_t n, u32 threads) {
        return std::size_t{chunk_count(n, threads)} * (kChunk + sizeof(u32)) +
               (std::size_t{link_limit(n)} + 512) * sizeof(u32);
    }

    const u8* const text;
    const u32 n;
    u8* const rows;
    u32* const starts;
    const PieceFinder pieces;
    const u32 piece;

    std::byte* const arena;  // chunks for records, sorted values and queues
    const u32 chunks;
    u32* const next;                   // links between chunks
    u32* const links;                  // entries of long chains
    const i64 budget;                  // limit for the effort that a thread spends on ties
    std::atomic<u32> fresh{0};         // first chunk that was never used
    std::atomic<u32> returned{kNone};  // list of chunks that one thread has passed on to the others

    u32 buckets = 0;
    u32 skip = 0;      // if not 0, records are deep ones, with the code from this many characters on
    u32 sentinel = 0;  // queue entry for the last suffix
    std::atomic<bool> has_start[kMaxBuckets]{};  // buckets with B* suffixes that begin a piece
    u32 rows_before[257];                        // number of rows for suffixes with a smaller first character

    [[nodiscard]] std::byte* chunk(u32 i) const { return arena + std::size_t{i} * kChunk; }
    [[nodiscard]] u32 chunk_of(const u32* p) const {
        return static_cast<u32>((reinterpret_cast<const std::byte*>(p) - arena) / kChunk);
    }
};

// Tells which bucket a key belongs to. Real text is far from random even at this code, so the key range is
// divided by sampled keys: the top bits select an entry that says how many more bits are needed, those select
// the bucket.
struct BucketMap {
    alignas(64) u32 top[1u << kTopBits];
    alignas(64) u16 sub[kSubTable + 1024];
    u8 common[kMaxBuckets];  // key bits that all records of a bucket share

    [[nodiscard]] FURL_INLINE u32 bucket(u64 key) const {
        const u32 e = top[key >> (64 - kTopBits)];
        return sub[(e >> 6) + (key << kTopBits >> 1 >> (e & 63))];
    }

    struct Statistics {
        double suffixes;  // estimate of the number of B* suffixes
        double same;      // share of sampled keys that agree with a neighbour
    };
    // Sets Block::buckets. `keys` and `scratch` have kMaxLocal + 64 words.
    Statistics build(Block& b, const Codes& codes, u64* keys, u64* scratch) {
        constexpr u32 kPerBucket = 12;  // sampled keys
        const u8* const text = b.text;
        const u32 wanted = std::clamp(b.n / 3 / kBucketTarget, 16u, kMaxBuckets * 7 / 10);
        u32 count = 0, looked_at = 0;
        const Codes::Sample from = Codes::sample(b.n, wanted * kPerBucket * 7 / 2);
        for (u32 k = 0; k < from.count; ++k) {
            if (count >= kMaxLocal - from.stretch / 2) break;
            const u32 begin = from.at(k), end = begin + from.stretch;
            looked_at += from.stretch;
            u64 window = 0;
            for (u32 i = std::min(end + 32, b.n - 1); i > end; --i) window = codes.extend(text + i, window);
            bool right_is_b = false;
            for (u32 i = end; i-- > begin + 1;) {
                window = codes.extend(text + i + 1, window);
                const bool is_b = text[i] < text[i + 1] || (text[i] == text[i + 1] && right_is_b);
                if (is_b && !right_is_b) {
                    keys[count] = kWordBase | (codes.key(text[i], window) >> 3 & ~kIndexMask) | count;
                    ++count;
                }
                right_is_b = is_b;
            }
        }
        sort_words(keys, count, scratch, true);
        u32 same = 0;
        for (u32 i = 1; i < count; ++i) same += (keys[i] ^ keys[i - 1]) <= kIndexMask;

        const u32 target = std::max(1u, count / wanted);
        u32 used = 0, id = 0, filled = 0, at = 0;
        u64 bucket_low = 0, last_high = 0;
        for (u32 h = 0; h < 1u << kTopBits; ++h) {
            const u64 low = u64{h} << (64 - kTopBits);
            u32 end = at;
            while (end < count && keys[end] < kWordBase + (u64{h + 1} << (61 - kTopBits))) ++end;
            unsigned bits = 0;
            if (end - at > target) bits = std::min(10u, 2u + std::bit_width((end - at - 1) / target));
            if (used + (1u << bits) + (1u << kTopBits) > kSubTable) bits = 0;
            top[h] = used << 6 | (63 - bits);
            for (u32 j = 0; j < 1u << bits; ++j) {
                const u64 span = u64{1} << (64 - kTopBits - bits);
                const u64 part_low = low + j * span, part_high = part_low + (span - 1);
                const u32 from_key = at;
                while (at < end && keys[at] < kWordBase + (part_high >> 3) + 1) ++at;
                const u32 here = at - from_key;
                if (filled > 0 && filled + here > target && id + 1 < kMaxBuckets) {
                    common[id++] = static_cast<u8>(std::countl_zero(bucket_low ^ last_high));
                    filled = 0;
                    bucket_low = part_low;
                }
                filled += here;
                last_high = part_high;
                sub[used++] = static_cast<u16>(id);
            }
            at = end;
        }
        common[id] = static_cast<u8>(std::countl_zero(bucket_low ^ last_high));
        b.buckets = id + 1;
        return {static_cast<double>(count) / std::max(looked_at, 1u) * b.n,
                static_cast<double>(same) / std::max(count, 1u)};
    }
};

struct Tables {
    Codes codes;
    BucketMap map;
};

}  // namespace furl::bwt::detail
