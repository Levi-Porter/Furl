#include "compact_sort.hpp"

#include <algorithm>
#include <type_traits>
#include <utility>

#include "bwt.hpp"
#include "simd.hpp"
#include "word_sort.hpp"

// Suffixes are of type S if they are smaller than their right neighbour, else of type L; the last one is L.
// LMS suffixes are those of type S whose left neighbour is of type L, at most half of all. Once they are in
// order, two scans place all others, see scan_up() and scan_down().
//
// The LMS suffixes are sorted by their characters. Some may agree for very long. Those that agree up to where
// the next LMS suffix is get the same name, which is their place in the order, and are left alone: whoever
// has the smaller name is the smaller suffix, and between equal names the next LMS suffixes decide. So what
// remains is to sort the suffixes of the string of names, the same problem again, but at most half as large.
namespace furl::bwt::detail {
namespace {

constexpr u32 kPartition = 1u << 15;  // words that are sorted by sort_words() at once
constexpr u32 kAhead = 48;            // entries by which the scans look ahead to fetch the text
constexpr u32 kEnough = 64;  // suffixes that agree in so many characters are candidates for the same name

// Sorts the suffixes of a string of bytes or names, s[0, n) with s[i] < symbols.
template <class Symbol>
class Level {
  public:
    static constexpr bool kBytes = std::is_same_v<Symbol, u8>;

    // `memory` is aligned to 64 bytes.
    Level(const Symbol* s, u32 n, u32 symbols, std::byte* memory) : s_(s), n_(n), symbols_(symbols) {
        const std::size_t most = n / 2 + 1;  // LMS suffixes
        words_ = reinterpret_cast<u64*>(memory);
        scratch_ = words_ + most + 64;
        order_ = reinterpret_cast<u32*>(scratch_);  // when the words are not needed any more
        place_ = scratch_ + most + 64;
        begin_ = reinterpret_cast<u32*>(place_ + symbols + 1);
        middle_ = begin_ + symbols + 1;
        array_ = middle_ + symbols + 1;
        position_ = array_;  // and the names behind the positions, until the array is needed
    }
    static std::size_t memory(std::size_t n, std::size_t symbols) {
        return 2 * (n / 2 + 65) * sizeof(u64) + (symbols + 1) * 2 * sizeof(u64) + (n + 18) * sizeof(u32);
    }

    // Returns the suffix array, which lies in the memory.
    const u32* sort() {
        scan_up(sort_lms());
        scan_down([](u32) FURL_LAMBDA {}, [](u32, u32) FURL_LAMBDA {});
        return array_;
    }
    // Writes the transform of the text, see bwt::forward.
    void transform(u8* out, u32* starts, const PieceFinder& pieces, bool many_pieces) {
        scan_up(sort_lms());
        u8* to = out + n_;
        const auto put = [&](u32 c) FURL_LAMBDA { *--to = static_cast<u8>(c); };
        if (many_pieces) {
            scan_down(put, [&](u32 position, u32 row) FURL_LAMBDA {
                if (const int k = pieces.at(position); k >= 0) starts[k] = row + 1;
            });
        } else {
            scan_down(put, [&](u32 position, u32 row) FURL_LAMBDA {
                if (position == 0) [[unlikely]]
                    starts[0] = row + 1;
            });
        }
        out[0] = static_cast<u8>(s_[n_ - 1]);  // the sentinel's row; that of the whole text was left out
    }

  private:
    static constexpr u32 kNone = ~u32{0};

