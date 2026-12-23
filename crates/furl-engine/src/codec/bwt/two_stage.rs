//! The suffix sorter behind bwt::forward for large blocks. Very repetitive ones are left to compact.rs.
//!
//! With many threads at work, memory is the bottleneck: one random access to the text costs a whole 64-byte line, and a
//! classic suffix sorter makes several per byte. This one makes almost none.
//!
//! Vocabulary: a suffix is of type B if it is smaller than its right neighbour in the text, else of type A (the last
//! one is A). B* suffixes are those of type B followed by one of type A, about a third of all. Once they are sorted,
//! two scans place all others: right to left through the sorted order for type B, left to right for type A. Each suffix
//! met in a scan places its left neighbour in the text.
//!
//!  1. Codes: an order-preserving prefix code for characters given the one before, from a sample. Its code strings
//!     compare like the text, but 64 bits of them cover 10 to 20 characters.
//!  2. BucketMap: cuts the key range into buckets of similar size, from a sample again.
//!  3. Worker::scatter(): one pass over the text sends a record of each B* suffix to its bucket: 64 bits of code, the
//!     position, and the characters to its left up to the B* suffix before it. In repetitive texts many suffixes agree
//!     in that much; then records have another 64 bits of code.
//!  4. Worker::sort(): sorts a bucket. It fits the L2 cache.
//!  5. Scanner: goes through the sorted buckets from the largest key down and places their suffixes and those of type B
//!     that they lead to. Then the same in the other direction for type A.
//!
//! The scans pass suffixes on through queues, one per first character. An entry does not say which suffix it is, but
//! what the scan will need: the next characters to the left. So neither the text nor a suffix array is touched, all
//! access is sequential, and memory is recycled in chunks while it is still in the cache.
//!
//! One thread sorts each bucket when the scan needs it. Several threads scatter parts of the text; then one of them
//! scans while the others sort buckets ahead of it. Nobody ever waits for a thread that has not come: work that nobody
//! has begun is done by those who need it.
use core::sync::atomic::Ordering::{AcqRel, Acquire, Relaxed, Release};
use core::sync::atomic::{AtomicBool, AtomicPtr, AtomicU32};

use super::block::*;
use super::codes::Codes;
use super::scanner::{CHUNK_VALUES, ENTRY_MASK, START, ScanState, Scanner};
use super::word_sort::WORD_BASE;
use super::worker::{Bucket, Desk, Sink, Worker, position_of};
use super::{CHECKS, tell, wait_until};
use crate::base::unlikely;

pub const MAX_THREADS: usize = 16; // that work on one block

struct Memory {
    tables: *mut Tables,
    scan: *mut ScanState,
    desks: *mut Desk,
    arena: *mut u8,
}
const TABLES: usize = size_of::<Tables>().next_multiple_of(CHUNK);
impl Memory {
    unsafe fn new(at: *mut u8, threads: usize) -> Self {
        let scan = at.add(TABLES);
        let desks = scan.add(size_of::<ScanState>());
        Self {
            tables: at.cast(),
            scan: scan.cast(),
            desks: desks.cast(),
            arena: desks.add(threads * size_of::<Desk>()),
        }
    }
}

/// Bytes of page-aligned memory that a sort of n characters by so many threads needs.
pub fn memory(n: usize, threads: usize) -> usize {
    let threads = threads.clamp(1, MAX_THREADS);
    TABLES + size_of::<ScanState>() + threads * size_of::<Desk>() + Block::arena_size(n, threads as u32)
}

/// Fills the tables and decides on the kind of records.
unsafe fn prepare(block: &mut Block, memory: &Memory, threads: u32, allow_deep: bool) {
    let desk = memory.desks;
    Worker::clear(desk);
    let tables = &mut *memory.tables;
    let average_code = tables.codes.build(block.text, block.n, &mut (*memory.scan).tails_b); // borrowed
    let (keys, scratch) = ((&raw mut (*desk).words).cast(), (&raw mut (*desk).sorted).cast());
    let about = tables.map.build(block, &tables.codes, keys, scratch);
    // Texts that repeat all the time are not for this sorter. Two thirds is much, even for a table of numbers.
    if !CHECKS && about.same > 0.8 {
        give_up();
    }
    // Deep records pay if a good part of the suffixes agree in their keys, but not if most of them do: then the second
    // word of code hardly tells them apart either. Two sampled keys agree in less than neighbours among the hundred
    // times as many suffixes of the text will: 47 common bits here stand for some 60 there.
    let useful = if CHECKS { block.n % 2 == 0 } else { about.same > 0.125 && about.same < 0.286 };
    if allow_deep && useful && chunks_for::<Deep>(about.suffixes * 1.03, threads) <= block.chunks {
        block.skip = ((48.0 / average_code) as usize).clamp(2, MAX_SKIP);
    }
}

