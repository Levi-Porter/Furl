// A small thread pool with priorities and a blocking parallel loop.
#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <type_traits>
#include <vector>

#include "core/base.hpp"

namespace furl {

// Higher runs first. Long tasks get high priorities so that they do not end up alone at the end of a job.
enum class Priority : int { background = 0, normal = 1, high = 2, urgent = 3 };

// Thrown when memory that stands for a file could not be read or written because the disk failed.
struct DiskFailed {};

namespace detail {
bool call_with_disk(void (*f)(void*), void* x);
}
// Calls f() and turns the operating system's exception for such failures into DiskFailed. What f() was in the
// middle of is abandoned without running destructors.
template <class F>
void run_with_disk(F&& f) {
    if (!detail::call_with_disk([](void* x) { (*static_cast<std::remove_reference_t<F>*>(x))(); },
                                const_cast<void*>(static_cast<const void*>(std::addressof(f)))))
        throw DiskFailed{};
}

class Pool {
  public:
    explicit Pool(unsigned threads);
    ~Pool();
    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;

    [[nodiscard]] unsigned size() const noexcept { return static_cast<unsigned>(workers_.size()); }

    void submit(Priority priority, std::move_only_function<void()> task);

    // Calls body(i) for i in [0, n) on the pool's threads and, when called from one of them, on the caller as
    // well. Returns when all calls are done; the first exception is rethrown here.
    template <class Body>
    void each(usize n, Priority priority, Body&& body) {
        if (n == 0) return;
        const bool inside = on_worker();
        if (n == 1 && inside) {
            body(usize{0});
            return;
        }
        struct Shared {
            std::atomic<usize> next{0};
            std::atomic<usize> left;
            std::mutex mutex;
            std::exception_ptr error;
        };
        auto shared = std::make_shared<Shared>();
        shared->left = n;
        auto run = [shared, n, &body] {
            usize done = 0;
            for (usize i; (i = shared->next.fetch_add(1, std::memory_order_relaxed)) < n; ++done) {
                try {
                    run_with_disk([&] { body(i); });
                } catch (...) {
                    std::scoped_lock lock(shared->mutex);
                    if (!shared->error) shared->error = std::current_exception();
                }
            }
            if (done && shared->left.fetch_sub(done, std::memory_order_acq_rel) == done)
                shared->left.notify_all();
        };
        submit_all(priority, std::min<usize>(n - (inside ? 1 : 0), size()), run);
        if (inside) run();
        for (usize left; (left = shared->left.load(std::memory_order_acquire)) != 0;) shared->left.wait(left);
        if (shared->error) std::rethrow_exception(shared->error);
    }

    // The same for a few long tasks, one by one, so that more urgent work of others comes in between. Not for
    // callers from the pool.
    template <class Body>
    void each_apart(usize n, Priority priority, Body&& body) {
        if (n == 0) return;
        struct Shared {
            std::atomic<usize> next{0}, left;
            std::mutex mutex;
            std::exception_ptr error;
        };
        const auto shared = std::make_shared<Shared>();
        shared->left = n;
        submit_all(priority, n, [shared, &body] {
            try {
                run_with_disk([&] { body(shared->next.fetch_add(1, std::memory_order_relaxed)); });
            } catch (...) {
                std::scoped_lock lock(shared->mutex);
                if (!shared->error) shared->error = std::current_exception();
            }
            if (shared->left.fetch_sub(1, std::memory_order_acq_rel) == 1) shared->left.notify_all();
        });
        for (usize left; (left = shared->left.load(std::memory_order_acquire)) != 0;) shared->left.wait(left);
        if (shared->error) std::rethrow_exception(shared->error);
    }

  private:
    // All of them or, when memory runs out, none: whoever submits them lends them things that only live until
    // they end.
    template <class Task>
    void submit_all(Priority priority, usize count, const Task& task) {
        {
            std::scoped_lock lock(mutex_);
            auto& queue = queues_[static_cast<int>(priority)];
            const usize before = queue.size();
            try {
                for (usize i = 0; i < count; ++i) queue.emplace_back(task);
            } catch (...) {
                while (queue.size() > before) queue.pop_back();
                throw;
            }
        }
        for (usize i = 0; i < count; ++i) wake_.notify_one();
    }
    [[nodiscard]] bool on_worker() const noexcept;
    void work(std::stop_token stop);

    std::mutex mutex_;
    std::condition_variable_any wake_;
    std::deque<std::move_only_function<void()>> queues_[4];
    std::vector<std::jthread> workers_;
};

// Gives unused memory back to the system without waiting for it: the pool does it as soon as it has nothing
// better to do, at the latest before it ends.
void trim_memory(Pool& pool);

}  // namespace furl
