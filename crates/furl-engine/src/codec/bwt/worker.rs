//! What a thread does for the sort of a block except for the scans: it scatters parts of the text and sorts buckets.
//! Part of two_stage.rs.
use core::arch::x86_64::*;
use core::cell::Cell;
use core::sync::atomic::Ordering::{Acquire, Relaxed, Release};

use super::block::*;
use super::codes::{self, Codes, prepend};
use super::word_sort::{WORD_BASE, sort_words};
use super::{CHECKS, prefetch};
use crate::base::pool::cancelled;
use crate::base::{likely, load, unlikely};

#[derive(Clone, Copy)]
#[repr(C)]
struct Repeat {
    distance: u32,
    from: u32,
    to: u32,
}
#[derive(Clone, Copy)]
#[repr(C)]
struct Group {
    at: u32,
    count: u32,
    depth: u32, // characters that the suffixes are known to have in common
}

#[repr(C, align(64))]
struct A<T>(T);

const MAX_FOUND: usize = WINDOW / 2 + 16;
/// The memory for it. Large, and used by one thread at a time.
#[repr(C, align(4096))]
pub struct Desk {
    // Scattering
    lines: A<[u8; MAX_BUCKETS * LINE * size_of::<Deep>()]>,
    end: A<[u32; MAX_BUCKETS]>, // next free record of each bucket, counted from the arena's start
    pub counts: A2<[[u32; 256]; 4]>, // of characters, four tables to be added up
    window: A<[u64; WINDOW + MAX_SKIP + 8]>,
    bits: A<[u32; WINDOW + MAX_SKIP + 8]>, // length of all code from there to the end, modulo 2^32
    /// The B* suffixes of a window, from right to left. Entry 0 is the last one of the window before.
    star: A<[u32; WINDOW / 2 + 80]>,
    bucket: A<[u32; MAX_FOUND]>,
    longer: A<[u32; MAX_FOUND]>, // those with chains that do not fit into a queue entry
    records: A<[u8; MAX_FOUND * size_of::<Deep>()]>,
    // Sorting
    pub words: A2<[u64; MAX_LOCAL + 64]>,
    pub sorted: A2<[u64; MAX_LOCAL + 64]>,
    values: A<[u64; MAX_LOCAL + 64]>,
    groups: [Group; MAX_LOCAL / 2 + 8],
    repeats: [Repeat; 1024],
}
#[repr(C, align(64))]
pub struct A2<T>(pub T);

#[derive(Clone, Copy, Default)]
pub struct Bucket {
    pub common: u32,      // number of leading key bits that all records share
    pub has_start: bool,  // has B* suffixes that begin a piece
    pub same_start: bool, // keys were replaced by text further on; all suffixes had the key `key`
    pub depth: u32,       // characters before the text the keys stand for
    pub level: u32,
    pub key: u64, // of any record
}

/// A list of blocks of records. The first block is the newest one and the only one that may not be full.
#[derive(Clone, Copy)]
pub struct List {
    pub block: u32,
    pub count: u32,
    pub differ: u64, // the bits in which any key differs from another one; 0: unknown
}

/// Gets the sorted suffixes of a bucket in one or more parts, the part with the largest ones first. In each part the
/// words are in ascending order; their index bits say which of the values belongs to a word.
pub trait Sink {
    unsafe fn take(&mut self, words: *const u64, count: u32, bucket: &Bucket, values: *const u64);
}

pub fn position_of(value: u64) -> u32 {
    (value >> 40) as u32
}

/// Everything that changes is in cells, because the scanner takes chunks from its worker while that hands it buckets.
pub struct Worker<'a> {
    b: &'a Block,
    text: *const u8,
    n: u32,
    codes: &'a Codes,
    map: &'a BucketMap,
    d: *mut Desk,
    next: *mut u32,
    work: Cell<i64>,
    free: Cell<u32>,
    free_triple: Cell<u32>,
    free_count: Cell<u32>,
    link_next: Cell<u32>,
    link_end: Cell<u32>,
    piece_start: Cell<i64>, // last start of a piece not dealt with
    special: Cell<i64>,     // chains that reach below this position are special
    upcoming: Cell<u32>,
}

const FIVE_CHARACTERS: u64 = 0x7F_FFFF_FFFF; // the fifth without its top bit
#[inline(always)]
fn fits(length: i64, left: u64) -> bool {
    length * 2 + (left >> 39 & 1) as i64 <= 10
}
unsafe fn reversed_mask(low: __m256i, high: __m256i) -> u64 {
    // bit k: byte 63 - k
    let r = _mm256_setr_epi8(
        15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0,
    );
    let half = |v: __m256i| (_mm256_movemask_epi8(_mm256_shuffle_epi8(v, r)) as u32).rotate_left(16);
    u64::from(half(low)) << 32 | u64::from(half(high))
}

impl<'a> Worker<'a> {
    pub unsafe fn new(b: &'a Block, tables: &'a Tables, d: *mut Desk) -> Self {
        Self {
            b,
            text: b.text,
            n: b.n,
            codes: &tables.codes,
            map: &tables.map,
            d,
            next: b.next,
            work: Cell::new(0),
            free: Cell::new(NONE),
            free_triple: Cell::new(NONE),
            free_count: Cell::new(0),
            link_next: Cell::new(0),
            link_end: Cell::new(0),
            piece_start: Cell::new(0),
            special: Cell::new(0),
            upcoming: Cell::new(NONE),
        }
    }

    /// To be called once for each block before sorting. sort_words() looks behind the end of its input, where it must
    /// find words or zeros.
    pub unsafe fn clear(d: *mut Desk) {
        core::ptr::write_bytes(&raw mut (*d).words, 0, 1);
        core::ptr::write_bytes(&raw mut (*d).sorted, 0, 1);
        core::ptr::write_bytes(&raw mut (*d).repeats, 0, 1);
    }
    #[inline(always)]
    unsafe fn words(&self) -> *mut u64 {
        (&raw mut (*self.d).words).cast()
    }
    #[inline(always)]
    unsafe fn values(&self) -> *mut u64 {
        (&raw mut (*self.d).values).cast()
    }
    #[inline(always)]
    unsafe fn at(&self, i: u32) -> u8 {
        *self.text.add(i as usize)
    }

