// What a thread does for the sort of a block except for the scans: it scatters parts of the text and sorts
// buckets. Part of two_stage.cpp.
#pragma once

#include <cstdio>
#include <cstdlib>
#include <utility>

#include "block.hpp"

namespace furl::bwt::detail {

struct Repeat {
    u32 distance, from, to;
};
struct Group {
    u32 at, count, depth;  // depth: characters that the suffixes are known to have in common
};

// The memory for it. Large, and used by one thread at a time.
struct alignas(kChunk) Desk {
    // Scattering
    static constexpr u32 kMaxFound = kWindow / 2 + 16;
    alignas(64) std::byte lines[kMaxBuckets * kLine * sizeof(DeepRecord)];
    alignas(64) u32 end[kMaxBuckets];  // next free record of each bucket, counted from the arena's start
    alignas(64) u32 counts[4][256];    // of characters, four tables to be added up
    alignas(64) u64 window[kWindow + kMaxSkip + 8];
    alignas(64) u32 bits[kWindow + kMaxSkip + 8];  // length of all code from there to the end, modulo 2^32
    // The B* suffixes of a window, from right to left. Entry 0 is the last one of the window before.
    alignas(64) u32 star[kWindow / 2 + 80];
    alignas(64) u32 bucket[kMaxFound];
    alignas(64) u32 longer[kMaxFound];  // those with chains that do not fit into a queue entry
    alignas(64) std::byte records[kMaxFound * sizeof(DeepRecord)];
    // Sorting
    alignas(64) u64 words[kMaxLocal + 64];
    alignas(64) u64 sorted[kMaxLocal + 64];
    alignas(64) u64 values[kMaxLocal + 64];
    Group groups[kMaxLocal / 2 + 8];
    Repeat repeats[1024];
};

struct Bucket {
    unsigned common = 0;      // number of leading key bits that all records share
    bool has_start = false;   // has B* suffixes that begin a piece
    bool same_start = false;  // keys were replaced by text further on; all suffixes had the key `key`
    u32 depth = 0;            // characters before the text the keys stand for
    unsigned level = 0;
    u64 key = 0;  // of any record
};

class Worker {
  public:
    Worker(Block& block, const Tables& tables, Desk& desk)
        : b_(block),
          text_(block.text),
          n_(block.n),
          codes_(tables.codes),
          map_(tables.map),
          d_(desk),
          next_(block.next) {}

    // To be called once for each block before sorting. sort_words() looks behind the end of its input, where
    // it must find words or zeros.
    static void clear(Desk& d) {
        std::memset(d.words, 0, sizeof d.words);
        std::memset(d.sorted, 0, sizeof d.sorted);
        std::memset(d.repeats, 0, sizeof d.repeats);
    }

    // -----------------------------------------------------------------------------------------
    // Chunks: a free list that hands out the chunk freed last, which is likely still in the cache
    // -----------------------------------------------------------------------------------------

    u32 take_chunk() {
        if (free_ == kNone) [[unlikely]]
            refill();
        --free_count_;
        return std::exchange(free_, next_[free_]);
    }
    void give_chunk(u32 c) {
        next_[c] = std::exchange(free_, c);
        ++free_count_;
    }
    // Lets the other threads have the chunks that this one does not need.
    void return_chunks() {
        if (free_ == kNone) return;
        u32 last = free_;
        while (next_[last] != kNone) last = next_[last];
        u32 head = b_.returned.load(std::memory_order_relaxed);
        do next_[last] = head;
        while (!b_.returned.compare_exchange_weak(head, free_, std::memory_order_release,
                                                  std::memory_order_relaxed));
        free_ = kNone;
        free_count_ = 0;
    }
    [[nodiscard]] u32 free_count() const { return free_count_; }

    // Blocks of records. next_[first chunk] links them.
    template <class R>
    u32 take_block() {
        if constexpr (kBlockChunks<R> == 1) {
            return take_chunk();
        } else {
            if (free_triple_ == kNone) [[unlikely]]
                refill_triples();
            return std::exchange(free_triple_, next_[free_triple_]) / kBlockChunks<R>;
        }
    }
    template <class R>
    void give_block(u32 b) {
        if constexpr (kBlockChunks<R> == 1)
            give_chunk(b);
        else
            next_[b * kBlockChunks<R>] = std::exchange(free_triple_, b * kBlockChunks<R>);
    }

    // -----------------------------------------------------------------------------------------
    // Scatter
    // -----------------------------------------------------------------------------------------

    template <class R>
    void begin_scatter() {
        for (u32 b = 0; b < b_.buckets; ++b) {
            const u32 c = take_block<R>();
            next_block<R>(c) = kNone;
            d_.end[b] = c * kBlock<R>;
        }
        std::memset(d_.counts, 0, sizeof d_.counts);
    }

