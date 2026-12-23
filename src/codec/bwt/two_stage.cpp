#include "two_stage.hpp"

#include <algorithm>
#include <new>
#include <optional>

#include "block.hpp"
#include "scanner.hpp"
#include "worker.hpp"

// With many threads at work, memory is the bottleneck: one random access to the text costs a whole 64-byte
// line, and a classic suffix sorter makes several per byte. This one makes almost none.
//
// Vocabulary: a suffix is of type B if it is smaller than its right neighbour in the text, else of type A
// (the last one is A). B* suffixes are those of type B followed by one of type A, about a third of all.
// Once they are sorted, two scans place all others: right to left through the sorted order for type B, left
// to right for type A. Each suffix met in a scan places its left neighbour in the text.
//
//  1. Codes: an order-preserving prefix code for characters given the one before, from a sample. Its code
//     strings compare like the text, but 64 bits of them cover 10 to 20 characters.
//  2. BucketMap: cuts the key range into buckets of similar size, from a sample again.
//  3. Worker::scatter(): one pass over the text sends a record of each B* suffix to its bucket: 64 bits of
//     code, the position, and the characters to its left up to the B* suffix before it. In repetitive texts
//     many suffixes agree in that much; then records have another 64 bits of code.
//  4. Worker::sort(): sorts a bucket. It fits the L2 cache.
//  5. Scanner: goes through the sorted buckets from the largest key down and places their suffixes and those
//     of type B that they lead to. Then the same in the other direction for type A.
//
// The scans pass suffixes on through queues, one per first character. An entry does not say which suffix it
// is, but what the scan will need: the next characters to the left. So neither the text nor a suffix array
// is touched, all access is sequential, and memory is recycled in chunks while it is still in the cache.
//
// One thread sorts each bucket when the scan needs it. Several threads scatter parts of the text; then one of
// them scans while the others sort buckets ahead of it. Nobody ever waits for a thread that has not come:
// work that nobody has begun is done by those who need it.
namespace furl::bwt::detail {
namespace {

struct Memory {
    Tables& tables;
    ScanState& scan;
    Desk* desks;
    std::byte* arena;

    explicit Memory(std::byte* at, u32 threads)
        : tables(*reinterpret_cast<Tables*>(at)),
          scan(*reinterpret_cast<ScanState*>(at + kTables)),
          desks(reinterpret_cast<Desk*>(at + kTables + sizeof(ScanState))),
          arena(at + kTables + sizeof(ScanState) + threads * sizeof(Desk)) {}
    static constexpr std::size_t kTables = (sizeof(Tables) + kChunk - 1) & ~(kChunk - 1);
    static std::size_t size(std::size_t n, u32 threads) {
        return kTables + sizeof(ScanState) + threads * sizeof(Desk) + Block::arena_size(n, threads);
    }
};

// Fills the tables and decides on the kind of records.
void prepare(Block& block, const Memory& memory, u32 threads, bool allow_deep) {
    Desk& desk = memory.desks[0];
    Worker::clear(desk);
    const double average_code =
        memory.tables.codes.build(block.text, block.n, memory.scan.tails_b);  // borrowed
    const auto about = memory.tables.map.build(block, memory.tables.codes, desk.words, desk.sorted);
    // Texts that repeat all the time are not for this sorter. Two thirds is much, even for a table of
    // numbers.
    if (!kChecks && about.same > 0.8) give_up();
    // Deep records pay if a good part of the suffixes agree in their keys, but not if most of them do: then
    // the second word of code hardly tells them apart either. Two sampled keys agree in less than neighbours
    // among the hundred times as many suffixes of the text will: 47 common bits here stand for some 60 there.
    const bool useful = kChecks ? block.n % 2 == 0 : about.same > 0.125 && about.same < 0.286;
    if (allow_deep && useful && chunks_for<DeepRecord>(about.suffixes * 1.03, threads) <= block.chunks) {
        block.skip = std::clamp(static_cast<u32>(48 / average_code), 2u, kMaxSkip);
    }
}

void add_counts(Block& block, Desk* const* desks, u32 number) {
    block.rows_before[0] = 1;  // row 0 is the sentinel's
    for (u32 c = 0; c < 256; ++c) {
        u32 count = 0;
        for (u32 t = 0; t < number; ++t) {
            for (const auto& table : desks[t]->counts) count += table[c];
        }
        block.rows_before[c + 1] = block.rows_before[c] + count;
    }
}

template <class R>
FURL_NOINLINE void sort_alone(Block& block, const Memory& memory) {
    Desk* const desk = memory.desks;
    Worker worker(block, memory.tables, *desk);
    worker.begin_scatter<R>();
    worker.scatter<R>(0, block.n);
    add_counts(block, &desk, 1);

    Scanner scanner(block, memory.tables, worker, memory.scan);
    scanner.begin_b();
    for (u32 b = block.buckets; b-- > 0;) {
        worker.fetch_next(b ? desk->end[b - 1] / kBlock<R> : kNone);
        const bool has_start = block.has_start[b].load(std::memory_order_relaxed);
        worker.sort<R>(worker.join<R>(b, &desk, 1),
                       {.common = memory.tables.map.common[b], .has_start = has_start}, scanner);
    }
    scanner.end_b();
    scanner.scan_a();
}

// Waits for a value: spins for a moment, then sleeps on it.
template <class T, class Condition>
void wait_until(const std::atomic<T>& variable, Condition condition) {
    for (;;) {
        T value = variable.load(std::memory_order_acquire);
        for (int spins = 0; spins < 4000; ++spins) {
            if (condition(value)) return;
            _mm_pause();
            value = variable.load(std::memory_order_acquire);
        }
        if (condition(value)) return;
        variable.wait(value, std::memory_order_acquire);
    }
}

// Takes the sorted suffixes of a bucket and keeps their values for the scan, from the largest suffix to the
// smallest.
class Keeper {
  public:
    Keeper(const Block& block, const Codes& codes, Worker& worker)
        : b_(block),
          codes_(codes),
          worker_(worker),
          first_(worker.take_chunk()),
          last_(first_),
          at_(values_of(first_)),
          end_(at_ + kChunkValues) {}