unsafe fn add_counts(block: &Block, desks: &[*mut Desk]) {
    let mut rows = 1; // row 0 is the sentinel's
    block.rows_before[0].store(rows, Relaxed);
    for c in 0..256 {
        for d in desks {
            let counts = &raw const (**d).counts.0;
            rows += (0..4).map(|k| (*counts)[k][c]).sum::<u32>();
        }
        block.rows_before[c + 1].store(rows, Relaxed);
    }
}

fn bucket_of(block: &Block, tables: &Tables, b: u32) -> Bucket {
    let b = b as usize;
    Bucket {
        common: u32::from(tables.map.common[b]),
        has_start: block.has_start[b].load(Relaxed),
        ..Default::default()
    }
}

#[inline(never)]
unsafe fn sort_alone<R: Record>(block: &Block, memory: &Memory) {
    let desk = memory.desks;
    let tables = &*memory.tables;
    let worker = Worker::new(block, tables, desk);
    worker.begin_scatter::<R>();
    worker.scatter::<R>(0, i64::from(block.n));
    add_counts(block, &[desk]);

    let mut scanner = Scanner::new(block, tables, &worker, memory.scan);
    scanner.begin_b();
    for b in (0..block.buckets).rev() {
        worker.fetch_next(if b != 0 { Worker::first_block::<R>(desk, b - 1) } else { NONE });
        worker.sort::<R, _>(worker.join::<R>(b, &[desk]), bucket_of(block, tables, b), &mut scanner);
    }
    scanner.end_b();
    scanner.scan_a();
}

/// Takes the sorted suffixes of a bucket and keeps their values for the scan, from the largest suffix to the smallest.
struct Keeper<'a> {
    b: &'a Block,
    codes: &'a Codes,
    worker: &'a Worker<'a>,
    first: u32,
    last: u32,
    count: u32,
    at: *mut u64,
    end: *mut u64,
}
impl<'a> Keeper<'a> {
    unsafe fn new(b: &'a Block, codes: &'a Codes, worker: &'a Worker<'a>) -> Self {
        let first = worker.take_chunk();
        let at: *mut u64 = b.chunk(first).cast();
        Self { b, codes, worker, first, last: first, count: 0, at, end: at.add(CHUNK_VALUES as usize) }
    }
    #[inline(always)]
    unsafe fn put(&mut self, v: u64) {
        if unlikely(self.at == self.end) {
            let c = self.worker.take_chunk();
            *self.b.next.add(self.last as usize) = c;
            self.last = c;
            self.at = self.b.chunk(c).cast();
            self.end = self.at.add(CHUNK_VALUES as usize);
        }
        *self.at = v;
        self.at = self.at.add(1);
    }
}
impl Sink for Keeper<'_> {
    unsafe fn take(&mut self, words: *const u64, count: u32, bucket: &Bucket, values: *const u64) {
        let common = bucket.common;
        let shared = if common != 0 { bucket.key >> (64 - common) << (64 - common) } else { 0 };
        self.count += count;
        let mut count = count as usize;
        while count != 0 {
            let key = if bucket.same_start {
                bucket.key
            } else {
                shared | ((*words.add(count - 1) & !INDEX_MASK) - WORD_BASE) << 3 >> common
            };
            let two = self.codes.first_two(key);
            // All words from `low` up stand for suffixes with the same first two characters.
            let low_key = self.codes.lowest_key_of(two >> 8, two & 255);
            let all = bucket.same_start || (common != 0 && low_key >> (64 - common) < shared >> (64 - common));
            let low = if all { 0 } else { WORD_BASE | (low_key << common >> 3 & !INDEX_MASK) };
            while count != 0 && *words.add(count - 1) >= low {
                let v = *values.add((*words.add(count - 1) & INDEX_MASK) as usize);
                let position = position_of(v);
                let start = bucket.has_start && self.b.pieces.at(position).is_some();
                let entry = if start { u64::from(position) | START } else { v & ENTRY_MASK };
                self.put(entry | u64::from(two) << 40);
                count -= 1;
            }
        }
    }
}