    // ---- chunks: a free list that hands out the chunk freed last, which is likely still in the cache

    #[inline(always)]
    pub unsafe fn take_chunk(&self) -> u32 {
        if unlikely(self.free.get() == NONE) {
            self.refill();
        }
        self.free_count.set(self.free_count.get().wrapping_sub(1));
        let c = self.free.get();
        self.free.set(*self.next.add(c as usize));
        c
    }
    #[inline(always)]
    pub unsafe fn give_chunk(&self, c: u32) {
        *self.next.add(c as usize) = self.free.replace(c);
        self.free_count.set(self.free_count.get().wrapping_add(1));
    }
    /// Lets the other threads have the chunks that this one does not need.
    pub unsafe fn return_chunks(&self) {
        let free = self.free.get();
        if free == NONE {
            return;
        }
        let mut last = free;
        while *self.next.add(last as usize) != NONE {
            last = *self.next.add(last as usize);
        }
        let mut head = self.b.returned.load(Relaxed);
        loop {
            *self.next.add(last as usize) = head;
            match self.b.returned.compare_exchange_weak(head, free, Release, Relaxed) {
                Ok(_) => break,
                Err(now) => head = now,
            }
        }
        self.free.set(NONE);
        self.free_count.set(0);
    }
    pub fn free_count(&self) -> u32 {
        self.free_count.get()
    }

    /// Blocks of records. next[first chunk] links them.
    #[inline(always)]
    unsafe fn take_block<R: Record>(&self) -> u32 {
        if R::BLOCK_CHUNKS == 1 {
            return self.take_chunk();
        }
        if unlikely(self.free_triple.get() == NONE) {
            self.refill_triples();
        }
        let c = self.free_triple.get();
        self.free_triple.set(*self.next.add(c as usize));
        c / R::BLOCK_CHUNKS
    }
    #[inline(always)]
    unsafe fn give_block<R: Record>(&self, b: u32) {
        if R::BLOCK_CHUNKS == 1 {
            return self.give_chunk(b);
        }
        let c = b * R::BLOCK_CHUNKS;
        *self.next.add(c as usize) = self.free_triple.replace(c);
    }
    #[cold]
    #[inline(never)]
    unsafe fn refill(&self) {
        if self.free_triple.get() != NONE {
            let c = self.free_triple.get();
            self.free_triple.set(*self.next.add(c as usize));
            for k in 0..3 {
                self.give_chunk(c + k);
            }
            return;
        }
        let list = self.b.returned.swap(NONE, Acquire);
        if list != NONE {
            self.free.set(list);
            let mut c = list;
            while c != NONE {
                self.free_count.set(self.free_count.get().wrapping_add(1));
                c = *self.next.add(c as usize);
            }
            return;
        }
        let c = self.take_fresh();
        for k in (0..FRESH).rev() {
            self.give_chunk(c + k);
        }
    }
    #[cold]
    #[inline(never)]
    unsafe fn refill_triples(&self) {
        let c = self.take_fresh();
        for k in (0..FRESH).step_by(3).rev() {
            *self.next.add((c + k) as usize) = self.free_triple.replace(c + k);
        }
    }
    fn take_fresh(&self) -> u32 {
        let c = self.b.fresh.fetch_add(FRESH, Relaxed);
        if c + FRESH > self.b.chunks {
            give_up();
        }
        c
    }
    #[inline(always)]
    unsafe fn next_block<R: Record>(&self, b: u32) -> u32 {
        *self.next.add((b * R::BLOCK_CHUNKS) as usize)
    }
    #[inline(always)]
    unsafe fn link_block<R: Record>(&self, b: u32, to: u32) {
        *self.next.add((b * R::BLOCK_CHUNKS) as usize) = to;
    }
    #[inline(always)]
    unsafe fn record<R: Record>(&self, i: u32) -> *mut R {
        self.b.arena.cast::<R>().add(i as usize)
    }
    #[inline(always)]
    unsafe fn line<R: Record>(&self, b: u32) -> *mut R {
        (&raw mut (*self.d).lines).cast::<R>().add(b as usize * LINE)
    }

    /// Accounts for effort spent on ties and uneven buckets.
    #[inline(always)]
    fn spend(&self, effort: i64) {
        let work = self.work.get() + effort;
        self.work.set(work);
        if unlikely(work > self.b.budget) {
            give_up();
        }
    }

    // ---- scatter

    pub unsafe fn begin_scatter<R: Record>(&self) {
        let end: *mut u32 = (&raw mut (*self.d).end).cast();
        for b in 0..self.b.buckets {
            let c = self.take_block::<R>();
            self.link_block::<R>(c, NONE);
            *end.add(b as usize) = c * R::BLOCK;
        }
        core::ptr::write_bytes(&raw mut (*self.d).counts, 0, 1);
    }

