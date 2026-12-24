//! Finds long stretches of a group that repeat earlier ones, whatever they contain and however far apart they are: other
//! versions of a file, the same picture in several documents, copied folders. They are taken out before anything else looks
//! at the data, which saves space and time.
//!
//! Sampling is separate because it is cheapest while the data is still in the cache from being read.
use core::arch::x86_64::*;
use core::slice::from_raw_parts;
use std::sync::OnceLock;

use super::classify::{Cell, Survey};
use super::group::{RawBytes, Repeats};
use super::index::Repeat;
use crate::base::heap::{self, Roomy};
use crate::base::per_thread::PerThread;
use crate::base::pool::{Pool, Priority};
use crate::base::{Res, load, log2_floor, trace, unlikely};

pub const SHORTEST: u64 = 512;
/// Bytes behind a sampled position that are hashed.
const WINDOW: usize = 48;

#[inline(always)]
fn mix(a: u64, b: u64) -> u64 {
    crate::base::hash::fold_multiply(a ^ 0x9E37_79B9_7F4A_7C15, b ^ 0xD6E8_FEB8_6659_FD93)
}
#[inline(always)]
unsafe fn hash_window(p: *const u8) -> u64 {
    let at = |k: usize| load::<u64>(p.add(k));
    mix(mix(at(0), at(8)).wrapping_add(at(16)), mix(at(24), at(32)).wrapping_add(at(40)))
}

/// Bit k is set when position p + k is sampled: one in 64 is, chosen by the eight bytes there. Reads up to p + 39.
#[inline(always)]
unsafe fn chosen(p: *const u8) -> u32 {
    // every byte is replaced by a random one ...
    let low = _mm256_broadcastsi128_si256(_mm_setr_epi8(
        37, -114, 91, 6, -63, 122, -29, -88, 55, -5, 104, -47, 19, 73, -98, -76,
    ));
    let high = _mm256_broadcastsi128_si256(_mm_setr_epi8(
        -19, 83, 44, -71, 109, -126, 14, 61, -52, 97, -105, 28, -34, 118, -83, 3,
    ));
    let nibble = _mm256_set1_epi8(15);
    let mapped = |k: usize| {
        let v: __m256i = load(p.add(k));
        _mm256_xor_si256(
            _mm256_shuffle_epi8(low, _mm256_and_si256(v, nibble)),
            _mm256_shuffle_epi8(high, _mm256_and_si256(_mm256_srli_epi16::<4>(v), nibble)),
        )
    };
    // ... and they are added up, each doubled as often as it lies before the last
    let mut h = mapped(0);
    let mut k = 1;
    while k < 8 {
        h = _mm256_add_epi8(_mm256_add_epi8(h, h), mapped(k));
        k += 1;
    }
    // 4 of 256 values
    _mm256_movemask_epi8(_mm256_cmpgt_epi8(_mm256_set1_epi8(-124), h)) as u32
}

/// Equal bytes from a and b onwards, at most `most`.
unsafe fn common_forward(a: *const u8, b: *const u8, most: usize) -> usize {
    let mut n = 0;
    while n + 32 <= most {
        let ne = !(_mm256_movemask_epi8(_mm256_cmpeq_epi8(load(a.add(n)), load(b.add(n)))) as u32);
        if ne != 0 {
            return n + ne.trailing_zeros() as usize;
        }
        n += 32;
    }
    while n < most && *a.add(n) == *b.add(n) {
        n += 1;
    }
    n
}
/// The same for those before a and b.
unsafe fn common_backward(a: *const u8, b: *const u8, most: usize) -> usize {
    let mut n = 0;
    while n < most && *a.sub(n + 1) == *b.sub(n + 1) {
        n += 1;
    }
    n
}

#[derive(Clone, Copy)]
struct Sample {
    hash: u32,
    at: u32,
}
const PARTITION_BITS: u32 = 6;
const PARTITIONS: usize = 1 << PARTITION_BITS;
struct Stretch {
    /// Grouped by the top bits of the hash.
    samples: Vec<Sample>,
    bounds: [u32; PARTITIONS + 1],
}
impl Stretch {
    fn part(&self, p: usize) -> &[Sample] {
        &self.samples[self.bounds[p] as usize..self.bounds[p + 1] as usize]
    }
}

