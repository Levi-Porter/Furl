// The suffix sorter behind bwt::forward for large blocks. Very repetitive ones are left to compact_sort().
#pragma once

#include <cstddef>
#include <cstdint>

namespace furl::bwt::detail {

inline constexpr unsigned kMaxThreads = 16;  // that work on one block

// Bytes of page-aligned memory that a sort of n characters by so many threads needs.
[[nodiscard]] std::size_t two_stage_memory(std::size_t n, unsigned threads) noexcept;

// Writes the transform as described for bwt::forward, except that empty pieces keep what `starts` holds.
// Returns false if the text would take too long or too much memory; `out` and `starts` are garbage then.
// n is at least 2.
[[nodiscard]] bool two_stage(const std::uint8_t* text, std::size_t n, std::uint8_t* out,
                             std::uint32_t* starts, unsigned lanes, std::byte* memory);

// The same by several threads.
class SharedSort {
  public:
    SharedSort(const std::uint8_t* text, std::size_t n, std::uint8_t* out, std::uint32_t* starts,
               unsigned lanes, std::byte* memory, unsigned threads);
    ~SharedSort();
    SharedSort(const SharedSort&) = delete;
    SharedSort& operator=(const SharedSort&) = delete;

    // Takes part until there is nothing left to do for this thread. The transform is complete when all calls
    // have returned, and there was at least one.
    void work() noexcept;
    [[nodiscard]] bool succeeded() const noexcept;

  private:
    struct State;
    State* state_;
};

}  // namespace furl::bwt::detail
