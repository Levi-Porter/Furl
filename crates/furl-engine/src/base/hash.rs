//! Fast 64-bit content hash for finding damage and duplicates (not a cryptographic hash).
//!
//! Content is hashed in leaves of 1 MB whose results are hashed again, so big files can be hashed by many
//! threads.
use core::arch::x86_64::*;

use super::load;

pub const HASH_LEAF: usize = 1 << 20;

const P1: u64 = 0x9E37_79B9_7F4A_7C15;
const P2: u64 = 0xC2B2_AE3D_27D4_EB4F;
const P3: u64 = 0x1656_67B1_9E37_79F9;

const KEY: [u64; 8] = [
    0xA076_1D64_78BD_642F,
    0xE703_7ED1_A0B4_28DB,
    0x8EBC_6AF0_9C88_C6E3,
    0x5899_65CC_7537_4CC3,
    0x1D8E_4E27_C47D_124F,
    0xEB44_ACCA_B455_D165,
    0x72B2_B0C0_E3A1_B6F7,
    0xD6E8_FEB8_6659_FD93,
];

#[inline(always)]
pub fn fold_multiply(a: u64, b: u64) -> u64 {
    let x = u128::from(a) * u128::from(b);
    x as u64 ^ (x >> 64) as u64
}
#[inline(always)]
fn finish(mut h: u64) -> u64 {
    h ^= h >> 32;
    h = h.wrapping_mul(P2);
    h ^= h >> 29;
    h = h.wrapping_mul(P3);
    h ^ h >> 32
}

/// Hash of one leaf (any size, though normally at most HASH_LEAF).
pub fn hash_leaf(data: &[u8], seed: u64) -> u64 {
    let mut n = data.len();
    let mut p = data.as_ptr();
    let mut h = seed ^ (n as u64).wrapping_mul(P1);
    unsafe {
        if n >= 256 {
            // four accumulators of 4 x 64 bits: 32 x 32 bit products of keyed input plus the swapped input
            let mut acc: [__m256i; 4] =
                core::array::from_fn(|i| _mm256_set1_epi64x(h.wrapping_add((i as u64).wrapping_mul(P2)) as i64));
            let key: [__m256i; 2] = [load(KEY.as_ptr().cast()), load(KEY.as_ptr().add(4).cast())];
            let keys: [__m256i; 4] =
                core::array::from_fn(|i| _mm256_add_epi64(key[i & 1], _mm256_set1_epi64x(i as i64 * 0x5851_F42D)));
            let mult = _mm256_set1_epi64x((P1 | 1) as i64);
            let mut since = 0;
            while n >= 128 {
                for i in 0..4 {
                    let v: __m256i = load(p.add(32 * i));
                    let k = _mm256_xor_si256(v, keys[i]);
                    let product = _mm256_mul_epu32(k, _mm256_srli_epi64::<32>(k));
                    acc[i] = _mm256_add_epi64(acc[i], _mm256_add_epi64(product, _mm256_shuffle_epi32::<0x4E>(v)));
                }
                p = p.add(128);
                n -= 128;
                since += 1;
                if since == 16 {
                    // scramble regularly so that position matters
                    since = 0;
                    for a in &mut acc {
                        let x = _mm256_xor_si256(*a, _mm256_srli_epi64::<47>(*a));
                        let lo = _mm256_mul_epu32(x, mult);
                        let hi = _mm256_mul_epu32(_mm256_srli_epi64::<32>(x), mult);
                        *a = _mm256_add_epi64(lo, _mm256_slli_epi64::<32>(hi));
                    }
                }
            }
            let x: [u64; 16] = core::mem::transmute(acc);
            for i in (0..16).step_by(2) {
                h = finish(h ^ fold_multiply(x[i] ^ KEY[i / 2], x[i + 1] ^ P3)).wrapping_add(P1);
            }
        }
        while n >= 16 {
            h = fold_multiply(load::<u64>(p) ^ KEY[0] ^ h, load::<u64>(p.add(8)) ^ KEY[1]).wrapping_add(P1);
            p = p.add(16);
            n -= 16;
        }
        let (mut a, mut b) = (0u64, 0u64);
        if n >= 8 {
            a = load(p);
            b = load(p.add(n - 8));
        } else {
            for i in 0..n {
                a = a << 8 | u64::from(*p.add(i));
            }
        }
        finish(fold_multiply(a ^ KEY[2] ^ h, b ^ KEY[3] ^ (n as u64).wrapping_add(P3)))
    }
}

/// Hash of a file from the hashes of its leaves.
pub fn hash_combine(leaves: &[u64], size: u64) -> u64 {
    if let [one] = leaves {
        return finish(one ^ size.wrapping_mul(P1));
    }
    let bytes = unsafe { core::slice::from_raw_parts(leaves.as_ptr().cast::<u8>(), size_of_val(leaves)) };
    hash_leaf(bytes, size.wrapping_mul(P1).wrapping_add(P2))
}

/// Both steps at once.
pub fn hash_bytes(data: &[u8]) -> u64 {
    if data.len() <= HASH_LEAF {
        return hash_combine(&[hash_leaf(data, 0)], data.len() as u64);
    }
    let leaves: Vec<u64> = data.chunks(HASH_LEAF).map(|x| hash_leaf(x, 0)).collect();
    hash_combine(&leaves, data.len() as u64)
}
