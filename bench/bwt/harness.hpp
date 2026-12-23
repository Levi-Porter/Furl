// Throughput measurement shared by the BWT benchmark and by experiments that compare variants.
#pragma once

#include <windows.h>

#include <intrin.h>

#include <ammintrin.h>  // needs the one before

#include <algorithm>
#include <atomic>
#include <barrier>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "codec/bwt/bwt.hpp"

namespace bench {

namespace bwt = furl::bwt;

using ForwardFn = void (*)(const std::uint8_t*, std::size_t, std::uint8_t*, std::uint32_t*, unsigned,
                           bwt::Workspace&);
using InverseFn = bool (*)(const std::uint8_t*, std::size_t, const std::uint32_t*, unsigned, std::uint8_t*,
                           bwt::Workspace&);

inline double tsc_hz() {
    static const double hz = [] {
        LARGE_INTEGER f, a, b;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&a);
        const std::uint64_t t = __rdtsc();
        do QueryPerformanceCounter(&b);
        while (b.QuadPart - a.QuadPart < f.QuadPart / 50);
        return static_cast<double>(__rdtsc() - t) * static_cast<double>(f.QuadPart) /
               static_cast<double>(b.QuadPart - a.QuadPart);
    }();
    return hz;
}

// Current core clock in Hz: times a chain of multiplications, which takes 3 cycles each on any recent CPU.
inline double core_hz() {
    std::uint64_t best = ~0ull;
    volatile std::uint64_t sink;
    for (int i = 0; i < 3; ++i) {
        std::uint64_t x = 3;
        const std::uint64_t t = __rdtsc();
        for (int k = 0; k < 500; ++k) {
            x *= x;
            x *= x;
            x *= x;
            x *= x;
        }
        best = std::min(best, __rdtsc() - t);
        sink = x;
    }
    (void)sink;
    return 6000.0 * tsc_hz() / static_cast<double>(best);
}

struct Topology {
    unsigned cores = 0, threads = 0;
};
inline Topology topology() {
    Topology t;
    DWORD size = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &size);
    std::vector<char> buffer(size);
    auto* p = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data());
    if (GetLogicalProcessorInformationEx(RelationProcessorCore, p, &size)) {
        for (DWORD at = 0; at < size;) {
            p = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data() + at);
            ++t.cores;
            t.threads += static_cast<unsigned>(__popcnt64(p->Processor.GroupMask[0].Mask));
            at += p->Size;
        }
    }
    return t;
}

// Idles a logical CPU. MWAITX, on AMD, hands the shared resources to the other thread of the core; PAUSE does
// not.
#if defined(__clang__)
__attribute__((target("mwaitx")))
#endif
inline void park() {
    static const bool has_mwaitx = [] {
        int r[4];
        __cpuid(r, 0x80000001);
        return (r[2] >> 29 & 1) != 0;
    }();
    if (!has_mwaitx) return _mm_pause();
    alignas(64) static thread_local volatile long line;
    _mm_monitorx(const_cast<long*>(&line), 0, 0);
    _mm_mwaitx(2, 0, 200000);
}

inline void pin(unsigned cpu) {
    SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << cpu);
}

struct Speed {
    double bytes_per_second = 0;
    double hz = 0;
    [[nodiscard]] double mb() const { return bytes_per_second / 1e6; }
    // Core cycles spent per byte when `cores` cores produced this throughput.
    [[nodiscard]] double cycles(unsigned cores) const { return hz * cores / bytes_per_second; }
};

// Runs `work(thread)`, which handles a block and returns its size, on `threads` pinned threads for
// `seconds`, and adds up the speeds. With fewer threads than CPUs, the first ones sit on separate cores
// and idle spinners keep other programs off the rest of their L3 domain (this PC is never quiet).
inline Speed measure(unsigned threads, double seconds, const std::function<std::size_t(unsigned)>& work) {
    const Topology topo = topology();
    const bool all = threads >= topo.threads;
    const unsigned shield = all ? 0 : std::min(topo.threads / 2, 16u);
    // Whatever goes wrong in `work`, no thread keeps a processor busy for longer than this.
    const std::uint64_t give_up = __rdtsc() + static_cast<std::uint64_t>((seconds * 4 + 20) * tsc_hz());
    std::vector<double> speed(threads), hz(threads);
    std::atomic<bool> stop{false};
    std::atomic<unsigned> finished{0};
    std::barrier sync(static_cast<std::ptrdiff_t>(threads));
    std::vector<std::thread> pool, spinners;
    if (!all && threads * 2 <= shield) {
        for (unsigned cpu = 0; cpu < shield; ++cpu) {
            if (cpu % 2 == 0 && cpu / 2 < threads) continue;
            spinners.emplace_back([&stop, cpu, give_up] {
                pin(cpu);
                while (!stop.load(std::memory_order_relaxed) && __rdtsc() < give_up) park();
            });
        }
    }
    for (unsigned i = 0; i < threads; ++i) {
        pool.emplace_back([&, i] {
            pin(all ? i % topo.threads : i * 2 % topo.threads + i * 2 / topo.threads);
            work(i);  // warm-up: page faults, workspace growth
            sync.arrive_and_wait();
            const std::uint64_t begin = __rdtsc();
            const auto limit = static_cast<std::uint64_t>(seconds * tsc_hz());
            std::uint64_t busy = 0, now = begin;
            std::size_t bytes = 0;
            double clock = 0;
            int samples = 0;
            do {
                bytes += work(i);
                const std::uint64_t end = __rdtsc();
                busy += end - now;
                clock += core_hz();
                ++samples;
                now = __rdtsc();
            } while (now - begin < limit);
            speed[i] = static_cast<double>(bytes) * tsc_hz() / static_cast<double>(busy);
            hz[i] = clock / samples;
            ++finished;  // keep the load up until everybody is done measuring
            while (finished < threads && __rdtsc() < give_up) work(i);
        });
    }
    for (auto& t : pool) t.join();
    stop = true;
    for (auto& t : spinners) t.join();
    Speed s;
    for (unsigned i = 0; i < threads; ++i) {
        s.bytes_per_second += speed[i];
        s.hz += hz[i] / threads;
    }
    return s;
}

