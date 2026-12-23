// Hands big blocks of memory from one stage of the work to the next.
//
// Fresh memory is expensive: the system has to find, clear and map every page when it is first touched, and
// to take all of them apart in the end. That can cost more than the work done on them, so blocks are kept and
// reused.
#pragma once

#include <cstddef>
#include <memory>
#include <mutex>
#include <vector>

namespace furl::memory {

inline constexpr std::size_t kBig = std::size_t{64} << 10;  // smaller requests go to the normal heap

// Aligned to 64 bytes, contents undefined. Throws std::bad_alloc.
[[nodiscard]] void* take(std::size_t bytes);
// `bytes` as passed to take().
void give(void* p, std::size_t bytes) noexcept;
// Returns what nobody uses to the system: at once, or block by block as the caller likes, which allows
// several threads to share the work.
void trim() noexcept;
[[nodiscard]] std::vector<void*> drain();
void release(void* drained) noexcept;

// While one of these lives, what the calling thread gives back goes to the system at once. For memory that
// nobody is going to need again: threads that are busy anyway then share the cost, instead of one paying it
// in the end.
class Goodbye {
  public:
    Goodbye() noexcept;
    ~Goodbye();
    Goodbye(const Goodbye&) = delete;
    Goodbye& operator=(const Goodbye&) = delete;

  private:
    bool before_;
};

struct Usage {
    std::size_t in_use = 0, kept = 0, peak = 0;  // bytes; peak of both together
};
[[nodiscard]] Usage usage() noexcept;

}  // namespace furl::memory

namespace furl {

// Working memory for tasks: as many objects as tasks run at the same time, rather than one per thread, and no
// more than there are tasks left to use them.
template <class T>
class Stock {
  public:
    // Announces that take() will be called `tasks` more times.
    void expect(std::size_t tasks) noexcept {
        const std::scoped_lock lock(mutex_);
        expected_ += tasks;
    }

    class Lease {
      public:
        Lease(Stock& from, std::unique_ptr<T> what) noexcept : from_(&from), what_(std::move(what)) {}
        Lease(Lease&&) noexcept = default;
        Lease& operator=(Lease&&) = delete;
        ~Lease() {
            if (what_) from_->put(std::move(what_));
        }
        T& operator*() noexcept { return *what_; }
        T* operator->() noexcept { return what_.get(); }

      private:
        Stock* from_;
        std::unique_ptr<T> what_;
    };

    [[nodiscard]] Lease take() {
        std::unique_ptr<T> x;
        {
            const std::scoped_lock lock(mutex_);
            if (expected_) --expected_;
            if (!free_.empty()) {
                x = std::move(free_.back());  // the last one returned is the one most likely in the cache
                free_.pop_back();
            }
        }
        return Lease(*this, x ? std::move(x) : std::make_unique<T>());
    }

  private:
    void put(std::unique_ptr<T> x) noexcept {
        {
            const std::scoped_lock lock(mutex_);
            if (free_.size() < expected_) {
                try {
                    free_.push_back(std::move(x));
                    return;
                } catch (...) {
                }
            }
        }
        const memory::Goodbye last;
        x.reset();
    }
    std::mutex mutex_;
    std::vector<std::unique_ptr<T>> free_;
    std::size_t expected_ = 0;
};

}  // namespace furl