    /// Sends a record of each B* suffix in text[begin, end) to its bucket. `begin` is a multiple of WINDOW.
    pub unsafe fn scatter<R: Record>(&self, begin: i64, end: i64) {
        let d = self.d;
        let n = i64::from(self.n);
        let skip = self.b.skip as i64;
        let window: *mut u64 = (&raw mut (*d).window).cast();
        let bits: *mut u32 = (&raw mut (*d).bits).cast();
        let counts: *mut u32 = (&raw mut (*d).counts).cast();
        // Code strings of the first suffixes on the right. No code is empty, so 64 characters more decide all bits.
        core::ptr::write_bytes(window, 0, MAX_SKIP + 1);
        core::ptr::write_bytes(bits, 0, MAX_SKIP + 1);
        {
            let (mut string, mut length) = (0, 0u32);
            let mut i = (n - 1).min(end + MAX_SKIP as i64 + 64);
            while i >= end {
                let p = self.b.at(i);
                string = self.codes.extend(p, string);
                length = length.wrapping_add(codes::length(self.codes.pair[usize::from(load::<u16>(p.sub(1)))]));
                if i - end <= MAX_SKIP as i64 {
                    *window.add((i - end) as usize) = string;
                    *bits.add((i - end) as usize) = length;
                }
                i -= 1;
            }
        }
        let links = u64::from(link_limit(self.n as usize));
        self.link_next.set((links * begin as u64 / n as u64) as u32);
        self.link_end.set((links * end as u64 / n as u64) as u32);
        // The chain of a suffix is complete when the next one to the left is found, so the last one of each window is
        // left for the next. The sentinel counts as the first one, but it is not sorted.
        let star: *mut u32 = (&raw mut (*d).star).cast();
        let record: *mut R = (&raw mut (*d).records).cast();
        let bucket: *mut u32 = (&raw mut (*d).bucket).cast();
        let longer_ones: *mut u32 = (&raw mut (*d).longer).cast();
        *star = if end == n { self.n } else { NONE };
        let piece = i64::from(self.b.piece);
        self.piece_start.set((end - 1) / piece * piece);
        self.special.set(self.piece_start.get().max(8));
        let mut right_type = self.type_at(end); // type of the position just above the current group, 1 for B
        let mut low = (end - 1) & !(WINDOW as i64 - 1);
        while low >= begin {
            let high = (low + WINDOW as i64).min(end);
            let here = (high - low) as usize;
            // Code strings of all suffixes here. window[i] is the one at low + i.
            for k in 0..=MAX_SKIP {
                *window.add(here + k) = *window.add(k);
            }
            if R::DEEP {
                for k in 0..=MAX_SKIP {
                    *bits.add(here + k) = *bits.add(k);
                }
            }
            self.code_strings::<R>(low, low.max(1), high, window, bits);
            let mut i = low;
            while i + 8 <= high {
                // four tables, or runs would wait for one counter
                let x = load::<u64>(self.b.at(i));
                for k in 0..8 {
                    *counts.add((k % 4) << 8 | (x >> (8 * k) & 255) as usize) += 1;
                }
                i += 8;
            }
            while i < high {
                *counts.add(usize::from(*self.b.at(i))) += 1;
                i += 1;
            }

            let mut found = 0usize;
            let mut at = (high - 1) & !63;
            while at >= low {
                let mut stars = self.stars_at(at, &mut right_type);
                let count = stars.count_ones() as usize;
                let top = (at + 63) as u32;
                // Eight at a time, whether there are so many or not: far fewer mispredicted branches.
                let mut k = 0;
                while k < count {
                    for j in 1..=8 {
                        *star.add(found + k + j) = top.wrapping_sub(_tzcnt_u64(stars) as u32);
                        stars = _blsr_u64(stars);
                    }
                    k += 8;
                }
                found += count;
                at -= 64;
            }
            if found == 0 {
                low -= WINDOW as i64;
                continue;
            }
            for k in 1..=found {
                let q = *star.add(k);
                let i = (i64::from(q) - low) as usize;
                let first = *self.codes.first.as_ptr().add(usize::from(self.at(q)));
                let key = prepend(first, *window.add(i + 1));
                let mut deeper = 0;
                if R::DEEP {
                    // Suffixes with equal keys have the first `skip` characters in common if the key covers these. Then
                    // the code from there on can decide. If it does not cover them, that holds for all of them.
                    let covered =
                        codes::length(first).wrapping_add(*bits.add(i + 1)).wrapping_sub(*bits.add(i + skip as usize));
                    deeper = if covered <= 64 { *window.add(i + skip as usize) } else { 0 };
                }
                *record.add(k) = R::new(key, deeper, 0);
            }
            let with_value = |k: usize, value: u64| {
                let r = *record.add(k);
                *record.add(k) = R::new(r.key(), r.deeper(), value);
            };
            let mut first = 0;
            if *star >= self.n {
                // no B* suffix yet
                first = 1;
                let q = i64::from(*star.add(1));
                if *star == self.n {
                    self.b.sentinel.store((self.chain(n, q, 0) >> 8) as u32, Relaxed);
                } else {
                    self.piece_start.set(q / piece * piece);
                    self.special.set(self.piece_start.get().max(8));
                }
            }
            if unlikely(first != 0 || i64::from(*star.add(found)) < self.special.get()) {
                for k in first..found {
                    let (p, q) = (i64::from(*star.add(k)), i64::from(*star.add(k + 1)));
                    with_value(k, self.chain(p, q, (*record.add(k)).key()));
                    self.put(record.add(k));
                }
            } else {
                let mut longer = 0;
                for k in 0..found {
                    let p = *star.add(k);
                    let left = self.left_of(i64::from(p));
                    let r = *record.add(k);
                    *record.add(k) = R::new(r.key(), r.deeper(), (left & FIVE_CHARACTERS) | u64::from(p) << 40);
                    *longer_ones.add(longer) = k as u32;
                    longer += usize::from(!fits(i64::from(p - *star.add(k + 1)), left));
                    *bucket.add(k) = self.map.bucket(r.key());
                }
                for k in 0..longer {
                    let j = *longer_ones.add(k) as usize;
                    let (p, q) = (i64::from(*star.add(j)), i64::from(*star.add(j + 1)));
                    with_value(j, self.list_chain(p, q, self.left_of(p)) | (p as u64) << 40);
                }
                self.put_all(record, found, bucket);
            }
            *star = *star.add(found);
            *record = *record.add(found);
            low -= WINDOW as i64;
        }
        if *star == self.n {
            self.b.sentinel.store((self.chain(n, self.star_before(n), 0) >> 8) as u32, Relaxed);
        } else if *star != NONE {
            let p = i64::from(*star);
            let r = *record;
            *record = R::new(r.key(), r.deeper(), self.chain(p, self.star_before(p), r.key()));
            self.put(record);
        }
        _mm_sfence();
    }