    // Fills order_ with the positions of the LMS suffixes in the right order. Returns their number.
    u32 sort_lms() {
        count();
        const u32 m = find_lms();
        if (m == 0) return 0;
        index_bits_ = static_cast<unsigned>(std::bit_width(m));
        index_mask_ = (u64{1} << index_bits_) - 1;
        if constexpr (!kBytes) {
            symbol_bits_ =
                static_cast<unsigned>(std::bit_width(symbols_));  // names go up by one: 0 is the end
            in_word_ = (61 - index_bits_) / symbol_bits_;
        } else {
            in_word_ = (61 - index_bits_) / 8;
        }
        for (u32 i = 0; i < m; ++i) words_[i] = kWordBase | (key(position_[i]) >> 3 & ~index_mask_) | i;
        std::memset(words_ + m, 0, 64 * sizeof(u64));  // sort_words() looks behind the end
        std::memset(scratch_, 0, (std::min(m, kPartition) + 64) * sizeof(u64));
        sort_all_words(words_, m, 0);
        if (!settle(m)) {
            for (u32 i = 0; i < m; ++i) {
                prefetch(position_ + (words_[i + 32] & index_mask_));
                order_[i] = position_[words_[i] & index_mask_];
            }
            return m;
        }
        u32* const names = position_ + m;
        u32 count = 0;
        for (u32 i = 0; i < m; ++i) {
            prefetch_write(names + (words_[i + 32] & index_mask_));
            count += !has_same_name(words_[i]);
            names[words_[i] & index_mask_] = count - 1;
        }
        Workspace memory;
        const u32* const sorted =
            Level<u32>(names, m, count, memory.reserve(Level<u32>::memory(m, count))).sort();
        for (u32 i = 0; i < m; ++i) {
            prefetch(position_ + sorted[std::min(i + 32, m - 1)]);
            order_[i] = position_[sorted[i]];
        }
        return m;
    }

    void count() {
        std::memset(begin_, 0, (std::size_t{symbols_} + 1) * sizeof(u32));
        if constexpr (kBytes) {
            u32 c[4][256] = {};  // four tables, or runs would wait for one counter
            u32 i = 0;
            for (; i + 8 <= n_; i += 8) {
                const u64 x = load<u64>(s_ + i);
                ++c[0][x & 255], ++c[1][x >> 8 & 255], ++c[2][x >> 16 & 255], ++c[3][x >> 24 & 255];
                ++c[0][x >> 32 & 255], ++c[1][x >> 40 & 255], ++c[2][x >> 48 & 255], ++c[3][x >> 56];
            }
            for (; i < n_; ++i) ++c[0][s_[i]];
            for (u32 a = 0; a < 256; ++a) begin_[a] = c[0][a] + c[1][a] + c[2][a] + c[3][a];
        } else {
            for (u32 i = 0; i < n_; ++i) ++begin_[s_[i]];
        }
        u32 sum = 0;
        for (u32 a = 0; a <= symbols_; ++a) sum += std::exchange(begin_[a], sum);
    }

    // Collects the positions of the LMS suffixes in ascending order. Each is the first place of a valley:
    // behind a descent, and before an ascent.
    u32 find_lms() {
        u32 m = 0, valley = kNone;
        for (u32 i = 1; i < n_; ++i) {
            const Symbol before = s_[i - 1], here = s_[i];
            position_[m] = valley;
            const bool found = here > before && valley != kNone;
            m += found;
            valley = here < before ? i : found ? kNone : valley;
        }
        return m;
    }

    // The first characters of a suffix as a number that compares like them, zeros behind the end.
    [[nodiscard]] FURL_INLINE u64 key(u32 p) const {
        if constexpr (kBytes) {
            if (p + 8 <= n_) [[likely]]
                return std::byteswap(load<u64>(s_ + p));
            return p >= n_ ? 0 : std::byteswap(load<u64>(s_ + p)) & ~u64{0} << (8 * (8 - (n_ - p)));
        } else {
            u64 k = 0;
            for (u32 i = 0; i < in_word_; ++i) k = k << symbol_bits_ | (p + i < n_ ? s_[p + i] + 1 : 0);
            return k << (64 - in_word_ * symbol_bits_);
        }
    }
    [[nodiscard]] FURL_INLINE u32 position_of(u64 word) const { return position_[word & index_mask_]; }

