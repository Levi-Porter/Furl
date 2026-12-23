#include "codec/lz/far.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <mutex>

#include "core/trace.hpp"

// Three passes over the whole stream, each of them parallel:
//   sample   every chunk picks some of its positions by content, so that repeats are sampled alike wherever
//            they are, hashes the bytes there and sorts the samples into partitions by hash
//   match    every partition walks its samples in stream order with a small hash table
//   order    every block gathers what was found for it
// Memory traffic is what limits this. Samples are few and small, and partitions are small enough for their
// tables to stay in the L2 cache.

namespace furl::lz {
namespace {

// Closer repeats are for the block's own search, which knows the last places with the same six bytes. It does
// not see that well which of them go on for long.
inline constexpr u32 kNearShort = 1u << 14, kNearLong = 1u << 11;
inline constexpr u32 kChunkBits = 17;  // chunks are small enough to spread evenly over the threads
inline constexpr u32 kMinPartitionBits = 6, kMaxPartitionBits = 12;
inline constexpr usize kSmall = usize{64} << 20;  // a stream that is searched more closely

// ---- which positions are sampled
// -------------------------------------------------------------------------------
//
// Every position gets a hash of the first eight bytes there, or six; a sample is a position whose hash is the
// smallest of some neighbours in a row. That spreads the samples evenly, and repeats always share one if they
// are long enough: with rows of two, one byte more than what is hashed will do. The hash looks at the
// difference between four bytes and those that follow (or overlap them, if six bytes have to do), which
// leaves out runs and other patterns with a short period: they are full of repeats of themselves.

inline constexpr usize kTile = 1024;  // positions handled at once, so that everything stays in the L1 cache
inline constexpr usize kMargin = 16;  // hashes needed on either side

struct Tile {
    using Numbers = std::array<u16, kMargin + kTile + 64>;
    alignas(32) Numbers hash, least, most, aside;
};

// Hashes of the 32 positions from p on.
template <usize Step>
FURL_INLINE void hash_positions(const u8* p, u16* to) noexcept {
    const auto at = [&](usize i) FURL_INLINE_LAMBDA {
        return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
    };
    const __m256i factor = _mm256_set1_epi32(static_cast<i32>(0x9E3779B1u));
    // lane k of mixed(j) belongs to position 4k + j; its upper half counts, minus one so that 0 becomes the
    // largest
    const auto mixed = [&](usize j) FURL_INLINE_LAMBDA {
        return _mm256_mullo_epi32(_mm256_sub_epi32(at(j), at(j + Step)), factor);
    };
    const __m256i one = _mm256_set1_epi16(1);
    const __m256i even =
        _mm256_sub_epi16(_mm256_blend_epi16(_mm256_srli_epi32(mixed(0), 16), mixed(2), 0xAA), one);
    const __m256i odd =
        _mm256_sub_epi16(_mm256_blend_epi16(_mm256_srli_epi32(mixed(1), 16), mixed(3), 0xAA), one);
    const __m256i low = _mm256_unpacklo_epi16(even, odd), high = _mm256_unpackhi_epi16(even, odd);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(to), _mm256_permute2x128_si256(low, high, 0x20));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(to + 16), _mm256_permute2x128_si256(low, high, 0x31));
}

// Which bits are set in a byte, as a list.
inline constexpr auto kBitsOf = [] {
    std::array<std::array<u8, 8>, 256> t{};
    for (u32 b = 0; b < 256; ++b)
        for (u32 i = 0, n = 0; i < 8; ++i)
            if (b >> i & 1) t[b][n++] = static_cast<u8>(i);
    return t;
}();