    // Sends a record of each B* suffix in text[begin, end) to its bucket. `begin` is a multiple of kWindow.
    template <class R>
    void scatter(i64 begin, i64 end) {
        constexpr bool kDeep = sizeof(R) == sizeof(DeepRecord);
        const u32 skip = b_.skip;
        u64* const window = d_.window;
        u32* const bits = d_.bits;
        auto& counts = d_.counts;
        // Code strings of the first suffixes on the right. No code is empty, so 64 characters more decide all
        // bits.
        std::fill_n(window, kMaxSkip + 1, u64{0});
        std::fill_n(bits, kMaxSkip + 1, 0u);
        {
            u64 string = 0;
            u32 length = 0;
            for (i64 i = std::min<i64>(n_ - 1, end + kMaxSkip + 64); i >= end; --i) {
                string = codes_.extend(text_ + i, string);
                length += Codes::length(codes_.pair[load<u16>(text_ + i - 1)]);
                if (i - end <= kMaxSkip) {
                    window[i - end] = string;
                    bits[i - end] = length;
                }
            }
        }
        link_next_ = static_cast<u32>(u64{link_limit(n_)} * static_cast<u64>(begin) / n_);
        link_end_ = static_cast<u32>(u64{link_limit(n_)} * static_cast<u64>(end) / n_);
        // The chain of a suffix is complete when the next one to the left is found, so the last one of each
        // window is left for the next. The sentinel counts as the first one, but it is not sorted.
        u32* const star = d_.star;
        R* const record = reinterpret_cast<R*>(d_.records);
        star[0] = end == n_ ? n_ : kNone;
        piece_start_ = (end - 1) / b_.piece * b_.piece;
        special_ = std::max<i64>(piece_start_, 8);
        u64 right_type = type_at(end);  // type of the position just above the current group, 1 for B
        for (i64 low = (end - 1) & ~i64{kWindow - 1}; low >= begin; low -= kWindow) {
            const i64 high = std::min<i64>(low + kWindow, end);
            // Code strings of all suffixes here. window[i] is the one at low + i.
            for (u32 k = 0; k <= kMaxSkip; ++k) window[high - low + k] = window[k];
            if constexpr (kDeep) {
                for (u32 k = 0; k <= kMaxSkip; ++k) bits[high - low + k] = bits[k];
            }
            code_strings<kDeep>(std::max<i64>(low, 1), high, window - low, bits - low);
            i64 i = low;
            for (; i + 8 <= high; i += 8) {  // four tables, or runs would wait for one counter
                const u64 x = load<u64>(text_ + i);
                ++counts[0][x & 255], ++counts[1][x >> 8 & 255], ++counts[2][x >> 16 & 255],
                    ++counts[3][x >> 24 & 255];
                ++counts[0][x >> 32 & 255], ++counts[1][x >> 40 & 255], ++counts[2][x >> 48 & 255],
                    ++counts[3][x >> 56];
            }
            for (; i < high; ++i) ++counts[0][text_[i]];

            u32 found = 0;
            for (i64 at = (high - 1) & ~i64{63}; at >= low; at -= 64) {
                u64 stars = stars_at(at, right_type);
                const u32 count = static_cast<u32>(std::popcount(stars));
                const u32 top = static_cast<u32>(at + 63);
                // Eight at a time, whether there are so many or not: far fewer mispredicted branches.
                for (u32 k = 0; k < count; k += 8) {
                    for (u32 j = 1; j <= 8; ++j) {
                        star[found + k + j] = top - static_cast<u32>(_tzcnt_u64(stars));
                        stars = _blsr_u64(stars);
                    }
                }
                found += count;
            }
            if (found == 0) continue;
            for (u32 k = 1; k <= found; ++k) {
                const u32 q = star[k];
                record[k].key = codes_.key(text_[q], window[q + 1 - low]);
                if constexpr (kDeep) {
                    // Suffixes with equal keys have the first `skip` characters in common if the key covers
                    // these. Then the code from there on can decide. If it does not cover them, that holds
                    // for all of them.
                    const u32 covered =
                        Codes::length(codes_.first[text_[q]]) + bits[q + 1 - low] - bits[q + skip - low];
                    record[k].deeper = covered <= 64 ? window[q + skip - low] : 0;
                }
            }
            u32 first = 0;
            if (star[0] >= n_) {  // no B* suffix yet
                first = 1;
                if (star[0] == n_) {
                    b_.sentinel = static_cast<u32>(chain(n_, star[1], 0) >> 8);
                } else {
                    piece_start_ = i64{star[1]} / b_.piece * b_.piece;
                    special_ = std::max<i64>(piece_start_, 8);
                }
            }
            if (first || star[found] < special_) [[unlikely]] {
                for (u32 k = first; k < found; ++k) {
                    record[k].value = chain(star[k], star[k + 1], record[k].key);
                    put(record[k]);
                }
            } else {
                u32 longer = 0;
                for (u32 k = 0; k < found; ++k) {
                    const u32 p = star[k];
                    const u64 left = left_of(p);
                    record[k].value = (left & kFiveCharacters) | u64{p} << 40;
                    d_.longer[longer] = k;
                    longer += !fits(p - star[k + 1], left);
                    d_.bucket[k] = map_.bucket(record[k].key);
                }
                for (u32 k = 0; k < longer; ++k) {
                    const u32 j = d_.longer[k], p = star[j];
                    record[j].value = list_chain(p, star[j + 1], left_of(p)) | u64{p} << 40;
                }
                put_all(record, found);
            }
            star[0] = star[found];
            record[0] = record[found];
        }
        if (star[0] == n_) {
            b_.sentinel = static_cast<u32>(chain(n_, star_before(n_), 0) >> 8);
        } else if (star[0] != kNone) {
            record[0].value = chain(star[0], star_before(star[0]), record[0].key);
            put(record[0]);
        }
        _mm_sfence();
    }

    // -----------------------------------------------------------------------------------------
    // Sorting
    // -----------------------------------------------------------------------------------------

