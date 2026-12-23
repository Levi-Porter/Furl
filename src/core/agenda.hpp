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
    // Something that keeps a good part of a cache busy, and that several threads near it can do together.
    class Team {
      public:
        virtual ~Team() = default;
        [[nodiscard]] virtual usize memory() const noexcept = 0;  // bytes that it goes through at random
        virtual void begin() = 0;                                 // one thread, before all others
        virtual void
        work() = 0;  // any number of threads, each at any time; returns when there is nothing left to begin
        virtual void end() = 0;  // one thread, when all have returned
    };

    explicit Agenda(Pool& pool);

    // Runs body(i) for i in [0, n), the long tasks, begun in this order, and everything they add. Returns
    // when all is done. After the first exception nothing new is begun; it is rethrown in the end. A small
    // job is done sooner by few threads than all of them can be woken.
    void run(usize n, std::function<void(usize)> body, usize threads = ~usize{0});

    // To be called by tasks. A team is begun by one thread as soon as there is room for it in a cache: more
    // of them at a time would only make each other wait for the memory. Short tasks come next, they are the
    // end of something and set memory free, and then the long ones. When nothing else is left, threads join
    // the teams.
    void add(std::unique_ptr<Team> team);
    void add(std::move_only_function<void()> short_task);

  private:
    struct Running {
        std::unique_ptr<Team> team;
        usize memory = 0;
        unsigned inside = 0;
        bool open = false;  // ready for others, and there is something left to begin
    };
    struct Cache {
        std::vector<std::shared_ptr<Running>> teams;
        usize taken = 0, room = 0;  // bytes
    };

    void work();
    // Calls f() without the lock; exceptions end up in error_.
    template <class F>
    void perform(std::unique_lock<std::mutex>& lock, F&& f);
    // False if there is no team that a thread near this cache can begin or join.
    bool begin_team(std::unique_lock<std::mutex>& lock, usize cache);
    bool join_team(std::unique_lock<std::mutex>& lock, usize cache);
    void take_part(std::unique_lock<std::mutex>& lock, usize cache, const std::shared_ptr<Running>& team);

    Pool& pool_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::function<void(usize)> body_;
    usize next_ = 0, count_ = 0;
    std::deque<std::unique_ptr<Team>> teams_;
    std::deque<std::move_only_function<void()>> short_;
    std::vector<Cache> caches_;
    usize busy_ = 0;     // threads that are doing something and may add to the agenda
    usize waiting_ = 0;  // threads that have found nothing to do
    std::exception_ptr error_;
};

}  // namespace furl
