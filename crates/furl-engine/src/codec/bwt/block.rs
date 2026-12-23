//! One block of text on its way through the sort, and what the threads that work on it share. Part of two_stage.rs.
use core::sync::atomic::{AtomicBool, AtomicU32, Ordering::Relaxed};
use std::panic::{AssertUnwindSafe, catch_unwind, resume_unwind};

use super::codes::{Codes, Sample};
use super::word_sort::{WORD_BASE, sort_words};
use super::{CHECKS, PieceFinder, piece_size};

// Queue entries, one 32-bit word for a suffix:
//   top bit 0:  the characters to its left, nearest one in the lowest byte, up to and including the B* suffix that ends
//   the
//               chain. At most four, and the fourth below 128.
//   LIST:       the nearest character in the low byte, and in bits 8-29 the index in `links` of the entry for the
//   suffix one
//               further left. For longer chains.
//   POSITION:   the position of the suffix in the text. For chains that contain the start of a piece, whose row has to
//   be
//               noted, and for very long ones.
//   RUN:        to the left, the first character of the suffix itself is repeated some more times, as many as bits
//   24-27
//               tell. Before that come the three characters in bits 0-23, or with THEN_LIST what the entry in `links`
//               with this index says. Indented text has many such chains.
pub const FLAG: u32 = 0x8000_0000;
pub const LIST: u32 = FLAG;
pub const POSITION: u32 = 0xC000_0000;
pub const POSITION_MASK: u32 = 0xFF_FFFF;
pub const RUN: u32 = 0xE000_0000;
pub const THEN_LIST: u32 = 0x1000_0000;
pub const LONGEST_RUN: u32 = 15;
pub const RUN_SHIFT: u32 = 24;
pub const MAX_LINKS: u32 = 1 << 22;
pub const LONGEST_LIST: u32 = 1000; // characters of a chain that does without the text

pub const CHUNK: usize = 4096; // bytes; a page, so that the hardware prefetcher follows
pub const CHUNK_WORDS: usize = CHUNK / 4;
pub const NONE: u32 = u32::MAX;

pub const LINE: usize = 32; // records written to memory at once

pub trait Record: Copy + 'static {
    /// Whether there is a second word of code.
    const DEEP: bool;
    /// Records are kept in blocks of 256 or 512: one or three chunks.
    const BLOCK: u32;
    const BLOCK_CHUNKS: u32 = (Self::BLOCK as usize * size_of::<Self>() / CHUNK) as u32;
    fn new(key: u64, deeper: u64, value: u64) -> Self;
    fn key(&self) -> u64;
    /// The code string from some characters further on, see `Block::skip`.
    fn deeper(&self) -> u64;
    /// Character to the left, queue entry for the suffix one further left (32 bits), position (24).
    fn value(&self) -> u64;
}
#[derive(Clone, Copy)]
#[repr(C)]
pub struct Plain {
    key: u64,
    value: u64,
}
impl Record for Plain {
    const DEEP: bool = false;
    const BLOCK: u32 = 256;
    #[inline(always)]
    fn new(key: u64, _: u64, value: u64) -> Self {
        Self { key, value }
    }
    #[inline(always)]
    fn key(&self) -> u64 {
        self.key
    }
    #[inline(always)]
    fn deeper(&self) -> u64 {
        0
    }
    #[inline(always)]
    fn value(&self) -> u64 {
        self.value
    }
}
#[derive(Clone, Copy)]
#[repr(C)]
pub struct Deep {
    key: u64,
    deeper: u64,
    value: u64,
}
impl Record for Deep {
    const DEEP: bool = true;
    const BLOCK: u32 = 512;
    #[inline(always)]
    fn new(key: u64, deeper: u64, value: u64) -> Self {
        Self { key, deeper, value }
    }
    #[inline(always)]
    fn key(&self) -> u64 {
        self.key
    }
    #[inline(always)]
    fn deeper(&self) -> u64 {
        self.deeper
    }
    #[inline(always)]
    fn value(&self) -> u64 {
        self.value
    }
}

pub const MAX_BUCKETS: usize = if CHECKS { 24 } else { 512 };
const BUCKET_TARGET: u32 = if CHECKS { 60 } else { 1500 }; // suffixes per bucket, if there can be enough buckets
const TOP_BITS: u32 = 11;
const SUB_TABLE: u32 = 1 << 15;

// Words to sort: WORD_BASE | leading bits of the key | index of the record.
pub const INDEX_BITS: u32 = if CHECKS { 9 } else { 14 };
pub const MAX_LOCAL: usize = 1 << INDEX_BITS; // largest bucket that is sorted in one go
pub const INDEX_MASK: u64 = MAX_LOCAL as u64 - 1;
pub const WORD_KEY_BITS: u32 = 61 - INDEX_BITS;

pub const DIVIDE_BITS: u32 = 6; // larger ones are divided by so many bits of the key