    // A list of blocks of records. The first block is the newest one and the only one that may not be full.
    struct List {
        u32 block, count;
        u64 any = 0,
            differ =
                0;  // key of one of the records, and the bits in which any key differs from it; 0: unknown
    };
    // Joins what several threads have put into a bucket.
    template <class R>
    List join(u32 bucket, Desk* const* desks, u32 number) {
        List list{};
        for (u32 t = 0; t < number; ++t) {
            Desk& d = *desks[t];
            const u32 end = d.end[bucket], c = end / kBlock<R>, here = end % kBlock<R>;
            R* const block = record<R>(c * kBlock<R>);
            const R* const unfinished = reinterpret_cast<const R*>(d.lines) + bucket * kLine;
            std::memcpy(block + here / kLine * kLine, unfinished, here % kLine * sizeof(R));
            if (t == 0) {
                list = {c, here};
                for (u32 k = next_block<R>(c); k != kNone; k = next_block<R>(k)) list.count += kBlock<R>;
                continue;
            }
            if (const u32 full = next_block<R>(c); full != kNone) {  // these go behind the first block
                u32 last = full;
                for (;; last = next_block<R>(last)) {
                    list.count += kBlock<R>;
                    if (next_block<R>(last) == kNone) break;
                }
                next_block<R>(last) = next_block<R>(list.block);
                next_block<R>(list.block) = full;
            }
            for (u32 moved = 0; moved < here;) {
                const u32 at = list.count % kBlock<R>, now = std::min(here - moved, kBlock<R> - at);
                std::memcpy(record<R>(list.block * kBlock<R> + at), block + moved, now * sizeof(R));
                moved += now;
                list.count += now;
                if (at + now == kBlock<R>) {
                    const u32 k = take_block<R>();
                    next_block<R>(k) = list.block;
                    list.block = k;
                }
            }
            give_block<R>(c);
        }
        return list;
    }
    // The block to be fetched while the first one sorted next is being read.
    void fetch_next(u32 block) { upcoming_ = block; }

    // Sorts the records of a list and hands them to sink(words, count, bucket, values) in one or more parts,
    // the part with the largest suffixes first. In each part the words are in ascending order; their index
    // bits say which of the values belongs to a word. Frees the blocks before.
    template <class R, class Sink>
    void sort(List list, Bucket bucket, Sink& sink) {
        if (list.count == 0) return give_block<R>(list.block);
        if (list.count > kMaxLocal) return divide<R>(list, bucket, sink);
        const u32 count = list.count;
        u32 c = list.block, here = count % kBlock<R>;
        if (here == 0) {
            const u32 empty = std::exchange(c, next_block<R>(c));
            give_block<R>(empty);
            here = kBlock<R>;
        }
        const u64 any = record<R>(c * kBlock<R>)->key;
        if (!bucket.same_start) bucket.key = any;
        const u32 first_block = c;
        const R* block[kMaxLocal / 256 + 2];  // where the records are: one entry for each kBlock<R>
        u32 blocks = 0;
        u64 differ = 0;
        for (u32 i = 0; c != kNone; c = next_block<R>(c), here = kBlock<R>) {
            // Fetch as much of the next bucket as is being read of this one.
            if (upcoming_ != kNone) {
                const char* const p = reinterpret_cast<const char*>(record<R>(upcoming_ * kBlock<R>));
                for (std::size_t k = 0; k < kBlock<R> * sizeof(R); k += 64) _mm_prefetch(p + k, _MM_HINT_T1);
                upcoming_ = next_block<R>(upcoming_);
            }
            const R* r = record<R>(c * kBlock<R>);
            // The records of the first block, which may be short, get the indexes up to the end of the block.
            block[blocks++] = r - i;
            for (const u32 end = i + here; i < end; ++i, ++r) {
                differ |= r->key ^ any;
                d_.words[i] = kWordBase | (r->key << bucket.common >> 3 & ~kIndexMask) | i;
                d_.values[i] = r->value;
            }
        }
        u64* words = d_.words;
        if (differ << bucket.common >> 3 & ~kIndexMask) {
            sort_words(d_.words, count, d_.sorted, false);
            words = d_.sorted;
        }
        const u32 first = count % kBlock<R> ? count % kBlock<R> : kBlock<R>;
        break_ties(words, count, bucket, [&](u32 i) FURL_LAMBDA -> const R& {
            return block[i < first ? 0 : (i - first) / kBlock<R> + 1][i];
        });
        if constexpr (kChecks) check_order(words, count, bucket);
        // Only now, as queues will soon overwrite them.
        for (c = first_block; c != kNone;) {
            const u32 done = std::exchange(c, next_block<R>(c));
            give_block<R>(done);
        }
        sink(words, count, bucket, d_.values);
    }

    [[nodiscard]] FURL_INLINE static u32 position_of(u64 value) { return static_cast<u32>(value >> 40); }

