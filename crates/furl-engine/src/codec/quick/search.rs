//! The search for matches of the quick codec, which the LZ codec uses as well where time counts.
//!
//! It looks at every position once, in batches, with a single table that fits the L2 cache. What it finds goes to a
//! sink.
use core::arch::x86_64::*;

use super::{LAST, MAX_BLOCK, NEW, SECOND};
use crate::base::{load, log2_floor, store, unlikely};

pub const BATCH: u32 = 2048; // positions looked up at a time, a multiple of 8
/// No match begins so close to the end of a segment, so nothing behind it is compared.
pub const TAIL: u32 = 32;
/// Nothing refers to the first bytes of a block. This allows reading eight bytes before a match and its source, also
/// when they begin a little earlier than where they were found.
pub const FIRST_PLACE: u32 = 16;

/// An entry holds a position and, above it, more bits of the hash. They tell without a look at the old string whether
/// it is worth one.
const PLACE_BITS: u32 = 20;
const PLACE_MASK: u32 = (1 << PLACE_BITS) - 1;
const _: () = assert!(MAX_BLOCK <= 1 << PLACE_BITS);

pub trait Sink {
    /// Takes a match and the literals before it.
    unsafe fn add(&mut self, from: *const u8, literals: u32, length: u32, distance: u32, source: u32);
    /// Takes those behind the last match of a segment.
    unsafe fn add_literals(&mut self, from: *const u8, n: usize);
}

#[repr(C, align(32))]
struct Aligned<T>(T);

/// Looks up where the strings at a batch of positions occurred last. This looks at all positions, also those inside of
/// matches, but does it so evenly that it costs less than finding out which ones could be left out. The table has
/// 2^BITS entries and has to fit the L2 cache together with much else.
pub struct Finder<const BITS: i32, const TAG: i32> {
    input: *const u8,
    table: *mut u32,
    last: [u32; 3],
    from: Aligned<[u32; BATCH as usize + 64]>, // the most recent place with the same five bytes, or any
    found: Aligned<[u8; BATCH as usize / 8 + 16]>, // one bit for each position: whether there is one
}
impl<const BITS: i32, const TAG: i32> Finder<BITS, TAG> {
    pub const ENTRIES: usize = 1 << BITS;

    /// `block`: where positions are counted from.
    ///
    /// # Safety
    /// The table holds ENTRIES, and both live as long as this.
    pub unsafe fn new(block: *const u8, table: *mut u32) -> Self {
        const { assert!(BITS + TAG == 32) };
        core::ptr::write_bytes(table, 0, Self::ENTRIES);
        Self {
            input: block,
            table,
            last: [1, 4, 8],
            from: Aligned([FIRST_PLACE; BATCH as usize + 64]),
            found: Aligned([0; BATCH as usize / 8 + 16]),
        }
    }

    /// Hashes of the five bytes from each of eight positions on.
    #[inline(always)]
    unsafe fn hash8(p: *const u8) -> __m256i {
        let words = |q: *const u8| {
            let spread = _mm256_setr_epi8(
                0, 1, 2, 3, 1, 2, 3, 4, 2, 3, 4, 5, 3, 4, 5, 6, 4, 5, 6, 7, 5, 6, 7, 8, 6, 7, 8, 9, 7, 8, 9, 10,
            );
            _mm256_shuffle_epi8(_mm256_broadcastsi128_si256(load(q)), spread)
        };
        let times = |v: __m256i, by: u32| _mm256_mullo_epi32(v, _mm256_set1_epi32(by as i32));
        let four = times(words(p), 2654435761);
        let fifth = times(_mm256_and_si256(words(p.add(4)), _mm256_set1_epi32(0xff)), 2246822519);
        _mm256_add_epi32(_mm256_xor_si256(four, _mm256_srli_epi32::<15>(four)), fifth)
    }
    #[inline(always)]
    unsafe fn entry_of(hash: __m256i, place: __m256i) -> __m256i {
        let tag = _mm256_andnot_si256(_mm256_set1_epi32(PLACE_MASK as i32), _mm256_slli_epi32::<BITS>(hash));
        _mm256_or_si256(tag, place)
    }

