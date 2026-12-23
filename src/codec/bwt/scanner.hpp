// The two scans that place all suffixes, given the sorted B* suffixes. One thread does this for a block.
// Part of two_stage.cpp.
#pragma once

#include "worker.hpp"

namespace furl::bwt::detail {

struct Queue {
    u32* tail;
    u64 step;  // 4, or 0 once the character is done: entries are then written to nowhere
};

struct alignas(kChunk) ScanState {
    // Queue tails when the scan was done with a first character, [first character][queue].
    alignas(64) u32 tails_b[256][256];
    alignas(64) u32 tails_a[256][256];
    alignas(64)
        u8 row_line[128];  // upwards: the line that row_ is in; downwards: that of row_ - 1 is the second one
    alignas(64) Queue queue[256];
    alignas(64) u32 nowhere[16];
    u32* head[256];
    u32* stack_base[256];
    u32 rows_b[256];
};

// Sorted B* suffixes that another thread has prepared: a value for each, from the largest suffix to the
// smallest.
//   bits 0-39:   as in a record: the character to the left and the queue entry for the suffix one further
//   left bits 40-55:  the first two characters of the suffix kStart:      the suffix begins a piece; bits
//   0-23 are its position
inline constexpr u64 kStart = u64{1} << 56;
inline constexpr u64 kEntryMask = (u64{1} << 40) - 1;
inline constexpr u32 kChunkValues = kChunk / sizeof(u64);

class Scanner {
  public:
    Scanner(Block& block, const Tables& tables, Worker& worker, ScanState& state)
        : b_(block),
          text_(block.text),
          rows_(block.rows),
          links_(block.links),
          codes_(tables.codes),
          w_(worker),
          s_(state),
          next_(block.next) {}

    // -----------------------------------------------------------------------------------------
    // Scan for type B, from the largest suffix to the smallest
    // -----------------------------------------------------------------------------------------
    // Among suffixes that start with the same two characters, B* suffixes are smaller than other type B ones.
    // The latter have been queued, for a given first character in the right order already: from large to
    // small second characters. So the rows of a first character are filled by turns from its queue and from
    // the sorted B* suffixes.

    void begin_b() {
        scanning_a_ = false;
        for (u32 c = 0; c < 256; ++c) {
            s_.queue[c] = {new_queue_chunk(kNone), 4};
            s_.head[c] = s_.queue[c].tail;
        }
        c_ = 255;
        turn_ = seen_count_ = 0;
        set_due();
        begin_rows(b_.n + 1);
    }
    // Places a part of a bucket that this thread has sorted. The parts must come from the largest to the
    // smallest.
    void operator()(const u64* words, u32 count, const Bucket& bucket, const u64* values) {
        if (bucket.has_start) {
            for (u32 i = count; i-- > 0;) {
                const int piece = b_.pieces.at(Worker::position_of(values[words[i] & kIndexMask]));
                if (piece < 0) continue;
                place_sorted(words + i + 1, count - i - 1, bucket, values);
                make_due(words + i, 1, bucket);
                note_start(static_cast<u32>(piece));
                if (piece)
                    place_sorted(words + i, 1, bucket, values);
                else
                    after_primary_ = 0;  // the row that is left out
                count = i;
            }
        }
        place_sorted(words, count, bucket, values);
    }
    // Places a bucket that another thread has sorted. Frees its chunks.
    void place_ready(u32 c, u32 count) {
        const auto two = [](u64 v) { return static_cast<u32>(v >> 40) & 0xFFFF; };
        while (count) {
            const u64* v = reinterpret_cast<const u64*>(b_.chunk(c));
            u32 here = std::min(count, kChunkValues);
            count -= here;
            if (count) {
                for (u32 i = 0; i < 8; ++i) prefetch(b_.chunk(next_[c]) + 64 * i);
            }
            while (here) {
                if (two(v[0]) < due_two_) {
                    next_turn(Two{two(v[0])}, true);
                    continue;
                }
                u32 now = here;
                if (two(v[here - 1]) < due_two_) {
                    now = 1;
                    while (two(v[now]) >= due_two_) ++now;
                }
                place_values(v, now);
                v += now;
                here -= now;
            }
            const u32 done = std::exchange(c, next_[c]);
            w_.give_chunk(done);
        }
    }
    void end_b() {
        while (next_turn(u64{0}, false)) {
        }
    }

