// Small helpers shared by the executable filter.
#pragma once

#include <immintrin.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>

#if defined(_MSC_VER) && !defined(__clang__)
#define FURL_INLINE __forceinline
#define FURL_NOINLINE __declspec(noinline)
#else
#define FURL_INLINE inline __attribute__((always_inline))
#define FURL_NOINLINE __attribute__((noinline))
#endif

namespace furl::exe::detail {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i8 = std::int8_t;
using i32 = std::int32_t;
using i64 = std::int64_t;

template <class T>
FURL_INLINE T load(const void* p) noexcept {
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}
template <class T>
FURL_INLINE void store(void* p, T v) noexcept {
    std::memcpy(p, &v, sizeof v);
}

// Fibonacci hashing: the top `bits` bits of a multiplicative hash.
FURL_INLINE u32 hash(u64 x, unsigned bits) noexcept {
    return static_cast<u32>((x * 0x9E3779B97F4A7C15ull) >> (64 - bits));
}

// Number of significant bits, 0 for 0.
FURL_INLINE unsigned bit_width(u32 x) noexcept {
    return static_cast<unsigned>(std::bit_width(x));
}

// All ones for true. For choices that depend on unpredictable data: compilers like to turn ?: into branches.
FURL_INLINE u32 mask(bool b) noexcept {
    return 0u - u32{b};
}
FURL_INLINE u32 select(u32 mask, u32 yes, u32 no) noexcept {
    return no ^ ((no ^ yes) & mask);
}

// Growing storage that is never cleared, so memory that is not used is never touched.
template <class T>
class Buffer {
  public:
    [[nodiscard]] T* data() noexcept { return data_.get(); }
    [[nodiscard]] const T* data() const noexcept { return data_.get(); }
    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }
    // Makes room for `size` elements and keeps the first `used`.
    void grow(std::size_t size, std::size_t used) {
        if (size <= capacity_) return;
        const std::size_t capacity = size + size / 2;
        auto larger = std::make_unique_for_overwrite<T[]>(capacity);
        if (used) std::memcpy(larger.get(), data_.get(), used * sizeof(T));
        data_ = std::move(larger);
        capacity_ = capacity;
    }

  private:
    std::unique_ptr<T[]> data_;
    std::size_t capacity_ = 0;
};

}  // namespace furl::exe::detail
