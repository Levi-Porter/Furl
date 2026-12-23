// The optimal parser: a shortest path search over the positions of a block, with prices that follow the data.
//
// At every position it visits, the search tries a literal, the last four distances and a few new ones, with
// all lengths up to sixteen. What it costs to get to each of the next sixteen positions stays in one register
// that moves along, so a few instructions try all lengths of a candidate at once. A longer match is tried
// with its whole length, and as a chain of hops for the lengths in between; those after the first cost only
// what the additional length does.
#include <array>
#include <memory>
#include <type_traits>
#include <utility>

#include "codec/lz/models.hpp"
#include "codec/lz/parse.hpp"

namespace furl::lz {
namespace {

inline constexpr u32 kHop = 16;        // lengths tried at once
inline constexpr u32 kStretch = 2048;  // positions searched before a decision is made
inline constexpr u32 kAgain = 64;  // so many of them are left to the next search, which knows what follows
inline constexpr u32 kLongEnough = 64;  // such matches are taken without further search

// How a position was reached: with one of the last four distances, with a new one, or by a literal, which is
// the last number the rules allow.
enum Way : u32 { kRepeat = 0, kFresh = 4 };

// What distinguishes a quick search from a thorough one. Every byte of progress is worth kPerByte, which is
// taken off all prices. That changes nothing about which way to a position is the cheapest and makes
// positions comparable: the higher it is, the more positions are passed over.
struct Quick {
    static constexpr u32 kWayBits = 3, kPerByte = 6;
    // For so many bytes the match finder looks up the latest place where they occurred.
    static constexpr std::array<u32, 2> kBytes{3, 5}, kTableBits{12, 16};
};
struct Thorough {
    static constexpr u32 kWayBits = 4, kPerByte = 0;
    // About a megabyte in all: with every thread at work, larger tables would live in main memory, which is
    // far too slow. What lies farther back comes from the search over the whole stream.
    static constexpr std::array<u32, 8> kBytes{2, 3, 4, 5, 6, 8, 12, 16},
        kTableBits{12, 13, 15, 16, 15, 15, 15, 15};
};
template <class Rules>
struct Ways {
    // the longest match comes after those from the tables
    static constexpr u32 kFreshCount = static_cast<u32>(Rules::kBytes.size()) + 1,
                         kLongest = kFresh + kFreshCount - 1, kCount = 1u << Rules::kWayBits,
                         kLiteral = kCount - 1;
    static_assert(kFresh + kFreshCount <= kLiteral);
};

// A cost in the search is a 16-bit number: 1/16 bits in relation to the position the search is at, which is
// at kBase, times eight. The lowest bits hold the way instead, which comes along for free.
inline constexpr u32 kScale = 3, kBase = 1024;
inline constexpr u16 kNever = 0xffff;  // sums stop here
// A position nobody has reached yet. While the search approaches, this number shrinks by what the literals on
// the way cost, but not as far as the price of a real match (some 20000 at most).
inline constexpr u16 kUnknown = 48000;

struct alignas(32) Lanes {
    u16 v[kHop];
    [[nodiscard]] FURL_INLINE __m256i get() const noexcept {
        return _mm256_load_si256(reinterpret_cast<const __m256i*>(v));
    }
};

// What the search needs to know about the way to a position: whether the last match was a repeat, and the
// number of literals since, up to a limit. Two more contexts follow a full hop, which may go on; both count
// as no literals.
inline constexpr u32 kRuns = 32, kContexts = 3 * kRuns + 1;
[[nodiscard]] constexpr u32 context(bool repeat, u32 run) noexcept {
    return (repeat ? kRuns : 0) + run;
}
[[nodiscard]] constexpr u32 after_full_hop(bool repeat) noexcept {
    return (repeat ? 3 : 2) * kRuns;
}

template <class Rules>
struct Tables {
    static constexpr u32 kWays = Ways<Rules>::kCount, kLiteral = Ways<Rules>::kLiteral;
    // Added to prices: the way, and `never` for the lengths a match does not have. Lane k is for length k
    // + 1.
    Lanes reach[kFresh + Ways<Rules>::kFreshCount][33];
    // Moves lanes down by k + 1: bytes to take from the same half, bytes to take from the upper half, what
    // comes in.
    struct Slide {
        Lanes same, upper, fill;
    } slide[kHop];
    // The last distances after a step, by way. The first of them is put in separately.
    alignas(16) u8 keep[kWays][16];
    // The next context, by way and whether the step was a full hop (+ kHop).
    u8 next[2 * kHop][4 * kRuns];
};
template <class Rules>
inline constexpr Tables<Rules> kTables = [] {
    Tables<Rules> t{};
    constexpr u32 kWays = t.kWays, kLiteral = t.kLiteral;
    for (u32 way = 0; way < std::size(t.reach); ++way)
        for (u32 len = 0; len <= 32; ++len)
            for (u32 k = 0; k < kHop; ++k)
                t.reach[way][len].v[k] = k + 1 >= kMinMatch && k + 1 <= len ? static_cast<u16>(way) : kNever;
    for (u32 skip = 0; skip < kHop; ++skip)
        for (u32 k = 0; k < kHop; ++k) {
            const u32 from = k + skip + 1;
            const auto bytes = [](u32 lane) { return static_cast<u16>((2 * lane + 1) << 8 | 2 * lane); };
            t.slide[skip].same.v[k] = from / 8 == k / 8 ? bytes(from % 8) : 0x8080;
            t.slide[skip].upper.v[k] = k < 8 && from >= 8 && from < kHop ? bytes(from - 8) : 0x8080;
            t.slide[skip].fill.v[k] = from >= kHop ? kUnknown : 0;
        }
    for (u32 way = 0; way < kWays; ++way) {
        const u32 out = way < kFresh      ? way
                        : way == kLiteral ? 0
                                          : 3;  // the one that goes, or goes to the front
        for (u32 i = 0; i < 4; ++i) {
            const u32 from = i > out ? i : i ? i - 1 : 0;
            for (u32 b = 0; b < 4; ++b) t.keep[way][4 * i + b] = static_cast<u8>(4 * from + b);
        }
    }
    for (u32 c = 0; c < kContexts; ++c) {
        const bool full = c >= 2 * kRuns, repeat = c / kRuns % 2;
        const u32 run = full ? 0 : c % kRuns;
        t.next[kLiteral][c] = static_cast<u8>(context(repeat, std::min(run + 1, kRuns - 1)));
        for (u32 way = 0; way < kLiteral; ++way) {
            const bool now =
                full && way == kRepeat ? repeat : way < kFresh;  // a hop that goes on is not a new match
            t.next[way][c] = static_cast<u8>(context(now, 0));
            t.next[kHop + way][c] = static_cast<u8>(after_full_hop(now));
        }
    }
    return t;
}();

// ---- prices
// ----------------------------------------------------------------------------------------------------

// Rows of prices as the search adds them up, made from counts of what was decided so far.
template <class Rules>
class Prices {
  public:
    [[nodiscard]] static FURL_INLINE constexpr u32 scaled(u32 price) noexcept {
        return price << kScale & ~(Ways<Rules>::kCount - 1);
    }
    struct alignas(32) Head {
        u32 fresh, older[3];  // each value twice, ready to be spread over a register
        u32 literal;          // kNever minus the price
    };
    alignas(64) std::array<Head, kContexts> head;
    std::array<Lanes, kContexts> last{};  // a match with the last distance
    std::array<Lanes, 33> fresh{};        // length and distance, by leading zeros of the distance minus one
    Lanes older{};                        // length of a match with one of the distances before the last
    // What a match costs more than one of a full hop, by length: with a new distance or a repeated one (+ 1),
    // from its beginning or after a full hop (+ 2).
    std::array<std::array<i16, kLongEnough>, 4> extra{};