    unsafe fn put<R: Record>(&self, r: *const R) {
        let b = self.map.bucket((*r).key());
        let i = self.take_slot::<R>(b);
        *self.line::<R>(b).add(i as usize % LINE) = *r;
        if i as usize % LINE == LINE - 1 {
            self.flush::<R>(b, i);
        }
    }
    #[inline(always)]
    unsafe fn take_slot<R: Record>(&self, b: u32) -> u32 {
        let end = (&raw mut (*self.d).end).cast::<u32>().add(b as usize);
        let i = *end;
        *end = i + 1;
        if unlikely((i + 1) % R::BLOCK == 0) {
            let c = self.take_block::<R>();
            self.link_block::<R>(c, i / R::BLOCK);
            *end = c * R::BLOCK;
        }
        i
    }
    /// Streaming stores: the records are read again much later, and this way memory is not read first. The more is
    /// written at once, the less time the memory needs for it.
    #[inline(always)]
    unsafe fn flush<R: Record>(&self, b: u32, last: u32) {
        let from: *const __m256i = self.line::<R>(b).cast();
        let to: *mut __m256i = self.record::<R>(last - (LINE as u32 - 1)).cast();
        for i in 0..LINE * size_of::<R>() / 32 {
            _mm256_stream_si256(to.add(i), _mm256_load_si256(from.add(i)));
        }
    }
    /// Sends records[0, count) to their buckets. First the slots of eight, then the records: a store whose address
    /// depends on a counter just read would hold up the reading of the next counter.
    unsafe fn put_all<R: Record>(&self, records: *const R, count: usize, bucket: *const u32) {
        let mut i = 0;
        while i + 8 <= count {
            let mut slot = [0u32; 8];
            for k in 0..8 {
                slot[k] = self.take_slot::<R>(*bucket.add(i + k));
            }
            for k in 0..8 {
                let b = *bucket.add(i + k);
                *self.line::<R>(b).add(slot[k] as usize % LINE) = *records.add(i + k);
                if slot[k] as usize % LINE == LINE - 1 {
                    self.flush::<R>(b, slot[k]);
                }
            }
            i += 8;
        }
        while i < count {
            self.put(records.add(i));
            i += 1;
        }
    }

    /// The value of the record of B* suffix p. Its chain, the suffixes that it will lead to one after the other,
    /// reaches back to the B* suffix q, or to the start of the text if q is -1.
    unsafe fn chain(&self, p: i64, q: i64, key: u64) -> u64 {
        let position = (p as u64) << 40;
        if q < self.special.get() {
            return self.special_chain(p, q, key) | position;
        }
        let left = self.left_of(p);
        (if fits(p - q, left) { left & FIVE_CHARACTERS } else { self.list_chain(p, q, left) }) | position
    }
    /// Eight characters before p, the nearest one in the low byte.
    #[inline(always)]
    unsafe fn left_of(&self, p: i64) -> u64 {
        load::<u64>(self.b.at(p - 8)).swap_bytes()
    }

    /// Chains of six characters or more, or of five with the fifth above 127, become a list of entries.
    #[inline(always)]
    unsafe fn list_chain(&self, p: i64, q: i64, left: u64) -> u64 {
        let length = (p - q) as u32;
        let i = self.link_next.get();
        let run = left as u32 == (left as u32).rotate_left(8); // the nearest four are the same
        if unlikely(length > 8 || i + 4 > self.link_end.get() || run) {
            return self.long_chain(p, q);
        }
        // One to four list entries: write four, then the one with the remaining characters over one of them.
        let count = length - 5 + (left >> (8 * length - 1) & 1) as u32;
        let out = self.b.links.add(i as usize);
        for k in 0..4 {
            *out.add(k as usize) = LIST | (i + k + 1) << 8 | (left >> (16 + 8 * k) & 255) as u32;
        }
        let rest = left & (u64::MAX >> (64 - 8 * length));
        *out.add(count as usize - 1) = (rest >> (8 * (count + 1))) as u32;
        self.link_next.set(i + count);
        (left & 255) | u64::from(LIST | i << 8 | (left >> 8 & 255) as u32) << 8
    }
    /// The general case.
    #[inline(never)]
    unsafe fn long_chain(&self, p: i64, q: i64) -> u64 {
        let length = (p - q) as u32;
        let first = u64::from(*self.b.at(p - 1));
        if length > LONGEST_LIST || self.link_next.get() + length > self.link_end.get() {
            return first | u64::from(POSITION | (p - 1) as u32) << 8;
        }
        let left = |i: u32| u32::from(*self.b.at(p - i64::from(i)));
        // The three characters from the i-th one on. Beyond the end of the chain they do not matter.
        let three = |i: u32| left(i) | left(i + 1) << 8 | left(i + 2) << 16;
        let mut result = 0u32;
        let mut entry: *mut u32 = &raw mut result;
        let mut i = 1;
        loop {
            // finds the entry for the suffix that begins with the i-th character
            let rest = length - i;
            if rest <= 3 {
                *entry = three(i + 1);
                break;
            }
            if rest == 4 && left(length) < 128 {
                *entry = three(i + 1) | left(i + 4) << 24;
                break;
            }
            let link = self.link_next.get();
            self.link_next.set(link + 1);
            if left(i + 1) == left(i) {
                let mut run = 1;
                while run < LONGEST_RUN && left(i + run + 1) == left(i) {
                    run += 1;
                }
                i += run;
                if length.wrapping_sub(i) <= 3 {
                    self.link_next.set(link);
                    *entry = RUN | run << RUN_SHIFT | three(i + 1);
                    break;
                }
                *entry = RUN | THEN_LIST | run << RUN_SHIFT | link;
            } else {
                i += 1;
                *entry = LIST | link << 8 | left(i);
            }
            entry = self.b.links.add(link as usize);
        }
        first | u64::from(result) << 8
    }
    /// Contains the start of a piece, or lies so close to the start of the text that the fast path would read before
    /// it.
    #[inline(never)]
    unsafe fn special_chain(&self, p: i64, q: i64, key: u64) -> u64 {
        let piece = i64::from(self.b.piece);
        if self.piece_start.get() == p {
            note(&self.b.has_start[self.map.bucket(key) as usize]);
        }
        if self.piece_start.get() > q {
            self.piece_start.set(if q < 0 { -1 } else { q / piece * piece });
        }
        self.special.set(self.piece_start.get().max(8));
        if p == 0 {
            return 0; // nothing to the left; the scan knows its position
        }
        u64::from(*self.b.at(p - 1)) | u64::from(POSITION | (p - 1) as u32) << 8
    }

