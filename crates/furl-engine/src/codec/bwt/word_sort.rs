//! Vectorised quicksort for 64-bit words, with bitonic networks for up to 64 of them as the base case.
//!
//! Words must lie in [2^61, 2^62). Read as doubles these are positive normal numbers in the same order, so AVX2's
//! one-instruction double min and max do what it lacks for 64-bit integers. Tuned for a few hundred to a few thousand
//! unique words.
use core::arch::x86_64::*;

use crate::base::{likely, unlikely};

pub const WORD_BASE: u64 = 1 << 61;
pub const WORD_MAX: u64 = (1 << 62) - 1;

type V = __m256d;

#[inline(always)]
unsafe fn get(p: *const u64) -> V {
    _mm256_loadu_pd(p.cast())
}
#[inline(always)]
unsafe fn put(p: *mut u64, v: V) {
    _mm256_storeu_pd(p.cast(), v);
}
#[inline(always)]
unsafe fn order(a: &mut V, b: &mut V) {
    let low = _mm256_min_pd(*a, *b);
    *b = _mm256_max_pd(*a, *b);
    *a = low;
}
/// 1 0 3 2
#[inline(always)]
unsafe fn swap_pairs(v: V) -> V {
    _mm256_permute_pd::<0b0101>(v)
}
/// 3 2 1 0
#[inline(always)]
unsafe fn reverse(v: V) -> V {
    swap_pairs(_mm256_permute2f128_pd::<0x01>(v, v))
}

/// Sorts each of the four columns of R rows (networks checked with the 0-1 principle).
#[inline(always)]
unsafe fn sort_columns<const R: usize>(v: &mut [V; R]) {
    macro_rules! stage {
        ($($pair:literal)*) => { $(
            let (a, b) = (v[$pair / 16], v[$pair % 16]);
            v[$pair / 16] = _mm256_min_pd(a, b);
            v[$pair % 16] = _mm256_max_pd(a, b);
        )* };
    }
    if R == 4 {
        stage!(0x01 0x23 0x02 0x13 0x12);
    } else if R == 8 {
        stage!(0x02 0x13 0x46 0x57 0x04 0x15 0x26 0x37 0x01 0x23 0x45 0x67 0x24 0x35 0x14 0x36 0x12 0x34 0x56);
    } else {
        // Green's network, 60 exchanges
        stage!(0x01 0x23 0x45 0x67 0x89 0xAB 0xCD 0xEF 0x02 0x13 0x46 0x57 0x8A 0x9B 0xCE 0xDF);
        stage!(0x04 0x15 0x26 0x37 0x8C 0x9D 0xAE 0xBF 0x08 0x19 0x2A 0x3B 0x4C 0x5D 0x6E 0x7F);
        stage!(0x5A 0x69 0x3C 0xDE 0x48 0x12 0x7B 0x14 0x7D 0x28 0xBE 0x24 0x56 0x9A 0xBD 0x38 0x7C);
        stage!(0x68 0xAC 0x35 0x79 0x34 0x56 0x78 0x9A 0xBC 0x67 0x89);
    }
}

/// Exchanges row i with the mirrored row of its block, for blocks of R, R / 2, ... rows.
#[inline(always)]
unsafe fn mirror_stages<const R: usize, const WHOLE_ROW: bool>(v: &mut [V; R]) {
    let mut block = R;
    while block > 1 {
        let mut at = 0;
        while at < R {
            let mut i = 0;
            while i < block / 2 {
                let (p, q) = (at + i, at + block - 1 - i);
                let mut a = v[p];
                let mut m = if WHOLE_ROW { reverse(v[q]) } else { swap_pairs(v[q]) };
                order(&mut a, &mut m);
                v[p] = a;
                v[q] = m;
                i += 1;
            }
            at += block;
        }
        block /= 2;
    }
}

/// Sorts R rows of four into row-major order.
#[inline(always)]
unsafe fn sort_rows<const R: usize>(v: &mut [V; R]) {
    sort_columns(v);
    // Merge columns 0 with 1 and 2 with 3.
    mirror_stages::<R, false>(v);
    let mut i = 0;
    while i < R {
        let mut p = _mm256_unpacklo_pd(v[i], v[i + 1]);
        let mut q = _mm256_unpackhi_pd(v[i], v[i + 1]);
        order(&mut p, &mut q);
        v[i] = _mm256_unpacklo_pd(p, q);
        v[i + 1] = _mm256_unpackhi_pd(p, q);
        i += 2;
    }
    // Merge the two halves. The mirrored exchanges leave the upper pair of each row swapped.
    mirror_stages::<R, true>(v);
    let mut i = 0;
    while i < R {
        let mut x = _mm256_permute2f128_pd::<0x20>(v[i], v[i + 1]);
        let mut y = swap_pairs(_mm256_permute2f128_pd::<0x31>(v[i], v[i + 1]));
        order(&mut x, &mut y);
        let mut p = _mm256_unpacklo_pd(x, y);
        let mut q = _mm256_unpackhi_pd(x, y);
        order(&mut p, &mut q);
        let x = _mm256_unpacklo_pd(p, q);
        let y = _mm256_unpackhi_pd(p, q);
        v[i] = _mm256_permute2f128_pd::<0x20>(x, y);
        v[i + 1] = _mm256_permute2f128_pd::<0x31>(x, y);
        i += 2;
    }
}

/// From 64 - n on: 0 for the first n words and WORD_MAX for those behind.
#[repr(C, align(64))]
struct FillTable([u64; 128]);
static FILL: FillTable = {
    let mut m = [0; 128];
    let mut i = 64;
    while i < 128 {
        m[i] = WORD_MAX;
        i += 1;
    }
    FillTable(m)
};