    Prices() {
        static constexpr u32 kRun[4] = {12, 3, 2, 3}, kKind[5] = {3, 1, 1, 1, 6};
        for (auto& a : heads_)
            for (u32 r = 0; r < 4; ++r)
                for (u32 k = 0; k < 5; ++k) a[r][k] = kRun[r] * kKind[k];
        for (u32 i = 0; i < 16; ++i) runs_[i] = i < 8 ? 6 : 2;
        for (auto& a : lens_)
            for (u32 i = 0; i < 16; ++i) a[i] = i < 4 ? 20 : i < 8 ? 10 : 4;
        for (auto& a : slots_)
            for (u32 i = 0; i < 16; ++i) a[i] = i < 11 ? 8 : 1;
        for (auto& a : beyond_)
            for (u32 i = 0; i < 16; ++i) a[i] = i < 6 ? 4 : i < 10 ? 1 : 0;
        update();
    }

    // way: kFresh for a new distance, else which of the last ones it is
    FURL_INLINE void count(bool after_repeat, u32 run, u32 way, u32 len, u32 distance) noexcept {
        heads_[after_repeat][std::min(run, 3u)][way] += 1;
        runs_[std::min(run - 3, 15u)] += run >= 3;
        lens_[(way > 0) + (way == kFresh)][std::min(len - kMinMatch, 15u)] += 1;
        slots_[length_class(len)][slot_class(static_cast<u32>(_lzcnt_u32(distance - 1)))] += way == kFresh;
        if (len > kHop) beyond_[way < kFresh][std::min(log2_floor(len - kHop), 15u)] += 1;
        if FURL_UNLIKELY (++seen_ == 512) {
            seen_ = 0;
            update();
            const auto fade = [](auto& t) {
                for (u32& c : t) c -= c >> 2;
            };
            for (auto& a : heads_)
                for (auto& b : a) fade(b);
            fade(runs_);
            for (auto& a : lens_) fade(a);
            for (auto& a : slots_) fade(a);
            for (auto& a : beyond_) fade(a);
        }
    }

  private:
    // The first symbol of a distance: its logarithm in steps of two.
    [[nodiscard]] static constexpr u32 slot_class(u32 zeros) noexcept {
        return zeros >= 31 ? 0 : (31 - zeros) >> 1;
    }

    [[nodiscard]] static u32 cost(u32 part, u32 whole) noexcept {
        return std::min(log2_16(whole) - log2_16(part), 14 * kBit);
    }
    static void to_prices(const std::array<u32, 16>& c, std::array<u32, 16>& p) noexcept {
        u32 sum = 0;
        for (u32 x : c) sum += 8 * x + 1;
        for (u32 i = 0; i < 16; ++i) p[i] = cost(8 * c[i] + 1, sum);
    }
    // As the search wants it. The way is added there.
    [[nodiscard]] static constexpr u16 lane(u32 price, u32 len) noexcept {
        return static_cast<u16>(scaled(kBase + price - len * Rules::kPerByte));
    }