    // -----------------------------------------------------------------------------------------
    // Scan for type A, from the smallest suffix to the largest
    // -----------------------------------------------------------------------------------------
    // Among suffixes that start with the same two characters, those whose right neighbour is of type A come
    // first. They were queued by this scan, the others lie on the stack that the first scan has filled.

    void scan_a() {
        scanning_a_ = true;
        u32* stack[256];
        for (u32 c = 0; c < 256; ++c) {
            stack[c] = s_.queue[c].tail;
            s_.head[c] = s_.queue[c].tail = new_queue_chunk(kNone);
        }
        struct Done {
            u32 c;
            bool a, b;  // which types there were
        };
        Done done[256];
        u32 done_count = 0;
        // The last suffix follows from the sentinel and precedes all others with the same first character.
        const u32 last = text_[b_.n - 1];
        rows_[0] = static_cast<u8>(last);
        push(last, b_.sentinel);
        u32* const after_last = s_.queue[last].tail;
        for (c_ = 0; c_ < 256; ++c_) {
            begin_rows(b_.rows_before[c_]);
            const u8* const begin = row_;
            u32* const base = s_.stack_base[c_];
            if (c_ == last) drain<true>(after_last);
            for (u32 k = 0; k < done_count; ++k) {
                if (done[k].a) drain<true>(at_offset(s_.tails_a[done[k].c][c_]));
                if (done[k].b && stack[c_] != base) {
                    // Down to where the stack was when the first scan was done with the next higher
                    // character.
                    u32 above = k + 1;
                    while (above < done_count && !done[above].b) ++above;
                    pop(stack[c_], above < done_count ? at_offset(s_.tails_b[done[above].c][c_]) : base);
                }
            }
            while (s_.head[c_] != s_.queue[c_].tail) drain<true>(s_.queue[c_].tail);
            w_.give_chunk(b_.chunk_of(s_.head[c_]));
            w_.give_chunk(b_.chunk_of(stack[c_]));
            s_.queue[c_] = {s_.nowhere + 1, 0};
            end_rows<true>();
            const bool has_a = row_ != begin;
            if (has_a) {
                for (u32 c = c_ + 1; c < 256; ++c) s_.tails_a[c_][c] = offset(s_.queue[c].tail);
            }
            if (has_a || s_.rows_b[c_]) done[done_count++] = {c_, has_a, s_.rows_b[c_] != 0};
        }
        _mm_sfence();
    }

  private:
    struct Two {  // the first two characters of a suffix
        u32 value;
    };

    // -----------------------------------------------------------------------------------------
    // Queues
    // -----------------------------------------------------------------------------------------

    static FURL_INLINE bool at_chunk_end(const u32* p) {
        return (reinterpret_cast<std::uintptr_t>(p) & (kChunk - 1)) == 0;
    }
    static FURL_INLINE u32* advance(u32* p, u64 step) {
        return reinterpret_cast<u32*>(reinterpret_cast<std::byte*>(p) + step);
    }
    [[nodiscard]] u32 offset(const u32* p) const {
        return static_cast<u32>(p - reinterpret_cast<const u32*>(b_.arena));
    }
    [[nodiscard]] u32* at_offset(u32 o) const { return reinterpret_cast<u32*>(b_.arena) + o; }

