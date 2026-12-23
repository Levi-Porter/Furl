// Agenda under stress: tasks, teams and short tasks that fail in every place, that use the pool themselves,
// with allocations that fail, and with one agenda used again and again. agenda.exe seconds seed [reuse]
#include "core/agenda.hpp"
#include <windows.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <new>
#include <random>
#include <string>
#include <thread>
#include "core/topology.hpp"
std::atomic<long long> g_count{0}, g_fails{-1};
void* get(size_t n, size_t align) {
    if (g_count.fetch_add(1, std::memory_order_relaxed) == g_fails.load(std::memory_order_relaxed))
        throw std::bad_alloc();
    void* p = align > 16 ? _aligned_malloc(n ? n : 1, align) : malloc(n ? n : 1);
    if (!p) throw std::bad_alloc();
    return p;
}
void* operator new(size_t n) {
    return get(n, 0);
}
void* operator new(size_t n, std::align_val_t a) {
    return get(n, (size_t)a);
}
void operator delete(void* p) noexcept {
    free(p);
}
void operator delete(void* p, size_t) noexcept {
    free(p);
}
void operator delete(void* p, std::align_val_t a) noexcept {
    (size_t)a > 16 ? _aligned_free(p) : free(p);
}
void operator delete(void* p, size_t, std::align_val_t a) noexcept {
    (size_t)a > 16 ? _aligned_free(p) : free(p);
}

using namespace furl;
std::atomic<long long> g_round{0}, g_since{0};
int g_bad = 0;
void bad(const std::string& what) {
    printf("round %lld: %s\n", (long long)g_round, what.c_str());
    fflush(stdout);
    if (++g_bad > 20) _Exit(1);
}
struct Count {
    std::atomic<int> tasks{0}, begun{0}, worked{0}, ended{0}, alive{0}, inside{0}, late{0};
};
struct Plan {
    int throw_task = -1, throw_begin = -1, throw_work = -1, throw_end = -1, throw_short = -1;
    bool nested = false, disk = false;
};
struct Oops {};
void trouble(bool disk) {
    if (disk) {
        ULONG_PTR a[3] = {0, 0, 0xC000009C};
        RaiseException(EXCEPTION_IN_PAGE_ERROR, 0, 3, a);
    }
    throw Oops{};
}
bool rng_bit(size_t x) {
    return x * 2654435761u >> 16 & 1;
}
class T final : public Agenda::Team {
  public:
    T(Agenda& a, Pool& p, Count& c, const Plan& plan, int id, int portions, bool big)
        : a_(a), p_(p), c_(c), plan_(plan), id_(id), left_(portions), portions_(portions), big_(big) {
        ++c_.alive;
    }
    ~T() override { --c_.alive; }
    size_t memory() const noexcept override { return big_ ? size_t{1} << 40 : 5 << 20; }
    void begin() override {
        if (began_.exchange(true)) bad("begun twice");
        if (id_ == plan_.throw_begin) trouble(plan_.disk);
        if (plan_.nested) p_.each(5, Priority::urgent, [&](usize) { ++c_.worked; });
        ++c_.begun;
        ready_ = true;
    }
    void work() override {
        if (!ready_) bad("work before begin is through");
        if (over_) bad("work after end");
        ++in_;
        for (int k; (k = left_.fetch_sub(1)) > 0;) {
            if (id_ == plan_.throw_work && k == portions_ / 2 + 1) {
                --in_;
                trouble(plan_.disk);
            }
            ++c_.worked;
            if (k % 5 == 0) std::this_thread::yield();
        }
        --in_;
    }
    void end() override {
        if (in_) bad("end while others are at work");
        if (over_.exchange(true)) bad("ended twice");
        if (id_ == plan_.throw_end) trouble(plan_.disk);
        ++c_.ended;
        a_.add([&c = c_, &plan = plan_, id = id_] {
            if (id == plan.throw_short) trouble(plan.disk);
            ++c.tasks;
        });
    }