    void update() noexcept {
        std::array<std::array<u32, 16>, 3> len_price;
        for (u32 k = 0; k < 3; ++k) to_prices(lens_[k], len_price[k]);
        std::array<std::array<u32, 16>, 5> slot_price;
        for (u32 c = 0; c < 5; ++c) to_prices(slots_[c], slot_price[c]);
        for (u32 zeros = 0; zeros <= 32; ++zeros) {
            // after the class: which of its two logarithms, and all lower bits
            const u32 bits = std::max(zeros > 31 ? 0 : 32 - zeros, 2u) * kBit;
            for (u32 l = kMinMatch; l <= kHop; ++l)
                fresh[zeros].v[l - 1] = lane(
                    len_price[2][l - kMinMatch] + slot_price[length_class(l)][slot_class(zeros)] + bits, l);
        }
        std::array<Lanes, 2> going_on{};
        for (u32 k = 0; k < 2; ++k) {  // new distance, repeated one
            std::array<u32, 16> logarithm;
            to_prices(beyond_[k], logarithm);
            // Beyond a full hop there is an escape symbol, the logarithm of the rest, and its bits.
            const auto price = [&](u32 len) {
                const auto& p = len_price[k ? 0 : 2];
                const u32 hop = p[kHop - kMinMatch], rest = log2_floor(len - kHop);
                return len == kHop ? hop : std::max(p[15] + logarithm[rest] + rest * kBit, hop + kBit / 4);
            };
            const auto more = [&](u32 len, u32 than) {
                return static_cast<i16>(scaled(price(len) - price(than) - (len - than) * Rules::kPerByte));
            };
            for (u32 l = 1; l <= kHop; ++l) going_on[k].v[l - 1] = lane(price(kHop + l) - price(kHop), l);
            for (u32 l = kHop + 1; l < kLongEnough; ++l) {
                extra[k][l] = more(l, kHop);
                extra[k + 2][l] = more(kHop + l, 2 * kHop);
            }
        }
        for (u32 l = kMinMatch; l <= kHop; ++l) older.v[l - 1] = lane(len_price[1][l - kMinMatch], l);

        // A literal costs what makes the run at least that long; the match that ends the run pays for the run
        // being no longer, and for its kind. Both are never negative.
        std::array<u32, 17> longer{};  // runs of at least three, by how many more there are
        for (u32 i = 16; i-- > 0;) longer[i] = longer[i + 1] + 8 * runs_[i] + 1;
        for (u32 c = 0; c < kContexts; c += c < 2 * kRuns ? 1 : kRuns) {
            const bool going = c >= 2 * kRuns;
            const auto& counts = heads_[c / kRuns % 2];
            const u32 run = going ? 0 : c % kRuns, r = std::min(run, 3u),
                      beyond_three = run < 3 ? 0 : std::min(run - 3, 15u);
            std::array<u32, 5> at_least{};
            for (u32 i = 4; i-- > 0;) {
                at_least[i] = at_least[i + 1];
                for (u32 k = 0; k < 5; ++k) at_least[i] += 8 * counts[i][k] + 1;
            }
            const u32 stop = run < 3 ? 0
                                     : cost(8 * runs_[beyond_three] + 1, longer[beyond_three]) +
                                           (beyond_three == 15 ? 3 * kBit : 0);
            const auto kind = [&](u32 k) { return cost(8 * counts[r][k] + 1, at_least[r]) + stop; };
            const auto twice = [](u32 v) { return scaled(v) * 0x10001u; };
            Head& o = head[c];
            o.fresh = twice(kind(kFresh));
            for (u32 k = 0; k < 3; ++k) o.older[k] = twice(kind(k + 1));
            o.literal =
                kNever - (lane(run < 3             ? cost(at_least[r + 1], at_least[r])
                               : beyond_three < 15 ? cost(longer[beyond_three + 1], longer[beyond_three])
                                                   : kBit / 8,
                               1) |
                          Ways<Rules>::kLiteral);
            if (going)
                last[c] = going_on[c / kRuns % 2];
            else
                for (u32 l = kMinMatch; l <= kHop; ++l)
                    last[c].v[l - 1] =
                        static_cast<u16>(lane(len_price[0][l - kMinMatch], l) + scaled(kind(kRepeat)));
        }
    }

    std::array<std::array<std::array<u32, 5>, 4>, 2> heads_{};  // after a repeat or not, literals, way
    std::array<u32, 16> runs_{};                                // literals beyond three
    std::array<std::array<u32, 16>, 3> lens_{};                 // last distance, older one, new one; length
    std::array<std::array<u32, 16>, 5> slots_{};                // length class; class of the distance
    std::array<std::array<u32, 16>, 2>
        beyond_{};  // new distance or not; logarithm of the length beyond a hop
    u32 seen_ = 0;
};

// ---- candidates for new distances
// ----------------------------------------------------------------------------------------------
//
// The match finder works ahead of the search, for some hundred positions at once. A distance is a number to
// add to a position.

// The distances to try at a position, by way: the last ones on the cheapest way here, and new ones.
template <class Rules>
struct alignas(32) Node {
    i32 back[kFresh + Ways<Rules>::kFreshCount];
    [[nodiscard]] FURL_INLINE __m128i last() const noexcept {
        return _mm_load_si128(reinterpret_cast<const __m128i*>(back));
    }
    FURL_INLINE void set_last(__m128i v) noexcept { _mm_store_si128(reinterpret_cast<__m128i*>(back), v); }
};

inline constexpr u64 kFactor = 0x9E3779B97F4A7C15ull;  // for hashes

// Hints come from anywhere in the stream, so their bytes should be on the way before they are needed.
FURL_INLINE void fetch_soon(const u8* base, const FarMatch* hint, const FarMatch* stop) noexcept {
    if (stop - hint > 24)
        _mm_prefetch(reinterpret_cast<const char*>(base + hint[24].at -
                                                   static_cast<std::ptrdiff_t>(hint[24].distance)),
                     _MM_HINT_T0);
}

// Tells Clang not to make a branch of a choice, because it cannot be foreseen.
#ifdef __clang__
#define FURL_UNFORESEEN(x) __builtin_unpredictable(x)
#else
#define FURL_UNFORESEEN(x) (x)
#endif
// The larger one of two ratings, see Finder::rate(). The comparison is a little off (if only the last bit
// differs, either will do), as Clang would see a plain maximum in it and forget the hint.
[[nodiscard]] FURL_INLINE u64 larger(u64 a, u64 b) noexcept {
    return FURL_UNFORESEEN((a | 1) < b) ? b : a;
}

// Finds candidates for every position: the latest places with the same bytes, for a few lengths, which are
// the nearest matches of at least that length; and the longest match around.
//
// The latest place with the same bytes is seldom the one that agrees for longest. But most long matches have
// a few bytes somewhere that did not occur anywhere else since, and those lead to it. So the longest match
// known so far is kept while the finder goes on, and when a longer one turns up, it is followed back to where
// it begins. For that the finder has to be some way ahead of the search. Matches from far away come from the
// search over the whole stream.
template <class Rules>
class Finder {
    static constexpr u32 kTables = static_cast<u32>(Rules::kBytes.size());