    /// Code strings of the suffixes in [low, high) from that of the one at `high`, into `window`, which begins at
    /// `base`. With deep records, the number of bits up to the end of the text as well.
    #[inline(always)]
    unsafe fn code_strings<R: Record>(&self, base: i64, low: i64, high: i64, window: *mut u64, bits: *mut u32) {
        let pair = self.codes.pair.as_ptr();
        let text = self.b.at(base - 1);
        let (low, high) = ((low - base) as usize, (high - base) as usize);
        let mut w = *window.add(high);
        let mut length = if R::DEEP { *bits.add(high) } else { 0 };
        let mut i = high;
        while i > low {
            i -= 1;
            let code = *pair.add(usize::from(load::<u16>(text.add(i))));
            w = prepend(code, w);
            *window.add(i) = w;
            if R::DEEP {
                length = length.wrapping_add(codes::length(code));
                *bits.add(i) = length;
            }
        }
    }

    /// Which of the 64 suffixes from `at` on are B*: bit k stands for at + 63 - k. `right` is the type of suffix at +
    /// 64, 1 for B, and becomes that of suffix `at`.
    #[inline(always)]
    unsafe fn stars_at(&self, at: i64, right: &mut u8) -> u64 {
        let p = self.b.at(at);
        let (a0, b0): (__m256i, __m256i) = (load(p), load(p.add(1)));
        let (a1, b1): (__m256i, __m256i) = (load(p.add(32)), load(p.add(33)));
        let mut less = !reversed_mask(
            _mm256_cmpeq_epi8(_mm256_max_epu8(a0, b0), a0),
            _mm256_cmpeq_epi8(_mm256_max_epu8(a1, b1), a1),
        );
        let mut same = reversed_mask(_mm256_cmpeq_epi8(a0, b0), _mm256_cmpeq_epi8(a1, b1));
        if unlikely(at + 64 >= i64::from(self.n)) {
            // the last suffix is of type A, whatever lies behind it
            let drop = at + 64 - (i64::from(self.n) - 1);
            let valid = if drop >= 64 { 0 } else { u64::MAX << drop };
            less &= valid;
            same &= valid;
        }
        // A suffix is of type B if its first character is less than the next one, and if they are the same, when its
        // neighbour is: exactly how an adder passes on its carry.
        let mut sum = 0;
        *right = _addcarry_u64(*right, less | same, less, &mut sum);
        let types = sum ^ same; // of the right neighbours
        (types >> 1 | u64::from(*right) << 63) & !types
    }
    unsafe fn type_at(&self, i: i64) -> u8 {
        let n = i64::from(self.n);
        let mut i = i;
        while i + 1 < n && *self.b.at(i) == *self.b.at(i + 1) {
            i += 1;
        }
        u8::from(i + 1 < n && *self.b.at(i) < *self.b.at(i + 1))
    }
    /// The nearest B* suffix to the left of B* suffix p, or -1. For p = n: the last one.
    unsafe fn star_before(&self, p: i64) -> i64 {
        let mut i = p;
        if p < i64::from(self.n) {
            while i > 0 && *self.b.at(i - 1) <= *self.b.at(i) {
                i -= 1;
            }
            if i == 0 {
                return -1;
            }
        }
        i -= 1;
        while i > 0 && *self.b.at(i - 1) >= *self.b.at(i) {
            i -= 1;
        }
        i - 1
    }

    // ---- sorting

    /// Joins what several threads have put into a bucket.
    pub unsafe fn join<R: Record>(&self, bucket: u32, desks: &[*mut Desk]) -> List {
        let mut list = List { block: 0, count: 0, differ: 0 };
        for (t, d) in desks.iter().enumerate() {
            let end = *(&raw mut (**d).end).cast::<u32>().add(bucket as usize);
            let (c, here) = (end / R::BLOCK, (end % R::BLOCK) as usize);
            let block = self.record::<R>(c * R::BLOCK);
            let unfinished = (&raw const (**d).lines).cast::<R>().add(bucket as usize * LINE);
            core::ptr::copy_nonoverlapping(unfinished, block.add(here / LINE * LINE), here % LINE);
            if t == 0 {
                list.block = c;
                list.count = here as u32;
                let mut k = self.next_block::<R>(c);
                while k != NONE {
                    list.count += R::BLOCK;
                    k = self.next_block::<R>(k);
                }
                continue;
            }
            let full = self.next_block::<R>(c);
            if full != NONE {
                // these go behind the first block
                let mut last = full;
                loop {
                    list.count += R::BLOCK;
                    let k = self.next_block::<R>(last);
                    if k == NONE {
                        break;
                    }
                    last = k;
                }
                self.link_block::<R>(last, self.next_block::<R>(list.block));
                self.link_block::<R>(list.block, full);
            }
            let mut moved = 0;
            while moved < here {
                let at = list.count % R::BLOCK;
                let now = (here - moved).min((R::BLOCK - at) as usize);
                let to = self.record::<R>(list.block * R::BLOCK + at);
                core::ptr::copy_nonoverlapping(block.add(moved), to, now);
                moved += now;
                list.count += now as u32;
                if at + now as u32 == R::BLOCK {
                    let k = self.take_block::<R>();
                    self.link_block::<R>(k, list.block);
                    list.block = k;
                }
            }
            self.give_block::<R>(c);
        }
        list
    }
    /// The block to be fetched while the first one sorted next is being read.
    pub fn fetch_next(&self, block: u32) {
        self.upcoming.set(block);
    }
    /// The first block of a bucket that this desk has filled, for `fetch_next()`.
    pub unsafe fn first_block<R: Record>(d: *const Desk, bucket: u32) -> u32 {
        *(&raw const (*d).end).cast::<u32>().add(bucket as usize) / R::BLOCK
    }

