// Suffix sorting by induced copying (SA-IS), written for simplicity. The tests compare the library with it:
// it shares no code with either of the sorters there.
#pragma once

#include <cstddef>
#include <cstdint>

namespace furl::bwt::detail {

// Ints of scratch space that suffix_array() needs besides `sa`.
[[nodiscard]] constexpr std::size_t suffix_array_extra(std::size_t n) noexcept {
    return n + 1024;
}

// Fills sa[0, n) with the suffix array of text[0, n) (a virtual sentinel follows, it is not listed).
void suffix_array(const std::uint8_t* text, std::int32_t* sa, std::int32_t n, std::int32_t* extra);

}  // namespace furl::bwt::detail