    // The first word of a queue chunk stays unused, so that a tail never points to a chunk's very start.
    u32* new_queue_chunk(u32 link) {
        const u32 c = w_.take_chunk();
        next_[c] = link;
        return reinterpret_cast<u32*>(b_.chunk(c)) + 1;
    }
    // In the scan for type B, characters above the current one have a stack instead: what is placed there is
    // of type A and read backwards by the other scan.
    FURL_NOINLINE void grow(u32 c) {
        const u32 full = b_.chunk_of(s_.queue[c].tail - 1);
        u32* const p = new_queue_chunk(full);
        if (scanning_a_ || c <= c_) next_[full] = b_.chunk_of(p);
        s_.queue[c].tail = p;
    }
    FURL_INLINE void push(u32 c, u32 entry) {
        Queue& q = s_.queue[c];
        *q.tail = entry;
        q.tail = advance(q.tail, q.step);
        if (at_chunk_end(q.tail)) [[unlikely]]
            grow(c);
    }
    // Eight at once: all places first, then the entries. A store whose address depends on a tail just read
    // would hold up the reading of the next tail, which might be the same one.
    template <class Character, class Entry>
    FURL_INLINE void push8(Character character, Entry entry) {
        u32* place[8];
        for (int i = 0; i < 8; ++i) {
            const u32 c = character(i);
            Queue& q = s_.queue[c];
            u32* const p = q.tail;
            place[i] = p;
            q.tail = advance(p, q.step);
            if (at_chunk_end(q.tail)) [[unlikely]]
                grow(c);
        }
        for (int i = 0; i < 8; ++i) *place[i] = entry(i);
    }
    // Runs: when all eight entries go to the queue of c and its chunk has room, a single store does it.
    template <bool kBackwards>
    FURL_INLINE bool push_run(__m256i entries, u32 c) {
        const __m256i differ = _mm256_xor_si256(entries, _mm256_set1_epi32(static_cast<int>(c)));
        if (!_mm256_testz_si256(differ, _mm256_set1_epi32(255))) return false;
        Queue& q = s_.queue[c];
        if (q.step == 0) return true;
        if ((reinterpret_cast<std::uintptr_t>(q.tail) & (kChunk - 1)) >= kChunk - 32) return false;
        entries = _mm256_srli_epi32(entries, 8);
        if constexpr (kBackwards) {
            entries = _mm256_permutevar8x32_epi32(entries, _mm256_setr_epi32(7, 6, 5, 4, 3, 2, 1, 0));
        }
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(q.tail), entries);
        q.tail += 8;
        return true;
    }

