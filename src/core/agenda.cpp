#include "core/agenda.hpp"

#include <windows.h>

#include <algorithm>
#include <utility>

#include "core/topology.hpp"

namespace furl {
namespace {

// Which of the caches this thread is using at the moment.
[[nodiscard]] usize cache_here() noexcept {
    PROCESSOR_NUMBER here;
    GetCurrentProcessorNumberEx(&here);
    const auto& all = cache_groups();
    for (usize i = 0; i < all.size(); ++i)
        if (all[i].group == here.Group && all[i].mask >> here.Number & 1) return i;
    return 0;
}

}  // namespace

Agenda::Agenda(Pool& pool) : pool_(pool), caches_(cache_groups().size()) {
    for (usize i = 0; i < caches_.size(); ++i) caches_[i].room = cache_groups()[i].bytes / 3 * 2;
}

void Agenda::run(usize n, std::function<void(usize)> body, usize threads) {
    body_ = std::move(body);
    next_ = 0;
    count_ = n;
    // What was not begun because of an error must not turn up in the next job: it refers to things of this
    // one.
    const auto forget_the_rest = [this] {
        teams_.clear();
        short_.clear();
        for (Cache& c : caches_) {
            c.teams.clear();
            c.taken = 0;
        }
    };
    try {
        pool_.each(std::min<usize>(threads, pool_.size()), Priority::normal, [this](usize) { work(); });
    } catch (...) {
        forget_the_rest();
        error_ = nullptr;
        throw;
    }
    if (!error_) return;
    forget_the_rest();
    std::rethrow_exception(std::exchange(error_, nullptr));
}

void Agenda::add(std::unique_ptr<Team> team) {
    {
        const std::scoped_lock lock(mutex_);
        teams_.push_back(std::move(team));
    }
    wake_.notify_all();
}

void Agenda::add(std::move_only_function<void()> short_task) {
    {
        const std::scoped_lock lock(mutex_);
        short_.push_back(std::move(short_task));
    }
    wake_.notify_one();
}

template <class F>
void Agenda::perform(std::unique_lock<std::mutex>& lock, F&& f) {
    ++busy_;
    lock.unlock();
    std::exception_ptr e;
    try {
        run_with_disk(f);
    } catch (...) {
        e = std::current_exception();
    }
    lock.lock();
    if (e && !error_) error_ = e;
    if (--busy_ == 0 || e) wake_.notify_all();
}

bool Agenda::begin_team(std::unique_lock<std::mutex>& lock, usize cache) {
    if (teams_.empty()) return false;
    Cache& here = caches_[cache];
    const usize memory = teams_.front()->memory();
    if (here.taken && here.taken + memory > here.room) return false;
    const auto team = std::make_shared<Running>(std::move(teams_.front()), memory);
    teams_.pop_front();
    here.teams.push_back(team);
    here.taken += memory;
    bool ready = false;
    perform(lock, [&] {
        const StayNear near_cache(cache_groups()[cache]);
        team->team->begin();
        ready = true;
    });
    if (!ready) return true;
    team->open = true;
    if (waiting_) wake_.notify_all();
    take_part(lock, cache, team);
    return true;
}

bool Agenda::join_team(std::unique_lock<std::mutex>& lock, usize cache) {
    std::shared_ptr<Running> best;
    for (const auto& t : caches_[cache].teams)
        if (t->open && (!best || t->inside < best->inside)) best = t;
    if (!best) return false;
    take_part(lock, cache, best);
    return true;
}

void Agenda::take_part(std::unique_lock<std::mutex>& lock, usize cache,
                       const std::shared_ptr<Running>& team) {
    ++team->inside;
    perform(lock, [&] {
        const StayNear near_cache(cache_groups()[cache]);
        team->team->work();
    });
    team->open = false;  // nothing left to begin
    if (--team->inside) return;
    if (!error_) perform(lock, [&] { team->team->end(); });
    perform(lock, [&] { team->team.reset(); });  // without the lock: it may have a lot of memory to give back
    Cache& here = caches_[cache];
    std::erase(here.teams, team);
    here.taken -= team->memory;
    if (waiting_) wake_.notify_all();
}

void Agenda::work() {
    std::unique_lock lock(mutex_);

    for (;;) {
        if (!error_) {
            const usize cache = cache_here();
            if (begin_team(lock, cache)) continue;
            if (!short_.empty()) {
                auto task = std::move(short_.front());
                short_.pop_front();
                perform(lock, task);
                continue;
            }
            if (next_ < count_) {
                const usize i = next_++;
                perform(lock, [&] { body_(i); });
                continue;
            }
            if (join_team(lock, cache)) continue;
        }
        if (busy_ == 0) return;
        ++waiting_;
        wake_.wait(lock);
        --waiting_;
    }
}

}  // namespace furl
