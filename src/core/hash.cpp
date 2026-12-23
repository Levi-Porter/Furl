#include "core/hash.hpp"

namespace furl {
namespace {

inline constexpr u64 kP1 = 0x9E3779B97F4A7C15ull, kP2 = 0xC2B2AE3D27D4EB4Full, kP3 = 0x165667B19E3779F9ull;

alignas(64) inline constexpr u64 kKey[8] = {
    0xA0761D6478BD642Full, 0xE7037ED1A0B428DBull, 0x8EBC6AF09C88C6E3ull, 0x589965CC75374CC3ull,
    0x1D8E4E27C47D124Full, 0xEB44ACCAB455D165ull, 0x72B2B0C0E3A1B6F7ull, 0xD6E8FEB86659FD93ull};

FURL_INLINE u64 fold_multiply(u64 a, u64 b) noexcept {
    unsigned long long hi;
    const u64 lo = _mulx_u64(a, b, &hi);
    return lo ^ hi;
}
FURL_INLINE u64 finish(u64 h) noexcept {
    h ^= h >> 32;
    h *= kP2;
    h ^= h >> 29;
    h *= kP3;
    return h ^ h >> 32;
}

}  // namespace

u64 hash_leaf(ByteSpan data, u64 seed) noexcept {
    const u8* p = data.data();
    usize n = data.size();
    u64 h = seed ^ (n * kP1);
    if (n >= 256) {
        // four accumulators of 4 x 64 bits: 32 x 32 bit products of keyed input plus the swapped input
        __m256i acc[4];
        for (int i = 0; i < 4; ++i)
            acc[i] = _mm256_set1_epi64x(static_cast<i64>(h + static_cast<u64>(i) * kP2));
        const __m256i key[2] = {_mm256_load_si256(reinterpret_cast<const __m256i*>(kKey)),
                                _mm256_load_si256(reinterpret_cast<const __m256i*>(kKey + 4))};
        const __m256i mult = _mm256_set1_epi64x(static_cast<i64>(kP1 | 1));
        usize since = 0;
        while (n >= 128) {
            for (int i = 0; i < 4; ++i) {
                const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 32 * i));
                const __m256i k = _mm256_xor_si256(
                    v, _mm256_add_epi64(key[i & 1], _mm256_set1_epi64x(static_cast<i64>(i) * 0x5851F42D)));
                const __m256i product = _mm256_mul_epu32(k, _mm256_srli_epi64(k, 32));
                acc[i] = _mm256_add_epi64(acc[i], _mm256_add_epi64(product, _mm256_shuffle_epi32(v, 0x4E)));
            }
            p += 128;
            n -= 128;
            if (++since == 16) {  // scramble regularly so that position matters
                since = 0;
                for (__m256i& a : acc) {
                    a = _mm256_xor_si256(a, _mm256_srli_epi64(a, 47));
                    const __m256i lo = _mm256_mul_epu32(a, mult);
                    const __m256i hi = _mm256_mul_epu32(_mm256_srli_epi64(a, 32), mult);
                    a = _mm256_add_epi64(lo, _mm256_slli_epi64(hi, 32));
                }
            }
        }
        alignas(32) u64 x[16];
        for (int i = 0; i < 4; ++i) _mm256_store_si256(reinterpret_cast<__m256i*>(x + 4 * i), acc[i]);
        for (int i = 0; i < 16; i += 2)
            h = finish(h ^ fold_multiply(x[i] ^ kKey[i / 2], x[i + 1] ^ kP3)) + kP1;
    }
    while (n >= 16) {
        h = fold_multiply(load<u64>(p) ^ kKey[0] ^ h, load<u64>(p + 8) ^ kKey[1]) + kP1;
        p += 16;
        n -= 16;
    }
    u64 a = 0, b = 0;
    if (n >= 8) {
        a = load<u64>(p);
        b = load<u64>(p + n - 8);
    } else {
        for (usize i = 0; i < n; ++i) a = a << 8 | p[i];
    }
    return finish(fold_multiply(a ^ kKey[2] ^ h, b ^ kKey[3] ^ (n + kP3)));
}

u64 hash_combine(std::span<const u64> leaves, u64 size) noexcept {
    if (leaves.size() == 1) return finish(leaves[0] ^ size * kP1);
    return hash_leaf({reinterpret_cast<const u8*>(leaves.data()), leaves.size_bytes()}, size * kP1 + kP2);
}

u64 hash_bytes(ByteSpan data) {
    if (data.size() <= kHashLeaf) {
        const u64 one = hash_leaf(data);
        return hash_combine({&one, 1}, data.size());
    }
    std::vector<u64> leaves;
    for (usize i = 0; i < data.size(); i += kHashLeaf)
        leaves.push_back(hash_leaf(data.subspan(i, std::min(kHashLeaf, data.size() - i))));
    return hash_combine(leaves, data.size());
}

}  // namespace furl