const UNTOUCHED: u32 = 0;
const TAKEN: u32 = 1;
const SORTED: u32 = 2;
#[repr(align(16))]
struct Prepared {
    state: AtomicU32,
    chunk: AtomicU32,
    count: AtomicU32,
}
#[repr(align(64))]
struct Apart<T>(T);

/// The same by several threads.
pub struct SharedSort {
    threads: usize,
    memory: Memory,
    block: Block,
    parts: u32,
    used: [AtomicBool; MAX_THREADS],       // desks that have scattered something,
    desks: [AtomicPtr<Desk>; MAX_THREADS], // and the list of those
    number: AtomicU32,
    joined: Apart<AtomicU32>,
    next_part: AtomicU32,
    parts_left: AtomicU32,
    scattered: AtomicU32, // 1 when all parts are done
    scanning: AtomicBool, // somebody does the scan
    failed: AtomicBool,
    done: AtomicBool,
    next_bucket: Apart<AtomicU32>,
    prepared: Apart<[Prepared; MAX_BUCKETS]>,
}
impl SharedSort {
    /// # Safety
    /// As for `two_stage()`, as long as this lives, with memory for so many threads.
    pub unsafe fn new(
        text: *const u8, n: usize, out: *mut u8, starts: &mut [u32], at: *mut u8, threads: usize,
    ) -> Box<Self> {
        let threads = threads.clamp(1, MAX_THREADS);
        let memory = Memory::new(at, threads);
        let block = Block::new(text, n, out, starts.as_mut_ptr(), starts.len(), memory.arena, threads as u32);
        let parts = ((n >> 16) as u32).max(1);
        let mut s = Box::new(Self {
            threads,
            memory,
            block,
            parts,
            used: [const { AtomicBool::new(false) }; MAX_THREADS],
            desks: [const { AtomicPtr::new(core::ptr::null_mut()) }; MAX_THREADS],
            number: AtomicU32::new(0),
            joined: Apart(AtomicU32::new(0)),
            next_part: AtomicU32::new(0),
            parts_left: AtomicU32::new(parts),
            scattered: AtomicU32::new(0),
            scanning: AtomicBool::new(false),
            failed: AtomicBool::new(false),
            done: AtomicBool::new(false),
            next_bucket: Apart(AtomicU32::new(0)),
            prepared: Apart(
                [const { Prepared { state: AtomicU32::new(UNTOUCHED), chunk: AtomicU32::new(0), count: AtomicU32::new(0) } };
                    MAX_BUCKETS],
            ),
        });
        let x = &mut *s;
        if !succeeds(|| prepare(&mut x.block, &x.memory, threads as u32, true)) {
            x.failed.store(true, Relaxed);
        }
        s
    }
    /// Takes part until there is nothing left to do for this thread. The transform is complete when all calls have
    /// returned, and there was at least one.
    pub unsafe fn work(&self) {
        if self.block.skip != 0 {
            self.work_with::<Deep>();
        } else {
            self.work_with::<Plain>();
        }
    }
    pub fn succeeded(&self) -> bool {
        self.done.load(Acquire)
    }

    fn part_begin(&self, k: u32) -> i64 {
        let n = u64::from(self.block.n);
        if k == self.parts {
            n as i64
        } else {
            (n * u64::from(k) / u64::from(self.parts)) as i64 & !(WINDOW as i64 - 1)
        }
    }
    fn fail(&self) {
        self.failed.store(true, Release);
        for p in &self.prepared.0[..self.block.buckets as usize] {
            tell(&p.state, SORTED); // wakes those who wait for a bucket
        }
    }
    fn desks(&self) -> ([*mut Desk; MAX_THREADS], usize) {
        (core::array::from_fn(|i| self.desks[i].load(Relaxed)), self.number.load(Relaxed) as usize)
    }