    unsafe fn look_up(&mut self, begin: u32, end: u32) {
        let from = self.from.0.as_mut_ptr();
        let table = self.table;
        let mut at = begin;
        while at < end {
            let h = Self::hash8(self.input.add(at as usize));
            let place = _mm256_add_epi32(_mm256_set1_epi32(at as i32), _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7));
            let index: [u32; 8] = core::mem::transmute(_mm256_srli_epi32::<TAG>(h));
            let fresh: [u32; 8] = core::mem::transmute(Self::entry_of(h, place));
            let to = from.add((at - begin) as usize);
            for k in 0..8 {
                let x = table.add(index[k] as usize);
                *to.add(k) = *x;
                *x = fresh[k];
            }
            at += 8;
        }
        // A second pass, because reading several fresh small values as one big one is slow.
        let mut at = begin;
        while at < end {
            let i = (at - begin) as usize;
            let to = from.add(i).cast::<u8>();
            // with the same tag only the place is left
            let x = _mm256_xor_si256(
                load(to),
                Self::entry_of(Self::hash8(self.input.add(at as usize)), _mm256_setzero_si256()),
            );
            let good = _mm256_andnot_si256(
                _mm256_cmpgt_epi32(x, _mm256_set1_epi32(PLACE_MASK as i32)),
                _mm256_cmpgt_epi32(x, _mm256_set1_epi32(FIRST_PLACE as i32 - 1)),
            );
            store(to, _mm256_max_epi32(_mm256_and_si256(x, good), _mm256_set1_epi32(FIRST_PLACE as i32)));
            *self.found.0.get_unchecked_mut(i / 8) = _mm256_movemask_ps(_mm256_castsi256_ps(good)) as u8;
            at += 8;
        }
        store::<u64>(self.found.0.as_mut_ptr().add((end - begin).div_ceil(8) as usize), 0);
    }
}

/// One bit for each of 32 bytes that are the same in a and b.
#[inline(always)]
pub unsafe fn same_bytes(a: *const u8, b: *const u8) -> u32 {
    _mm256_movemask_epi8(_mm256_cmpeq_epi8(load(a), load(b))) as u32
}
/// How many bytes from bit k on are the same.
#[inline(always)]
pub fn run_from(same: u32, k: u32) -> u32 {
    (!(u64::from(same) >> k)).trailing_zeros()
}

/// How many bytes of a and b agree, up to `most`; `n` are known to.
#[inline(always)]
pub unsafe fn extend(a: *const u8, b: *const u8, mut n: u32, most: u32) -> u32 {
    while n < most {
        let more = run_from(same_bytes(a.add(n as usize), b.add(n as usize)), 0);
        n += more;
        if more < 32 {
            break;
        }
    }
    n.min(most)
}

/// About how many bits a byte costs that is not part of a match: the entropy of a sample, within limits that have
/// turned out well.
pub fn price_of_bytes(data: &[u8]) -> u32 {
    const SAMPLE_BITS: u32 = 12;
    const LEAST: u32 = 3;
    const MOST: u32 = 6;
    let step = data.len() >> SAMPLE_BITS;
    if step == 0 {
        return MOST;
    }
    let mut count = [0u32; 256];
    for i in 0..1 << SAMPLE_BITS {
        count[usize::from(data[i * step])] += 1;
    }
    let mut sum = 0;
    for c in count {
        // log2(c) * 256: the leading bit, the bits after it, and a correction of their straight line
        let whole = log2_floor(c);
        let part = (c << (16 - whole) & 0xffff) >> 8;
        sum += c * (SAMPLE_BITS * 256 - (whole << 8 | part) - (part * (256 - part) * 88 >> 16));
    }
    (((sum >> SAMPLE_BITS) + 128) >> 8).clamp(LEAST, MOST)
}