// The largest, or smallest, of `Row` numbers Step apart, for the sixteen rows that begin at p, p + 1 and so
// on.
template <usize Row, usize Step, bool Largest>
FURL_INLINE __m256i best_of(const u16* p) noexcept {
    if constexpr (Row == 1) {
        return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
    } else {
        const __m256i a = best_of<Row / 2, Step, Largest>(p),
                      b = best_of<Row / 2, Step, Largest>(p + Row / 2 * Step);
        return Largest ? _mm256_max_epu16(a, b) : _mm256_min_epu16(a, b);
    }
}
// The same for every row that begins in [begin, end). Long rows are put together from shorter ones.
template <usize Row, bool Largest>
void best_of_rows(const u16* from, u16* to, u16* aside, std::ptrdiff_t begin, std::ptrdiff_t end) noexcept {
    const auto put = [](u16* p, __m256i v)
                         FURL_INLINE_LAMBDA { _mm256_storeu_si256(reinterpret_cast<__m256i*>(p), v); };
    if constexpr (Row <= 4) {
        for (std::ptrdiff_t i = begin; i < end; i += 16) put(to + i, best_of<Row, 1, Largest>(from + i));
    } else {
        for (std::ptrdiff_t i = begin; i < end + 16; i += 16)
            put(aside + i, best_of<4, 1, Largest>(from + i));
        for (std::ptrdiff_t i = begin; i < end; i += 16) put(to + i, best_of<Row / 4, 4, Largest>(aside + i));
    }
}

// Lists the samples among the positions [at, at + n) of the stream as numbers relative to `base`. May write 8
// more.
template <usize Row, usize Step>
u32* list_samples(const u8* stream, usize at, usize n, usize base, Tile& t, u32* out) noexcept {
    constexpr std::ptrdiff_t kBefore = static_cast<std::ptrdiff_t>(Row) - 1;
    u16 *const hash = t.hash.data() + kMargin, *const least = t.least.data() + kMargin,
               *const most = t.most.data() + kMargin;
    if (at >= kMargin) {
        for (usize i = 0; i < kMargin + n + 16; i += 32)
            hash_positions<Step>(stream + at - kMargin + i, hash - kMargin + i);
    } else {
        std::memset(hash - kMargin, 0xff, kMargin * sizeof(u16));
        for (usize i = 0; i < n + 16; i += 32) hash_positions<Step>(stream + at + i, hash + i);
    }
    // a hash is the smallest of some row if it is as large as the largest minimum of the rows it belongs to
    best_of_rows<Row, false>(hash, least, t.aside.data() + kMargin, -kBefore, static_cast<std::ptrdiff_t>(n));
    best_of_rows<Row, true>(least, most, t.aside.data() + kMargin, -kBefore,
                            static_cast<std::ptrdiff_t>(n) - kBefore);
    const __m256i limit = _mm256_set1_epi16(static_cast<i16>(0xfffe));
    for (usize i = 0; i < n; i += 32) {
        const auto picked = [&](usize j) FURL_INLINE_LAMBDA {
            const auto get = [&](const u16* p) FURL_INLINE_LAMBDA {
                return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i + j));
            };
            return _mm256_cmpeq_epi16(_mm256_min_epu16(get(most - kBefore), limit), get(hash));
        };
        u32 picks = static_cast<u32>(
            _mm256_movemask_epi8(_mm256_permute4x64_epi64(_mm256_packs_epi16(picked(0), picked(16)), 0xD8)));
        if FURL_UNLIKELY (n - i < 32) picks &= (1u << (n - i)) - 1;
        u32 first = static_cast<u32>(at + i - base);
        for (u32 k = 0; k < 4; ++k, first += 8, picks >>= 8) {
            const u32 byte = picks & 255;
            const __m256i places =
                _mm256_cvtepu8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(kBitsOf[byte].data())));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(out),
                                _mm256_add_epi32(places, _mm256_set1_epi32(static_cast<i32>(first))));
            out += _mm_popcnt_u32(byte);
        }
    }
    return out;
}

// ---- samples by partition
// --------------------------------------------------------------------------------------

// Memory that is needed for longer comes in big pieces: getting and returning many small ones takes too long.
class Pieces {
  public:
    // Aligned to 64 bytes, with room up to the next multiple of 64.
    [[nodiscard]] u8* take(usize bytes) {
        bytes = (bytes + 63) & ~usize{63};
        if (used_ + bytes > size_) {
            const usize size = std::max(bytes, usize{1} << 20);
            all.emplace_back(
                size);  // first: if there is no memory for it, the next one to come must not go on here
            size_ = size;
            used_ = 0;
        }
        return all.back().data() + std::exchange(used_, used_ + bytes);
    }
    std::vector<Buffer<u8>> all;

