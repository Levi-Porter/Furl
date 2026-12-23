// Text in UTF-16 becomes UTF-8: half the bytes, and the same words and contexts as in all other text.
//
// Windows and its programs write UTF-16 in scripts, setup files, logs and exported tables. A piece of an
// archive may hold several files of any kind, and begin in the middle of a letter. So the result says in
// front which stretches of it are which: how many there are, then for each one how many bytes stay as they
// are and how many letters follow them. What comes behind the last one stays as it is, too.
#pragma once

#include <vector>

#include "core/base.hpp"

namespace furl::text {

// Largest output of narrow() for n bytes.
[[nodiscard]] constexpr usize narrow_bound(usize n) noexcept {
    return 2 * n + 64;
}
// Returns the size of the result, or 0 if there is no UTF-16 in it or nothing to gain. `runs` is working
// space. `in` must be readable kSlack bytes past its end.
[[nodiscard]] usize narrow(ByteSpan in, u8* out, std::vector<u32>& runs);

// Restores exactly out_size bytes and never writes past them; false when damaged.
[[nodiscard]] bool widen(ByteSpan in, u8* out, usize out_size) noexcept;

}  // namespace furl::text
