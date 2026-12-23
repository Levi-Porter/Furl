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

Agenda::Agenda(Pool& pool) : pool_(pool), caches_(cache_groups().size()) {}

void Agenda::run(usize n, std::function<void(usize)> body, usize threads) {
    body_ = std::move(body);
    next_ = 0;
    count_ = n;
    // What was not begun because of an error must not turn up in the next job: it refers to things of this
    // one.
    const auto forget_the_rest = [this] {
        teams_.clear();
        short_.clear();
        for (Cache& c : caches_) c = {};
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

bool Agenda::join_team(std::unique_lock<std::mutex>& lock, usize cache) {
    Cache& here = caches_[cache];
    std::shared_ptr<Running> team = here.open;
    if (!team) {
        if (teams_.empty() || here.full) return false;
        team = std::make_shared<Running>();
        team->team = std::move(teams_.front());
        teams_.pop_front();
        here.full = team->team->large();
        bool ready = false;
        perform(lock, [&] {
            const StayNear near_cache(cache_groups()[cache]);
            team->team->begin();
            ready = true;
        });
        if (!ready) return true;
        here.open = team;
        wake_.notify_all();
    }
    ++team->inside;
    perform(lock, [&] {
        const StayNear near_cache(cache_groups()[cache]);
        team->team->work();
    });
    if (here.open == team) here.open.reset();  // nothing left to begin
    if (--team->inside) return true;
    const bool large = team->team->large();
    if (!error_) perform(lock, [&] { team->team->end(); });
    perform(lock, [&] { team->team.reset(); });  // without the lock: it may have a lot of memory to give back
    if (large) here.full = false;
    wake_.notify_all();
    return true;
}

void Agenda::work() {
    std::unique_lock lock(mutex_);
    for (;;) {
        if (!error_) {
            if (next_ < count_) {
                const usize i = next_++;
                perform(lock, [&] { body_(i); });
                continue;
            }
            if (!short_.empty()) {
                auto task = std::move(short_.front());
                short_.pop_front();
                perform(lock, task);
                continue;
            }
            if (join_team(lock, cache_here())) continue;
        }
        if (busy_ == 0) return;
        wake_.wait(lock);
    }
}

}  // namespace furl
