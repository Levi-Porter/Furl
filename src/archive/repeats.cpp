#include "archive/repeats.hpp"

#include <algorithm>
#include <bit>

#include "archive/classify.hpp"
#include "core/trace.hpp"

namespace furl::archive {
namespace {

inline constexpr usize kWindow = 48;  // bytes behind a sampled position that are hashed

FURL_INLINE u64 mix(u64 a, u64 b) noexcept {
    unsigned long long hi;
    const u64 lo = _mulx_u64(a ^ 0x9E3779B97F4A7C15ull, b ^ 0xD6E8FEB86659FD93ull, &hi);
    return lo ^ hi;
}
FURL_INLINE u64 hash_window(const u8* p) noexcept {
    return mix(mix(load<u64>(p), load<u64>(p + 8)) + load<u64>(p + 16),
               mix(load<u64>(p + 24), load<u64>(p + 32)) + load<u64>(p + 40));
}

// Bit k is set when position p + k is sampled: one in 64 is, chosen by the eight bytes there. Reads up to p
// + 39.
FURL_INLINE u32 chosen(const u8* p) noexcept {
    // every byte is replaced by a random one ...
    const __m256i low =
        _mm256_setr_epi8(37, -114, 91, 6, -63, 122, -29, -88, 55, -5, 104, -47, 19, 73, -98, -76,  //
                         37, -114, 91, 6, -63, 122, -29, -88, 55, -5, 104, -47, 19, 73, -98, -76);
    const __m256i high =
        _mm256_setr_epi8(-19, 83, 44, -71, 109, -126, 14, 61, -52, 97, -105, 28, -34, 118, -83, 3,  //
                         -19, 83, 44, -71, 109, -126, 14, 61, -52, 97, -105, 28, -34, 118, -83, 3);
    const __m256i nibble = _mm256_set1_epi8(15);
    const auto mapped = [&](const u8* q) FURL_INLINE_LAMBDA {
        const __m256i v = load<__m256i>(q);
        return _mm256_xor_si256(_mm256_shuffle_epi8(low, _mm256_and_si256(v, nibble)),
                                _mm256_shuffle_epi8(high, _mm256_and_si256(_mm256_srli_epi16(v, 4), nibble)));
    };
    // ... and they are added up, each doubled as often as it lies before the last
    __m256i h = mapped(p);
    for (int k = 1; k < 8; ++k) h = _mm256_add_epi8(_mm256_add_epi8(h, h), mapped(p + k));
    // 4 of 256 values
    return static_cast<u32>(_mm256_movemask_epi8(_mm256_cmpgt_epi8(_mm256_set1_epi8(-124), h)));
}

// Equal bytes from a and b onwards, at most `most`.
usize common_forward(const u8* a, const u8* b, usize most) noexcept {
    usize n = 0;
    for (; n + 32 <= most; n += 32) {
        const u32 ne = ~static_cast<u32>(
            _mm256_movemask_epi8(_mm256_cmpeq_epi8(load<__m256i>(a + n), load<__m256i>(b + n))));
        if (ne) return n + static_cast<usize>(std::countr_zero(ne));
    }
    while (n < most && a[n] == b[n]) ++n;
    return n;
}
usize common_backward(const u8* a, const u8* b, usize most) noexcept {
    usize n = 0;
    while (n < most && a[-1 - static_cast<std::ptrdiff_t>(n)] == b[-1 - static_cast<std::ptrdiff_t>(n)]) ++n;
    return n;
}

}  // namespace

void RepeatFinder::sample(usize index, std::span<const Window> windows, bool sparse) {
    FURL_SPAN("dedup sample");
    thread_local std::vector<Sample> found;
    found.clear();
    for (const Window& w : windows) {
        if (w.size <= kWindow) continue;
        const usize end = w.size - kWindow;
        const auto take = [&](usize i) FURL_INLINE_LAMBDA {
            if (load<u64>(w.bytes + i) == load<u64>(w.bytes + i + 1))
                return;  // inside a run of one byte everything looks alike
            const u32 hash = static_cast<u32>(hash_window(w.bytes + i));
            if (!sparse || hash % 4 == 0) found.push_back({hash, static_cast<u32>(w.at + i)});
        };
        for (usize i = 0; i < end; i += 32) {
            u32 m = chosen(w.bytes + i);
            if FURL_UNLIKELY (end - i < 32) m &= (1u << (end - i)) - 1;
            for (; m; m &= m - 1) take(i + static_cast<usize>(std::countr_zero(m)));
        }
    }
    Stretch& s = stretches_[index];
    for (const Sample& x : found) ++s.bounds[(x.hash >> (32 - kPartitionBits)) + 1];
    for (usize p = 0; p < kPartitions; ++p) s.bounds[p + 1] += s.bounds[p];
    std::array<u32, kPartitions> next;
    std::copy_n(s.bounds.begin(), kPartitions, next.begin());
    s.samples.resize(found.size());
    for (const Sample& x : found) s.samples[next[x.hash >> (32 - kPartitionBits)]++] = x;
}

// Repeats must have this length to be worth a copy. Block sorting sees what is up to a few megabytes away and
// LZ all of its lane, and both make more of a repeat than a copy does, which also tears apart what surrounds
// it. Data that is packed already will hardly shrink otherwise and may go out as it is.
[[nodiscard]] u64 shortest_copy(const Survey::Cell& cell, u64 distance,
                                const RepeatFinder::OfText& text) noexcept {
    constexpr u64 kLong = u64{64} << 10;
    if (is_text(cell.look) && distance > text.reach) return text.shortest;
    return cell.dense ? kShortestCopy : kLong;
}

RepeatFinder::Repeats RepeatFinder::find(ByteSpan raw, const Survey& survey, const OfText& text, Pool& pool) {
    Repeats result;
    std::vector<Copy>& out = result.copies;
    if (raw.size() < 2 * kShortestCopy) return result;
    const u8* const data = raw.data();

    // for every sample the first place with the same hash
    struct Pair {
        u32 at, first;
    };
    std::vector<std::vector<Pair>> pairs(kPartitions);  // each in order of `at`
    pool.each(kPartitions, Priority::urgent, [&](usize p) {
        FURL_SPAN("dedup match");
        usize total = 0;
        for (const Stretch& s : stretches_) total += s.bounds[p + 1] - s.bounds[p];
        if (total == 0) return;
        const u32 bits = log2_floor(static_cast<u32>(total)) + 2;
        thread_local std::vector<Sample> table;
        table.assign(usize{1} << bits, Sample{0, ~0u});
        const u32 mask = (1u << bits) - 1;
        for (const Stretch& s : stretches_)
            for (u32 i = s.bounds[p]; i < s.bounds[p + 1]; ++i) {
                const Sample x = s.samples[i];
                u32 at = (x.hash * 0x9E3779B1u) >> (32 - bits);
                while (table[at].at != ~0u && table[at].hash != x.hash) at = (at + 1) & mask;
                if (table[at].at == ~0u) {
                    table[at] = x;
                } else {
                    pairs[p].push_back({x.at, table[at].at});
                }
            }
    });

    // grow every hit as far as it goes, one stretch at a time; a copy may run on beyond its stretch
    std::vector<std::vector<Copy>> found(stretches_.size()), left(stretches_.size());
    pool.each(stretches_.size(), Priority::urgent, [&](usize k) {
        FURL_SPAN("dedup verify");
        const u64 begin = k * kStretch, end = std::min<u64>(raw.size(), begin + kStretch);
        thread_local std::vector<Pair> all;
        all.clear();
        for (const auto& p : pairs) {
            const auto a = std::ranges::lower_bound(p, begin, {}, &Pair::at),
                       b = std::ranges::lower_bound(p, end, {}, &Pair::at);
            all.insert(all.end(), a, b);
        }
        std::ranges::sort(all, {}, &Pair::at);
        u64 done = begin, hopeless = 0;
        const auto cells = survey.cells();
        auto cell = std::ranges::upper_bound(cells, begin, {}, &Survey::Cell::offset);
        for (const Pair& p : all) {
            if (p.at < done || p.at < hopeless) continue;
            const usize back = common_backward(data + p.first, data + p.at,
                                               static_cast<usize>(std::min<u64>(p.at - done, p.first)));
            const u64 to = p.at - back, from = p.first - back;
            const usize n = common_forward(data + from, data + to,
                                           static_cast<usize>(std::min<u64>(raw.size() - to, to - from)));
            while (cell != cells.end() && cell->offset <= p.at) ++cell;
            if (n <
                (cell == cells.begin() ? kShortestCopy : shortest_copy(*std::prev(cell), to - from, text))) {
                hopeless = p.at + std::max<u64>(
                                      16, n / 4);  // the next samples most likely belong to the same repeat
                if (n < kShortestCopy) continue;
                const u64 before = left[k].empty() ? begin : left[k].back().to + left[k].back().size;
                if (to + n > before)
                    left[k].push_back({std::max(to, before), from, to + n - std::max(to, before)});
                continue;
            }
            found[k].push_back({to, from, n});
            done = to + n;
        }
    });

    // join what belongs together across stretches and clip what overlaps
    for (const auto& f : found)
        for (Copy c : f) {
            if (!out.empty()) {
                Copy& last = out.back();
                const u64 end = last.to + last.size;
                if (c.to < end) {
                    const u64 cut = std::min(end - c.to, c.size);
                    c.to += cut;
                    c.from += cut;
                    c.size -= cut;
                }
                if (c.size == 0) continue;
                if (c.to == end && last.from + last.size == c.from && c.from + c.size <= last.to) {
                    last.size += c.size;
                    continue;
                }
                if (c.size < kShortestCopy / 4) continue;
            }
            out.push_back(c);
        }
    for (const auto& l : left) result.left.insert(result.left.end(), l.begin(), l.end());
    return result;
}

}  // namespace furl::archive