  private:
    FURL_NOINLINE void refill() {
        if (free_triple_ != kNone) {
            const u32 c = std::exchange(free_triple_, next_[free_triple_]);
            for (u32 k = 0; k < 3; ++k) give_chunk(c + k);
            return;
        }
        if (const u32 list = b_.returned.exchange(kNone, std::memory_order_acquire); list != kNone) {
            free_ = list;
            for (u32 c = list; c != kNone; c = next_[c]) ++free_count_;
            return;
        }
        const u32 c = take_fresh();
        for (u32 k = kFresh; k-- > 0;) give_chunk(c + k);
    }
    FURL_NOINLINE void refill_triples() {
        const u32 c = take_fresh();
        for (u32 k = kFresh; k > 0; k -= 3) next_[c + k - 3] = std::exchange(free_triple_, c + k - 3);
    }
    u32 take_fresh() {
        const u32 c = b_.fresh.fetch_add(kFresh, std::memory_order_relaxed);
        if (c + kFresh > b_.chunks) give_up();
        return c;
    }
    template <class R>
    [[nodiscard]] FURL_INLINE u32& next_block(u32 b) const {
        return next_[b * kBlockChunks<R>];
    }
    template <class R>
    [[nodiscard]] FURL_INLINE R* record(u32 i) const {
        return reinterpret_cast<R*>(b_.arena) + i;
    }
    template <class R>
    [[nodiscard]] FURL_INLINE R* line(u32 b) const {
        return reinterpret_cast<R*>(d_.lines) + b * kLine;
    }

    // Accounts for effort spent on ties and uneven buckets.
    FURL_INLINE void spend(i64 effort) {
        work_ += effort;
        if (work_ > b_.budget) [[unlikely]]
            give_up();
    }

    // -----------------------------------------------------------------------------------------
    // Parts of scatter()
    // -----------------------------------------------------------------------------------------

    template <class R>
    void put(const R& r) {
        const u32 b = map_.bucket(r.key);
        const u32 i = take_slot<R>(b);
        line<R>(b)[i % kLine] = r;
        if (i % kLine == kLine - 1) flush<R>(b, i);
    }
    template <class R>
    FURL_INLINE u32 take_slot(u32 b) {
        const u32 i = d_.end[b];
        d_.end[b] = i + 1;
        if ((i + 1) % kBlock<R> == 0) [[unlikely]] {
            const u32 c = take_block<R>();
            next_block<R>(c) = i / kBlock<R>;
            d_.end[b] = c * kBlock<R>;
        }
        return i;
    }
    // Streaming stores: the records are read again much later, and this way memory is not read first. The
    // more is written at once, the less time the memory needs for it.
    template <class R>
    FURL_INLINE void flush(u32 b, u32 last) {
        const auto* from = reinterpret_cast<const __m256i*>(line<R>(b));
        auto* to = reinterpret_cast<__m256i*>(record<R>(last - (kLine - 1)));
        for (u32 i = 0; i < kLine * sizeof(R) / 32; ++i)
            _mm256_stream_si256(to + i, _mm256_load_si256(from + i));
    }
    // Sends records[0, count) to their buckets. First the slots of eight, then the records: a store whose
    // address depends on a counter just read would hold up the reading of the next counter.
    template <class R>
    void put_all(const R* records, u32 count) {
        u32 i = 0;
        for (; i + 8 <= count; i += 8) {
            u32 slot[8];
            for (u32 k = 0; k < 8; ++k) slot[k] = take_slot<R>(d_.bucket[i + k]);
            for (u32 k = 0; k < 8; ++k) {
                const u32 b = d_.bucket[i + k];
                std::memcpy(line<R>(b) + slot[k] % kLine, records + i + k, sizeof(R));
                if (slot[k] % kLine == kLine - 1) flush<R>(b, slot[k]);
            }
        }
        for (; i < count; ++i) put(records[i]);
    }

    // The value of the record of B* suffix p. Its chain, the suffixes that it will lead to one after the
    // other, reaches back to the B* suffix q, or to the start of the text if q is -1.
    u64 chain(i64 p, i64 q, u64 key) {
        const u64 position = static_cast<u64>(p) << 40;
        if (q < special_) return special_chain(p, q, key) | position;
        const u64 left = left_of(p);
        return (fits(p - q, left) ? left & kFiveCharacters : list_chain(p, q, left)) | position;
    }
    static constexpr u64 kFiveCharacters = 0x7FFFFFFFFF;  // the fifth without its top bit
    static FURL_INLINE bool fits(i64 length, u64 left) {
        return length * 2 + static_cast<i64>(left >> 39 & 1) <= 10;
    }
    // Eight characters before p, the nearest one in the low byte.
    [[nodiscard]] FURL_INLINE u64 left_of(i64 p) const { return std::byteswap(load<u64>(text_ + p - 8)); }