    // sort_words() for any number of words. Many words are first distributed by their leading bits, until the
    // parts fit the cache or have all the same characters, which happens soon in repetitive texts. `scratch_`
    // is only clean, as sort_words() needs it, up to kPartition words.
    void sort_all_words(u64* w, u32 count, int level) {
        if (count <= kPartition || level == 6) {
            if (count > kPartition) std::memset(scratch_, 0, (std::size_t{count} + 64) * sizeof(u64));
            return sort_words(w, count, scratch_, true);
        }
        u64 differ = 0;
        for (u32 i = 0; i < count; ++i) differ |= w[i] ^ w[0];
        if (differ <= index_mask_) return;  // the numbers are in order from the start
        constexpr unsigned kBits = 9;
        const unsigned shift =
            static_cast<unsigned>(std::max(std::bit_width(differ) - static_cast<int>(kBits), 0));
        constexpr u64 kMask = (u64{1} << kBits) - 1;
        u32 end[(1u << kBits) + 1] = {};
        for (u32 i = 0; i < count; ++i) ++end[(w[i] >> shift & kMask) + 1];
        for (u32 b = 0; b < 1u << kBits; ++b) end[b + 1] += end[b];
        u32 next[1u << kBits];
        std::copy_n(end, 1u << kBits, next);
        for (u32 i = 0; i < count; ++i) scratch_[next[w[i] >> shift & kMask]++] = w[i];
        std::memcpy(w, scratch_, std::size_t{count} * sizeof(u64));
        std::memset(scratch_, 0, (kPartition + 64) * sizeof(u64));
        for (u32 b = 0; b < 1u << kBits; ++b) {
            if (end[b + 1] - end[b] > 1) sort_all_words(w + end[b], end[b + 1] - end[b], level + 1);
        }
    }

    // Length of the common prefix of two suffixes, known to be at least `depth`. Any number from `limit` up
    // stands for `limit` or more.
    [[nodiscard]] u32 common_prefix(u32 a, u32 b, u32 depth, u32 limit) const {
        constexpr u32 kStep = 32 / sizeof(Symbol);
        const u32 room = n_ - std::max(a, b);
        for (; depth < limit && depth + kStep <= room; depth += kStep) {
            const __m256i same = _mm256_cmpeq_epi8(load256(s_ + a + depth), load256(s_ + b + depth));
            if (const u32 m = ~static_cast<u32>(_mm256_movemask_epi8(same))) {
                return depth + static_cast<u32>(std::countr_zero(m)) / static_cast<u32>(sizeof(Symbol));
            }
        }
        while (depth < limit && depth < room && s_[a + depth] == s_[b + depth]) ++depth;
        return depth;
    }
    // How many characters another suffix must share with LMS suffix p to have its next LMS suffix at the same
    // place.
    [[nodiscard]] u32 reach(u32 p) const {
        u32 i = p + 1;
        while (i < n_ && s_[i] >= s_[i - 1]) ++i;  // up to the next descent,
        while (i < n_ && s_[i] <= s_[i - 1]) ++i;  // and to the ascent that ends the valley behind it
        return i < n_ ? i - p + 1 : kNone;         // no other suffix agrees with the last one to the end
    }

    // The words get a mark in place of their characters when they have the same name as the one before them.
    [[nodiscard]] bool has_same_name(u64 word) const { return word >> index_bits_ == 1; }

