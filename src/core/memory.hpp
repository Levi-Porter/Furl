// Hands big blocks of memory from one stage of the work to the next.
//
// Fresh memory is expensive: the system has to find, clear and map every page when it is first touched, and
// to take all of them apart in the end. That can cost more than the work done on them, so blocks are kept and
// reused.
#pragma once

#include <algorithm>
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
// Returns what nobody uses to the system: at once, or piece by piece as the caller likes, which allows
// several threads to share the work.
void trim() noexcept;
[[nodiscard]] std::vector<void*> drain();
void release(void* piece) noexcept;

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

// The same for all that the calling thread is still going to give back, because it is about to end.
void leave() noexcept;

// A stretch of memory that a task uses from its beginning, and the next task again: whatever they do, both
// touch the same pages, which are there already the second time and perhaps even in the cache.
class Arena {
  public:
    Arena() = default;
    ~Arena();
    Arena(const Arena&) = delete;
    Arena& operator=(const Arena&) = delete;

    // While one of these lives, what the calling thread takes comes from the arena, as long as there is room.
    // It is only valid until the end of the Use: nothing that lives longer may take memory meanwhile. What is
    // given back before all that was taken earlier makes room for something else.
    class Use {
      public:
        explicit Use(Arena& arena) noexcept;
        ~Use();
        Use(const Use&) = delete;
        Use& operator=(const Use&) = delete;
    };
    // Suspends the Use of the calling thread, for results that others are going to need.
    class Outside {
      public:
        Outside() noexcept;
        ~Outside();
        Outside(const Outside&) = delete;
        Outside& operator=(const Outside&) = delete;

      private:
        Arena* before_;
    };
    [[nodiscard]] void* take(std::size_t bytes) noexcept;  // null when there is no room
    static bool give(void* block) noexcept;                // false if it is not from an arena

  private:
    struct Head {
        std::size_t none;  // where other blocks have their size
        Arena* arena;
        std::size_t begin, end;
    };
    static constexpr std::size_t kSize = std::size_t{128} << 20;  // of address space
    std::byte* base_ = nullptr;
    std::size_t used_ = 0, there_ = 0;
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
    // Corrects that: no more than so often from now on.
    void expect_at_most(std::size_t tasks) noexcept {
        const std::scoped_lock lock(mutex_);
        expected_ = std::min(expected_, tasks);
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