    // Chains of six characters or more, or of five with the fifth above 127, become a list of entries.
    FURL_INLINE u64 list_chain(i64 p, i64 q, u64 left) {
        const u32 length = static_cast<u32>(p - q), i = link_next_;
        const bool run =
            static_cast<u32>(left) == std::rotl(static_cast<u32>(left), 8);  // the nearest four are the same
        if (length > 8 || i + 4 > link_end_ || run) [[unlikely]]
            return long_chain(p, q);
        // One to four list entries: write four, then the one with the remaining characters over one of them.
        const u32 count = length - 5 + static_cast<u32>(left >> (8 * length - 1) & 1);
        u32* const out = b_.links + i;
        for (u32 k = 0; k < 4; ++k)
            out[k] = kList | (i + k + 1) << 8 | static_cast<u32>(left >> (16 + 8 * k) & 255);
        const u64 rest = left & (~u64{0} >> (64 - 8 * length));
        out[count - 1] = static_cast<u32>(rest >> (8 * (count + 1)));
        link_next_ = i + count;
        return (left & 255) | u64{kList | i << 8 | static_cast<u32>(left >> 8 & 255)} << 8;
    }
    // The general case.
    FURL_NOINLINE u64 long_chain(i64 p, i64 q) {
        const u32 length = static_cast<u32>(p - q);
        const u64 first = text_[p - 1];
        if (length > kLongestList || link_next_ + length > link_end_)
            return first | u64{kPosition | static_cast<u32>(p - 1)} << 8;
        const auto left = [end = text_ + p](u32 i) { return u32{end[-static_cast<i64>(i)]}; };
        // The three characters from the i-th one on. Beyond the end of the chain they do not matter.
        const auto three = [&](u32 i) { return left(i) | left(i + 1) << 8 | left(i + 2) << 16; };
        u32 result, *entry = &result;
        for (u32 i = 1;;) {  // finds the entry for the suffix that begins with the i-th character
            const u32 rest = length - i;
            if (rest <= 3) {
                *entry = three(i + 1);
                break;
            }
            if (rest == 4 && left(length) < 128) {
                *entry = three(i + 1) | left(i + 4) << 24;
                break;
            }
            const u32 link = link_next_++;
            if (left(i + 1) == left(i)) {
                u32 run = 1;
                while (run < kLongestRun && left(i + run + 1) == left(i)) ++run;
                i += run;
                if (length - i <= 3) {
                    --link_next_;
                    *entry = kRun | run << kRunShift | three(i + 1);
                    break;
                }
                *entry = kRun | kThenList | run << kRunShift | link;
            } else {
                ++i;
                *entry = kList | link << 8 | left(i);
            }
            entry = b_.links + link;
        }
        return first | u64{result} << 8;
    }
    // Contains the start of a piece, or lies so close to the start of the text that the fast path would read
    // before it.
    FURL_NOINLINE u64 special_chain(i64 p, i64 q, u64 key) {
        if (piece_start_ == p) b_.has_start[map_.bucket(key)].store(true, std::memory_order_relaxed);
        if (piece_start_ > q) piece_start_ = q < 0 ? -1 : q / b_.piece * b_.piece;
        special_ = std::max<i64>(piece_start_, 8);
        if (p == 0) return 0;  // nothing to the left; the scan knows its position
        return text_[p - 1] | u64{kPosition | static_cast<u32>(p - 1)} << 8;
    }

    // Code strings of the suffixes in [low, high) from that of the one at `high`, into window[low, high).
    // With kDeep, the number of bits up to the end of the text as well.
    template <bool kDeep>
    void code_strings(i64 low, i64 high, u64* window, u32* bits) const {
        const u8* const text = text_;
        const u32* const pair = codes_.pair;
        u64 w = window[high];
        u32 length = kDeep ? bits[high] : 0;
        const auto step = [&](i64 i) FURL_LAMBDA {
            const u32 code = pair[load<u16>(text + i - 1)];
            window[i] = w = Codes::prepend(code, w);
            if constexpr (kDeep) bits[i] = length += Codes::length(code);
        };
        i64 i = high - 1;
        for (; i - 3 >= low; i -= 4) step(i), step(i - 1), step(i - 2), step(i - 3);
        for (; i >= low; --i) step(i);
    }

    static u64 reversed_mask(__m256i low, __m256i high) {  // bit k: byte 63 - k
        const __m256i r = _mm256_setr_epi8(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0,  //
                                           15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);
        const u32 a = std::rotl(static_cast<u32>(_mm256_movemask_epi8(_mm256_shuffle_epi8(low, r))), 16);
        const u32 b = std::rotl(static_cast<u32>(_mm256_movemask_epi8(_mm256_shuffle_epi8(high, r))), 16);
        return u64{a} << 32 | b;
    }
    // Which of the 64 suffixes from `at` on are B*: bit k stands for at + 63 - k. `type` is that of suffix at
    // + 64, 1 for B, and becomes that of suffix `at`.
    FURL_INLINE u64 stars_at(i64 at, u64& type) const {
        const __m256i a0 = load256(text_ + at), b0 = load256(text_ + at + 1);
        const __m256i a1 = load256(text_ + at + 32), b1 = load256(text_ + at + 33);
        u64 less = ~reversed_mask(_mm256_cmpeq_epi8(_mm256_max_epu8(a0, b0), a0),
                                  _mm256_cmpeq_epi8(_mm256_max_epu8(a1, b1), a1));
        u64 same = reversed_mask(_mm256_cmpeq_epi8(a0, b0), _mm256_cmpeq_epi8(a1, b1));
        if (at + 64 >= n_) [[unlikely]] {  // the last suffix is of type A, whatever lies behind it
            const i64 drop = at + 64 - (n_ - 1);
            const u64 valid = drop >= 64 ? 0 : ~u64{0} << drop;
            less &= valid;
            same &= valid;
        }
        // A suffix is of type B if its first character is less than the next one, and if they are the same,
        // when its neighbour is: exactly how an adder passes on its carry.
        u64 sum;
        type = _addcarry_u64(static_cast<u8>(type), less | same, less, &sum);
        const u64 right = sum ^ same;  // types of the right neighbours
        return (right >> 1 | type << 63) & ~right;
    }
    [[nodiscard]] u64 type_at(i64 i) const {
        while (i + 1 < n_ && text_[i] == text_[i + 1]) ++i;
        return i + 1 < n_ && text_[i] < text_[i + 1];
    }
    // The nearest B* suffix to the left of B* suffix p, or -1. For p = n: the last one.
    [[nodiscard]] i64 star_before(i64 p) const {
        i64 i = p;
        if (p < n_) {
            while (i > 0 && text_[i - 1] <= text_[i]) --i;
            if (i == 0) return -1;
        }
        --i;
        while (i > 0 && text_[i - 1] >= text_[i]) --i;
        return i - 1;
    }