  public:
    using Node = lz::Node<Rules>;
    static constexpr u32 kBatch = 192, kLead = 96;  // positions prepared at once; those that may still change
    static constexpr u32 kAhead = kBatch + kLead;

    // Pairs of positions share the longest match. It is chosen for the second one.
    struct Step {
        i32 back;
        u32 end;     // in the block, as far as it is known
        u32 before;  // so many bytes before the second position agree as well, up to four
    };
    struct Room {  // working memory
        static constexpr u32 kSteps = (kStretch + kHop + kAhead) / 2 + 2;
        Step step[1 + kSteps];  // the one before the first is there, too
        u64 hint[kSteps];       // the best hint for a step, see rate()
    };

    Finder(const u8* base, u32 n, u32 before, std::span<const FarMatch> hints, Node* node, Room& room,
           Workspace& ws)
        : base_(base),
          n_(n),
          before_(before),
          hint_(hints.data()),
          last_hint_(hints.data() + hints.size()),
          node_(node),
          step_(room.step + 1),
          offered_(room.hint) {
        ws.tables.resize(kSize / sizeof(u32));
        tables_ = reinterpret_cast<u8*>(ws.tables.data());
        std::memset(tables_, 0, kOffset[kTables]);
        std::fill_n(reinterpret_cast<u32*>(tables_ + kOffset[kTables]), usize{1} << kBits8,
                    kFirst << 16 | kFirst);
    }

    // The search goes on at position `at` of the block. Returns its place among the nodes.
    [[nodiscard]] u32 move_to(u32 at) noexcept {
        const u32 to = at & ~1u, passed = to - place_;
        if (passed < ready_) {
            ready_ -= passed;
            std::memmove(node_, node_ + passed, ready_ * sizeof(Node));
            std::memmove(step_ - 1, step_ + passed / 2 - 1, (ready_ / 2 + 1) * sizeof(Step));
        } else {
            skip(place_ + ready_, to);
            while (hint_ != last_hint_ && hint_->at < to) ++hint_;
            ready_ = 0;
            step_[-1] = kNone;
        }
        settled_ = ready_ > kLead ? ready_ - kLead : 0;
        place_ = to;
        return at - to;
    }
    // Nodes from this one on are not ready yet.
    [[nodiscard]] FURL_INLINE u32 settled() const noexcept { return settled_; }
    // Prepares the next ones. The search has come to node i.
    FURL_NOINLINE void prepare(u32 i) noexcept {
        const u32 all = (n_ - place_ + 1) & ~1u, stop = std::min(ready_ + kBatch, all);
        rate_hints(stop);
        find(stop);
        follow_back(i / 2, stop / 2);
        ready_ = stop;
        settled_ = stop == all ? ~0u : stop - kLead;
    }
    // Called when the search has come to node i, for what is not chosen before.
    FURL_INLINE void complete(u32 i) const noexcept {
        const Step* const s = step_ + i / 2;
        // the first of a pair may lie before the match
        node_[i].back[Ways<Rules>::kLongest] = s[-static_cast<std::ptrdiff_t>((i & 1) + s->before == 0)].back;
    }

  private:
    // Tables for less than four bytes hold positions modulo 65536, which is as far as they reach back.
    template <u32 K>
    using Entry = std::conditional_t<(Rules::kBytes[K] < 4), u16, u32>;
    // Where the tables begin. The last one has the latest two places with the same eight bytes, modulo 65536
    // and the newer one in the lower half: candidates for the longest match.
    static constexpr u32 kBits8 = 13;
    static constexpr std::array<u32, kTables + 1> kOffset = [] {
        std::array<u32, kTables + 1> at{};
        for (u32 k = 0; k < kTables; ++k)
            at[k + 1] = at[k] + ((Rules::kBytes[k] < 4 ? 2u : 4u) << Rules::kTableBits[k]);
        return at;
    }();
    static constexpr usize kSize = kOffset[kTables] + (sizeof(u32) << kBits8);
    static constexpr u32 kLook = std::max(Rules::kBytes[kTables - 1], 8u);  // bytes that are looked at

    static constexpr u32 kFirst = 4;  // rate() looks at so many bytes before a match, which must be there
    static constexpr Step kNone{-1, 0, 0};  // the byte before is a candidate that is always there