  private:
    usize used_ = 0, size_ = 0;
};

// What a thread that takes part in a search works with. It stays with its thread, and so in that core's
// cache.
struct Scratch {
    Tile tile;
    alignas(32) std::array<u32, kTile + 8> places;
    static constexpr u32 kRecent = 1u << 12;
    std::array<u32, kRecent> recent;
    std::array<u32, (1u << kMaxPartitionBits) + 1> count;
    Buffer<u64> kept, table;
    Buffer<u8> sorted;
    Buffer<FarMatch> found, by_block;
    Buffer<u32> bounds;
    Pieces samples, finds;
};
class Scratches {
  public:
    [[nodiscard]] Scratch& mine() {
        thread_local std::pair<u64, Scratch*> last{};
        if (last.first != id_) {
            auto fresh = std::make_unique<Scratch>();
            Scratch* const scratch = fresh.get();
            const std::scoped_lock lock(mutex_);
            all_.push_back(std::move(fresh));
            last = {id_, scratch};  // once it is sure to stay
        }
        return *last.second;
    }
    [[nodiscard]] std::span<const std::unique_ptr<Scratch>> all() const noexcept { return all_; }

  private:
    [[nodiscard]] static u64 next_id() noexcept {
        static std::atomic<u64> count{0};
        return ++count;
    }
    const u64 id_ = next_id();
    std::mutex mutex_;
    std::vector<std::unique_ptr<Scratch>> all_;
};

// Copies to memory that is not in the cache, without reading it first. `to` must be aligned to 32 bytes;
// writes up to the next multiple of 32.
void stream_out(void* to, const void* from, usize bytes) noexcept {
    for (usize i = 0; i < bytes; i += 32)
        _mm256_stream_si256(
            reinterpret_cast<__m256i*>(static_cast<u8*>(to) + i),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(static_cast<const u8*>(from) + i)));
    _mm_sfence();
}

// A sample in five bytes: position in its chunk, then what the partition does not tell about the hash.
inline constexpr usize kSampleBytes = 5;
inline constexpr u32 kKeyMask = (1u << (40 - kChunkBits)) - 1;

// A piece of a block. Samples are sorted by partition; within one they keep their order.
struct Chunk {
    usize begin, end;
    u32 block;
    const u8* memory =
        nullptr;  // number of the first sample of every partition, and the end; then the samples
    [[nodiscard]] const u32* bounds() const noexcept { return reinterpret_cast<const u32*>(memory); }
};
[[nodiscard]] constexpr usize samples_at(u32 partition_bits) noexcept {
    return ((usize{1} << partition_bits) + 1) * sizeof(u32);
}