pub const WINDOW: usize = 1024; // text bytes handled at once when scattering
pub const MAX_SKIP: usize = 24;

// Memory for records, and later for queues, which need less than the records that they replace. At most every second
// suffix is B*, typically a third. On top of that come unfinished blocks of all buckets, chunks of all queues, and
// unfinished blocks of divided buckets. The latter can be too many in strange texts: then the sorter gives up.
pub const MAX_LEVEL: u32 = 60;
/// Chunks that a thread takes from the arena at once; a multiple of BLOCK_CHUNKS.
pub const FRESH: u32 = 48;
pub fn chunks_for<R: Record>(suffixes: f64, threads: u32) -> u32 {
    let levels = if CHECKS { MAX_LEVEL + 1 } else { 6 };
    (suffixes * size_of::<R>() as f64 / CHUNK as f64) as u32
        + (threads * MAX_BUCKETS as u32 + (levels << DIVIDE_BITS)) * R::BLOCK_CHUNKS
        + 2 * 256
        + (threads + 1) * FRESH
}
/// Of B* suffixes; there is always room for so many deep records.
const USUAL_SHARE: f64 = if CHECKS { 0.5 } else { 0.36 };
fn chunk_count(n: usize, threads: u32) -> u32 {
    let size = n as f64;
    chunks_for::<Plain>(size / 2.0, threads).max(chunks_for::<Deep>(size * USUAL_SHARE, threads))
}
pub fn link_limit(n: usize) -> u32 {
    (n / 4).min(MAX_LINKS as usize - 256) as u32
}

/// What the sort unwinds with when a text takes too much effort or memory: very repetitive ones, which other algorithms
/// handle better.
struct GaveUp;
#[cold]
#[inline(never)]
pub fn give_up() -> ! {
    resume_unwind(Box::new(GaveUp))
}
/// False if f() gave up.
pub fn succeeds(f: impl FnOnce()) -> bool {
    match catch_unwind(AssertUnwindSafe(f)) {
        Ok(()) => true,
        Err(why) if why.is::<GaveUp>() => false,
        Err(why) => resume_unwind(why),
    }
}

pub struct Block {
    pub text: *const u8,
    pub n: u32,
    pub rows: *mut u8,
    pub starts: *mut u32,
    pub pieces: PieceFinder,
    pub piece: u32,

    pub arena: *mut u8, // chunks for records, sorted values and queues
    pub chunks: u32,
    pub next: *mut u32,      // links between chunks
    pub links: *mut u32,     // entries of long chains
    pub budget: i64,         // limit for the effort that a thread spends on ties
    pub fresh: AtomicU32,    // first chunk that was never used
    pub returned: AtomicU32, // list of chunks that one thread has passed on to the others

    pub buckets: u32,
    pub skip: usize, // if not 0, records are deep ones, with the code from this many characters on
    pub sentinel: AtomicU32, // queue entry for the last suffix
    pub has_start: [AtomicBool; MAX_BUCKETS], // buckets with B* suffixes that begin a piece
    pub rows_before: [AtomicU32; 257], // number of rows for suffixes with a smaller first character
}
unsafe impl Sync for Block {}
unsafe impl Send for Block {}

impl Block {
    pub unsafe fn new(
        text: *const u8, n: usize, out: *mut u8, starts: *mut u32, lanes: usize, arena: *mut u8, threads: u32,
    ) -> Self {
        let chunks = chunk_count(n, threads);
        let next: *mut u32 = arena.add(chunks as usize * CHUNK).cast();
        Self {
            text,
            n: n as u32,
            rows: out,
            starts,
            pieces: PieceFinder::new(piece_size(n, lanes)),
            piece: piece_size(n, lanes) as u32,
            arena,
            chunks,
            next,
            links: next.add(chunks as usize),
            budget: 4 * n as i64,
            fresh: AtomicU32::new(0),
            returned: AtomicU32::new(NONE),
            buckets: 0,
            skip: 0,
            sentinel: AtomicU32::new(0),
            has_start: [const { AtomicBool::new(false) }; MAX_BUCKETS],
            rows_before: [const { AtomicU32::new(0) }; 257],
        }
    }
    pub fn arena_size(n: usize, threads: u32) -> usize {
        chunk_count(n, threads) as usize * (CHUNK + size_of::<u32>())
            + (link_limit(n) as usize + 512) * size_of::<u32>()
    }

    #[inline(always)]
    pub unsafe fn chunk(&self, i: u32) -> *mut u8 {
        self.arena.add(i as usize * CHUNK)
    }
    #[inline(always)]
    pub unsafe fn chunk_of(&self, p: *const u32) -> u32 {
        ((p as usize - self.arena as usize) / CHUNK) as u32
    }
    /// The text around a position, which may be a little below 0.
    #[inline(always)]
    pub unsafe fn at(&self, i: i64) -> *const u8 {
        self.text.wrapping_offset(i as isize)
    }
}