    // How good a match is around p + 4. The number grows with the length from there on (up to 28), then with
    // the number of equal bytes right before, up to four, and then with proximity. Its lower half is the
    // distance.
    [[nodiscard]] static FURL_INLINE u64 rate(const u8* p, __m256i here, i32 back) noexcept {
        const u32 same = static_cast<u32>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(
                      here, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + back))))),
                  other = ~same & ~15u;
        return static_cast<u64>((other ^ (other - 1)) & (same | ~15u)) << 32 | static_cast<u32>(back);
    }
    // Whether there are enough bytes around position `at` for that, all of them in the block.
    [[nodiscard]] FURL_INLINE bool inside(u32 at) const noexcept { return at > kFirst + 2 && at + 28 <= n_; }

    FURL_NOINLINE void rate_hints(const u32 stop) noexcept {
        std::fill(offered_ + ready_ / 2, offered_ + stop / 2, u64{static_cast<u32>(kNone.back)});
        for (; hint_ != last_hint_ && hint_->at < place_ + stop; ++hint_) {
            fetch_soon(base_, hint_, last_hint_);
            const u32 at = hint_->at | 1;
            if FURL_UNLIKELY (!inside(at)) continue;
            const u8* const p = base_ + at - 4;
            u64& best = offered_[(at - place_) / 2];
            best = larger(best, rate(p, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p)),
                                     -static_cast<i32>(hint_->distance)));
        }
    }

    [[nodiscard]] static FURL_INLINE u64 hash_of(const u8* p) noexcept { return load<u64>(p) * kFactor; }
    template <u32 K>
    [[nodiscard]] static FURL_INLINE Entry<K>& latest(u8* tables, const u8* p, u64 hash) noexcept {
        constexpr u32 kBytes = Rules::kBytes[K], kBits = Rules::kTableBits[K];
        if constexpr (kBytes > 8) {
            const u64 v = load<u64>(p);
            hash = ((v ^ load<u64>(p + kBytes - 8) * 0xD6E8FEB86659FD93ull) ^ v >> 29) * kFactor;
        }
        // the upper bits of the product depend on all bytes, those farther down only on the first few
        const u64 place = hash >> (8 * std::min(kBytes, 8u) - kBits) & ((u64{1} << kBits) - 1);
        return reinterpret_cast<Entry<K>*>(tables + kOffset[K])[place];
    }
    // Looks up the bytes at position i in all tables, and remembers it there.
    static FURL_INLINE void look(u8* tables, const u8* p, u64 hash, u32 i, Node& node) noexcept {
        const auto one = [&]<u32 K>() FURL_INLINE_LAMBDA {
            Entry<K>& entry = latest<K>(tables, p, hash);
            constexpr u32 kAbove = sizeof(entry) == sizeof(u16) ? 0xffff0000 : 0;
            node.back[kFresh + K] = static_cast<i32>((entry - i) | kAbove);
            entry = static_cast<Entry<K>>(i);
        };
        [&]<u32... K>(std::integer_sequence<u32, K...>) FURL_INLINE_LAMBDA {
            (one.template operator()<K>(), ...);
        }(std::make_integer_sequence<u32, kTables>{});
    }
    // Remembers position i as one with these eight bytes. Returns the entry as it was.
    static FURL_INLINE u32 remember(u8* tables, u64 hash, u32 i) noexcept {
        u32& same = reinterpret_cast<u32*>(tables + kOffset[kTables])[hash >> (64 - kBits8)];
        const u32 before = same;
        same = before << 16 | (i & 0xffff);
        return before;
    }

    // Finds candidates for the nodes from ready_ to `stop`.
    FURL_NOINLINE void find(const u32 stop) noexcept {
        const u8* const base = base_;
        u8* const tables = tables_;
        i32 longest = longest_;
        Node* node = node_ + ready_;
        Step* step = step_ + ready_ / 2;
        const u64* offered = offered_ + ready_ / 2;
        for (u32 i = place_ + ready_; i != place_ + stop; i += 2, node += 2, ++step, ++offered) {
            const u32 at = i + 1;
            if FURL_UNLIKELY (!inside(at)) {
                // Near the end the last candidate has to do: what lies behind the block may be anything, and
                // no decision must depend on it.
                for (u32 k = 0; k < 2; ++k) {
                    const u8* const p = base + i + k;
                    if (i + k > 0 && i + k + kLook <= n_)
                        look(tables, p, hash_of(p), i + k, node[k]);
                    else
                        std::fill_n(node[k].back + kFresh, kTables, -1);
                }
                *step = {longest, 0, 4};
                continue;
            }
            const u64 first = hash_of(base + i), second = hash_of(base + at);
            look(tables, base + i, first, i, node[0]);
            look(tables, base + at, second, at, node[1]);
            static_cast<void>(remember(tables, first, i));
            const u32 places = remember(tables, second, at);
            const u8* const p = base + at - 4;
            const __m256i here = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
            const auto place = [&](u32 low)
                                   FURL_INLINE_LAMBDA { return static_cast<i32>((low - at) | 0xffff0000); };
            const u64 best =
                larger(larger(rate(p, here, longest), *offered),
                       larger(rate(p, here, place(places & 0xffff)), rate(p, here, place(places >> 16))));
            longest = static_cast<i32>(best);
            const u32 rating = static_cast<u32>(best >> 32);
            *step = {longest, at + 27 - _lzcnt_u32(rating | 15), _lzcnt_u32(~(rating << 28))};
        }
        longest_ = longest;
    }

    // Offers every match to the steps before the one it was found at, from the last one to step `first`.
    FURL_NOINLINE void follow_back(const u32 first, const u32 stop) noexcept {
        i32 back = 0;  // the match that comes from behind, if any
        u32 end = 0;
        for (u32 k = stop; k-- > first;) {
            Step& step = step_[k];
            if (step.back != back) {
                if (end > step.end) {
                    const u32 at = place_ + 2 * k + 1;
                    if FURL_UNLIKELY (before_ + at < static_cast<u32>(-back) + 4) {  // the stream begins here
                        back = 0;
                        end = 0;
                        continue;
                    }
                    const u8* const p = base_ + at - 4;
                    step.back = back;
                    step.before = _lzcnt_u32(load<u32>(p) ^ load<u32>(p + back)) / 8;
                } else {
                    if (k < ready_ / 2) return;  // the same as last time from here on
                    back = step.back;
                }
            }
            step.end = end = std::max(end, step.end);
            if (step.before < 2) {  // it does not agree with the step before
                back = 0;
                end = 0;
            }
        }
    }

    // Remembers positions without looking. Matches of two or three bytes are of no use at such a distance.
    void skip(u32 i, const u32 stop) noexcept {
        const u32 stride = Rules::kPerByte == 0 ? 1 : stop - i > 512 ? 8 : 2;
        for (; i < stop && i + kLook <= n_; i += stride) {
            const u8* const p = base_ + i;
            const u64 hash = hash_of(p);
            [&]<u32... K>(std::integer_sequence<u32, K...>) FURL_INLINE_LAMBDA {
                ((Rules::kBytes[K] < 4
                      ? static_cast<void>(0)
                      : static_cast<void>(latest<K>(tables_, p, hash) = static_cast<Entry<K>>(i))),
                 ...);
            }(std::make_integer_sequence<u32, kTables>{});
            static_cast<void>(remember(tables_, hash, i));
        }
    }

    const u8* const base_;
    const u32 n_, before_;  // size of the block and of the stream before it
    const FarMatch* hint_;
    const FarMatch* const last_hint_;
    Node* const node_;
    Step* const step_;
    u64* const offered_;
    u8* tables_;
    u32 place_ = 0, ready_ = 0,
        settled_ = 0;   // position of the first node; nodes prepared; those that will not change
    i32 longest_ = -1;  // the longest match at the end of what is prepared
};

