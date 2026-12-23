// Splits a block into literals and matches: the fast way, and what all parsers share.
#include "codec/lz/parse.hpp"
#include "codec/quick/search.hpp"

namespace furl::lz {
namespace {

struct Match {
    i32 gain = 0;
    u32 len = 0;
    u32 distance = 0;
};

// ---- the fast parser
// -------------------------------------------------------------------------------------------
//
// One look at the latest place with the same four and with the same eight bytes, one at the last two
// distances. A match has to save more than its successor by one position does. Literals count with their
// average price.

class FastParser {
  public:
    FastParser(const u8* base, u32 n, usize before, std::span<const FarMatch> hints, Workspace& ws)
        : base_(base),
          end_(base + n),
          n_(n),
          before_(static_cast<u32>(std::min<usize>(before, kMaxDistance))),
          hints_(hints),
          out_(ws.sequences) {
        // enough entries to remember a good part of the block, few enough to stay close to the processor
        bits_ = std::clamp(log2_floor(n) - 3 + (n >= (1u << 19) ? 0 : 1), 10u, 16u);
        ws.tables.resize(usize{2} << bits_);
        t4_ = ws.tables.data();
        t8_ = t4_ + (usize{1} << bits_);
        std::memset(t4_, 0, 2 * sizeof(u32) << bits_);
        literal_ = average_price();
    }

    [[nodiscard]] u32 run(SequenceSink& sink) {
        out_.clear();
        u32 i = 0, done = 0;
        const u32 last = n_ > 16 ? n_ - 16 : 0;
        while (i < last) {
            Match m = best_at(i);
            if (m.gain <= 0) {
                i += 1 + ((i - done) >> 7);  // nothing for a while: look less often
                continue;
            }
            while (i + 1 < last && m.len < 64) {
                const Match next = best_at(i + 1);
                if (next.gain <= m.gain) break;
                m = next;
                ++i;
            }
            out_.push_back({i - done, m.len, m.distance});
            if (m.distance != rep_[0]) rep_ = {m.distance, rep_[0]};
            const u32 stop = i + m.len;
            // the beginning is in the tables already; add some of the rest
            if (stop < last) {
                for (u32 k = i + 2; k < stop; k += 3) insert(k);
                insert(stop - 1);
            }
            i = done = stop;
        }
        sink.take(out_);
        return n_ - done;
    }

  private:
    // What a literal costs on average, from the block's byte statistics; the models do better than that.
    [[nodiscard]] i32 average_price() const noexcept {
        std::array<u32, 256> count{};
        const u32 stride = n_ > (1u << 17) ? 3 : 1;
        u32 total = 0;
        for (u32 i = 0; i < n_; i += stride, ++total) ++count[base_[i]];
        u64 sum = 0;
        const u32 all = log2_16(total);
        for (u32 c : count) sum += u64{c} * (all - log2_16(c + (c == 0)));
        return static_cast<i32>(std::max<u64>(sum * 7 / 8 / std::max(total, 1u), kBit));
    }
    [[nodiscard]] FURL_INLINE u32 place4(u64 v) const noexcept {
        return (static_cast<u32>(v) * 0x9E3779B1u) >> (32 - bits_);
    }
    [[nodiscard]] FURL_INLINE u32 place8(u64 v) const noexcept {
        return static_cast<u32>(v * 0x9E3779B97F4A7C15ull >> (64 - bits_));
    }
    FURL_INLINE void insert(u32 i) noexcept {
        const u64 v = load<u64>(base_ + i);
        t4_[place4(v)] = i + 1;
        t8_[place8(v)] = i + 1;
    }
    [[nodiscard]] FURL_INLINE i32 gain(u32 len, u32 price) const noexcept {
        return static_cast<i32>(len) * literal_ - static_cast<i32>(price);
    }

