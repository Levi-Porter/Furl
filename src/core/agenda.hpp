// The order of work for a job whose tasks lead to further tasks. No thread waits as long as there is anything
// to do, and there are no phases that would end with everybody waiting for the last one.
#pragma once

#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include "core/pool.hpp"

namespace furl {

class Agenda {
  public:
    // Something that several threads do together, all of them near the same cache.
    class Team {
      public:
        virtual ~Team() = default;
        // Whether two of them would be too much for one cache.
        [[nodiscard]] virtual bool large() const noexcept = 0;
        virtual void begin() = 0;  // one thread, before all others
        virtual void
        work() = 0;  // any number of threads, each at any time; returns when there is nothing left to begin
        virtual void end() = 0;  // one thread, when all have returned
    };

    explicit Agenda(Pool& pool);

    // Runs body(i) for i in [0, n), the long tasks, begun in this order, and everything they add. Returns
    // when all is done. After the first exception nothing new is begun; it is rethrown in the end. A small
    // job is done sooner by few threads than all of them can be woken.
    void run(usize n, std::function<void(usize)> body, usize threads = ~usize{0});

    // To be called by tasks. Both come after the long tasks: first the short ones, which are the end of
    // something and set memory free, then teams.
    void add(std::unique_ptr<Team> team);
    void add(std::move_only_function<void()> short_task);

  private:
    struct Running {
        std::unique_ptr<Team> team;
        unsigned inside = 0;
    };
    struct Cache {
        std::shared_ptr<Running> open;  // the team that can be joined
        bool full = false;              // a large one is there
    };

    void work();
    // Calls f() without the lock; exceptions end up in error_.
    template <class F>
    void perform(std::unique_lock<std::mutex>& lock, F&& f);
    // False if there is no team for a thread near this cache.
    bool join_team(std::unique_lock<std::mutex>& lock, usize cache);

    Pool& pool_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::function<void(usize)> body_;
    usize next_ = 0, count_ = 0;
    std::deque<std::unique_ptr<Team>> teams_;
    std::deque<std::move_only_function<void()>> short_;
    std::vector<Cache> caches_;
    usize busy_ = 0;  // threads that are doing something and may add to the agenda
    std::exception_ptr error_;
};

}  // namespace furl