    /// Sorts the records of a list and hands them to the sink. Frees the blocks before.
    pub unsafe fn sort<R: Record, S: Sink>(&self, list: List, mut bucket: Bucket, sink: &mut S) {
        if cancelled() {
            give_up();
        }
        if list.count == 0 {
            return self.give_block::<R>(list.block);
        }
        if list.count as usize > MAX_LOCAL {
            return self.divide::<R, S>(list, bucket, sink);
        }
        let count = list.count;
        let (mut c, mut here) = (list.block, count % R::BLOCK);
        if here == 0 {
            let empty = c;
            c = self.next_block::<R>(c);
            self.give_block::<R>(empty);
            here = R::BLOCK;
        }
        let any = (*self.record::<R>(c * R::BLOCK)).key();
        if !bucket.same_start {
            bucket.key = any;
        }
        let first_block = c;
        // where the records are: one entry for each block
        let mut block = [core::ptr::null::<R>(); MAX_LOCAL / 256 + 2];
        let mut blocks = 0;
        let mut differ = 0;
        let (mut words, values) = (self.words(), self.values());
        let mut i = 0usize;
        while c != NONE {
            // Fetch as much of the next bucket as is being read of this one.
            let upcoming = self.upcoming.get();
            if upcoming != NONE {
                let p: *const i8 = self.record::<R>(upcoming * R::BLOCK).cast();
                for k in (0..R::BLOCK as usize * size_of::<R>()).step_by(64) {
                    _mm_prefetch::<_MM_HINT_T1>(p.add(k));
                }
                self.upcoming.set(self.next_block::<R>(upcoming));
            }
            // The records of the first block, which may be short, get the indexes up to the end of the block.
            let r = self.record::<R>(c * R::BLOCK).cast_const().wrapping_sub(i);
            block[blocks] = r;
            blocks += 1;
            let end = i + here as usize;
            while i < end {
                let r = &*r.wrapping_add(i);
                differ |= r.key() ^ any;
                *words.add(i) = WORD_BASE | (r.key() << bucket.common >> 3 & !INDEX_MASK) | i as u64;
                *values.add(i) = r.value();
                i += 1;
            }
            c = self.next_block::<R>(c);
            here = R::BLOCK;
        }
        if differ << bucket.common >> 3 & !INDEX_MASK != 0 {
            let sorted = (&raw mut (*self.d).sorted).cast();
            sort_words(words, count as usize, sorted, false);
            words = sorted;
        }
        let first = if count % R::BLOCK != 0 { count % R::BLOCK } else { R::BLOCK };
        let record_of = |i: u32| {
            let k = if i < first { 0 } else { (i - first) / R::BLOCK + 1 };
            (*block.as_ptr().add(k as usize)).wrapping_add(i as usize)
        };
        self.break_ties::<R>(words, count, &bucket, &record_of);
        if CHECKS {
            self.check_order(words, count, &bucket);
        }
        // Only now, as queues will soon overwrite them.
        let mut c = first_block;
        while c != NONE {
            let done = c;
            c = self.next_block::<R>(c);
            self.give_block::<R>(done);
        }
        sink.take(words, count, &bucket, values);
    }

    // ---- large buckets

    /// Calls f for the records of a list.
    unsafe fn for_each<R: Record>(&self, list: &List, mut f: impl FnMut(*mut R)) {
        let (mut i, mut here) = (list.block, list.count % R::BLOCK);
        if here == 0 {
            i = self.next_block::<R>(i);
            here = R::BLOCK;
        }
        while i != NONE {
            let r = self.record::<R>(i * R::BLOCK);
            i = self.next_block::<R>(i);
            if i != NONE {
                self.prefetch_block::<R>(i);
            }
            for k in 0..here as usize {
                f(r.add(k));
            }
            here = R::BLOCK;
        }
    }
    #[inline(always)]
    unsafe fn prefetch_block<R: Record>(&self, b: u32) {
        let p = self.record::<R>(b * R::BLOCK).cast::<u8>();
        for i in 0..8 {
            prefetch(p.add(64 * i));
        }
    }

    /// Too many records for the local arrays: distribute them once more.
    unsafe fn divide<R: Record, S: Sink>(&self, list: List, mut bucket: Bucket, sink: &mut S) {
        let count = list.count;
        self.upcoming.set(NONE);
        self.spend(i64::from(count));
        if bucket.level >= MAX_LEVEL {
            give_up();
        }
        let with_records = if count % R::BLOCK != 0 { list.block } else { self.next_block::<R>(list.block) };
        let one = self.record::<R>(with_records * R::BLOCK).cast_const();
        let mut differ = list.differ;
        let compare = || {
            let (mut differ, any) = (0, (*one).key());
            self.for_each::<R>(&list, |r| differ |= (*r).key() ^ any);
            differ
        };
        if differ == 0 {
            differ = compare();
        }
        if differ == 0 && !bucket.same_start {
            bucket.key = (*one).key();
            bucket.same_start = true;
            if R::DEEP {
                self.for_each::<R>(&list, |r| *r = R::new((*r).deeper(), 0, (*r).value()));
                bucket.common = 0;
                differ = compare();
            }
        }
        while differ == 0 {
            // All keys are the same: go on with the text itself where the common prefix ends.
            let first = position_of((*one).value());
            let (mut last, mut depth) = (0, self.n);
            self.for_each::<R>(&list, |r| {
                let p = position_of((*r).value());
                if p != first {
                    depth = self.common_prefix(first, p, bucket.depth, depth);
                }
                last = last.max(p);
            });
            self.spend(2 * i64::from(count));
            bucket.depth = depth;
            bucket.common = 0;
            self.for_each::<R>(&list, |r| {
                *r = R::new(self.text_at(position_of((*r).value()) + depth), (*r).deeper(), (*r).value())
            });
            differ = compare();
            // The shortest suffix is a prefix of all others, and there are more than a few: a very unusual text.
            if differ == 0 && last + depth >= self.n {
                give_up();
            }
        }
        let shared = differ.leading_zeros().min(64 - DIVIDE_BITS);
        const PARTS: usize = 1 << DIVIDE_BITS;
        #[derive(Clone, Copy)]
        struct Part {
            end: u32,
            count: u32,
            any: u64,
            differ: u64,
        }
        let mut part = [Part { end: 0, count: 0, any: 0, differ: 0 }; PARTS];
        for p in &mut part {
            let k = self.take_block::<R>();
            self.link_block::<R>(k, NONE);
            p.end = k * R::BLOCK;
        }
        let (mut c, mut here) = (list.block, count % R::BLOCK);
        while c != NONE {
            let r = self.record::<R>(c * R::BLOCK).cast_const();
            let following = self.next_block::<R>(c);
            if following != NONE {
                self.prefetch_block::<R>(following);
            }
            for k in 0..here as usize {
                let r = *r.add(k);
                let p = &mut part[(r.key() << shared >> (64 - DIVIDE_BITS)) as usize & (PARTS - 1)];
                *self.record::<R>(p.end) = r;
                p.end += 1;
                if p.count == 0 {
                    p.any = r.key();
                }
                p.count += 1;
                p.differ |= r.key() ^ p.any;
                if p.end % R::BLOCK == 0 {
                    let k = self.take_block::<R>();
                    self.link_block::<R>(k, p.end / R::BLOCK - 1);
                    p.end = k * R::BLOCK;
                }
            }
            self.give_block::<R>(c);
            c = following;
            here = R::BLOCK;
        }
        bucket.common = (shared + DIVIDE_BITS).min(63);
        bucket.level += 1;
        for p in part.iter().rev() {
            let list = List { block: p.end / R::BLOCK, count: p.count, differ: p.differ };
            self.sort::<R, S>(list, bucket, sink);
        }
    }