    void operator()(const u64* words, u32 count, const Bucket& bucket, const u64* values) {
        const unsigned common = bucket.common;
        const u64 shared = common ? bucket.key >> (64 - common) << (64 - common) : 0;
        count_ += count;
        while (count) {
            const u64 key = bucket.same_start
                                ? bucket.key
                                : shared | ((words[count - 1] & ~kIndexMask) - kWordBase) << 3 >> common;
            const u32 two = codes_.first_two(key);
            // All words from `low` up stand for suffixes with the same first two characters.
            const u64 low_key = codes_.lowest_key(two >> 8, two & 255);
            const bool all =
                bucket.same_start || (common && low_key >> (64 - common) < shared >> (64 - common));
            const u64 low = all ? 0 : kWordBase | (low_key << common >> 3 & ~kIndexMask);
            for (; count && words[count - 1] >= low; --count) {
                const u64 v = values[words[count - 1] & kIndexMask];
                const bool start = bucket.has_start && b_.pieces.at(Worker::position_of(v)) >= 0;
                put((start ? Worker::position_of(v) | kStart : v & kEntryMask) | u64{two} << 40);
            }
        }
    }
    [[nodiscard]] u32 first_chunk() const { return first_; }
    [[nodiscard]] u32 count() const { return count_; }

  private:
    [[nodiscard]] u64* values_of(u32 chunk) const { return reinterpret_cast<u64*>(b_.chunk(chunk)); }
    FURL_INLINE void put(u64 v) {
        if (at_ == end_) [[unlikely]] {
            const u32 c = worker_.take_chunk();
            b_.next[last_] = c;
            last_ = c;
            at_ = values_of(c);
            end_ = at_ + kChunkValues;
        }
        *at_++ = v;
    }
    const Block& b_;
    const Codes& codes_;
    Worker& worker_;
    const u32 first_;
    u32 last_, count_ = 0;
    u64 *at_, *end_;
};

}  // namespace

struct SharedSort::State {
    State(const u8* text, std::size_t n, u8* out, u32* starts, unsigned lanes, std::byte* at, u32 threads)
        : threads(threads), memory(at, threads), block(text, n, out, starts, lanes, memory.arena, threads) {
        try {
            prepare(block, memory, threads, true);
        } catch (const GaveUp&) {
            failed.store(true, std::memory_order_relaxed);
        }
        parts = std::max(1u, static_cast<u32>(n >> 16));
        parts_left.store(parts, std::memory_order_relaxed);
    }

    enum : u32 { kUntouched, kTaken, kSorted };
    struct alignas(16) Prepared {
        std::atomic<u32> state{kUntouched};
        u32 chunk = 0, count = 0;
    };

    [[nodiscard]] i64 part_begin(u32 k) const {
        return k == parts ? i64{block.n} : static_cast<i64>(u64{block.n} * k / parts) & ~i64{kWindow - 1};
    }
    void fail() {
        failed.store(true, std::memory_order_release);
        for (u32 b = 0; b < block.buckets; ++b) {  // wakes those who wait for a bucket
            prepared[b].state.store(kSorted, std::memory_order_release);
            prepared[b].state.notify_all();
        }
    }