    // -----------------------------------------------------------------------------------------
    // Large buckets
    // -----------------------------------------------------------------------------------------

    // Too many records for the local arrays: distribute them once more.
    template <class R, class Sink>
    void divide(List list, Bucket bucket, Sink& sink) {
        constexpr bool kDeep = sizeof(R) == sizeof(DeepRecord);
        u32 c = list.block;
        const u32 count = list.count;
        upcoming_ = kNone;
        spend(count);
        if (bucket.level >= kMaxLevel) give_up();
        const auto for_each = [&](auto f) {
            u32 i = c, here = count % kBlock<R>;
            if (here == 0) i = next_block<R>(i), here = kBlock<R>;
            for (; i != kNone; i = next_block<R>(i), here = kBlock<R>) {
                R* const r = record<R>(i * kBlock<R>);
                if (next_block<R>(i) != kNone) prefetch_block<R>(next_block<R>(i));
                for (u32 k = 0; k < here; ++k) f(r[k]);
            }
        };
        const R& one = *record<R>((count % kBlock<R> ? c : next_block<R>(c)) * kBlock<R>);
        u64 any = list.any, differ = list.differ;
        const auto compare = [&] {
            differ = 0;
            any = one.key;
            for_each([&](const R& r) { differ |= r.key ^ any; });
        };
        if (differ == 0) compare();
        if (differ == 0 && !bucket.same_start) {
            bucket.key = any;
            bucket.same_start = true;
            if constexpr (kDeep) {
                for_each([&](R& r) { r.key = std::exchange(r.deeper, 0); });
                bucket.common = 0;
                compare();
            }
        }
        while (differ == 0) {
            // All keys are the same: go on with the text itself where the common prefix ends.
            const u32 first = position_of(one.value);
            u32 last = 0, depth = n_;
            for_each([&](const R& r) {
                const u32 p = position_of(r.value);
                if (p != first) depth = common_prefix(first, p, bucket.depth, depth);
                last = std::max(last, p);
            });
            spend(2 * i64{count});
            bucket.depth = depth;
            bucket.common = 0;
            for_each([&](R& r) { r.key = text_at(position_of(r.value) + depth); });
            compare();
            // The shortest suffix is a prefix of all others, and there are more than a few: a very unusual
            // text.
            if (differ == 0 && last + depth >= n_) give_up();
        }
        const unsigned shared = std::min(static_cast<unsigned>(std::countl_zero(differ)), 64 - kDivideBits);
        struct Part {
            u32 end, count;
            u64 any, differ;
        };
        Part part[1u << kDivideBits];
        for (Part& p : part) {
            const u32 k = take_block<R>();
            next_block<R>(k) = kNone;
            p = {k * kBlock<R>, 0, 0, 0};
        }
        for (u32 here = count % kBlock<R>; c != kNone; here = kBlock<R>) {
            const R* const r = record<R>(c * kBlock<R>);
            if (next_block<R>(c) != kNone) prefetch_block<R>(next_block<R>(c));
            for (u32 k = 0; k < here; ++k) {
                Part& p = part[r[k].key << shared >> (64 - kDivideBits)];
                *record<R>(p.end++) = r[k];
                if (p.count++ == 0) p.any = r[k].key;
                p.differ |= r[k].key ^ p.any;
                if (p.end % kBlock<R> == 0) {
                    const u32 k2 = take_block<R>();
                    next_block<R>(k2) = p.end / kBlock<R> - 1;
                    p.end = k2 * kBlock<R>;
                }
            }
            const u32 done = std::exchange(c, next_block<R>(c));
            give_block<R>(done);
        }
        bucket.common = std::min(shared + kDivideBits, 63u);
        ++bucket.level;
        for (u32 b = 1u << kDivideBits; b-- > 0;) {
            sort<R>({part[b].end / kBlock<R>, part[b].count, part[b].any, part[b].differ}, bucket, sink);
        }
    }
    template <class R>
    FURL_INLINE void prefetch_block(u32 b) const {
        for (u32 i = 0; i < 8; ++i) prefetch(b_.arena + b * (kBlock<R> * sizeof(R)) + 64 * i);
    }

    // -----------------------------------------------------------------------------------------
    // Ties: words with equal keys, which hold only 47 bits of the code
    // -----------------------------------------------------------------------------------------

    [[nodiscard]] FURL_INLINE u32 position_in(u64 word) const {
        return position_of(d_.values[word & kIndexMask]);
    }

