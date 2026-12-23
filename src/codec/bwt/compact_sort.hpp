// A suffix sorter that keeps everything in one plain suffix array. For small blocks, where the tables and
// queues of two_stage() do not pay, and for texts that are too repetitive for it: takes linear time whatever
// the text.
#pragma once

#include <cstddef>
#include <cstdint>

namespace furl::bwt::detail {

[[nodiscard]] std::size_t compact_sort_memory(std::size_t n) noexcept;

// Writes the transform as described for bwt::forward, except that empty pieces keep what `starts` holds.
// `memory` is aligned to 64 bytes. n >= 1. Throws std::bad_alloc: very repetitive texts need some more
// memory.
void compact_sort(const std::uint8_t* text, std::size_t n, std::uint8_t* out, std::uint32_t* starts,
                  unsigned lanes, std::byte* memory);

}  // namespace furl::bwt::detail
