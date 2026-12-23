// A result that a thread of its own works out.
#pragma once

#include <exception>
#include <memory>
#include <optional>
#include <thread>
#include <utility>

namespace furl {

// Something that is made by a thread of its own. std::async does the same, but its state throws in the
// destructor when memory runs out inside of it, and that ends the program.
template <class T>
class Aside {
  public:
    Aside() = default;
    template <class F>
    explicit Aside(F make) : slot_(std::make_unique<Slot>()) {
        thread_ = std::jthread([to = slot_.get(), make = std::move(make)] {
            try {
                to->value.emplace(make());
            } catch (...) {
                to->error = std::current_exception();
            }
        });
    }
    [[nodiscard]] bool valid() const noexcept { return slot_ != nullptr; }
    // Waits for it. Can be called once.
    [[nodiscard]] T get() {
        thread_.join();
        const std::unique_ptr<Slot> slot = std::move(slot_);
        if (slot->error) std::rethrow_exception(slot->error);
        return std::move(*slot->value);
    }

  private:
    struct Slot {
        std::optional<T> value;
        std::exception_ptr error;
    };
    std::unique_ptr<Slot> slot_;
    std::jthread thread_;  // ends before what it writes to
};

}  // namespace furl