/// Sorts p[0, n), n <= 4 R, into q[0, n). Reads up to 64 words from both; words behind q[n - 1] keep their values. p ==
/// q is fine.
#[inline(never)]
unsafe fn sort_block<const R: usize>(p: *const u64, n: usize, q: *mut u64) {
    let fill = FILL.0.as_ptr().add(64 - n);
    let mut v = [_mm256_setzero_pd(); R];
    for i in 0..R {
        v[i] = _mm256_or_pd(get(p.add(4 * i)), get(fill.add(4 * i)));
    }
    sort_rows(&mut v);
    // The padding goes over what lies behind: put that back. (Masked stores are very slow on AMD.)
    let count = if R == 4 { 4 } else { R / 2 };
    let mut keep = [_mm256_setzero_pd(); 8];
    for i in 0..count {
        keep[i] = get(q.add(n + 4 * i));
    }
    for i in 0..R {
        put(q.add(4 * i), v[i]);
    }
    for i in 0..count {
        put(q.add(n + 4 * i), keep[i]);
    }
}

#[repr(C, align(64))]
struct PartitionTable([[u32; 8]; 16]);
static PARTITION: PartitionTable = {
    let mut lanes = [[0; 8]; 16];
    let mut m = 0;
    while m < 16 {
        // bit i set: word i goes to the right
        let mut at = 0;
        let mut right = 0;
        while right < 2 {
            let mut i = 0;
            while i < 4 {
                if m >> i & 1 == right {
                    lanes[m][2 * at] = 2 * i as u32;
                    lanes[m][2 * at + 1] = 2 * i as u32 + 1;
                    at += 1;
                }
                i += 1;
            }
            right += 1;
        }
        m += 1;
    }
    PartitionTable(lanes)
};

/// Moves p[0, n) to q[0, n), words <= pivot first, and returns their number. n >= 8.
#[inline(always)]
unsafe fn partition(mut p: *const u64, n: usize, pivot: u64, q: *mut u64) -> usize {
    let pivots = _mm256_castsi256_pd(_mm256_set1_epi64x(pivot as i64));
    let mut left = q;
    let mut right = q.add(n - 4);
    macro_rules! step {
        ($from:expr) => {
            let v = get($from);
            let above = _mm256_movemask_pd(_mm256_cmp_pd::<_CMP_GT_OQ>(v, pivots)) as usize;
            let lanes = _mm256_load_si256(PARTITION.0.as_ptr().add(above).cast());
            let w = _mm256_permutevar8x32_epi32(_mm256_castpd_si256(v), lanes);
            _mm256_storeu_si256(left.cast(), w);
            _mm256_storeu_si256(right.cast(), w);
            let k = above.count_ones() as usize;
            right = right.sub(k);
            left = left.add(4 - k);
        };
    }
    // The last 4 to 7 words are held back so that the two write fronts never cross.
    let end = p.add((n - 4) & !3);
    if (n - 4) & 4 != 0 {
        step!(p);
        p = p.add(4);
    }
    while p != end {
        step!(p);
        step!(p.add(4));
        p = p.add(8);
    }
    right = right.add(3);
    for i in 0..4 + n % 4 {
        let w = *p.add(i);
        let above = usize::from(w > pivot);
        *left = w;
        *right = w;
        left = left.add(1 - above);
        right = right.wrapping_sub(above);
    }
    left.offset_from(q) as usize
}

/// Sorts p[0, n) with q[0, n) as scratch space. The result ends up in p if `home`, else in q. Both arrays go on for at
/// least 64 words behind the range. These keep their values, but must be below 2^62 too: they are read along, and
/// anything else might be a NaN.
pub unsafe fn sort_words(mut p: *mut u64, mut n: usize, mut q: *mut u64, mut home: bool) {
    let mut bad = 0; // lopsided partitions in a row
    loop {
        if n <= 64 {
            let to = if home { p } else { q };
            return match n {
                33.. => sort_block::<16>(p, n, to),
                17..=32 => sort_block::<8>(p, n, to),
                _ => sort_block::<4>(p, n, to),
            };
        }
        let pivot = if likely(bad < 3) {
            let median = |a: u64, b: u64, c: u64| a.min(b).max(a.max(b).min(c));
            let s = n / 8;
            let at = |i: usize| *p.add(i);
            median(
                median(at(0), at(s), at(2 * s)),
                median(at(3 * s), at(4 * s), at(5 * s)),
                median(at(6 * s), at(7 * s), at(n - 1)),
            )
        } else {
            // halve the value range instead: that takes at most 61 steps
            let all = core::slice::from_raw_parts(p, n);
            let (low, high) = all.iter().fold((u64::MAX, 0), |(l, h), x| (l.min(*x), h.max(*x)));
            low + (high - low) / 2
        };
        let mut low = partition(p, n, pivot, q);
        if unlikely(low == n) {
            low = partition(p, n, pivot - 1, q); // it was the largest word
        }
        bad = if low.min(n - low) < n / 16 { bad + 1 } else { 0 };
        // Recurse into the smaller part, go on with the larger one.
        if low < n - low {
            sort_words(q, low, p, !home);
            p = p.add(low);
            q = q.add(low);
            n -= low;
        } else {
            sort_words(q.add(low), n - low, p.add(low), !home);
            n = low;
        }
        core::mem::swap(&mut p, &mut q);
        home = !home;
    }
}