// ---- working memory of the search, by position from its start
// --------------------------------------------------

template <class Rules>
struct Stage {
    static constexpr u32 kNodes = kStretch + kHop + Finder<Rules>::kAhead + 2;
    struct Turn {  // on the way chosen: a match that ends here (none at the start), and the literals after it
        u16 at, literals;
    };
    struct End {  // of a match that is longer than a full hop
        u32 cost;
        u16 from, way;
    };

    Node<Rules> node[kNodes];
    u16 from[kNodes];  // the position before on the cheapest way
    u8 context[kNodes];
    Turn trail[kNodes];
    End end[kNodes + kLongEnough];  // the cheapest one, for the positions where there are any
    typename Finder<Rules>::Room room;
    Prices<Rules> prices;  // kept from one pass to the next
};

// ---- the search
// ------------------------------------------------------------------------------------------------

template <class Rules>
class OptimalParser {
    using Stage = furl::lz::Stage<Rules>;
    using Tables = furl::lz::Tables<Rules>;
    static constexpr const Tables& kTables = furl::lz::kTables<Rules>;
    static constexpr u32 kWays = Ways<Rules>::kCount, kLiteral = Ways<Rules>::kLiteral,
                         kFreshCount = Ways<Rules>::kFreshCount;

  public:
    // In a later pass over the same block the search starts with the prices the one before ended with.
    OptimalParser(const u8* base, u32 n, u32 before, std::span<const FarMatch> hints, u32 pass, Workspace& ws)
        : base_(base),
          n_(n),
          out_(ws.sequences),
          literal_(ws.literal_prices.data()),
          stage_(stage_in(ws)),
          finder_(base, n, before, hints, stage_->node, stage_->room, ws) {
        if (pass == 0) std::construct_at(&stage_->prices);
    }

    [[nodiscard]] u32 run(SequenceSink& sink) {
        out_.clear();
        // the first byte is a literal, so that every position has a predecessor
        u32 at = std::min(n_, 1u);
        gap_ = at;
        __m128i last = _mm_set1_epi32(-1);
        u32 ctx = context(false, at);
        while (at < n_) {
            const u32 start = finder_.move_to(at);
            Leap leap;
            const u32 stop = search(at - start, start, start + std::min(n_ - at, kStretch), start + n_ - at,
                                    last, ctx, leap);
            const bool final = leap.len || at + (stop - start) == n_;
            const u32 done = retrace(start, stop, final ? stop : stop - kAgain);
            last = stage_->node[done].last();
            ctx = stage_->context[done];
            at += done - start;
            if (leap.len) {
                emit(leap.len, leap.back);
                const u32 way = way_of(last, leap.back);
                last = after(last, leap.back, way);
                ctx = context(way < kFresh, 0);
                at += leap.len;
            }
            if (gap_ == 0 && open_len_ >= kHop) ctx = after_full_hop(ctx / kRuns % 2);
            if (out_.size() >= kBatch) {
                sink.take(out_);
                out_.clear();
            }
        }
        if (open_len_) flush_match();
        sink.take(out_);
        return gap_;
    }

  private:
    static constexpr usize kBatch = 2048;  // sequences coded at once
    struct Leap {                          // a long match that ends the search
        u32 len = 0;
        i32 back = 0;
    };

    [[nodiscard]] static Stage* stage_in(Workspace& ws) {
        ws.search.resize(sizeof(Stage));
        return reinterpret_cast<Stage*>(ws.search.data());
    }
    // The last distances after a step that used `distance`.
    [[nodiscard]] static FURL_INLINE __m128i after(__m128i last, const i32& distance, u32 way) noexcept {
        return _mm_insert_epi32(
            _mm_shuffle_epi8(last, _mm_load_si128(reinterpret_cast<const __m128i*>(kTables.keep[way]))),
            distance, 0);
    }
    // Which of the last distances this is, or kFresh.
    [[nodiscard]] static FURL_INLINE u32 way_of(__m128i last, i32 distance) noexcept {
        return _tzcnt_u32(static_cast<u32>(_mm_movemask_ps(
                              _mm_castsi128_ps(_mm_cmpeq_epi32(last, _mm_set1_epi32(distance))))) |
                          1u << kFresh);
    }