  private:
    Agenda& a_;
    Pool& p_;
    Count& c_;
    const Plan& plan_;
    int id_;
    std::atomic<int> left_, in_{0};
    int portions_;
    bool big_;
    std::atomic<bool> began_{false}, ready_{false}, over_{false};
};
int main(int argc, char** argv) {
    const double seconds = atof(argv[1]);
    std::mt19937_64 rng(atoll(argv[2]));
    const bool reuse = argc > 3;
    std::thread watch([] {
        for (;;) {
            Sleep(100);
            const auto s = g_since.load();
            if (s && GetTickCount64() - s > 5000) {
                printf("HANGS in round %lld\n", (long long)g_round);
                fflush(stdout);
                if (IsDebuggerPresent()) DebugBreak();
                _Exit(3);
            }
        }
    });
    watch.detach();
    printf("%zu caches\n", cache_groups().size());
    const auto start = std::chrono::steady_clock::now();
    long long failed = 0, fine = 0, no_memory = 0;
    while (std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() < seconds) {
        ++g_round;
        const unsigned threads = 1 + (unsigned)(rng() % 12);
        Pool pool(threads);
        auto agenda = std::make_unique<Agenda>(pool);
        for (int again = 0; again < (reuse ? 3 : 1); ++again) {
            Count c;
            Plan plan;
            const int n = (int)(rng() % 20), teams = (int)(rng() % 4), portions = 1 + (int)(rng() % 60),
                      all = n * teams;
            plan.nested = rng() % 4 == 0;
            plan.disk = rng() % 3 == 0;
            bool expect = false;
            const auto some = [&](int& what, int most) {
                if (most && rng() % 6 == 0) what = (int)(rng() % most), expect = true;
            };
            some(plan.throw_task, n), some(plan.throw_begin, all), some(plan.throw_work, all),
                some(plan.throw_end, all), some(plan.throw_short, all);
            const bool starve = rng() % 3 == 0;
            g_since = GetTickCount64();
            std::string how = "fine";
            g_count = 0;
            if (starve) g_fails = (long long)(rng() % (20 + all * 6 + n * 3));
            try {
                agenda->run((usize)n, [&](usize i) {
                    if ((int)i == plan.throw_task) trouble(plan.disk);
                    if (plan.nested) pool.each(7, Priority::urgent, [&](usize) { ++c.worked; });
                    for (int k = 0; k < teams; ++k)
                        agenda->add(std::make_unique<T>(*agenda, pool, c, plan, (int)i * teams + k, portions,
                                                        rng_bit(i + (usize)k)));
                    agenda->add([&c] { ++c.tasks; });
                    ++c.tasks;
                });
            } catch (const Oops&) {
                how = "oops";
            } catch (const DiskFailed&) {
                how = "disk";
            } catch (const std::bad_alloc&) {
                how = "memory";
            } catch (...) {
                how = "something else";
            }
            g_fails = -1;
            g_since = 0;
            if (how == "fine") {
                ++fine;
                if (expect) bad("an error has got lost");
                if (c.tasks != 2 * n + all)
                    bad("tasks: " + std::to_string(c.tasks) + " instead of " + std::to_string(2 * n + all));
                if (c.begun != all || c.ended != all)
                    bad("teams: " + std::to_string(c.begun) + " begun and " + std::to_string(c.ended) +
                        " ended of " + std::to_string(all));
                if (c.alive) bad(std::to_string(c.alive) + " teams are still there");
            } else {
                how == "memory" ? ++no_memory : ++failed;
                if (!expect && !starve) bad("an error out of nowhere: " + how);
                if (reuse) continue;
                agenda.reset();  // may still hold what was not begun, which refers to `c`
                if (c.alive) bad(std::to_string(c.alive) + " teams have leaked");
            }
        }
        agenda.reset();
    }
    printf("%lld rounds: %lld fine, %lld failed on purpose, %lld without memory; %d problems\n",
           (long long)g_round, fine, failed, no_memory, g_bad);
    fflush(stdout);
    _Exit(g_bad != 0);
}