// `Window` bytes have to agree. Positions so close to the end that the choice would depend on what lies
// behind it are left out.
template <usize Row, usize Window>
void sample(const u8* stream, usize size, Chunk& c, u32 partition_bits, Scratch& s) {
    constexpr usize kTail = std::max(Window, usize{8}) + Row;
    const usize end = std::min(c.end, size > kTail ? size - kTail : 0), n = end > c.begin ? end - c.begin : 0;
    const u32 partitions = 1u << partition_bits, shift = 32 - partition_bits;
    s.kept.resize(n + 1);
    s.recent.fill(0);
    std::fill_n(s.count.data(), partitions, 0u);
    u32 *const seen = s.recent.data(), *const count = s.count.data();
    const u8* const base = stream + c.begin;
    u64* out = s.kept.data();
    for (usize i = 0; i < n; i += kTile) {
        const u32 *const stop = list_samples < Row,
                         Window<8 ? 2 : 4>(stream, c.begin + i, std::min(kTile, n - i), c.begin, s.tile,
                                           s.places.data());
        for (const u32* p = s.places.data(); p != stop; ++p) {
            u64 h64 = _mm_crc32_u64(0x9E3779B9u, load<u64>(base + *p) << (Window < 8 ? 64 - 8 * Window : 0));
            if constexpr (Window > 8) h64 = _mm_crc32_u64(h64, load<u64>(base + *p + Window - 8));
            const u32 h = static_cast<u32>(h64);
            // a repeat close by is for the block's own search; the first occurrence represents it here
            u32& last = seen[h % Scratch::kRecent];
            const bool fresh = last != h;
            last = h;
            *out = static_cast<u64>(h) << 32 | *p;
            out += fresh;
            count[h >> shift] += fresh;
        }
    }
    const usize total = static_cast<usize>(out - s.kept.data());
    const usize bytes = samples_at(partition_bits) + total * kSampleBytes + 8;
    s.sorted.resize(bytes);
    u32* const bounds = reinterpret_cast<u32*>(s.sorted.data());
    u32 sum = 0;
    for (u32 p = 0; p < partitions; ++p) {
        bounds[p] = sum;
        sum += std::exchange(count[p], sum);
    }
    bounds[partitions] = sum;
    u8* const to = s.sorted.data() + samples_at(partition_bits);
    for (const u64* q = s.kept.data(); q != out; ++q) {
        const u32 h = static_cast<u32>(*q >> 32);
        const u64 v =
            static_cast<u64>(h << partition_bits >> partition_bits) << kChunkBits | static_cast<u32>(*q);
        u8* const p = to + kSampleBytes * count[h >> shift]++;
        store(p, static_cast<u32>(v));
        p[4] = static_cast<u8>(v >> 32);
    }
    u8* const memory = s.samples.take(bytes);
    stream_out(memory, s.sorted.data(), bytes);
    c.memory = memory;
}

// ---- repeats
// ---------------------------------------------------------------------------------------------------

inline constexpr u32 kGroup = 8;  // partitions that share a task: their bounds share a cache line