/// Repeats of text are left in as long as a block for sorting sees both, up to `reach`. Farther away they are taken out
/// from `shortest` on.
#[derive(Clone, Copy)]
pub struct OfText {
    reach: u64,
    shortest: u64,
}
pub const SMALL_BLOCKS: OfText = OfText { reach: 2 << 20, shortest: SHORTEST };
/// The thorough way has larger blocks, and LZ, which sees all of the text there. It finds repeats itself and has less to
/// write down for them.
pub const ONE_STREAM: OfText = OfText { reach: 8 << 20, shortest: 2048 };

/// Repeats must have this length to be worth a copy. Block sorting sees what is up to a few megabytes away and LZ all of
/// its lane, and both make more of a repeat than a copy does, which also tears apart what surrounds it. Data that is packed
/// already will hardly shrink otherwise and may go out as it is.
fn shortest_copy(cell: Option<&Cell>, distance: u64, text: OfText) -> u64 {
    let Some(x) = cell.map(Cell::seen) else { return SHORTEST };
    if x.look.is_text() && distance > text.reach {
        text.shortest
    } else if x.dense {
        SHORTEST
    } else {
        64 << 10
    }
}

pub struct RepeatFinder {
    size: usize,
    stretches: Vec<OnceLock<Stretch>>,
}
/// Bytes of the group, and where they lie in it.
pub struct Window<'a> {
    pub bytes: &'a [u8],
    pub at: u64,
}
impl RepeatFinder {
    /// Data is sampled in stretches of so many bytes, each once, in any order and by any thread.
    pub const STRETCH: usize = 1 << 20;