    // Finds the cheapest ways from node `start` to those behind it; node 0 belongs to position `place`.
    // Returns the last one: it lies around `enough`, and not behind `limit`.
    FURL_NOINLINE u32 search(const u32 place, const u32 start, const u32 enough, const u32 limit,
                             const __m128i last, const u32 ctx, Leap& leap) noexcept {
        Stage& stage = *stage_;
        const Tables& tables = kTables;
        const u8* const base = base_ + place;
        const u8* const literals = literal_;
        stage.node[start].set_last(last);
        stage.context[start] = static_cast<u8>(ctx);
        // Lane k belongs to position i + 1 + k: what it costs to get there, and the last stop on the way.
        __m256i cost = _mm256_set1_epi16(static_cast<i16>(kUnknown)), from = _mm256_setzero_si256();
        u32 total = 0;  // makes costs comparable that belong to searches from different positions
        u64 ends = 0;   // which of the next 64 positions are ends of long matches
        for (u32 i = start;;) {
            if FURL_UNLIKELY (static_cast<u16>(ends)) {
                Lanes costs, origins;
                _mm256_store_si256(reinterpret_cast<__m256i*>(costs.v), cost);
                _mm256_store_si256(reinterpret_cast<__m256i*>(origins.v), from);
                compare_ends(i, static_cast<u16>(ends), total, costs, origins);
                cost = costs.get();
                from = origins.get();
                ends &= ~u64{0xffff};
            }
            if FURL_UNLIKELY (i >= finder_.settled()) finder_.prepare(i);
            finder_.complete(i);
            const u8* const p = base + i;
            const Node<Rules>& node = stage.node[i];
            const u32 c = stage.context[i];
            const Prices<Rules>& prices = stage.prices;
            const auto& head = prices.head[c];
            const __m256i here = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
            const auto equal = [&](u32 way) FURL_INLINE_LAMBDA {  // up to 32 bytes
                return _tzcnt_u32(
                    static_cast<u32>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(
                        here, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + node.back[way]))))) +
                    1);
            };
            const auto offer = [&](u32 way, u32 len, __m256i price) FURL_INLINE_LAMBDA {
                return _mm256_adds_epu16(price, tables.reach[way][len].get());
            };
            const auto spread = [](const u32& twice) FURL_INLINE_LAMBDA {
                return _mm256_castps_si256(_mm256_broadcast_ss(reinterpret_cast<const float*>(&twice)));
            };

            // new distances
            u32 longest = 0;  // not less than the longest one if that is longer than a full hop
            __m256i best = _mm256_set1_epi16(static_cast<i16>(kNever));
            for (u32 way = kFresh; way < kFresh + kFreshCount; ++way) {
                const u32 len = equal(way);
                longest |= len;
                best = _mm256_min_epu16(
                    best, offer(way, len, prices.fresh[_lzcnt_u32(~static_cast<u32>(node.back[way]))].get()));
            }
            best = _mm256_adds_epu16(best, spread(head.fresh));

            // the last distance
            const u32 len = equal(kRepeat);
            longest |= len;
            best = _mm256_min_epu16(best, offer(kRepeat, len, prices.last[c].get()));
            if FURL_UNLIKELY (longest > kHop)
                if (long_matches(i, p, limit - i, total, ends, leap)) return i;

            // the ones before that: most of the time a look at two bytes shows that they are of no use
            const u16 two = load<u16>(p);
            const auto differs = [&](u32 way) FURL_INLINE_LAMBDA -> u32 {
                return load<u16>(p + node.back[way]) != two;
            };
            if (!(differs(1) & differs(2) & differs(3)))
                for (u32 way = 1; way < kFresh; ++way)
                    best = _mm256_min_epu16(
                        best, offer(way, equal(way),
                                    _mm256_adds_epu16(prices.older.get(), spread(head.older[way - 1]))));
            if FURL_UNLIKELY (i + kHop > limit)
                best = _mm256_adds_epu16(best, tables.reach[0][limit - i].get());

            // a literal: no match covers a single byte, so the first lane is kNever up to now
            best = _mm256_sub_epi16(best, _mm256_zextsi128_si256(_mm_cvtsi32_si128(static_cast<i32>(
                                              head.literal - prices.scaled(literals[load<u16>(p - 1)])))));

            const __m256i known = _mm256_min_epu16(cost, best);
            from = _mm256_blendv_epi8(_mm256_set1_epi16(static_cast<i16>(i)), from,
                                      _mm256_cmpeq_epi16(known, cost));

            // The next position to look at is the one that is cheapest to reach: those before it are not
            // worth it.
            const u32 low =
                static_cast<u32>(_mm_cvtsi128_si32(_mm_minpos_epu16(_mm256_castsi256_si128(known))));
            const u32 high =
                static_cast<u32>(_mm_cvtsi128_si32(_mm_minpos_epu16(_mm256_extracti128_si256(known, 1)))) +
                (8u << 16);
            const u32 first = static_cast<u16>(high) < static_cast<u16>(low) ? high : low;
            // Its cost becomes kBase.
            total += (first & 0xffff & ~(kWays - 1)) - (kBase << kScale);
            const auto pass = [](__m256i v, __m256i first_cost) FURL_INLINE_LAMBDA {
                return _mm256_add_epi16(
                    _mm256_sub_epi16(
                        v, _mm256_and_si256(first_cost, _mm256_set1_epi16(static_cast<i16>(0u - kWays)))),
                    _mm256_set1_epi16(static_cast<i16>(kBase << kScale)));
            };

            // Most of the time that is a literal, whose cost is in the first lane. The branch lets the
            // processor go on before it knows the costs.
            if (first % kWays == kLiteral) {
                const auto next_lanes = [](__m256i v, __m256i end) FURL_INLINE_LAMBDA {
                    return _mm256_alignr_epi8(_mm256_permute2x128_si256(v, end, 0x21), v, 2);
                };
                cost = pass(next_lanes(known, _mm256_set1_epi16(static_cast<i16>(kUnknown))),
                            _mm256_broadcastw_epi16(_mm256_castsi256_si128(known)));
                from = next_lanes(from, from);
                stage.node[i + 1].set_last(node.last());
                stage.context[i + 1] = tables.next[kLiteral][c];
                stage.from[i + 1] = static_cast<u16>(i);
                ends >>= 1;
                if FURL_UNLIKELY (++i >= enough) return i;
                continue;
            }

            const u32 skip = first >> 16, way = first % kWays;
            alignas(32) std::array<u16, kHop> origins;
            _mm256_store_si256(reinterpret_cast<__m256i*>(origins.data()), from);
            const u32 origin = origins[skip];

            // move the lanes down so that they start behind it
            const auto& slide = tables.slide[skip];
            const auto moved = [&](__m256i v) FURL_INLINE_LAMBDA {
                return _mm256_or_si256(
                    _mm256_shuffle_epi8(v, slide.same.get()),
                    _mm256_shuffle_epi8(_mm256_permute2x128_si256(v, v, 0x81), slide.upper.get()));
            };
            cost = pass(_mm256_or_si256(moved(known), slide.fill.get()),
                        _mm256_set1_epi16(static_cast<i16>(first)));
            from = moved(from);
            ends >>= skip + 1;
            i += skip + 1;

            // the state there
            const auto& before = stage.node[origin];
            stage.node[i].set_last(after(before.last(), before.back[way], way));
            stage.from[i] = static_cast<u16>(origin);
            stage.context[i] = tables.next[(i - origin == kHop ? kHop : 0) + way][stage.context[origin]];
            if FURL_UNLIKELY (i >= enough) return i;
        }
    }
    // Of several matches that go on after a full hop, the lanes keep the cheapest one rather than the
    // longest. So each of them is offered to the position where it ends as well. If one is so long that it
    // should be taken at once, the result is true. `rest` is the number of bytes from p to the end of the
    // block.
    FURL_NOINLINE bool long_matches(u32 i, const u8* p, u32 rest, u32 total, u64& ends,
                                    Leap& leap) const noexcept {
        const Node<Rules>& node = stage_->node[i];
        const Prices<Rules>& prices = stage_->prices;
        const u32 c = stage_->context[i];
        const auto& head = prices.head[c];
        Leap best;
        for (u32 way = 0; way < kFresh + kFreshCount; ++way) {
            const i32 back = node.back[way];
            if (load<u16>(p + back) != load<u16>(p)) continue;
            const u32 len = common_length(p + back, p, p + rest);
            if (len > best.len + 2) best = {len, back};
            if (len <= kHop || len >= kLongEnough) continue;
            const u32 hop = way == kRepeat ? prices.last[c].v[kHop - 1]
                            : way < kFresh ? prices.older.v[kHop - 1] + (head.older[way - 1] & 0xffff)
                                           : prices.fresh[_lzcnt_u32(~static_cast<u32>(back))].v[kHop - 1] +
                                                 (head.fresh & 0xffff);
            const u32 kind = way == kRepeat && c >= 2 * kRuns ? 2 + c / kRuns % 2 : way < kFresh;
            const u32 cost = total + hop + static_cast<u32>(i32{prices.extra[kind][len]});
            const u64 bit = u64{1} << (len - 1);
            typename Stage::End& end = stage_->end[i + len];
            if (!(ends & bit) || cost < end.cost) end = {cost, static_cast<u16>(i), static_cast<u16>(way)};
            ends |= bit;
        }
        if (best.len < kLongEnough) return false;
        leap = best;
        return true;
    }
    // Compares the long matches that end at one of the next sixteen positions with what is known there. There
    // is a bit for each of them.
    FURL_NOINLINE void compare_ends(u32 i, u32 ends, u32 total, Lanes& cost, Lanes& from) const noexcept {
        for (; ends; ends &= ends - 1) {
            const u32 k = static_cast<u32>(std::countr_zero(ends));
            const typename Stage::End& end = stage_->end[i + 1 + k];
            const i32 here = std::clamp(static_cast<i32>(end.cost - total), i32{kWays}, i32{kUnknown});
            const u32 with_way = static_cast<u32>(here) + end.way;
            if (with_way >= cost.v[k]) continue;
            cost.v[k] = static_cast<u16>(with_way);
            from.v[k] = end.from;
        }
    }

    // ---- decisions

    // Follows the ways back from `stop` to `start` and lists the sequences that end no later than `sure`.
    // Returns the node where the last one of them ends, or a literal after it.
    u32 retrace(u32 start, u32 stop, u32 sure) {
        const Stage& s = *stage_;
        typename Stage::Turn* const trail = stage_->trail;
        u32 count = 0;
        for (u32 i = stop;;) {
            // the context counts literals in a row, up to a limit
            u32 literals = 0, run = 0;
            do {
                run = s.context[i - literals] % kRuns;
                literals = std::min(literals + run, i - start);
            } while (run == kRuns - 1 && literals < i - start);
            i -= literals;
            trail[count++] = {static_cast<u16>(i), static_cast<u16>(literals)};
            if (i == start) break;
            i = s.from[i];
        }
        for (;;) {
            const typename Stage::Turn t = trail[--count];
            if (t.at != start) emit(static_cast<u32>(t.at - s.from[t.at]), s.node[t.at].back[0]);
            const u32 literals = std::min(u32{t.literals}, sure - t.at);
            gap_ += literals;
            if (count == 0 || trail[count - 1].at > sure) return t.at + literals;
        }
    }
    // Takes a match that follows gap_ literals. It stays open, as hops with the same distance make one match.
    FURL_INLINE void emit(u32 len, i32 back) {
        if FURL_UNLIKELY (gap_ == 0 && back == open_back_) {
            open_len_ += len;
            return;
        }
        if FURL_LIKELY (open_len_) flush_match();
        run_ = gap_;
        gap_ = 0;
        open_len_ = len;
        open_back_ = back;
    }
    FURL_INLINE void flush_match() {
        const u32 way = way_of(emitted_, open_back_), distance = static_cast<u32>(-open_back_);
        stage_->prices.count(after_repeat_, run_, way, open_len_, distance);
        after_repeat_ = way < kFresh;
        out_.push_back({run_, open_len_, distance});
        emitted_ = after(emitted_, open_back_, way);
    }

    const u8* const base_;
    const u32 n_;
    std::vector<Sequence>& out_;
    const u8* const literal_;
    Stage* const stage_;
    Finder<Rules> finder_;
    // what was decided so far: literals, a match that may still grow, literals after it
    u32 run_ = 0, open_len_ = 0, gap_ = 0;
    i32 open_back_ = 0;
    bool after_repeat_ = false;
    __m128i emitted_ = _mm_set1_epi32(-1);  // the last distances before the open match
};

}  // namespace

u32 parse_optimal(const u8* base, u32 n, usize before, std::span<const FarMatch> hints, Effort effort,
                  u32 pass, SequenceSink& sink, Workspace& ws) {
    if (pass == 0) estimate_literal_prices(base, n, ws);
    const u32 reach = static_cast<u32>(std::min<usize>(before, kMaxDistance));
    if (effort == Effort::thorough) return OptimalParser<Thorough>(base, n, reach, hints, pass, ws).run(sink);
    return OptimalParser<Quick>(base, n, reach, hints, pass, ws).run(sink);
}

}  // namespace furl::lz
