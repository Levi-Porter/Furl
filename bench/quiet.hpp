// Pins the calling thread to one core and parks a spinning thread on the core's other hardware thread, so
// that single-thread timings are not disturbed by whatever else the PC is doing.
#pragma once

#include <windows.h>

#include <immintrin.h>

#include <atomic>
#include <thread>

namespace furl::bench {

class QuietCore {
  public:
    explicit QuietCore(unsigned core = 5) {
        SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
        old_ = SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << (2 * core));
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        sibling_ = std::thread([this, core] {
            SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << (2 * core + 1));
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
            while (!stop_.load(std::memory_order_relaxed)) _mm_pause();
        });
    }
    ~QuietCore() {
        stop_ = true;
        sibling_.join();
        if (old_) SetThreadAffinityMask(GetCurrentThread(), old_);
    }
    QuietCore(const QuietCore&) = delete;
    QuietCore& operator=(const QuietCore&) = delete;

  private:
    std::atomic<bool> stop_{false};
    std::thread sibling_;
    DWORD_PTR old_ = 0;
};

}  // namespace furl::bench