    template <class R>
    void work() {
        const u32 me = joined.fetch_add(1, std::memory_order_relaxed);
        if (me >= threads || done.load(std::memory_order_acquire) || failed.load(std::memory_order_acquire))
            return;
        Desk& desk = memory.desks[me];
        Worker worker(block, memory.tables, desk);
        for (u32 part; (part = next_part.fetch_add(1, std::memory_order_relaxed)) < parts;) {
            try {
                if (!failed.load(std::memory_order_relaxed)) {
                    if (!used[me]) worker.begin_scatter<R>();
                    used[me] = true;
                    worker.scatter<R>(part_begin(part), part_begin(part + 1));
                }
            } catch (const GaveUp&) {
                fail();
            }
            if (parts_left.fetch_sub(1, std::memory_order_acq_rel) > 1) continue;
            for (u32 t = 0; t < threads; ++t) {
                if (used[t]) desks[number++] = &memory.desks[t];
            }
            add_counts(block, desks, number);
            next_bucket.store(block.buckets - 1,
                              std::memory_order_relaxed);  // the scan begins with the last one
            scattered.store(1, std::memory_order_release);
            scattered.notify_all();
        }
        wait_until(scattered, [](u32 x) { return x != 0; });
        try {
            Worker::clear(desk);
            if (scanning.exchange(true, std::memory_order_acq_rel))
                sort_ahead<R>(worker);
            else
                scan<R>(worker);
        } catch (const GaveUp&) {
            fail();
        }
    }

    bool take(u32 b) {
        u32 expected = kUntouched;
        return prepared[b].state.load(std::memory_order_relaxed) == kUntouched &&
               prepared[b].state.compare_exchange_strong(expected, kTaken, std::memory_order_acquire,
                                                         std::memory_order_acquire);
    }
    [[nodiscard]] Bucket bucket(u32 b) const {
        return {.common = memory.tables.map.common[b],
                .has_start = block.has_start[b].load(std::memory_order_relaxed)};
    }

    template <class R>
    void sort_ahead(Worker& worker) {
        for (;;) {
            const u32 b = next_bucket.fetch_sub(1, std::memory_order_relaxed) - 1;
            if (b >= block.buckets || failed.load(std::memory_order_relaxed)) break;
            if (!take(b)) continue;
            Keeper keeper(block, memory.tables.codes, worker);
            worker.sort<R>(worker.join<R>(b, desks, number), bucket(b), keeper);
            prepared[b].chunk = keeper.first_chunk();
            prepared[b].count = keeper.count();
            prepared[b].state.store(kSorted, std::memory_order_release);
            prepared[b].state.notify_all();
            if (worker.free_count() > 2 * kFresh) worker.return_chunks();
        }
        worker.return_chunks();
    }

    template <class R>
    void scan(Worker& worker) {
        Scanner scanner(block, memory.tables, worker, memory.scan);
        scanner.begin_b();
        for (u32 b = block.buckets; b-- > 0;) {
            if (take(b)) {
                worker.sort<R>(worker.join<R>(b, desks, number), bucket(b), scanner);
                continue;
            }
            wait_until(prepared[b].state, [](u32 state) { return state == kSorted; });
            if (failed.load(std::memory_order_acquire)) give_up();
            scanner.place_ready(prepared[b].chunk, prepared[b].count);
        }
        scanner.end_b();
        scanner.scan_a();
        done.store(true, std::memory_order_release);
    }

    const u32 threads;
    const Memory memory;
    Block block;
    u32 parts = 0;
    bool used[kMaxThreads] = {};    // desks that have scattered something,
    Desk* desks[kMaxThreads] = {};  // and the list of those
    u32 number = 0;
    alignas(64) std::atomic<u32> joined{0};
    std::atomic<u32> next_part{0};
    std::atomic<u32> parts_left{0};
    std::atomic<u32> scattered{0};      // 1 when all parts are done
    std::atomic<bool> scanning{false};  // somebody does the scan
    std::atomic<bool> failed{false}, done{false};
    alignas(64) std::atomic<u32> next_bucket{0};
    alignas(64) Prepared prepared[kMaxBuckets];
};

SharedSort::SharedSort(const u8* text, std::size_t n, u8* out, u32* starts, unsigned lanes, std::byte* memory,
                       unsigned threads)
    : state_(new State(text, n, out, starts, lanes, memory, std::clamp(threads, 1u, kMaxThreads))) {}
SharedSort::~SharedSort() {
    delete state_;
}
void SharedSort::work() noexcept {
    if (state_->block.skip)
        state_->work<DeepRecord>();
    else
        state_->work<Record>();
}
bool SharedSort::succeeded() const noexcept {
    return state_->done.load(std::memory_order_acquire);
}

std::size_t two_stage_memory(std::size_t n, unsigned threads) noexcept {
    return Memory::size(n, std::clamp(threads, 1u, kMaxThreads));
}

bool two_stage(const u8* text, std::size_t n, u8* out, u32* starts, unsigned lanes, std::byte* at) {
    const Memory memory(at, 1);
    bool deep = true;
    for (;;) {
        Block block(text, n, out, starts, lanes, memory.arena, 1);
        try {
            prepare(block, memory, 1, deep);
            if (block.skip)
                sort_alone<DeepRecord>(block, memory);
            else
                sort_alone<Record>(block, memory);
            return true;
        } catch (const GaveUp&) {
            if (!block.skip) return false;
        }
        deep = false;  // plain records need less memory
        std::fill_n(starts, lanes, 0u);
    }
}

}  // namespace furl::bwt::detail
