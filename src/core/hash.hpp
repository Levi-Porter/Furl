// Fast 64-bit content hash for finding damage and duplicates (not a cryptographic hash).
//
// Content is hashed in leaves of 1 MB whose results are hashed again, so big files can be hashed by many
// threads.
#pragma once

#include <vector>

#include "core/base.hpp"

namespace furl {

inline constexpr usize kHashLeaf = usize{1} << 20;

// Hash of one leaf (any size, though normally at most kHashLeaf).
[[nodiscard]] u64 hash_leaf(ByteSpan data, u64 seed = 0) noexcept;

// Hash of a file from the hashes of its leaves.
[[nodiscard]] u64 hash_combine(std::span<const u64> leaves, u64 size) noexcept;

// Both steps at once.
[[nodiscard]] u64 hash_bytes(ByteSpan data);

}  // namespace furl