void match(std::span<const Chunk> chunks, std::span<const usize> borders, u32 partition_bits, u32 group,
           u32 near, FarIndex::Finds& out, Scratch& s) {
    const usize blocks = borders.size() - 1;
    const u32 first = group * kGroup;
    usize most = 0, all = 0;
    std::array<usize, kGroup> totals{};
    for (const Chunk& c : chunks)
        for (u32 k = 0; k < kGroup; ++k) totals[k] += c.bounds()[first + k + 1] - c.bounds()[first + k];
    for (usize t : totals) most = std::max(most, t), all += t;
    // Two entries for every hash, the newer one first: key in the upper half, position in the lower one.
    const auto bits_for = [](usize samples) { return static_cast<u32>(std::bit_width(samples / 2 + 4)); };
    s.table.resize(usize{2} << bits_for(most));
    s.found.resize(all + 1);
    s.bounds.resize(kGroup * borders.size());
    u64* const t = s.table.data();
    FarMatch* f = s.found.data();
    for (u32 k = 0; k < kGroup; ++k) {
        const u32 p = first + k, bits = bits_for(totals[k]);
        u32* const bounds = s.bounds.data() + k * borders.size();
        std::memset(t, 0xff, sizeof(u64) * 2 << bits);
        usize block = 0;
        bounds[0] = static_cast<u32>(f - s.found.data());
        constexpr usize kAhead = 8;
        for (usize i = 0; i < chunks.size(); ++i) {
            const Chunk& c = chunks[i];
            // the samples of a partition are spread over all of memory
            if (i + kAhead < chunks.size()) {
                const Chunk& soon = chunks[i + kAhead];
                const char* const samples =
                    reinterpret_cast<const char*>(soon.memory + samples_at(partition_bits));
                for (const char *q = samples + kSampleBytes * soon.bounds()[p],
                                *stop = samples + kSampleBytes * soon.bounds()[p + 1];
                     q < stop; q += 64)
                    _mm_prefetch(q, _MM_HINT_T0);
            }
            for (; block < c.block; ++block) bounds[block + 1] = static_cast<u32>(f - s.found.data());
            const u32 begin = static_cast<u32>(borders[block]), base = static_cast<u32>(c.begin);
            const u8* const samples = c.memory + samples_at(partition_bits);
            const u8* const stop = samples + kSampleBytes * c.bounds()[p + 1];
            for (const u8* q = samples + kSampleBytes * c.bounds()[p]; q != stop; q += kSampleBytes) {
                const u64 v = load<u64>(q);
                const u32 key = static_cast<u32>(v >> kChunkBits) & kKeyMask,
                          here = base + (static_cast<u32>(v) & ((1u << kChunkBits) - 1));
                u64* const e = t + 2 * ((key * 0x9E3779B1u) >> (32 - bits));
                const u64 newer = e[0], older = e[1];
                const bool in_newer = newer >> 32 == key;
                const u32 last = static_cast<u32>(in_newer ? newer : older);
                const bool known = in_newer | (older >> 32 == key);
                e[0] = static_cast<u64>(key) << 32 | here;
                e[1] = in_newer ? older : newer;
                // The parser looks at the bytes themselves, so an unlucky hash does no harm. It also follows
                // the match backwards, which must not lead out of the stream.
                const u32 distance = here - last;
                *f = {here - begin, distance};
                f += known & ((last < begin) | (distance > near)) & (distance <= kMaxDistance) &
                     (last >= kHintReach);
            }
        }
        for (; block + 1 < borders.size(); ++block) bounds[block + 1] = static_cast<u32>(f - s.found.data());
    }
    // now block after block, so that a block finds all of its own in one place
    const usize n = static_cast<usize>(f - s.found.data());
    s.by_block.resize(n + 4);
    u32* const first_of = reinterpret_cast<u32*>(s.finds.take(borders.size() * sizeof(u32)));
    FarMatch* to = s.by_block.data();
    for (usize b = 0; b < blocks; ++b) {
        first_of[b] = static_cast<u32>(to - s.by_block.data());
        for (u32 k = 0; k < kGroup; ++k) {
            const u32* const bounds = s.bounds.data() + k * borders.size() + b;
            const usize count = bounds[1] - bounds[0];
            std::memcpy(to, s.found.data() + bounds[0], count * sizeof(FarMatch));
            to += count;
        }
    }
    first_of[blocks] = static_cast<u32>(n);
    FarMatch* const matches = reinterpret_cast<FarMatch*>(s.finds.take(n * sizeof(FarMatch)));
    stream_out(matches, s.by_block.data(), n * sizeof(FarMatch));
    out = {matches, first_of};
}

// Lists what one kind of search found for a block, sorted by position. Returns the number.
usize order(std::span<const FarIndex::Finds> finds, usize block, FarMatch* const list) noexcept {
    const auto each = [&](auto&& f) {
        for (const FarIndex::Finds& x : finds)
            f(std::span(x.matches + x.first[block], x.first[block + 1] - x.first[block]));
    };
    // First by stretches of the block. One of them fits into the L1 cache, where every match goes straight to
    // its place: there is at most one for a position.
    constexpr u32 kStretch = 2048;
    std::array<u32, kMaxBlock / kStretch + 1> first{};
    each([&](std::span<const FarMatch> part) {
        for (const FarMatch& m : part) ++first[m.at / kStretch];
    });
    u32 n = 0;
    for (u32& x : first) n += std::exchange(x, n);
    each([&](std::span<const FarMatch> part) {
        for (const FarMatch& m : part) list[first[m.at / kStretch]++] = m;
    });
    std::array<u32, kStretch> distance;
    u32 done = 0;
    for (u32 s = 0; done < n; ++s) {  // now first[s] is the end of stretch s
        std::array<u64, kStretch / 64> present{};
        for (u32 i = done; i < first[s]; ++i) {
            const u32 place = list[i].at % kStretch;
            distance[place] = list[i].distance;
            present[place / 64] |= u64{1} << place % 64;
        }
        for (u32 w = 0; w < present.size(); ++w)
            for (u64 bits = present[w]; bits; bits &= bits - 1) {
                const u32 place = w * 64 + static_cast<u32>(std::countr_zero(bits));
                list[done++] = {s * kStretch + place, distance[place]};
            }
    }
    return n;
}

}  // namespace

