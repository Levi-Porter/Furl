// Working memory of which every thread has its own.
#pragma once

#include <optional>
#include <utility>

namespace furl {

// To be used like this: thread_local PerThread<Buffer<u8>> room;
//
// The system lets threads end one at a time and destroys their thread_local objects then. To give back the
// memory of many threads takes a while in this way, so a thread of a Pool empties all of these before it
// ends.
class PerThreadBase {
  public:
    static void empty_all() noexcept {
        while (first_) std::exchange(first_, first_->next_)->empty();
    }

  protected:
    PerThreadBase() = default;
    ~PerThreadBase() = default;
    void enlist() noexcept { next_ = std::exchange(first_, this); }

  private:
    virtual void empty() noexcept = 0;

    static inline thread_local PerThreadBase* first_ = nullptr;
    PerThreadBase* next_ = nullptr;
};

template <class T>
class PerThread final : PerThreadBase {
  public:
    // Made when it is needed for the first time.
    [[nodiscard]] T& operator*() {
        if (!value_) {
            value_.emplace();
            enlist();
        }
        return *value_;
    }

  private:
    void empty() noexcept override { value_.reset(); }

    std::optional<T> value_;
};

}  // namespace furl