/// Tells which bucket a key belongs to. Real text is far from random even at this code, so the key range is divided by
/// sampled keys: the top bits select an entry that says how many more bits are needed, those select the bucket.
#[repr(C, align(64))]
pub struct BucketMap {
    top: [u32; 1 << TOP_BITS],
    sub: [u16; SUB_TABLE as usize + 1024],
    /// Key bits that all records of a bucket share.
    pub common: [u8; MAX_BUCKETS],
}

pub struct Statistics {
    /// Estimate of the number of B* suffixes.
    pub suffixes: f64,
    /// Share of sampled keys that agree with a neighbour.
    pub same: f64,
}

impl BucketMap {
    #[inline(always)]
    pub unsafe fn bucket(&self, key: u64) -> u32 {
        let e = *self.top.as_ptr().add((key >> (64 - TOP_BITS)) as usize);
        let further = (key << TOP_BITS >> 1 >> (e & 63)) as usize;
        u32::from(*self.sub.as_ptr().add((e >> 6) as usize + further))
    }

    /// Sets `Block::buckets`. `keys` and `scratch` have MAX_LOCAL + 64 words.
    pub unsafe fn build(&mut self, b: &mut Block, codes: &Codes, keys: *mut u64, scratch: *mut u64) -> Statistics {
        const PER_BUCKET: u32 = 12; // sampled keys
        let wanted = (b.n / 3 / BUCKET_TARGET).clamp(16, MAX_BUCKETS as u32 * 7 / 10);
        let (mut count, mut looked_at) = (0usize, 0u32);
        let from = Sample::new(b.n, wanted * PER_BUCKET * 7 / 2);
        let text = |i: u32| *b.text.add(i as usize);
        for k in 0..from.count {
            if count >= MAX_LOCAL - from.stretch as usize / 2 {
                break;
            }
            let begin = from.at(k);
            let end = begin + from.stretch;
            looked_at += from.stretch;
            let mut window = 0;
            let mut i = (end + 32).min(b.n - 1);
            while i > end {
                window = codes.extend(b.text.add(i as usize), window);
                i -= 1;
            }
            let mut right_is_b = false;
            for i in (begin + 1..end).rev() {
                window = codes.extend(b.text.add(i as usize + 1), window);
                let is_b = text(i) < text(i + 1) || (text(i) == text(i + 1) && right_is_b);
                if is_b && !right_is_b {
                    *keys.add(count) = WORD_BASE | (codes.key(text(i), window) >> 3 & !INDEX_MASK) | count as u64;
                    count += 1;
                }
                right_is_b = is_b;
            }
        }
        sort_words(keys, count, scratch, true);
        let key = |i: usize| *keys.add(i);
        let same = (1..count).filter(|i| key(*i) ^ key(i - 1) <= INDEX_MASK).count();

        let target = (count / wanted as usize).max(1);
        let (mut used, mut id, mut filled, mut at) = (0u32, 0usize, 0, 0);
        let (mut bucket_low, mut last_high) = (0u64, 0u64);
        for h in 0..1u64 << TOP_BITS {
            let low = h << (64 - TOP_BITS);
            let mut end = at;
            while end < count && key(end) < WORD_BASE + ((h + 1) << (61 - TOP_BITS)) {
                end += 1;
            }
            let mut bits = 0;
            if end - at > target {
                let parts = ((end - at - 1) / target) as u32;
                bits = (2 + 32 - parts.leading_zeros()).min(10);
            }
            if used + (1 << bits) + (1 << TOP_BITS) > SUB_TABLE {
                bits = 0;
            }
            self.top[h as usize] = used << 6 | (63 - bits);
            for j in 0..1u64 << bits {
                let span = 1u64 << (64 - TOP_BITS - bits);
                let part_low = low + j * span;
                let part_high = part_low + (span - 1);
                let first = at;
                while at < end && key(at) < WORD_BASE + (part_high >> 3) + 1 {
                    at += 1;
                }
                let here = at - first;
                if filled > 0 && filled + here > target && id + 1 < MAX_BUCKETS {
                    self.common[id] = (bucket_low ^ last_high).leading_zeros() as u8;
                    id += 1;
                    filled = 0;
                    bucket_low = part_low;
                }
                filled += here;
                last_high = part_high;
                self.sub[used as usize] = id as u16;
                used += 1;
            }
            at = end;
        }
        self.common[id] = (bucket_low ^ last_high).leading_zeros() as u8;
        b.buckets = id as u32 + 1;
        Statistics {
            suffixes: count as f64 / f64::from(looked_at.max(1)) * f64::from(b.n),
            same: same as f64 / count.max(1) as f64,
        }
    }
}

#[repr(C)]
pub struct Tables {
    pub codes: Codes,
    pub map: BucketMap,
}

pub fn note(flag: &AtomicBool) {
    flag.store(true, Relaxed);
}
