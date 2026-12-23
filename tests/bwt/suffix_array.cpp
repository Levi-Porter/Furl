#include "suffix_array.hpp"

#include <immintrin.h>

#include <algorithm>
#include <utility>

namespace furl::bwt::detail {
namespace {

using Index = std::int32_t;
constexpr Index kEmpty = -1;
constexpr Index kAhead = 24;  // prefetch distance of the induction scans, in entries

inline void prefetch(const void* p) {
    _mm_prefetch(static_cast<const char*>(p), _MM_HINT_T0);
}

// One recursion level. A suffix is S-type when it is smaller than its right neighbour, L-type otherwise;
// an LMS suffix is an S-type one whose left neighbour is L-type. Sorting the LMS suffixes is enough: two
// scans then induce the order of all others.
template <class Sym>
class Sais {
  public:
    // The bucket counters of this level take the first `symbols` entries of `extra`.
    Sais(const Sym* s, Index* sa, Index n, Index symbols, Index* extra)
        : s_(s), sa_(sa), n_(n), symbols_(symbols), bucket_(extra), rest_(extra + symbols) {}

    void run() {
        const Index m = place_lms_unsorted();
        if (m > 1) {
            // Inducing from unsorted LMS suffixes sorts the LMS substrings.
            induce();
            collect_sorted_lms();
            if (const Index names = name_lms(m); names < m) recurse(m, names);
            place_lms_sorted(m);
        }
        induce();
    }

  private:
    void count() {
        std::fill_n(bucket_, symbols_, 0);
        for (Index i = 0; i < n_; ++i) ++bucket_[s_[i]];
    }
    void set_bucket_starts() {
        count();
        Index sum = 0;
        for (Index c = 0; c < symbols_; ++c) sum += std::exchange(bucket_[c], sum);
    }
    void set_bucket_ends() {
        count();
        Index sum = 0;
        for (Index c = 0; c < symbols_; ++c) bucket_[c] = sum += bucket_[c];
    }

    // Calls f(position) for every LMS suffix, right to left.
    template <class F>
    void for_each_lms(F f) const {
        bool right_is_s = false;  // the last suffix is L-type: the sentinel is smaller
        for (Index i = n_ - 2; i >= 0; --i) {
            const bool is_s = s_[i] < s_[i + 1] || (s_[i] == s_[i + 1] && right_is_s);
            if (right_is_s && !is_s) f(i + 1);
            right_is_s = is_s;
        }
    }

    Index place_lms_unsorted() {
        std::fill_n(sa_, n_, kEmpty);
        set_bucket_ends();
        Index m = 0;
        for_each_lms([&](Index i) {
            sa_[--bucket_[s_[i]]] = i;
            ++m;
        });
        return m;
    }

    void induce() {
        // Left to right: an L-type suffix follows its smaller successor, which has been placed already.
        set_bucket_starts();
        sa_[bucket_[s_[n_ - 1]]++] = n_ - 1;
        for (Index i = 0; i < n_; ++i) {
            if (i + kAhead < n_) prefetch(&s_[std::max(sa_[i + kAhead], 1) - 1]);
            const Index j = sa_[i];
            if (j <= 0) continue;
            if (const Sym c = s_[j - 1]; c >= s_[j]) sa_[bucket_[c]++] = j - 1;
        }
        // Right to left for the S-type ones. They fill their part of each bucket completely before the
        // scan arrives there, so leftover LMS entries are always overwritten in time. In a bucket, the
        // S-type part is what lies at or above the bucket pointer.
        set_bucket_ends();
        for (Index i = n_ - 1; i >= 0; --i) {
            if (i >= kAhead) prefetch(&s_[std::max(sa_[i - kAhead], 1) - 1]);
            const Index j = sa_[i];
            if (j <= 0) continue;
            if (const Sym c = s_[j - 1]; c <= s_[j] && bucket_[c] <= i) sa_[--bucket_[c]] = j - 1;
        }
    }

    // After induce(): gathers the LMS suffixes at the front, ordered by LMS substring.
    void collect_sorted_lms() {
        Index m = 0;
        for (Index i = 0; i < n_; ++i) {
            const Index j = sa_[i];
            if (j > 0 && s_[j - 1] > s_[j] && i >= bucket_[s_[j]]) sa_[m++] = j;
        }
    }

    // Numbers the distinct LMS substrings in order. The name of the one at position j goes to
    // sa_[m + j / 2]; LMS positions are at least two apart, so these cells do not collide.
    Index name_lms(Index m) {
        Index* const by_position = sa_ + m;
        std::fill(by_position, sa_ + n_, kEmpty);
        Index next = 0;  // the substring that runs into the sentinel gets length 0: equal to no other
        for_each_lms([&](Index i) {
            by_position[i / 2] = next ? next - i + 1 : 0;
            next = i;
        });
        Index names = 0, prev = 0, prev_length = -1;
        for (Index k = 0; k < m; ++k) {
            const Index j = sa_[k];
            const Index length = by_position[j / 2];
            if (length != prev_length || !std::equal(s_ + j, s_ + j + length, s_ + prev)) ++names;
            by_position[j / 2] = names - 1;
            prev = j;
            prev_length = length;
        }
        return names;
    }

    // Sorts the LMS suffixes by sorting the string of their names.
    void recurse(Index m, Index names) {
        Index* const reduced = sa_ + n_ - m;
        for (Index i = n_ - 1, k = n_ - 1; i >= m; --i) {
            if (sa_[i] != kEmpty) sa_[k--] = sa_[i];
        }
        Sais<Index>(reduced, sa_, m, names, rest_).run();
        Index k = m;
        for_each_lms([&](Index i) { reduced[--k] = i; });
        for (Index i = 0; i < m; ++i) sa_[i] = reduced[sa_[i]];
    }

    void place_lms_sorted(Index m) {
        std::fill(sa_ + m, sa_ + n_, kEmpty);
        set_bucket_ends();
        for (Index i = m - 1; i >= 0; --i) {
            const Index j = std::exchange(sa_[i], kEmpty);
            sa_[--bucket_[s_[j]]] = j;
        }
    }

    const Sym* s_;
    Index* sa_;
    Index n_;
    Index symbols_;
    Index* bucket_;
    Index* rest_;
};

}  // namespace

void suffix_array(const std::uint8_t* text, std::int32_t* sa, std::int32_t n, std::int32_t* extra) {
    if (n > 0) Sais<std::uint8_t>(text, sa, n, 256, extra).run();
}

}  // namespace furl::bwt::detail
