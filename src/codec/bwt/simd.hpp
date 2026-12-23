// Small helpers shared by the BWT sources.
#pragma once

#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#pragma warning(disable : 4324)  // padding from alignas is intended
#endif

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

// The hot paths rely on inlining that the compilers would not always do by themselves.
#if defined(_MSC_VER) && !defined(__clang__)
#define FURL_INLINE __forceinline
#define FURL_LAMBDA [[msvc::forceinline]]
#define FURL_NOINLINE __declspec(noinline)
#else
#define FURL_INLINE inline __attribute__((always_inline))
#define FURL_LAMBDA __attribute__((always_inline))
#define FURL_NOINLINE __attribute__((noinline))
#endif

namespace furl::bwt::detail {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i64 = std::int64_t;

template <class T>
FURL_INLINE T load(const void* p) {
    T x;
    std::memcpy(&x, p, sizeof x);
    return x;
}
FURL_INLINE __m256i load256(const void* p) {
    return _mm256_loadu_si256(static_cast<const __m256i*>(p));
}
FURL_INLINE void prefetch(const void* p) {
    _mm_prefetch(static_cast<const char*>(p), _MM_HINT_T0);
}
FURL_INLINE void prefetch_write(const void* p) {
#if defined(_MSC_VER) && !defined(__clang__)
    _m_prefetchw(p);
#else
    __builtin_prefetch(p, 1);
#endif
}

// Tells which piece of the text, if any, begins at a position, without a division.
class PieceFinder {
  public:
    PieceFinder() = default;
    explicit PieceFinder(std::size_t size) : size_(static_cast<u32>(size)), inverse_(~u64{0} / size + 1) {}
    // Index of the piece starting at `pos`, or -1.
    [[nodiscard]] int at(u32 pos) const {
        u64 k;
        (void)_mulx_u64(pos, inverse_, &k);
        return k * size_ == pos ? static_cast<int>(k) : -1;
    }

  private:
    u32 size_ = 1;
    u64 inverse_ = 0;
};

}  // namespace furl::bwt::detail