    // ---- ties: words with equal keys, which hold only 47 bits of the code

    #[inline(always)]
    unsafe fn position_in(&self, word: u64) -> u32 {
        position_of(*self.values().add((word & INDEX_MASK) as usize))
    }

    /// Orders words with equal keys, first by the rest of the code in the records and then by the text.
    unsafe fn break_ties<R: Record>(
        &self, words: *mut u64, count: u32, bucket: &Bucket, record_of: &impl Fn(u32) -> *const R,
    ) {
        let group: *mut Group = (&raw mut (*self.d).groups).cast();
        let mut groups = 0;
        core::ptr::write_bytes(words.add(count as usize), 0, 5); // equal to nothing
        for_groups(words, count as usize, |at, number| {
            let key = *words.add(at) & !INDEX_MASK;
            // The words hold the key's bits from bucket.common on, but the key ends at bit 64.
            let bit = (bucket.common + WORD_KEY_BITS).min(64);
            self.by_code::<R>(words.add(at), number, bit, record_of, &mut |w: *mut u64, k: usize| {
                let mut depth = bucket.depth;
                if R::DEEP {
                    let r = record_of((*w & INDEX_MASK) as u32);
                    if !bucket.same_start && (*r).deeper() != 0 {
                        depth = self.b.skip as u32;
                    }
                }
                let at = w.offset_from(words) as u32;
                *group.add(groups) = Group { at, count: k as u32, depth };
                groups += 1;
            });
            // The keys were replaced, but the scan looks at them.
            for i in 0..number {
                *words.add(at + i) = key | (*words.add(at + i) & INDEX_MASK);
            }
        });
        // Keep a number of text accesses under way.
        let (mut ahead, mut pending) = (0, 0);
        for g in 0..groups {
            while ahead < groups && pending < 24 {
                let a = *group.add(ahead);
                for i in 0..a.count.min(64) {
                    self.prefetch_text(*words.add((a.at + i) as usize), a.depth);
                }
                pending += a.count;
                ahead += 1;
            }
            let g = *group.add(g);
            let w = words.add(g.at as usize);
            let key = *w & !INDEX_MASK;
            self.refine(w, g.count as usize, g.depth);
            if g.count > 2 {
                for i in 0..g.count as usize {
                    *w.add(i) = key | (*w.add(i) & INDEX_MASK);
                }
            }
            pending -= g.count;
        }
    }

    /// Sorts words by the code of their records from bit `bit` on. Calls rest(words, count) for groups with the same
    /// code to the end.
    unsafe fn by_code<R: Record>(
        &self, w: *mut u64, count: usize, bit: u32, record_of: &impl Fn(u32) -> *const R,
        rest: &mut impl FnMut(*mut u64, usize),
    ) {
        if bit >= if R::DEEP { 128 } else { 64 } {
            return rest(w, count);
        }
        let code = |word: u64| {
            let r = &*record_of((word & INDEX_MASK) as u32);
            if !R::DEEP {
                r.key() << bit
            } else if bit < 64 {
                r.key() << bit | r.deeper() >> 1 >> (63 - bit)
            } else {
                r.deeper() << (bit - 64)
            }
        };
        if count == 2 {
            let (x, y) = (*w, *w.add(1));
            let (a, b) = (code(x), code(y));
            if a != b {
                *w = if a < b { x } else { y };
                *w.add(1) = if a < b { y } else { x };
                return;
            }
            return self.by_code::<R>(w, count, bit + 64, record_of, rest);
        }
        let any = code(*w);
        let differ = (0..count).fold(0, |d, i| d | (code(*w.add(i)) ^ any));
        if differ == 0 {
            return self.by_code::<R>(w, count, bit + 64, record_of, rest);
        }
        let same = differ.leading_zeros();
        for i in 0..count {
            let word = *w.add(i);
            *w.add(i) = WORD_BASE | (code(word) << same >> 3 & !INDEX_MASK) | (word & INDEX_MASK);
        }
        sort_words(w, count, self.scratch_for(w), true);
        let next = bit + (same + WORD_KEY_BITS).min(64);
        let mut i = 0;
        while i + 1 < count {
            let end = end_of_group(w, i, count);
            if end - i > 1 {
                self.by_code::<R>(w.add(i), end - i, next, record_of, rest);
            }
            i = end;
        }
    }
    unsafe fn scratch_for(&self, w: *const u64) -> *mut u64 {
        let words = self.words();
        let inside = w >= words.cast_const() && w < words.add(MAX_LOCAL).cast_const();
        if inside { (&raw mut (*self.d).sorted).cast() } else { words }
    }

    #[inline(always)]
    unsafe fn prefetch_text(&self, word: u64, depth: u32) {
        let p = self.text.wrapping_add((self.position_in(word) + depth) as usize);
        prefetch(p);
        prefetch(p.wrapping_add(31));
    }

