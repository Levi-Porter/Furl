// One background thread that only cares about the newest request: a new one replaces whatever is waiting,
// asks the running one to stop, and never blocks the caller.
#pragma once

#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include "app/ui/host.hpp"

namespace furl::app {

class LatestWorker {
  public:
    // Runs on the worker; what it returns runs on the UI thread, unless a newer request came in meanwhile.
    using Work = std::function<std::function<void()>(std::stop_token)>;

    explicit LatestWorker(Host& host) : host_(host), thread_([this](std::stop_token stop) { loop(stop); }) {}
    ~LatestWorker() {
        cancel();
        thread_.request_stop();
        wake_.notify_all();
    }
    LatestWorker(const LatestWorker&) = delete;
    LatestWorker& operator=(const LatestWorker&) = delete;

    void run(Work work) {
        {
            const std::lock_guard lock(mutex_);
            current_.request_stop();
            waiting_ = std::move(work);
            ++*latest_;
        }
        busy_ = true;
        wake_.notify_all();
    }
    void cancel() {
        const std::lock_guard lock(mutex_);
        current_.request_stop();
        waiting_.reset();
        ++*latest_;
        busy_ = false;
    }
    [[nodiscard]] bool busy() const { return busy_; }

  private:
    void loop(std::stop_token stop) {
        for (;;) {
            Work work;
            unsigned mine = 0;
            std::stop_token one;
            {
                std::unique_lock lock(mutex_);
                if (!wake_.wait(lock, stop, [this] { return waiting_.has_value(); })) return;
                work = std::move(*waiting_);
                waiting_.reset();
                current_ = std::stop_source();
                one = current_.get_token();
                mine = *latest_;
            }
            auto finish = work(one);
            if (!finish) continue;
            host_.post([this, latest = std::weak_ptr(latest_), mine, finish = std::move(finish)] {
                // `latest` doubles as the sign that this object still exists.
                const auto newest = latest.lock();
                if (!newest || *newest != mine) return;
                busy_ = false;
                finish();
            });
        }
    }

    Host& host_;
    std::mutex mutex_;
    std::condition_variable_any wake_;
    std::optional<Work> waiting_;
    std::stop_source current_;
    std::shared_ptr<std::atomic<unsigned>> latest_ = std::make_shared<std::atomic<unsigned>>(0u);
    bool busy_ = false;  // UI thread
    std::jthread thread_;
};

}  // namespace furl::app