    FURL_INLINE Match best_at(u32 i) noexcept {
        const u8* const p = base_ + i;
        const u64 v = load<u64>(p);
        Match best;
        for (u32 r = 0; r < 2; ++r) {
            const u32 d = rep_[r];
            if FURL_UNLIKELY (d > i + before_) continue;
            if (const u64 x = load<u64>(p - d) ^ v; (x & 0xffffff) == 0) {
                const u32 len =
                    x ? static_cast<u32>(std::countr_zero(x)) >> 3 : common_length(p - d, p, end_);
                if (const i32 g = gain(len, 5 * kBit + r * kBit); g > best.gain) best = {g, len, d};
            }
        }
        u32& e8 = t8_[place8(v)];
        u32& e4 = t4_[place4(v)];
        const u32 c8 = std::exchange(e8, i + 1), c4 = std::exchange(e4, i + 1);
        const auto consider = [&](u32 c) FURL_INLINE_LAMBDA {
            const u32 d = i + 1 - c;
            const u64 x = load<u64>(p - d) ^ v;
            if ((x & 0xffffffff) != 0) return;
            const u32 len = x ? static_cast<u32>(std::countr_zero(x)) >> 3 : common_length(p - d, p, end_);
            if (const i32 g = gain(len, 7 * kBit + log2_floor(d) * kBit); g > best.gain) best = {g, len, d};
        };
        if (c8 && c8 <= i) consider(c8);
        if (c4 && c4 <= i && c4 != c8) consider(c4);
        while (next_hint_ < hints_.size() && hints_[next_hint_].at < i) ++next_hint_;
        if FURL_UNLIKELY (next_hint_ < hints_.size() && hints_[next_hint_].at - i < 16) {
            const u32 d = hints_[next_hint_].distance;
            if (d <= before_ + i) {
                const u32 len = common_length(p - d, p, end_);
                if (const i32 g = gain(len, 7 * kBit + log2_floor(d) * kBit); g > best.gain)
                    best = {g, len, d};
            }
        }
        return best;
    }

    const u8* const base_;
    const u8* const end_;
    const u32 n_, before_;
    const std::span<const FarMatch> hints_;
    usize next_hint_ = 0;
    std::vector<Sequence>& out_;
    u32 *t4_, *t8_;
    u32 bits_;
    i32 literal_;
    std::array<u32, 2> rep_{1, 1};
};

// The search of the quick codec, segment by segment.
[[nodiscard]] u32 parse_quickly(const u8* base, u32 n, SequenceSink& sink, Workspace& ws) {
    // Twice as many entries as the quick codec has: that saves 1 % and still fits the L2 cache.
    using Finder = quick::Finder<16>;
    ws.tables.resize(Finder::kEntries);
    // a match covers at least two bytes
    ws.search.resize((quick::kSegment / 2 + 1) * sizeof(Sequence));
    struct Found {
        Sequence* const first;
        Sequence* next = first;
        u32 waiting = 0;  // literals from the segment before
        FURL_INLINE void add(const u8*, u32 literals, u32 length, u32 distance, u32) noexcept {
            *next++ = {literals + waiting, length, distance};
            waiting = 0;
        }
        void add_literals(const u8*, usize count) noexcept { waiting += static_cast<u32>(count); }
    } found{reinterpret_cast<Sequence*>(ws.search.data())};
    Finder finder(base, ws.tables.data());
    for (usize begin = 0; begin < n; begin += quick::kSegment) {
        quick::search(finder, begin, std::min<usize>(n, begin + quick::kSegment), found);
        sink.take({found.first, found.next});
        found.next = found.first;
    }
    return found.waiting;
}
}  // namespace

void estimate_literal_prices(const u8* p, u32 n, Workspace& ws) {
    ws.pairs.resize(65536);
    u32* const count = ws.pairs.data();
    std::memset(count, 0, 65536 * sizeof(u32));
    for (u32 i = 1; i < n; i += 3) ++count[load<u16>(p + i - 1)];  // a sample will do
    // columns of the table are what follows a byte: sum them up
    std::array<u32, 256> sums{};
    for (u32 b = 0; b < 256; ++b)
        for (u32 a = 0; a < 256; ++a) sums[a] += count[b << 8 | a];
    u8* const price = ws.literal_prices.data();
    std::array<u32, 256> totals;
    for (u32 a = 0; a < 256; ++a) totals[a] = log2_16(sums[a] * 32 + 256);
    for (u32 b = 0; b < 256; ++b)
        for (u32 a = 0; a < 256; ++a)
            price[b << 8 | a] = static_cast<u8>(std::min(
                (totals[a] - log2_16(count[b << 8 | a] * 32 + 1)) * 5 / 8 + 5 * kBit / 2, 12 * kBit));
}

u32 parse(const u8* base, u32 n, usize before, std::span<const FarMatch> hints, Effort effort,
          SequenceSink& sink, Workspace& ws) {
    if (effort == Effort::quick && n <= quick::kMaxBlock) return parse_quickly(base, n, sink, ws);
    if (effort <= Effort::fast) return FastParser(base, n, before, hints, ws).run(sink);
    return parse_optimal(base, n, before, hints, effort, sink, ws);
}

}  // namespace furl::lz