    // Calls f(at, number) for each group of words in w[0, count) that differ only in their indexes. Up to
    // five words behind them get overwritten.
    template <class F>
    FURL_INLINE static void for_groups(u64* w, u32 count, F f) {
        const __m256i limit = _mm256_set1_epi64x(static_cast<i64>(kIndexMask + 1));
        for (u32 i = 0; i + 1 < count;) {
            const __m256i differ = _mm256_xor_si256(load256(w + i), load256(w + i + 1));
            const u32 same =
                static_cast<u32>(_mm256_movemask_pd(_mm256_castsi256_pd(_mm256_cmpgt_epi64(limit, differ))));
            if (!same) {
                i += 4;
                continue;
            }
            i += static_cast<u32>(std::countr_zero(same));
            if (i + 1 >= count) break;
            u32 end = i + 2;
            while (end < count && (w[end] ^ w[i]) <= kIndexMask) ++end;
            f(i, end - i);
            i = end;
        }
    }

    // Orders words with equal keys, first by the rest of the code in the records and then by the text.
    template <class Records>
    void break_ties(u64* words, u32 count, const Bucket& bucket, Records record_of) {
        u32 groups = 0;
        std::memset(words + count, 0, 5 * sizeof(u64));  // equal to nothing
        for_groups(words, count, [&](u32 at, u32 number) {
            const u64 key = words[at] & ~kIndexMask;
            // The words hold the key's bits from bucket.common on, but the key ends at bit 64.
            by_code(words + at, number, std::min(bucket.common + kWordKeyBits, 64u), record_of,
                    [&](u64* w, u32 k) {
                        u32 depth = bucket.depth;
                        const auto& r = record_of(static_cast<u32>(w[0] & kIndexMask));
                        if constexpr (sizeof(r) == sizeof(DeepRecord)) {
                            if (!bucket.same_start && r.deeper) depth = b_.skip;
                        }
                        d_.groups[groups++] = {static_cast<u32>(w - words), k, depth};
                    });
            // The keys were replaced, but the scan looks at them.
            for (u32 i = 0; i < number; ++i) words[at + i] = key | (words[at + i] & kIndexMask);
        });
        // Keep a number of text accesses under way.
        u32 ahead = 0, pending = 0;
        for (u32 g = 0; g < groups; ++g) {
            for (; ahead < groups && pending < 24; ++ahead) {
                const Group& a = d_.groups[ahead];
                for (u32 i = 0; i < std::min(a.count, 64u); ++i) prefetch_text(words[a.at + i], a.depth);
                pending += a.count;
            }
            const Group group = d_.groups[g];
            const u64 key = words[group.at] & ~kIndexMask;
            refine(words + group.at, group.count, group.depth);
            if (group.count > 2) {
                for (u32 i = 0; i < group.count; ++i)
                    words[group.at + i] = key | (words[group.at + i] & kIndexMask);
            }
            pending -= group.count;
        }
    }

    // Sorts words by the code of their records from bit `bit` on. Calls rest(words, count) for groups with
    // the same code to the end.
    template <class Records, class Rest>
    void by_code(u64* w, u32 count, unsigned bit, Records record_of, Rest rest) {
        constexpr bool kDeep = sizeof(record_of(0)) == sizeof(DeepRecord);
        if (bit >= (kDeep ? 128 : 64)) return rest(w, count);
        const auto code = [&](u64 word) FURL_LAMBDA {
            const auto& r = record_of(static_cast<u32>(word & kIndexMask));
            if constexpr (kDeep) {
                return bit < 64 ? r.key << bit | r.deeper >> 1 >> (63 - bit) : r.deeper << (bit - 64);
            } else {
                return r.key << bit;
            }
        };
        if (count == 2) {
            const u64 x = w[0], y = w[1], a = code(x), b = code(y);
            if (a != b) {
                w[0] = a < b ? x : y;
                w[1] = a < b ? y : x;
                return;
            }
            return by_code(w, count, bit + 64, record_of, rest);
        }
        u64 differ = 0;
        const u64 any = code(w[0]);
        for (u32 i = 0; i < count; ++i) differ |= code(w[i]) ^ any;
        if (differ == 0) return by_code(w, count, bit + 64, record_of, rest);
        const unsigned same = static_cast<unsigned>(std::countl_zero(differ));
        for (u32 i = 0; i < count; ++i) {
            w[i] = kWordBase | (code(w[i]) << same >> 3 & ~kIndexMask) | (w[i] & kIndexMask);
        }
        sort_words(w, count, scratch_for(w), true);
        const unsigned next = bit + std::min(same + kWordKeyBits, 64u);
        for (u32 i = 0; i + 1 < count;) {
            u32 end = i + 1;
            while (end < count && (w[end] ^ w[i]) <= kIndexMask) ++end;
            if (end - i > 1) by_code(w + i, end - i, next, record_of, rest);
            i = end;
        }
    }
    [[nodiscard]] u64* scratch_for(const u64* w) const {
        return w >= d_.words && w < d_.words + kMaxLocal ? d_.sorted : d_.words;
    }

    FURL_INLINE void prefetch_text(u64 word, u32 depth) const {
        const u8* const p = text_ + position_in(word) + depth;
        prefetch(p);
        prefetch(p + 31);
    }