    // Rows are written in long sequences, upwards or downwards. They are collected in a line of 64 bytes,
    // which goes to memory with streaming stores: normal ones would first read what was there. The row of the
    // whole text, whose last column holds the sentinel, is left out. So all rows after it are written one
    // place lower, from the start.
    void begin_rows(u32 row) {
        after_primary_ = c_ > text_[0] || (c_ == text_[0] && !scanning_a_);
        row_ = first_row_ = rows_ + row - after_primary_;
    }
    template <bool kA>
    void end_rows() {
        const u32 i = static_cast<u32>(reinterpret_cast<std::uintptr_t>(row_) & 63);
        if (i == 0) return;
        u8* const line = row_ - i;
        if constexpr (kA) {
            u8* const from = std::max(line, first_row_);
            std::memcpy(from, s_.row_line + (from - line), static_cast<std::size_t>(row_ - from));
        } else {
            std::memcpy(row_, s_.row_line + 64 + i,
                        static_cast<std::size_t>(std::min(line + 64, first_row_) - row_));
        }
    }
    template <bool kA>
    FURL_INLINE void finish_line(u8* line) {
        const u8* const from = s_.row_line + (kA ? 0 : 64);
        if (kA ? line >= first_row_ : line + 64 <= first_row_) [[likely]] {
            _mm256_stream_si256(reinterpret_cast<__m256i*>(line), load256(from));
            _mm256_stream_si256(reinterpret_cast<__m256i*>(line + 32), load256(from + 32));
        } else if constexpr (kA) {
            std::memcpy(first_row_, from + (first_row_ - line),
                        static_cast<std::size_t>(line + 64 - first_row_));
        } else {
            std::memcpy(line, from, static_cast<std::size_t>(first_row_ - line));
        }
    }
    template <bool kA>
    FURL_INLINE void set_row(u32 c) {
        if constexpr (kA) {
            const u32 i = static_cast<u32>(reinterpret_cast<std::uintptr_t>(row_) & 63);
            s_.row_line[i] = static_cast<u8>(c);
            ++row_;
            if (i == 63) finish_line<true>(row_ - 64);
        } else {
            --row_;
            const u32 i = static_cast<u32>(reinterpret_cast<std::uintptr_t>(row_) & 63);
            s_.row_line[64 + i] = static_cast<u8>(c);
            if (i == 0) finish_line<false>(row_);
        }
    }
    // Eight rows, in the order in which they lie in memory.
    template <bool kA>
    FURL_INLINE void set_rows(u64 rows) {
        u8* const line = s_.row_line;
        if constexpr (kA) {
            const u32 i = static_cast<u32>(reinterpret_cast<std::uintptr_t>(row_) & 63);
            std::memcpy(line + i, &rows, 8);
            row_ += 8;
            if (i >= 56) {
                finish_line<true>(row_ - 8 - i);
                std::memcpy(line, line + 64, 8);
            }
        } else {
            const u32 i = static_cast<u32>((reinterpret_cast<std::uintptr_t>(row_) - 1) & 63);
            std::memcpy(line + 64 + i - 7, &rows, 8);
            row_ -= 8;
            if (i <= 7) {
                finish_line<false>(row_ + 7 - i);
                std::memcpy(line + 120, line + 56, 8);
            }
        }
    }
    // Notes the row of the suffix to be placed next.
    void note_start(u32 piece) {
        b_.starts[piece] = static_cast<u32>((scanning_a_ ? row_ : row_ - 1) - rows_) + after_primary_;
    }
    // Handles one entry: the suffix gets the next row, its left neighbour goes to the queue it belongs to.
    template <bool kA>
    FURL_INLINE void place(u32 entry) {
        if (entry >= kPosition) [[unlikely]]
            return entry >= kRun ? place_run<kA>(entry) : place_position<kA>(entry);
        set_row<kA>(entry);
        push(entry & 255, entry & kFlag ? links_[entry >> 8 & (kMaxLinks - 1)] : entry >> 8);
    }
    template <bool kA>
    FURL_NOINLINE void place_run(u32 entry) {
        set_row<kA>(c_);
        if ((entry >> kRunShift & kLongestRun) > 1) {
            push(c_, entry - (1u << kRunShift));
        } else {
            push(c_, entry & kThenList ? links_[entry & (kMaxLinks - 1)] : entry & 0xFFFFFF);
        }
    }
    template <bool kA>
    FURL_NOINLINE void place_position(u32 entry) {
        const u32 position = entry & kPositionMask;
        if (const int k = b_.pieces.at(position); k >= 0) note_start(static_cast<u32>(k));
        if (position == 0) {  // the row that is left out
            after_primary_ = kA;
            return;
        }
        const u32 c = text_[position - 1];
        set_row<kA>(c);
        push(c, entry - 1);
    }

