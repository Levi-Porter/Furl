// Small shared vocabulary: integer names, unaligned loads, bit helpers, aligned scratch buffers.
#pragma once

#include <immintrin.h>

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <span>
#include <utility>

#include "core/memory.hpp"

#if defined(_MSC_VER) && !defined(__clang__)
#define FURL_INLINE __forceinline
#define FURL_NOINLINE __declspec(noinline)
#define FURL_ASSUME(x) __assume(x)
#define FURL_INLINE_LAMBDA
#else
#define FURL_INLINE inline __attribute__((always_inline))
#define FURL_NOINLINE __attribute__((noinline))
#define FURL_ASSUME(x) __builtin_assume(x)
#define FURL_INLINE_LAMBDA __attribute__((always_inline))
#endif
#define FURL_LIKELY(...) (__VA_ARGS__) [[likely]]
#define FURL_UNLIKELY(...) (__VA_ARGS__) [[unlikely]]

namespace furl {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i16 = std::int16_t;
using i32 = std::int32_t;
using i64 = std::int64_t;
using usize = std::size_t;

using ByteSpan = std::span<const u8>;

template <class T>
[[nodiscard]] FURL_INLINE T load(const void* p) noexcept {
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}
template <class T>
FURL_INLINE void store(void* p, T v) noexcept {
    std::memcpy(p, &v, sizeof v);
}

// Index of the highest set bit; 0 for 0 and 1.
[[nodiscard]] FURL_INLINE u32 log2_floor(u32 x) noexcept {
    return 31u ^ static_cast<u32>(std::countl_zero(x | 1u));
}

// Bytes past the end of every codec buffer that may be read or written (never relied on for content).
inline constexpr usize kSlack = 64;

// Growable, uninitialised, 64-byte aligned memory. Keeps its capacity so steady state does not allocate.
template <class T>
class Buffer {
  public:
    Buffer() = default;
    explicit Buffer(usize n) { resize(n); }
    Buffer(Buffer&& o) noexcept
        : data_(std::exchange(o.data_, nullptr)),
          size_(std::exchange(o.size_, 0)),
          capacity_(std::exchange(o.capacity_, 0)) {}
    Buffer& operator=(Buffer&& o) noexcept {
        std::swap(data_, o.data_);
        std::swap(size_, o.size_);
        std::swap(capacity_, o.capacity_);
        return *this;
    }
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;
    ~Buffer() { release(); }

    // Contents are lost when it has to grow.
    void resize(usize n) {
        if (n > capacity_) {
            release();
            data_ = static_cast<T*>(memory::take(bytes_for(n)));
            capacity_ = n;
        }
        size_ = n;
    }
    // Contents are kept.
    void grow(usize n) {
        if (n > capacity_) {
            const usize cap = std::max(n, capacity_ + capacity_ / 2);
            T* p = static_cast<T*>(memory::take(bytes_for(cap)));
            if (size_) std::memcpy(p, data_, size_ * sizeof(T));
            const usize keep = size_;
            release();
            data_ = p;
            capacity_ = cap;
            size_ = keep;
        }
        size_ = n;
    }
    void release() noexcept {
        if (data_) memory::give(data_, bytes_for(capacity_));
        data_ = nullptr;
        size_ = capacity_ = 0;
    }

    [[nodiscard]] T* data() noexcept { return data_; }
    [[nodiscard]] const T* data() const noexcept { return data_; }
    [[nodiscard]] usize size() const noexcept { return size_; }
    [[nodiscard]] usize capacity() const noexcept { return capacity_; }
    [[nodiscard]] bool empty() const noexcept { return size_ == 0; }
    T& operator[](usize i) noexcept { return data_[i]; }
    const T& operator[](usize i) const noexcept { return data_[i]; }
    T* begin() noexcept { return data_; }
    T* end() noexcept { return data_ + size_; }
    [[nodiscard]] std::span<T> span() noexcept { return {data_, size_}; }
    [[nodiscard]] std::span<const T> span() const noexcept { return {data_, size_}; }

  private:
    [[nodiscard]] static constexpr usize bytes_for(usize n) noexcept { return n * sizeof(T) + kSlack; }

    T* data_ = nullptr;
    usize size_ = 0;
    usize capacity_ = 0;
};

}  // namespace furl
