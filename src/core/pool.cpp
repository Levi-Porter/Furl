#include "core/pool.hpp"

#include <windows.h>

#include "core/per_thread.hpp"

namespace furl {
namespace {
thread_local const Pool* t_pool = nullptr;
}

Pool::Pool(unsigned threads) {
    workers_.reserve(threads);
    for (unsigned i = 0; i < std::max(threads, 1u); ++i)
        workers_.emplace_back([this](std::stop_token stop) { work(stop); });
}

Pool::~Pool() {
    for (auto& w : workers_) w.request_stop();
    wake_.notify_all();
}

bool detail::call_with_disk(void (*f)(void*), void* x) {
    __try {
        f(x);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER
                                                              : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

bool Pool::on_worker() const noexcept {
    return t_pool == this;
}

void Pool::submit(Priority priority, std::move_only_function<void()> task) {
    {
        std::scoped_lock lock(mutex_);
        queues_[static_cast<int>(priority)].push_back(std::move(task));
    }
    wake_.notify_one();
}

void Pool::work(std::stop_token stop) {
    t_pool = this;
    while (true) {
        std::move_only_function<void()> task;
        {
            std::unique_lock lock(mutex_);
            const auto ready = [this] {
                for (const auto& q : queues_)
                    if (!q.empty()) return true;
                return false;
            };
            if (!wake_.wait(lock, stop, ready)) break;
            for (int p = 3; p >= 0; --p) {
                if (queues_[p].empty()) continue;
                task = std::move(queues_[p].front());
                queues_[p].pop_front();
                break;
            }
        }
        task();
    }
    memory::leave();
    PerThreadBase::empty_all();
}

void trim_memory(Pool& pool) {
    for (void* piece : memory::drain()) {
        const auto release = [piece] { memory::release(piece); };
        try {
            pool.submit(Priority::background, release);
        } catch (...) {  // no memory for that: then now
            release();
        }
    }
}

}  // namespace furl