    // Sorts what the words do not tell apart yet. True if some suffixes have got the same name.
    bool settle(u32 m) {
        shared_names_ = false;
        u32 fetched = 0;
        for (u32 i = 0; i + 1 < m;) {
            u32 end = i + 1;
            while (end < m && (words_[end] ^ words_[i]) <= index_mask_) ++end;
            if (end - i > 1) {
                if (m > kPartition) {  // the text may not be in the cache
                    for (u32 k = std::max(i, fetched); k < std::min(end + 24, m); ++k)
                        prefetch(s_ + position_of(words_[k]));
                    fetched = std::min(end + 24, m);
                }
                sort_group(words_ + i, end - i, 0, kEnough);
            }
            i = end;
        }
        return shared_names_;
    }
    // Sorts suffixes that agree in `depth` characters, until they agree in `enough`.
    void sort_group(u64* w, u32 count, u32 depth, u32 enough) {
        while (count > 1) {
            const u32 first = position_of(w[0]);
            if (depth >= enough) {
                enough = reach(first);
                if (depth >= enough) {
                    w[0] &= index_mask_;
                    for (u32 i = 1; i < count; ++i) w[i] = (w[i] & index_mask_) | u64{1} << index_bits_;
                    shared_names_ = true;
                    return;
                }
            }
            if (count == 2) {
                const u32 other = position_of(w[1]), common = common_prefix(first, other, depth, enough);
                if (common >= enough) {
                    depth = common;
                    continue;
                }
                if (is_less(other, first, common)) std::swap(w[0], w[1]);
                return;
            }
            // Compare all of them with the first one. `rank` tells where they differ from it, and in which
            // direction: it grows with the suffixes, and is `enough` for those that do not differ.
            const auto rank_of = [&](u64 word) FURL_LAMBDA { return (word ^ kWordBase) >> index_bits_; };
            const auto with_rank = [&](u64 word, u64 rank) FURL_LAMBDA {
                return kWordBase | rank << index_bits_ | (word & index_mask_);
            };
            u32 least = enough, number = 0;  // shortest common prefix, and how many have it
            bool ends = false;               // one of these reaches the end of the text there
            w[0] = with_rank(w[0], enough);
            for (u32 i = 1; i < count; ++i) {
                if (count > 64) {  // smaller groups are fetched by settle()
                    prefetch(position_ + (w[std::min(i + 64, count - 1)] & index_mask_));
                    prefetch(s_ + position_of(w[std::min(i + 32, count - 1)]) + depth);
                }
                const u32 p = position_of(w[i]), common = common_prefix(first, p, depth, enough);
                if (common >= enough) {
                    w[i] = with_rank(w[i], enough);
                    continue;
                }
                w[i] = with_rank(w[i], is_less(p, first, common) ? common : 2 * u64{enough} - common);
                if (common < least) {
                    least = common;
                    number = 0;
                    ends = false;
                }
                number += common == least;
                ends |= common == least && std::max(first, p) + common == n_;
            }
            if (number == 0) {
                depth = enough;
                continue;
            }
            // If many differ at the same place, sort by the characters from there on. Else by rank: that
            // tells the few from the many at once, however different the places are.
            const bool by_characters = number >= count / 8 && !ends;
            if (by_characters) {
                for (u32 i = 0; i < count; ++i) {
                    w[i] = kWordBase | (key(position_of(w[i]) + least) >> 3 & ~index_mask_) |
                           (w[i] & index_mask_);
                }
            }
            sort_all_words(w, count, 0);
            const auto depth_of = [&](u64 word) FURL_LAMBDA {
                if (by_characters) return least + in_word_;
                const u64 rank = rank_of(word);
                return static_cast<u32>(rank <= enough ? rank : 2 * u64{enough} - rank);
            };
            // Groups that are still equal: recurse, except for the largest one, which is the next round.
            u32 largest = 0, size = 1;
            for (u32 i = 0; i + 1 < count;) {
                u32 end = i + 1;
                while (end < count && (w[end] ^ w[i]) <= index_mask_) ++end;
                u32 at = i, members = end - i;
                if (members > size) {
                    std::swap(at, largest);
                    std::swap(members, size);
                }
                if (members > 1) sort_group(w + at, members, depth_of(w[at]), enough);
                i = end;
            }
            if (size > 1) depth = depth_of(w[largest]);
            w += largest;
            count = size;
        }
    }
    // Compares two suffixes with a common prefix of exactly `common` characters.
    [[nodiscard]] FURL_INLINE bool is_less(u32 a, u32 b, u32 common) const {
        return a + common >= n_ || (b + common < n_ && s_[a + common] < s_[b + common]);
    }