    void refine(u64* w, u32 count, u32 depth) {
        while (count > 1) {
            if (count == 2) {
                const u32 a = position_in(w[0]), b = position_in(w[1]);
                const u32 l = common_prefix(a, b, depth, n_);
                const bool swap = std::max(a, b) + l >= n_ ? a < b : text_[a + l] > text_[b + l];
                const u64 x = w[0], y = w[1];
                w[0] = swap ? y : x;
                w[1] = swap ? x : y;
                return;
            }
            spend(count);
            const u32 first = position_in(w[0]);
            const __m256i reference = load256(text_ + first + depth);
            __m256i differ = _mm256_setzero_si256();
            u32 last = first, l;
            for (u32 i = 1; i < count; ++i) {
                if (count > 64 && i + 24 < count) prefetch_text(w[i + 24], depth);  // see break_ties()
                const u32 p = position_in(w[i]);
                differ = _mm256_or_si256(differ, _mm256_xor_si256(reference, load256(text_ + p + depth)));
                last = std::max(last, p);
            }
            const u32 same =
                static_cast<u32>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(differ, _mm256_setzero_si256())));
            if (same != ~u32{0} && last + depth + 32 <= n_) {
                l = depth + static_cast<u32>(std::countr_one(same));
            } else {  // long, or close to the end of the text
                l = n_;
                for (u32 i = 1; i < count; ++i) l = common_prefix(first, position_in(w[i]), depth, l);
            }
            if (last + l >= n_) {  // the shortest suffix is a prefix of all others: it comes first
                for (u32 i = 0; i < count; ++i) {
                    if (position_in(w[i]) == last) std::swap(w[0], w[i]);
                }
                ++w;
                --count;
                depth = l;
                continue;
            }
            for (u32 i = 0; i < count; ++i) {
                w[i] = kWordBase | (text_at(position_in(w[i]) + l) >> 3 & ~kIndexMask) | (w[i] & kIndexMask);
            }
            sort_words(w, count, scratch_for(w), true);
            // Groups that are still equal: recurse, except for the largest one, which is the next round.
            depth = l + kWordKeyBits / 8;
            Group largest{0, 1, 0};
            for (u32 i = 0; i + 1 < count;) {
                u32 end = i + 1;
                while (end < count && (w[end] ^ w[i]) <= kIndexMask) ++end;
                Group group{i, end - i, 0};
                if (group.count > largest.count) std::swap(group, largest);
                if (group.count > 1) refine(w + group.at, group.count, depth);
                i = end;
            }
            w += largest.at;
            count = largest.count;
        }
    }

    // Length of the common prefix of the suffixes a and b, known to be at least `depth`, but at most `limit`.
    u32 common_prefix(u32 a, u32 b, u32 depth, u32 limit) {
        if (a > b) std::swap(a, b);
        const u32 room = std::min(limit, n_ - b);
        const auto differ = [&](u32 at) FURL_LAMBDA {
            return ~static_cast<u32>(
                _mm256_movemask_epi8(_mm256_cmpeq_epi8(load256(text_ + a + at), load256(text_ + b + at))));
        };
        for (int i = 0; i < 2; ++i, depth += 32) {
            if (depth >= room) return room;
            if (const u32 m = differ(depth))
                return std::min(room, depth + static_cast<u32>(std::countr_zero(m)));
        }
        // A long repeat. The same two copies will be compared again and again at other offsets: remember it.
        const u32 distance = b - a;
        Repeat& r = d_.repeats[distance * 2654435769u >> 22];
        if (r.distance == distance && a >= r.from && a + depth <= r.to) return std::min(room, r.to - a);
        const u32 end = n_ - b;
        for (; depth < end; depth += 32) {
            spend(1);
            if (const u32 m = differ(depth)) {
                depth += static_cast<u32>(std::countr_zero(m));
                break;
            }
        }
        depth = std::min(depth, end);
        r = {distance, a, a + depth};
        return std::min(room, depth);
    }

    // Eight characters as a number that compares like them; zeros behind the end.
    [[nodiscard]] FURL_INLINE u64 text_at(u32 p) const {
        if (p + 8 <= n_) [[likely]]
            return std::byteswap(load<u64>(text_ + p));
        if (p >= n_) return 0;
        return std::byteswap(load<u64>(text_ + p)) & ~u64{0} << (8 * (8 - (n_ - p)));
    }

    // Compares each suffix with the next one, character by character. Leaves out those that agree for very
    // long, or it would take forever; check_transform() finds wrong results there.
    void check_order(const u64* words, u32 count, const Bucket& bucket) const {
        for (u32 i = 0; i + 1 < count; ++i) {
            const u32 a = position_in(words[i]), b = position_in(words[i + 1]);
            u32 l = 0;
            while (std::max(a, b) + l < n_ && text_[a + l] == text_[b + l] && l < 1000) ++l;
            if (l == 1000 || (a != b && (std::max(a, b) + l == n_ ? a > b : text_[a + l] < text_[b + l])))
                continue;
            std::fprintf(
                stderr,
                "BWT order is wrong: suffixes %u and %u of %u, common prefix %u. Entries %u and %u of %u, "
                "%s records, bucket: common %u, same start %d, depth %u, level %u\n",
                a, b, n_, l, i, i + 1, count, b_.skip ? "deep" : "plain", bucket.common, bucket.same_start,
                bucket.depth, bucket.level);
            std::abort();
        }
    }

    Block& b_;
    const u8* const text_;
    const u32 n_;
    const Codes& codes_;
    const BucketMap& map_;
    Desk& d_;
    u32* const next_;
    i64 work_ = 0;
    u32 free_ = kNone, free_triple_ = kNone, free_count_ = 0;
    u32 link_next_ = 0, link_end_ = 0;
    i64 piece_start_ = 0;  // last start of a piece not dealt with
    i64 special_ = 0;      // chains that reach below this position are special
    u32 upcoming_ = kNone;
};

}  // namespace furl::bwt::detail