    // Eight suffixes in the middle of runs: all entries stay in this queue. False if they are not all of this
    // kind.
    template <bool kA, bool kBackwards>
    FURL_INLINE bool place_runs(__m256i entries) {
        // Without the marks: 2 << kRunShift or more if the run goes on, and less than 1 << 28 only for this
        // kind.
        const __m256i rest =
            _mm256_andnot_si256(_mm256_set1_epi32(static_cast<int>(kThenList)),
                                _mm256_xor_si256(entries, _mm256_set1_epi32(static_cast<int>(kRun))));
        const __m256i within = _mm256_min_epu32(_mm256_max_epu32(rest, _mm256_set1_epi32(2 << kRunShift)),
                                                _mm256_set1_epi32((1 << 28) - 1));
        if (_mm256_movemask_epi8(_mm256_cmpeq_epi32(rest, within)) != -1) return false;
        Queue& q = s_.queue[c_];
        if ((reinterpret_cast<std::uintptr_t>(q.tail) & (kChunk - 1)) >= kChunk - 32) return false;
        entries = _mm256_sub_epi32(entries, _mm256_set1_epi32(1 << kRunShift));
        if constexpr (kBackwards) {
            entries = _mm256_permutevar8x32_epi32(entries, _mm256_setr_epi32(7, 6, 5, 4, 3, 2, 1, 0));
        }
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(q.tail), entries);
        q.tail += 8;
        set_rows<kA>(0x0101010101010101 * u64{c_});
        return true;
    }

    // Handles the entries q[0, count) in this order, or q[-1], q[-2], ... if kBackwards.
    template <bool kA, bool kBackwards>
    void place_all(const u32* q, std::size_t count) {
        const auto flags = [](__m256i v) {
            return static_cast<u32>(_mm256_movemask_ps(_mm256_castsi256_ps(v)));
        };
        for (; count >= 8; count -= 8, q += kBackwards ? -8 : 8) {
            const u32* const v = kBackwards ? q - 8 : q;
            const u32* const later = kBackwards ? v - 24 : v + 24;
            for (u32 m = flags(load256(later)); m; m &= m - 1) [[unlikely]] {
                const u32 e = later[std::countr_zero(m)];
                if (e < kPosition)
                    prefetch(links_ + (e >> 8 & (kMaxLinks - 1)));
                else if (e < kRun)
                    prefetch(text_ + (e & kPositionMask));
                else if ((e & (kThenList | kLongestRun << kRunShift)) == (kThenList | 1u << kRunShift))
                    prefetch(links_ + (e & (kMaxLinks - 1)));
            }
            const __m256i entries = load256(v);
            const u32 flagged = flags(entries);
            if (flagged && (flags(_mm256_slli_epi32(entries, 1)) & flagged)) [[unlikely]] {
                if (place_runs<kA, kBackwards>(entries)) continue;
                for (int i = 0; i < 8; ++i) place<kA>(v[kBackwards ? 7 - i : i]);
                continue;
            }
            // All rows with one store: single bytes between other stores are slow on Zen.
            constexpr char x = -1;
            const __m256i pick = kA != kBackwards
                                     ? _mm256_setr_epi8(0, 4, 8, 12, x, x, x, x, x, x, x, x, x, x, x, x,  //
                                                        x, x, x, x, 0, 4, 8, 12, x, x, x, x, x, x, x, x)
                                     : _mm256_setr_epi8(x, x, x, x, 12, 8, 4, 0, x, x, x, x, x, x, x, x,  //
                                                        12, 8, 4, 0, x, x, x, x, x, x, x, x, x, x, x, x);
            const __m256i bytes = _mm256_shuffle_epi8(entries, pick);
            set_rows<kA>(static_cast<u64>(_mm_cvtsi128_si64(
                _mm_or_si128(_mm256_castsi256_si128(bytes), _mm256_extracti128_si256(bytes, 1)))));

            alignas(32) u32 rest[8];
            const auto push_all = [&](auto entry) FURL_LAMBDA {
                push8([&](int i) FURL_LAMBDA { return v[kBackwards ? 7 - i : i] & 255; },
                      [&](int i) FURL_LAMBDA { return entry(kBackwards ? 7 - i : i); });
            };
            if (!flagged) [[likely]] {
                if (!push_run<kBackwards>(entries, v[0] & 255))
                    push_all([&](int i) FURL_LAMBDA { return v[i] >> 8; });
            } else {
                _mm256_store_si256(reinterpret_cast<__m256i*>(rest), _mm256_srli_epi32(entries, 8));
                for (u32 m = flagged; m; m &= m - 1) {
                    u32& r = rest[std::countr_zero(m)];
                    r = links_[r & (kMaxLinks - 1)];
                }
                push_all([&](int i) FURL_LAMBDA { return rest[i]; });
            }
        }
        for (; count; --count) place<kA>(kBackwards ? *--q : *q++);
    }

    // Handles the queue of the current character up to `end`, and frees its chunks.
    template <bool kA>
    void drain(u32* const end) {
        u32*& q = s_.head[c_];
        while (q != end) {
            if (at_chunk_end(q)) {
                const u32 done = b_.chunk_of(q - 1);
                q = reinterpret_cast<u32*>(b_.chunk(next_[done])) + 1;
                w_.give_chunk(done);
                continue;
            }
            u32* stop = reinterpret_cast<u32*>((reinterpret_cast<std::uintptr_t>(q) | (kChunk - 1)) + 1);
            if (end > q && end < stop) {
                stop = end;
            } else {
                const std::byte* const following = b_.chunk(next_[b_.chunk_of(q)]);
                for (int i = 0; i < 16; ++i) prefetch(following + 64 * i);
            }
            place_all<kA, false>(q, static_cast<std::size_t>(stop - q));
            q = stop;
        }
    }
    // Handles the stack `q` of the current character down to `end`.
    void pop(u32*& q, u32* const end) {
        while (q != end) {
            u32* const base = reinterpret_cast<u32*>(reinterpret_cast<std::uintptr_t>(q - 1) & ~(kChunk - 1));
            if (q == base + 1) {
                const u32 done = b_.chunk_of(base);
                q = reinterpret_cast<u32*>(b_.chunk(next_[done])) + kChunkWords;
                w_.give_chunk(done);
                for (int i = 1; i <= 16; ++i) prefetch(reinterpret_cast<const std::byte*>(q) - 64 * i);
                continue;
            }
            u32* const stop = end < q && end > base ? end : base + 1;
            place_all<true, true>(q, static_cast<std::size_t>(q - stop));
            q = stop;
        }
    }

    // -----------------------------------------------------------------------------------------
    // Parts of the scan for type B
    // -----------------------------------------------------------------------------------------

    [[nodiscard]] bool reaches(u64 key) const { return key >= codes_.lowest_key(c_); }
    [[nodiscard]] bool reaches(Two two) const { return two.value >= c_ << 8; }
    [[nodiscard]] bool is_due(u64 key) const { return key >= due_; }
    [[nodiscard]] bool is_due(Two two) const { return two.value >= due_two_; }
    void set_due() {
        if (turn_ < seen_count_) {
            due_ = codes_.highest_key(c_, seen_[turn_]) + 1;
            due_two_ = (c_ << 8 | seen_[turn_]) + 1;
        } else {
            due_ = codes_.lowest_key(c_);
            due_two_ = c_ << 8;
        }
    }

    // B* suffixes from due_ up can be placed. Before smaller ones, more of the queue is due: this handles
    // that and lowers due_. `largest` is the key or the first two characters of the largest B* suffix left,
    // if there are any `more`. Moves on to the next first character when the current one has nothing left;
    // false after the last.
    template <class Where>
    bool next_turn(Where largest, bool more) {
        for (;;) {
            if (more && reaches(largest)) {
                drain<false>(at_offset(s_.tails_b[seen_[turn_++]][c_]));
                set_due();
                return true;
            }
            // Only queued suffixes are left. They keep feeding their own queue while the character repeats.
            while (s_.head[c_] != s_.queue[c_].tail) drain<false>(s_.queue[c_].tail);
            end_rows<false>();
            s_.rows_b[c_] = static_cast<u32>(first_row_ - row_);
            // From now on, what is placed here is of type A.
            w_.give_chunk(b_.chunk_of(s_.head[c_]));
            s_.stack_base[c_] = s_.queue[c_].tail = new_queue_chunk(kNone);
            if (s_.rows_b[c_]) {
                for (u32 c = 0; c < 256; ++c) s_.tails_b[c_][c] = offset(s_.queue[c].tail);
                seen_[seen_count_++] = static_cast<u8>(c_);
            }
            if (c_ == 0) return false;
            --c_;
            begin_rows(b_.rows_before[c_ + 1]);
            turn_ = 0;
            set_due();
            if (more && is_due(largest)) return true;
        }
    }

    // Moves the scan on until the last one of sorted B* suffixes can be placed. Returns the first one that
    // can.
    u32 make_due(const u64* words, u32 count, const Bucket& bucket) {
        const unsigned common = bucket.common;
        for (;;) {
            if (bucket.same_start) {
                if (bucket.key >= due_) return 0;
                next_turn(bucket.key, true);
                continue;
            }
            // Compare due_ with the keys in the form that the words have.
            const u64 shared = common ? bucket.key >> (64 - common) : 0;
            const u64 due_shared = common ? due_ >> (64 - common) : 0;
            const u64 due_word = kWordBase | (due_ << common >> 3 & ~kIndexMask);
            if (due_shared > shared || (due_shared == shared && words[count - 1] < due_word)) {
                const u64 rest = ((words[count - 1] & ~kIndexMask) - kWordBase) << 3 >> common;
                next_turn((common ? shared << (64 - common) : 0) | rest, true);
                continue;
            }
            if (due_shared < shared || words[0] >= due_word) return 0;
            u32 stop = count - 1;
            while (words[stop - 1] >= due_word) --stop;
            return stop;
        }
    }

    // Places sorted B* suffixes, words[0, count), from the last to the first.
    void place_sorted(const u64* words, u32 count, const Bucket& bucket, const u64* values) {
        while (count) {
            const u32 stop = make_due(words, count, bucket);
            const u64* p = words + count;
            const u64* const end = words + stop;
            for (; p - end >= 8; p -= 8) {
                u64 rows = 0;
                u32 entry[8];
                push8(
                    [&](int i) FURL_LAMBDA {
                        const u64 v = values[p[-1 - i] & kIndexMask];
                        rows = rows << 8 | (v & 255);
                        entry[i] = static_cast<u32>(v >> 8);
                        return static_cast<u32>(v & 255);
                    },
                    [&](int i) FURL_LAMBDA { return entry[i]; });
                set_rows<false>(rows);
            }
            for (; p != end; --p) {
                const u64 a = values[p[-1] & kIndexMask];
                set_row<false>(static_cast<u8>(a));
                push(a & 255, static_cast<u32>(a >> 8));
            }
            count = stop;
        }
    }
    // Places B* suffixes prepared by another thread, all of them due.
    void place_values(const u64* v, u32 count) {
        for (; count >= 8; count -= 8, v += 8) {
            if ((v[0] | v[1] | v[2] | v[3] | v[4] | v[5] | v[6] | v[7]) & kStart) [[unlikely]] {
                for (u32 i = 0; i < 8; ++i) place_value(v[i]);
                continue;
            }
            u64 rows = 0;
            push8(
                [&](int i) FURL_LAMBDA {
                    rows = rows << 8 | (v[i] & 255);
                    return static_cast<u32>(v[i] & 255);
                },
                [&](int i) FURL_LAMBDA { return static_cast<u32>(v[i] >> 8); });
            set_rows<false>(rows);
        }
        for (; count; --count) place_value(*v++);
    }
    void place_value(u64 v) {
        u32 c = static_cast<u32>(v & 255), entry = static_cast<u32>(v >> 8);
        if (v & kStart) {
            const u32 position = static_cast<u32>(v) & kPositionMask;
            note_start(position / b_.piece);
            if (position == 0) {  // the row that is left out
                after_primary_ = 0;
                return;
            }
            c = text_[position - 1];
            entry = kPosition | (position - 1);
        }
        set_row<false>(c);
        push(c, entry);
    }

    Block& b_;
    const u8* const text_;
    u8* const rows_;
    const u32* const links_;  // entries of long chains
    const Codes& codes_;
    Worker& w_;
    ScanState& s_;
    u32* const next_;

    bool scanning_a_ = false;
    u32 c_ = 0;  // first character of the suffixes being placed
    u8* row_ = nullptr;
    u8* first_row_ = nullptr;
    u32 after_primary_ = 0;  // 1 when the rows being placed come after that of the whole text
    u64 due_ = 0;
    u32 due_two_ = 0;  // the same as the first two characters of a suffix
    u32 turn_ = 0, seen_count_ = 0;
    u8 seen_[256];  // characters with type B suffixes, as the first scan comes across them
};

}  // namespace furl::bwt::detail