    unsafe fn refine(&self, mut w: *mut u64, mut count: usize, mut depth: u32) {
        let text_at = |p: u32| load::<__m256i>(self.text.add(p as usize));
        while count > 1 {
            if count == 2 {
                let (x, y) = (*w, *w.add(1));
                let (a, b) = (self.position_in(x), self.position_in(y));
                let l = self.common_prefix(a, b, depth, self.n);
                let swap = if a.max(b) + l >= self.n { a < b } else { self.at(a + l) > self.at(b + l) };
                *w = if swap { y } else { x };
                *w.add(1) = if swap { x } else { y };
                return;
            }
            self.spend(count as i64);
            let first = self.position_in(*w);
            let reference = text_at(first + depth);
            let mut differ = _mm256_setzero_si256();
            let mut last = first;
            for i in 1..count {
                if count > 64 && i + 24 < count {
                    self.prefetch_text(*w.add(i + 24), depth); // see break_ties()
                }
                let p = self.position_in(*w.add(i));
                differ = _mm256_or_si256(differ, _mm256_xor_si256(reference, text_at(p + depth)));
                last = last.max(p);
            }
            let same = _mm256_movemask_epi8(_mm256_cmpeq_epi8(differ, _mm256_setzero_si256())) as u32;
            let mut l;
            if same != !0 && last + depth + 32 <= self.n {
                l = depth + same.trailing_ones();
            } else {
                // long, or close to the end of the text
                l = self.n;
                for i in 1..count {
                    l = self.common_prefix(first, self.position_in(*w.add(i)), depth, l);
                }
            }
            if last + l >= self.n {
                // the shortest suffix is a prefix of all others: it comes first
                for i in 0..count {
                    if self.position_in(*w.add(i)) == last {
                        core::ptr::swap(w, w.add(i));
                    }
                }
                w = w.add(1);
                count -= 1;
                depth = l;
                continue;
            }
            for i in 0..count {
                let word = *w.add(i);
                let key = self.text_at(self.position_in(word) + l);
                *w.add(i) = WORD_BASE | (key >> 3 & !INDEX_MASK) | (word & INDEX_MASK);
            }
            sort_words(w, count, self.scratch_for(w), true);
            // Groups that are still equal: recurse, except for the largest one, which is the next round.
            depth = l + WORD_KEY_BITS / 8;
            let mut largest = (0, 1);
            let mut i = 0;
            while i + 1 < count {
                let end = end_of_group(w, i, count);
                let mut group = (i, end - i);
                if group.1 > largest.1 {
                    core::mem::swap(&mut group, &mut largest);
                }
                if group.1 > 1 {
                    self.refine(w.add(group.0), group.1, depth);
                }
                i = end;
            }
            w = w.add(largest.0);
            count = largest.1;
        }
    }

    /// Length of the common prefix of the suffixes a and b, known to be at least `depth`, but at most `limit`.
    unsafe fn common_prefix(&self, a: u32, b: u32, mut depth: u32, limit: u32) -> u32 {
        let (a, b) = (a.min(b), a.max(b));
        let room = limit.min(self.n - b);
        let differ = |at: u32| {
            let x: __m256i = load(self.text.add((a + at) as usize));
            let y: __m256i = load(self.text.add((b + at) as usize));
            !(_mm256_movemask_epi8(_mm256_cmpeq_epi8(x, y)) as u32)
        };
        for _ in 0..2 {
            if depth >= room {
                return room;
            }
            let m = differ(depth);
            if m != 0 {
                return room.min(depth + m.trailing_zeros());
            }
            depth += 32;
        }
        // A long repeat. The same two copies will be compared again and again at other offsets: remember it.
        let distance = b - a;
        let r = (&raw mut (*self.d).repeats).cast::<Repeat>().add((distance.wrapping_mul(2654435769) >> 22) as usize);
        if (*r).distance == distance && a >= (*r).from && a + depth <= (*r).to {
            return room.min((*r).to - a);
        }
        let end = self.n - b;
        while depth < end {
            self.spend(1);
            let m = differ(depth);
            if m != 0 {
                depth += m.trailing_zeros();
                break;
            }
            depth += 32;
        }
        depth = depth.min(end);
        *r = Repeat { distance, from: a, to: a + depth };
        room.min(depth)
    }

    /// Eight characters as a number that compares like them; zeros behind the end.
    #[inline(always)]
    unsafe fn text_at(&self, p: u32) -> u64 {
        let n = self.n;
        if likely(p + 8 <= n) {
            return load::<u64>(self.text.add(p as usize)).swap_bytes();
        }
        if p >= n {
            return 0;
        }
        load::<u64>(self.text.add(p as usize)).swap_bytes() & u64::MAX << (8 * (8 - (n - p)))
    }

    /// Compares each suffix with the next one, character by character. Leaves out those that agree for very long, or it
    /// would take forever; check_transform() finds wrong results there.
    unsafe fn check_order(&self, words: *const u64, count: u32, bucket: &Bucket) {
        for i in 0..count.saturating_sub(1) as usize {
            let (a, b) = (self.position_in(*words.add(i)), self.position_in(*words.add(i + 1)));
            let mut l = 0;
            while a.max(b) + l < self.n && self.at(a + l) == self.at(b + l) && l < 1000 {
                l += 1;
            }
            let right =
                l == 1000 || (a != b && if a.max(b) + l == self.n { a > b } else { self.at(a + l) < self.at(b + l) });
            assert!(
                right,
                "BWT order is wrong: suffixes {a} and {b} of {}, common prefix {l}. Entries {i} and {} of {count}, \
                 skip {}, bucket: common {}, same start {}, depth {}, level {}",
                self.n,
                i + 1,
                self.b.skip,
                bucket.common,
                bucket.same_start,
                bucket.depth,
                bucket.level
            );
        }
    }
}

/// Words from i on that differ only in their indexes.
#[inline(always)]
unsafe fn end_of_group(w: *const u64, i: usize, count: usize) -> usize {
    let mut end = i + 1;
    while end < count && *w.add(end) ^ *w.add(i) <= INDEX_MASK {
        end += 1;
    }
    end
}
/// Calls f(at, number) for each group of words in w[0, count) that differ only in their indexes. Up to five words
/// behind them get overwritten.
#[inline(always)]
unsafe fn for_groups(w: *const u64, count: usize, mut f: impl FnMut(usize, usize)) {
    let limit = _mm256_set1_epi64x(INDEX_MASK as i64 + 1);
    let mut i = 0;
    while i + 1 < count {
        let differ = _mm256_xor_si256(load(w.add(i).cast()), load(w.add(i + 1).cast()));
        let same = _mm256_movemask_pd(_mm256_castsi256_pd(_mm256_cmpgt_epi64(limit, differ))) as u32;
        if same == 0 {
            i += 4;
            continue;
        }
        i += same.trailing_zeros() as usize;
        if i + 1 >= count {
            break;
        }
        let end = end_of_group(w, i, count);
        f(i, end - i);
        i = end;
    }
}