    // Goes through the array from the smallest suffix up and places all suffixes of type L: each one follows
    // from its smaller right neighbour. A symbol is closed when the scan has passed its suffixes of type L;
    // from then on what comes for it is of type S, and goes nowhere. So nothing depends on types that a
    // branch would have to predict. place_[x] is where the next suffix with first symbol x goes, plus 1 << 32
    // as long as x is open.
    void scan_up(u32 m) {
        static constexpr u64 kOpen = u64{1} << 32;
        const Symbol* const s = s_;
        const u32* const begin = begin_;
        u64* const place = place_;
        u32* const array = array_;
        for (u32 a = 0; a < symbols_; ++a) place[a] = begin[a] | kOpen;
        const auto place_left_of = [&](u32 j) FURL_LAMBDA {
            if (j == 0) [[unlikely]]
                return;
            const u32 x = s[j - 1];
            const u64 at = place[x];
            array[static_cast<u32>(at)] = j - 1;
            place[x] = at + (at >> 32);
        };
        place_left_of(n_);  // follows from the sentinel
        const u32 *lms = order_, *const lms_end = lms + m;
        for (u32 a = 0; a < symbols_; ++a) {
            for (u32 i = begin[a]; i < static_cast<u32>(place[a]); ++i) {
                prefetch(s + array[std::min(i + kAhead, n_)] - 1);
                place_left_of(array[i]);
            }
            middle_[a] = static_cast<u32>(place[a]);
            place[a] = n_;  // a spare entry behind the array
            for (; lms != lms_end && s[*lms] == a; ++lms) {
                prefetch(s + lms[std::min<std::ptrdiff_t>(kAhead, lms_end - lms - 1)] - 1);
                place_left_of(*lms);
            }
        }
    }
    // The same from the largest suffix down for type S. By then everything is known about a suffix when the
    // scan gets to it: calls note(position, place in the array) and put(character before it).
    template <class Put, class Note>
    void scan_down(Put put, Note note) {
        static constexpr u64 kOpen = u64{1} << 32;
        const Symbol* const s = s_;
        const u32* const begin = begin_;
        u64* const place = place_;
        u32* const array = array_;
        for (u32 a = 0; a < symbols_; ++a) place[a] = begin[a + 1] | kOpen;
        const auto handle = [&](u32 i) FURL_LAMBDA {
            const u32 j = array[i];
            note(j, i);
            if (j == 0) [[unlikely]]
                return;
            const u32 x = s[j - 1];
            put(x);
            const u64 at = place[x] - (place[x] >> 32);
            array[static_cast<u32>(at)] = j - 1;
            place[x] = at;
        };
        for (u32 a = symbols_; a-- > 0;) {
            for (u32 i = begin[a + 1]; i > static_cast<u32>(place[a]);) {
                prefetch(s + array[i > kAhead ? i - kAhead - 1 : 0] - 1);
                handle(--i);
            }
            place[a] = n_;
            for (u32 i = middle_[a]; i > begin[a];) {
                prefetch(s + array[i > kAhead ? i - kAhead - 1 : 0] - 1);
                handle(--i);
            }
        }
    }

    const Symbol* const s_;
    const u32 n_, symbols_;
    u64 *words_, *scratch_;  // for sorting: characters of a suffix and its number among the LMS suffixes
    u32* order_;             // LMS suffixes in order
    u64* place_;
    u32* begin_;   // of the suffixes with a first symbol in the array
    u32* middle_;  // of those of type S among them
    u32* array_;   // the suffix array, and one spare entry
    u32* position_;
    unsigned index_bits_ = 0, symbol_bits_ = 8;
    u32 in_word_ = 0;  // whole symbols in a word
    u64 index_mask_ = 0;
    bool shared_names_ = false;
};

}  // namespace

std::size_t compact_sort_memory(std::size_t n) noexcept {
    return Level<u8>::memory(n, 256);
}

void compact_sort(const u8* text, std::size_t n, u8* out, u32* starts, unsigned lanes, std::byte* memory) {
    Level<u8>(text, static_cast<u32>(n), 256, memory)
        .transform(out, starts, PieceFinder(piece_size(n, lanes)), lanes > 1);
}

}  // namespace furl::bwt::detail
