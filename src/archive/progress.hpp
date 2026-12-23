// Calls a ProgressFn at a steady pace from its own thread while the engine works.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

#include "core/base.hpp"
#include "furl/furl.hpp"

namespace furl::archive {

class Reporter {
  public:
    explicit Reporter(const ProgressFn& fn) : fn_(fn), start_(std::chrono::steady_clock::now()) {
        if (fn_) thread_ = std::jthread([this](std::stop_token stop) { run(stop); });
    }
    ~Reporter() { finish(); }

    std::atomic<u64> bytes_total{0}, bytes_done{0}, bytes_packed{0};
    std::atomic<u32> files_total{0}, files_done{0};
    std::atomic<Phase> phase{Phase::scanning};

    void current(std::wstring_view name) {
        if (!fn_) return;
        std::scoped_lock lock(mutex_);
        name_ = name;
    }
    [[nodiscard]] double seconds() const {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - start_).count();
    }
    // Stops the reports; the last one shows the final state.
    void finish() {
        if (!thread_.joinable()) return;
        thread_.request_stop();
        wake_.notify_all();
        thread_.join();
        report();
    }

  private:
    void run(std::stop_token stop) {
        std::unique_lock lock(sleep_);
        while (!stop.stop_requested()) {
            wake_.wait_for(lock, stop, std::chrono::milliseconds(16), [] { return false; });
            if (!stop.stop_requested()) report();
        }
    }
    void report() {
        std::wstring name;
        try {
            std::scoped_lock lock(mutex_);
            name = name_;
        } catch (...) {  // no memory: nobody would catch that here, so the name is left out
        }
        Progress p;
        p.phase = phase;
        p.bytes_total = bytes_total;
        p.bytes_done = std::min<u64>(bytes_done, p.bytes_total ? p.bytes_total : ~u64{0});
        p.bytes_packed = bytes_packed;
        p.files_total = files_total;
        p.files_done = files_done;
        p.seconds = seconds();
        p.current = name;
        fn_(p);
    }

    const ProgressFn& fn_;
    std::chrono::steady_clock::time_point start_;
    std::mutex mutex_, sleep_;
    std::condition_variable_any wake_;
    std::wstring name_;
    std::jthread thread_;
};

}  // namespace furl::archive