    pub fn new(raw_size: usize) -> Self {
        let stretches = heap::gather((0..raw_size.div_ceil(Self::STRETCH)).map(|_| OnceLock::new()));
        Self { size: raw_size, stretches }
    }
    pub fn stretch_count(&self) -> usize {
        self.stretches.len()
    }
    /// Samples as much of a stretch as there are windows, which follow each other. `sparse`: a quarter of the usual samples,
    /// enough for repeats of a hundred kilobytes and more.
    pub fn sample<'a>(&self, index: usize, windows: impl Iterator<Item = Window<'a>>, sparse: bool) {
        let _span = trace::span("dedup sample");
        thread_local!(static FOUND: PerThread<Vec<Sample>> = const { PerThread::new() });
        PerThread::with(&FOUND, |found| {
            found.clear();
            for w in windows {
                let (bytes, size) = (w.bytes.as_ptr(), w.bytes.len());
                if size <= WINDOW {
                    continue;
                }
                let end = size - WINDOW;
                let mut i = 0;
                while i < end {
                    unsafe {
                        let mut m = chosen(bytes.add(i));
                        if unlikely(end - i < 32) {
                            m &= (1 << (end - i)) - 1;
                        }
                        while m != 0 {
                            let k = i + m.trailing_zeros() as usize;
                            m &= m - 1;
                            let p = bytes.add(k);
                            // inside a run of one byte everything looks alike
                            if load::<u64>(p) == load::<u64>(p.add(1)) {
                                continue;
                            }
                            let hash = hash_window(p) as u32;
                            if !sparse || hash % 4 == 0 {
                                found.add(Sample { hash, at: (w.at + k as u64) as u32 });
                            }
                        }
                    }
                    i += 32;
                }
            }
            let part = |x: &Sample| (x.hash >> (32 - PARTITION_BITS)) as usize;
            let mut bounds = [0; PARTITIONS + 1];
            for x in &*found {
                bounds[part(x) + 1] += 1;
            }
            for p in 0..PARTITIONS {
                bounds[p + 1] += bounds[p];
            }
            let mut next = bounds;
            let mut samples = heap::filled(Sample { hash: 0, at: 0 }, found.len());
            for x in &*found {
                let to = &mut next[part(x)];
                samples[*to as usize] = *x;
                *to += 1;
            }
            let _ = self.stretches[index].set(Stretch { samples, bounds });
        });
    }
    /// All of a stretch.
    ///
    /// # Safety
    /// `raw` is where the group begins, though only this stretch has to be there.
    pub unsafe fn sample_all(&self, raw: *const u8, index: usize) {
        let at = index * Self::STRETCH;
        let bytes = from_raw_parts(raw.add(at), (self.size - at).min(Self::STRETCH));
        self.sample(index, core::iter::once(Window { bytes, at: at as u64 }), false);
    }

    /// All stretches must have been sampled.
    ///
    /// # Safety
    /// The bytes stay for as long as this takes.
    pub unsafe fn find(&self, raw: RawBytes, survey: &Survey, text: OfText, pool: &Pool) -> Res<Repeats> {
        let mut result = Repeats::default();
        if raw.len() < 2 * SHORTEST as usize {
            return Ok(result);
        }
        let stretches: Vec<&Stretch> = heap::gather(self.stretches.iter().filter_map(OnceLock::get));

        /// For a sample the first place with the same hash.
        #[derive(Clone, Copy)]
        struct Pair {
            at: u32,
            first: u32,
        }
        let mut pairs: Vec<Vec<Pair>> = vec![Vec::new(); PARTITIONS]; // each in order of `at`
        pool.each_of(&mut pairs, Priority::Urgent, |p, pairs| {
            let _span = trace::span("dedup match");
            let total: usize = stretches.iter().map(|s| s.part(p).len()).sum();
            if total == 0 {
                return Ok(());
            }
            let bits = log2_floor(total as u32) + 2;
            const FREE: Sample = Sample { hash: 0, at: !0 };
            thread_local!(static TABLE: PerThread<Vec<Sample>> = const { PerThread::new() });
            PerThread::with(&TABLE, |table| {
                table.clear();
                table.stretch(1 << bits, FREE);
                let mask = (1usize << bits) - 1;
                for x in stretches.iter().flat_map(|s| s.part(p)) {
                    let mut at = (x.hash.wrapping_mul(0x9E37_79B1) >> (32 - bits)) as usize;
                    while table[at].at != !0 && table[at].hash != x.hash {
                        at = (at + 1) & mask;
                    }
                    if table[at].at == !0 {
                        table[at] = *x;
                    } else {
                        pairs.add(Pair { at: x.at, first: table[at].at });
                    }
                }
            });
            Ok(())
        })?;

        // grow every hit as far as it goes, one stretch at a time; a copy may run on beyond its stretch
        let mut found: Vec<Repeats> = heap::gather(self.stretches.iter().map(|_| Repeats::default()));
        let size = raw.len() as u64;
        pool.each_of(&mut found, Priority::Urgent, |k, found| {
            let data = raw.ptr();
            let _span = trace::span("dedup verify");
            let begin = (k * Self::STRETCH) as u64;
            let end = size.min(begin + Self::STRETCH as u64);
            let mut all: Vec<Pair> = Vec::new();
            for p in &pairs {
                let from = |at: u64| p.partition_point(|x| u64::from(x.at) < at);
                all.add_all(&p[from(begin)..from(end)]);
            }
            all.sort_unstable_by_key(|x| x.at);
            let (mut done, mut hopeless) = (begin, 0);
            let cells = survey.cells();
            let mut cell = cells.partition_point(|c| c.offset <= begin);
            for p in &all {
                let (at, first) = (u64::from(p.at), u64::from(p.first));
                if at < done || at < hopeless {
                    continue;
                }
                let (here, there) = (data.add(at as usize), data.add(first as usize));
                let back = common_backward(there, here, (at - done).min(first) as usize);
                let (to, from) = (at - back as u64, first - back as u64);
                let most = (size - to).min(to - from) as usize;
                let n = common_forward(there.sub(back), here.sub(back), most) as u64;
                while cell < cells.len() && cells[cell].offset <= at {
                    cell += 1;
                }
                let of = if cell == 0 { None } else { Some(&cells[cell - 1]) };
                if n < shortest_copy(of, to - from, text) {
                    hopeless = at + (n / 4).max(16); // the next samples most likely belong to the same repeat
                    if n < SHORTEST {
                        continue;
                    }
                    let before = found.left.last().map_or(begin, |x| x.to + x.size);
                    if to + n > before {
                        let to2 = to.max(before);
                        found.left.add(Repeat { to: to2, from, size: to + n - to2 });
                    }
                    continue;
                }
                found.taken.add(Repeat { to, from, size: n });
                done = to + n;
            }
            Ok(())
        })?;

        // join what belongs together across stretches and clip what overlaps
        let out = &mut result.taken;
        for mut c in found.iter().flat_map(|f| f.taken.iter().copied()) {
            if let Some(last) = out.last_mut() {
                let end = last.to + last.size;
                if c.to < end {
                    let cut = (end - c.to).min(c.size);
                    c.to += cut;
                    c.from += cut;
                    c.size -= cut;
                }
                if c.size == 0 {
                    continue;
                }
                if c.to == end && last.from + last.size == c.from && c.from + c.size <= last.to {
                    last.size += c.size;
                    continue;
                }
                if c.size < SHORTEST / 4 {
                    continue;
                }
            }
            out.add(c);
        }
        for f in &found {
            result.left.add_all(&f.left);
        }
        Ok(result)
    }
}