FarIndex::FarIndex(ByteSpan stream, std::span<const usize> borders, Effort effort, Pool& pool,
                   Priority priority) {
    if (stream.size() < 2 * usize{kNearLong}) return;
    std::vector<Chunk> chunks;
    for (usize b = 0; b + 1 < borders.size(); ++b) {
        const usize size = borders[b + 1] - borders[b],
                    parts = (size + (usize{1} << kChunkBits) - 1) >> kChunkBits;
        for (usize i = 0; i < parts; ++i)
            chunks.push_back(
                {borders[b] + size * i / parts, borders[b] + size * (i + 1) / parts, static_cast<u32>(b)});
    }
    // the smaller the rows, the more samples; some four thousand of them are a good number for a partition
    const u32 row = effort == Effort::fast ? 16 : 2;
    const u32 partition_bits = std::clamp(log2_floor(static_cast<u32>((stream.size() >> 13) / row)),
                                          kMinPartitionBits, kMaxPartitionBits);
    const usize groups = (usize{1} << partition_bits) / kGroup;
    const auto search = [&](auto* const sample, u32 near) {
        Scratches scratch;
        pool.each(chunks.size(), priority, [&](usize c) {
            FURL_SPAN("far sample");
            sample(stream.data(), stream.size(), chunks[c], partition_bits, scratch.mine());
        });
        const usize done = finds_.size();
        finds_.resize(done + groups);
        pool.each(groups, priority, [&](usize g) {
            FURL_SPAN("far match");
            match(chunks, borders, partition_bits, static_cast<u32>(g), near, finds_[done + g],
                  scratch.mine());
        });
        for (const auto& s : scratch.all())
            for (Buffer<u8>& piece : s->finds.all) memory_.push_back(std::move(piece));
        ends_.push_back(finds_.size());
    };
    if (effort == Effort::fast) {
        search(&sample<16, 8>, kNearLong);
        return;
    }
    // The latest place with the same six bytes is the nearest one, that with the same sixteen often better.
    // To look at every position is worth 0.3 %, but takes five bytes of memory for each of them.
    if (stream.size() <= kSmall)
        search(&sample<1, 6>, kNearShort);
    else
        search(&sample<2, 6>, kNearShort);
    search(&sample<2, 16>, kNearLong);
}

std::span<const FarMatch> FarIndex::matches(usize block, Buffer<FarMatch>& room) const {
    FURL_SPAN("far order");
    usize n = 0;
    for (const Finds& x : finds_) n += x.first[block + 1] - x.first[block];
    Buffer<FarMatch> all(n + 1);
    std::array<std::span<const FarMatch>, 2> lists{};
    usize begin = 0, used = 0;
    for (usize k = 0; k < ends_.size(); ++k) {
        FarMatch* const list = all.data() + used;
        const usize count = order(std::span(finds_).subspan(begin, ends_[k] - begin), block, list);
        // A long repeat is found at most of its positions. The parser follows it on its own, so to tell it
        // now and then is enough: half of the matches can go.
        constexpr u32 kAgain = 32;
        usize kept = 0;
        FarMatch last{0, 0};
        for (const FarMatch& m : std::span(list, count))
            if (m.distance != last.distance || m.at - last.at >= kAgain) list[kept++] = last = m;
        lists[k] = {list, kept};
        used += count;
        begin = ends_[k];
    }
    room.resize(lists[0].size() + lists[1].size() + 1);
    const auto end =
        std::ranges::merge(lists[0], lists[1], room.data(), {}, &FarMatch::at, &FarMatch::at).out;
    return {room.data(), end};
}

void find_far(ByteSpan stream, std::span<const usize> borders, Pool& pool, Priority priority,
              std::vector<std::vector<FarMatch>>& lists) {
    const FarIndex index(stream, borders, Effort::normal, pool, priority);
    lists.assign(borders.size() - 1, {});
    pool.each(lists.size(), priority, [&](usize b) {
        Buffer<FarMatch> room;
        const auto found = index.matches(b, room);
        lists[b].assign(found.begin(), found.end());
    });
}

}  // namespace furl::lz