// The same for the inverse by several threads: `members` neighbouring threads each have a series of blocks,
// and whoever finds nothing left to begin at one goes on to the next. With one block `at_a_time` it waits
// until all of the last one is complete, so that the same memory serves for the next table. `open(group, k,
// slot, job)` makes the job for the k-th block of a series and returns its size; jobs with the same slot
// never exist at the same time.
template <class Job, class Open>
Speed measure_series(unsigned threads, unsigned members, unsigned at_a_time, double seconds, Open open) {
    struct Slot {
        std::optional<Job> job;
        std::size_t size = 0;
        unsigned inside = 0;
        bool all_begun = false;
    };
    struct Series {
        std::mutex mutex;
        std::condition_variable changed;
        Slot slots[2];
        unsigned opened = 0;
        std::size_t bytes = 0;
        std::uint64_t begin = 0, end = 0;
        bool stop = false;
    };
    constexpr unsigned kWarmUp = 8;  // blocks
    const unsigned groups = std::max(1u, threads / members);
    std::vector<Series> all(groups);
    double hz = 0;
    std::vector<std::thread> pool;
    for (unsigned i = 0; i < groups * members; ++i) {
        pool.emplace_back([&, i] {
            pin(i % topology().threads);
            Series& s = all[i / members];
            std::unique_lock lock(s.mutex);
            for (;;) {
                if (Slot& now = s.slots[s.opened % at_a_time]; now.job && !now.all_begun) {
                    ++now.inside;
                    lock.unlock();
                    now.job->work();
                    lock.lock();
                    now.all_begun = true;
                    if (--now.inside) continue;
                    if (!now.job->finish()) std::abort();
                    now.job.reset();
                    s.bytes += now.size;
                    s.end = __rdtsc();
                    s.changed.notify_all();
                    continue;
                }
                if (s.stop) break;
                if (s.slots[(s.opened + 1) % at_a_time].job) {  // others are still at its last portions
                    s.changed.wait(lock);
                    continue;
                }
                const std::uint64_t time = __rdtsc();
                if (s.opened == kWarmUp) {
                    s.begin = time;
                    s.bytes = 0;
                } else if (s.opened > kWarmUp && static_cast<double>(time - s.begin) > seconds * tsc_hz()) {
                    s.stop = true;
                    break;
                }
                ++s.opened;
                Slot& next = s.slots[s.opened % at_a_time];
                next.all_begun = false;
                next.size = open(i / members, s.opened, s.opened % at_a_time, next.job);
            }
            if (i == 0) {
                lock.unlock();
                hz = core_hz();
            }
        });
    }
    for (auto& t : pool) t.join();
    Speed speed;
    speed.hz = hz;
    for (const Series& s : all)
        speed.bytes_per_second +=
            static_cast<double>(s.bytes) * tsc_hz() / static_cast<double>(s.end - s.begin);
    return speed;
}

struct Buffer {
    std::unique_ptr<std::uint8_t[]> data;
    std::size_t size = 0;
    void resize(std::size_t n) {
        data.reset(new std::uint8_t[n + bwt::kSlack]());
        size = n;
    }
    std::uint8_t* get() const { return data.get(); }
};

// Per-thread blocks cut from different places of a file, so that threads share no cache lines.
struct Block {
    Buffer text, transformed, back;
    std::vector<std::uint32_t> starts;
    bwt::Workspace ws;
};

inline std::vector<std::uint8_t> read_file(const std::string& path) {
    std::vector<std::uint8_t> v;
    if (std::FILE* f = std::fopen(path.c_str(), "rb")) {
        std::fseek(f, 0, SEEK_END);
        v.resize(static_cast<std::size_t>(std::ftell(f)));
        std::fseek(f, 0, SEEK_SET);
        v.resize(std::fread(v.data(), 1, v.size(), f));
        std::fclose(f);
    }
    return v;
}

inline std::vector<Block> make_blocks(const std::vector<std::uint8_t>& file, std::size_t block,
                                      unsigned count, unsigned lanes) {
    std::vector<Block> blocks(count);
    const std::size_t n = std::min(block, file.size());
    std::vector<std::thread> pool;
    for (unsigned i = 0; i < count; ++i) {
        pool.emplace_back([&, i] {
            Block& b = blocks[i];
            const std::size_t room = file.size() - n;
            // Single-thread runs use the middle of the file.
            const std::size_t at = count == 1 ? room / 2 : room * i / (count - 1);
            b.text.resize(n);
            b.transformed.resize(n);
            b.back.resize(n);
            b.starts.resize(lanes);
            std::memcpy(b.text.get(), file.data() + at, n);
        });
    }
    for (auto& t : pool) t.join();
    return blocks;
}

}  // namespace bench