/// Finds the matches of the block's bytes [begin, end). At the first position where there is one it looks at the four
/// next ones, too, and takes what saves most. All of this is written without branches that depend on the data where
/// that is possible: a wrong guess of the processor costs as much as everything else that is done for a match.
///
/// # Safety
/// The bytes up to `end` and SLACK more can be read, and everything before `begin` was searched before.
pub unsafe fn search<const BITS: i32, const TAG: i32, S: Sink>(
    f: &mut Finder<BITS, TAG>, begin: usize, end: usize, sink: &mut S,
) {
    const WINDOW: u32 = 28; // positions examined at once: the comparisons show 32 bytes
    // What a match costs in bits, besides the logarithm of its distance; a later begin has to pay off as well.
    const NEW_COST: i32 = 6;
    const LAST_COST: i32 = 4;
    const SECOND_COST: i32 = 6;
    const LATER_COST: u32 = 2;
    const LEAST_GAIN: i32 = 8;
    let input = f.input;
    let stop = end as u32;
    let limit = (end - (end - begin).min(TAIL as usize)) as u32;
    let price = price_of_bytes(core::slice::from_raw_parts(input.add(begin), end - begin));
    let mut done = begin as u32;
    let mut at = done.max(FIRST_PLACE);
    let [mut d0, mut d1, mut d2] = f.last;
    // Candidates are compared as numbers. From the top: gain, length, where it begins after the first position, where
    // it was found after it, source.
    let candidate = |gain: i32, length: u32, start: u32, k: u32, source: u32| {
        gain * 65536 + (length << 8 | start << 5 | k << 2 | source) as i32
    };
    let mut batch = begin as u32;
    while batch < limit {
        let batch_end = (batch + BATCH).min(stop);
        f.look_up(batch, batch_end);
        let from = f.from.0.as_ptr();
        let found_bits = f.found.0.as_ptr();
        let turn = batch_end.min(limit);
        while at < turn {
            let p = input.add(at as usize);
            let bit = at - batch;
            let found = (load::<u64>(found_bits.add((bit / 8) as usize)) >> (bit & 7)) as u32;
            let same0 = same_bytes(p, p.sub(d0 as usize));
            let same1 = same_bytes(p, p.sub(d1 as usize));
            let three = |same: u32| same & same >> 1 & same >> 2;
            let any = (found | three(same0) | three(same1)) & ((1 << WINDOW) - 1);
            if unlikely(any == 0) {
                at += WINDOW;
                continue;
            }
            let first = any.trailing_zeros();
            if unlikely(at + first >= limit) {
                at = limit; // which may lie in the next batch
                break;
            }

            let fresh = |k: u32| {
                let q = p.add(first as usize);
                let d = at + first + k - *from.add((bit + first + k) as usize);
                let same = same_bytes(q, q.sub(d as usize));
                // it may have begun before the position where it was found
                let back = ((u64::from(same) << (32 - k)) as u32).leading_ones();
                let start = k - back;
                let n = back + run_from(same, k);
                let gain = (n * price).wrapping_sub(log2_floor(d)).wrapping_sub(start * LATER_COST) as i32 - NEW_COST;
                if found >> (first + k) & 1 != 0 { candidate(gain, n, start, k, NEW) } else { 0 }
            };
            let old = |same: u32, k: u32, source: u32, cost: i32| {
                let n = run_from(same, first + k);
                candidate((n * price).wrapping_sub(k * LATER_COST) as i32 - cost, n, k, k, source)
            };
            let either = |k: u32| fresh(k).max(old(same0, k, LAST, LAST_COST));
            let a = either(0).max(either(1));
            let b = either(2).max(either(3));
            let best = a.max(b).max(old(same1, 0, SECOND, SECOND_COST));
            if unlikely(best < LEAST_GAIN << 16) {
                at += first + 1;
                continue;
            }
            let choice = best as u32;
            let source = choice & 3;
            let (k, start) = (first + (choice >> 2 & 7), first + (choice >> 5 & 7));
            let mut length = choice >> 8 & 255;
            let mut d = at + k - *from.add((bit + k) as usize);
            d = if source == LAST { d0 } else { d };
            d = if source == SECOND { d1 } else { d };
            at += start;
            // the comparison ended there
            if unlikely(start + length >= 32) {
                let q = input.add(at as usize);
                length = extend(q, q.sub(d as usize), length, stop - at);
            }
            let q = input.add(at as usize).sub(8);
            let differ = load::<u64>(q) ^ load::<u64>(q.sub(d as usize));
            let back = (differ.leading_zeros() >> 3).min(at - done);
            at -= back;
            length += back;
            sink.add(input.add(done as usize), at - done, length, d, source);
            d2 = if source == NEW { d1 } else { d2 };
            d1 = if source == LAST { d1 } else { d0 };
            d0 = d;
            at += length;
            done = at;
        }
        batch += BATCH;
    }
    sink.add_literals(input.add(done as usize), end - done as usize);
    f.last = [d0, d1, d2];
}
