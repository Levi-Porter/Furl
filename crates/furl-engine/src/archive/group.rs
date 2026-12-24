//! A group: a stretch of the stream that is held in memory while it is packed or unpacked.
use core::sync::atomic::{AtomicU64, Ordering};
use std::sync::Arc;

use super::index::Repeat;
use crate::StopToken;
use crate::base::bytes::ByteWriter;
use crate::base::heap;
use crate::base::memory::{Arena, Stock};
use crate::base::pool::{Pool, works_for};
use crate::base::{Buffer, Fault, Res, SLACK};
use crate::codec::text::words::WordCounter;
use crate::codec::{bwt, lz, runs};

/// Where a file lies in the group (or the part of it that does).
#[derive(Clone, Copy, Default, Debug)]
pub struct FilePart {
    /// In the group.
    pub offset: u64,
    pub size: u64,
    /// Of its first byte within the file.
    pub file_offset: u64,
}

/// What everybody who works for the caller needs.
#[derive(Clone, Copy)]
pub struct Job<'a> {
    pub pool: &'a Pool,
    pub stop: &'a StopToken,
    pub bytes_done: &'a AtomicU64,
}
impl Job<'_> {
    /// Also tells the codecs that this thread calls afterwards when to stop.
    pub fn check(&self) -> Res {
        works_for(self.stop);
        if self.stop.stopped() { Err(Fault::Cancelled) } else { Ok(()) }
    }
    pub fn done(&self, bytes: u64) {
        self.bytes_done.fetch_add(bytes, Ordering::Relaxed);
    }
}

/// Receives finished blocks: their number, position within the group's payload and content. Called from many threads, but
/// numbers and positions are given out in order.
pub type BlockSink<'a> = &'a (dyn Fn(usize, u64, &[u8]) -> Res + Sync);

/// Lets go of something when the last one who needs it is done.
pub struct Owner(Option<Box<dyn FnOnce() + Send + Sync>>);
impl Owner {
    pub fn new(let_go: impl FnOnce() + Send + Sync + 'static) -> Arc<Self> {
        Arc::new(Self(Some(Box::new(let_go))))
    }
}
impl Drop for Owner {
    fn drop(&mut self) {
        if let Some(let_go) = self.0.take() {
            let_go();
        }
    }
}

/// The bytes of a group, readable `SLACK` bytes past their end. They are only there as long as somebody has the `Owner`
/// that belongs to them.
#[derive(Clone, Copy)]
pub struct RawBytes {
    data: *const u8,
    size: usize,
}
unsafe impl Send for RawBytes {}
unsafe impl Sync for RawBytes {}
impl RawBytes {
    pub const fn new(data: *const u8, size: usize) -> Self {
        Self { data, size }
    }
    pub const fn ptr(self) -> *const u8 {
        self.data
    }
    pub const fn len(self) -> usize {
        self.size
    }
    pub const fn is_empty(self) -> bool {
        self.size == 0
    }
    /// # Safety
    /// Whoever calls holds the owner for as long as the result is used, and nobody writes there.
    pub unsafe fn part<'a>(self, at: usize, size: usize) -> &'a [u8] {
        debug_assert!(at <= self.size && size <= self.size - at);
        core::slice::from_raw_parts(self.data.add(at), size)
    }
    pub unsafe fn all<'a>(self) -> &'a [u8] {
        self.part(0, self.size)
    }
}

/// Copies bytes of a group, from a position on.
pub type Read<'a> = &'a (dyn Fn(u64, &mut [u8]) + Sync);

pub struct RawGroup<'a> {
    pub bytes: RawBytes,
    /// May serve as working space and be garbage afterwards.
    pub scratch: bool,
    /// Lets go of them; happens as soon as they are not needed any more.
    pub owner: Option<Arc<Owner>>,
    /// For whoever needs a good deal of them and only once: when they lie in a file, that takes less than to look at them
    /// there. None if they are in memory. What cannot be read is zero.
    pub read: Option<Read<'a>>,
    /// Of the file: `bytes` are only valid as long as somebody has this.
    pub view: Option<Arc<Owner>>,
    /// Checksums of the content that are still to be made, if any.
    pub leaves: &'a [AtomicU64],
    /// Of samples, if they have been counted already.
    pub words: &'a [WordCounter],
    /// Working memory that all groups have in common.
    pub space: &'a Stock<Arena>,
    /// No other group comes after this one ...
    pub last: bool,
    /// ... nor before.
    pub alone: bool,
    /// How to pack it, see `Patience`.
    pub thorough: bool,
    /// Called once, by any thread: there is hardly more left to begin than the threads can do at a time, so the next group
    /// should make its preparations.
    pub nearly_done: &'a (dyn Fn() + Sync),
}

/// The highest level packs everything the thorough way. The standard level does so where it hardly shows in the time.
/// Tests change the limits to see all ways at work.
pub struct Patience {
    /// For text, if there is no more of it than this: not enough for blocks for all threads anyway.
    pub text: AtomicU64,
    /// For everything, if files are no larger than this on average. To open them takes longer than all else then, as a
    /// virus scanner looks at each of them. Most of them are source code and the like, which gains the most.
    pub file: AtomicU64,
}
pub static PATIENCE: Patience = Patience { text: AtomicU64::new(64 << 20), file: AtomicU64::new(48 << 10) };

/// What the search for repeats has found.
#[derive(Default)]
pub struct Repeats {
    /// Sorted by target. Targets do not overlap, and every source ends before its target begins.
    pub taken: Vec<Repeat>,
    /// Repeats that are left to the lanes, because these make more of them; also sorted by target.
    pub left: Vec<Repeat>,
}

/// Small metadata is packed with whatever codec suits it best. The first byte of the result names it.
pub fn pack_small(data: &[u8]) -> Vec<u8> {
    let mut best = heap::list(data.len() + 1);
    best.push(0);
    best.extend_from_slice(data);
    let n = data.len();
    if !(16..=bwt::MAX_BLOCK).contains(&n) {
        return best;
    }
    let mut input = Buffer::copy_of(data);
    input.clear_slack();
    let mut out = Buffer::<u8>::with_size(runs::bound(n).max(lz::bound(n)) + SLACK);
    let mut offer = |method: u8, start: Option<u32>, coded: &[u8]| {
        if coded.is_empty() {
            return;
        }
        let mut w = ByteWriter::new();
        w.byte(method.into());
        w.number(n as u64);
        if let Some(start) = start {
            w.number(start.into());
        }
        w.bytes(coded);
        if w.len() < best.len() {
            best = w.into_data();
        }
    };
    unsafe {
        let mut sorted = Buffer::<u8>::with_size(n + SLACK);
        let mut start = [0];
        bwt::forward(input.ptr(), n, sorted.mut_ptr(), &mut start, &mut bwt::Workspace::default());
        let size = runs::encode(sorted.ptr(), n, out.mut_ptr(), &mut runs::Workspace::default());
        offer(1, Some(start[0]), &out[..size]);
        if n <= lz::MAX_BLOCK {
            let mut ws = lz::Workspace::default();
            let size = lz::encode(input.ptr(), 0, n, &[], lz::Effort::Normal, out.mut_ptr(), &mut ws);
            offer(2, None, &out[..size]);
        }
    }
    best
}