    unsafe fn work_with<R: Record>(&self) {
        let me = self.joined.0.fetch_add(1, Relaxed) as usize;
        if me >= self.threads || self.done.load(Acquire) || self.failed.load(Acquire) {
            return;
        }
        let desk = self.memory.desks.add(me);
        let worker = Worker::new(&self.block, &*self.memory.tables, desk);
        loop {
            let part = self.next_part.fetch_add(1, Relaxed);
            if part >= self.parts {
                break;
            }
            if !self.failed.load(Relaxed) {
                let good = succeeds(|| {
                    if !self.used[me].load(Relaxed) {
                        worker.begin_scatter::<R>();
                    }
                    self.used[me].store(true, Relaxed);
                    worker.scatter::<R>(self.part_begin(part), self.part_begin(part + 1));
                });
                if !good {
                    self.fail();
                }
            }
            if self.parts_left.fetch_sub(1, AcqRel) > 1 {
                continue;
            }
            let mut number = 0;
            for t in 0..self.threads {
                if self.used[t].load(Relaxed) {
                    self.desks[number].store(self.memory.desks.add(t), Relaxed);
                    number += 1;
                }
            }
            self.number.store(number as u32, Relaxed);
            add_counts(&self.block, &self.desks().0[..number]);
            self.next_bucket.0.store(self.block.buckets.wrapping_sub(1), Relaxed); // the scan begins with the last one
            tell(&self.scattered, 1);
        }
        wait_until(&self.scattered, |x| x != 0);
        let good = succeeds(|| {
            Worker::clear(desk);
            if self.scanning.swap(true, AcqRel) {
                self.sort_ahead::<R>(&worker);
            } else {
                self.scan::<R>(&worker);
            }
        });
        if !good {
            self.fail();
        }
    }

    fn take(&self, b: u32) -> bool {
        let state = &self.prepared.0[b as usize].state;
        state.load(Relaxed) == UNTOUCHED && state.compare_exchange(UNTOUCHED, TAKEN, Acquire, Acquire).is_ok()
    }

    unsafe fn sort_ahead<R: Record>(&self, worker: &Worker<'_>) {
        let (desks, number) = self.desks();
        let tables = &*self.memory.tables;
        loop {
            let b = self.next_bucket.0.fetch_sub(1, Relaxed).wrapping_sub(1);
            if b >= self.block.buckets || self.failed.load(Relaxed) {
                break;
            }
            if !self.take(b) {
                continue;
            }
            let mut keeper = Keeper::new(&self.block, &tables.codes, worker);
            let list = worker.join::<R>(b, &desks[..number]);
            worker.sort::<R, _>(list, bucket_of(&self.block, tables, b), &mut keeper);
            let p = &self.prepared.0[b as usize];
            p.chunk.store(keeper.first, Relaxed);
            p.count.store(keeper.count, Relaxed);
            tell(&p.state, SORTED);
            if worker.free_count() > 2 * FRESH {
                worker.return_chunks();
            }
        }
        worker.return_chunks();
    }

    unsafe fn scan<R: Record>(&self, worker: &Worker<'_>) {
        let (desks, number) = self.desks();
        let tables = &*self.memory.tables;
        let mut scanner = Scanner::new(&self.block, tables, worker, self.memory.scan);
        scanner.begin_b();
        for b in (0..self.block.buckets).rev() {
            if self.take(b) {
                let list = worker.join::<R>(b, &desks[..number]);
                worker.sort::<R, _>(list, bucket_of(&self.block, tables, b), &mut scanner);
                continue;
            }
            let p = &self.prepared.0[b as usize];
            wait_until(&p.state, |state| state == SORTED);
            if self.failed.load(Acquire) {
                give_up();
            }
            scanner.place_ready(p.chunk.load(Relaxed), p.count.load(Relaxed));
        }
        scanner.end_b();
        scanner.scan_a();
        self.done.store(true, Release);
    }
}

/// Writes the transform as described for bwt::forward, except that empty pieces keep what `starts` holds. Returns false
/// if the text would take too long or too much memory; `out` and `starts` are garbage then. n is at least 2.
pub unsafe fn two_stage(text: *const u8, n: usize, out: *mut u8, starts: &mut [u32], at: *mut u8) -> bool {
    let memory = Memory::new(at, 1);
    let mut deep = true;
    loop {
        let mut block = Block::new(text, n, out, starts.as_mut_ptr(), starts.len(), memory.arena, 1);
        let good = succeeds(|| {
            prepare(&mut block, &memory, 1, deep);
            if block.skip != 0 {
                sort_alone::<Deep>(&block, &memory);
            } else {
                sort_alone::<Plain>(&block, &memory);
            }
        });
        if good || block.skip == 0 {
            return good;
        }
        deep = false; // plain records need less memory
        starts.fill(0);
    }
}
