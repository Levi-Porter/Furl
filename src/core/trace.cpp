#include "core/trace.hpp"

#ifdef FURL_TRACE
#include <windows.h>

#include <intrin.h>

#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace furl::trace {
namespace {
using Clock = std::chrono::steady_clock;
struct Event {
    const char* name;
    int thread;
    Clock::time_point start, end;
    unsigned long long cycles;
};
unsigned long long cycles_so_far() noexcept {
    ULONG64 n = 0;
    QueryThreadCycleTime(GetCurrentThread(), &n);
    return n;
}
struct Log {
    Clock::time_point zero = Clock::now();
    unsigned long long zero_cycles = __rdtsc();
    std::mutex mutex;
    std::vector<Event> events;
    int threads = 0;
    struct Memory {
        std::size_t fresh = 0, reused = 0, count = 0;
    };
    std::map<std::string, Memory> memory;
    ~Log() {
        const char* path = std::getenv("FURL_TRACE");
        if (!path) return;
        if (FILE* f = std::fopen(path, "w")) {
            const auto ms = [&](Clock::time_point t) {
                return std::chrono::duration<double, std::milli>(t - zero).count();
            };
            const double per_ms = static_cast<double>(__rdtsc() - zero_cycles) / ms(Clock::now());
            for (const Event& e : events)
                std::fprintf(f, "%s\t%d\t%.3f\t%.3f\t%.3f\n", e.name, e.thread, ms(e.start), ms(e.end),
                             static_cast<double>(e.cycles) / per_ms);
            std::fclose(f);
        }
        if (FILE* f = std::fopen((std::string(path) + ".mem").c_str(), "w")) {
            for (const auto& [name, m] : memory)
                std::fprintf(f, "%-16s %5zu blocks, %8.1f MB fresh, %8.1f MB reused\n", name.c_str(), m.count,
                             static_cast<double>(m.fresh) / 1e6, static_cast<double>(m.reused) / 1e6);
            std::fclose(f);
        }
    }
};
Log g_log;
thread_local int t_thread = -1;
thread_local const char* t_span = "-";
}  // namespace

Span::Span(const char* name) noexcept
    : name_(name), outer_(t_span), start_(Clock::now()), cycles_(cycles_so_far()) {
    t_span = name;
}

void allocated(std::size_t bytes, bool fresh) noexcept {
    std::scoped_lock lock(g_log.mutex);
    auto& m = g_log.memory[t_span];
    (fresh ? m.fresh : m.reused) += bytes;
    ++m.count;
}

Span::~Span() {
    t_span = outer_;
    const auto end = Clock::now();
    const unsigned long long cycles = cycles_so_far() - cycles_;
    std::scoped_lock lock(g_log.mutex);
    if (t_thread < 0) t_thread = g_log.threads++;
    g_log.events.push_back({name_, t_thread, start_, end, cycles});
}
}  // namespace furl::trace
#endif
