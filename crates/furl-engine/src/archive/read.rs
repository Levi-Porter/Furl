//! Furl's own archives: listing and decoding.
use core::sync::atomic::{AtomicBool, AtomicU8, AtomicU32, AtomicU64, Ordering};
use std::collections::HashSet;
use std::path::Path;
use std::sync::{Mutex, OnceLock};

use super::container::Container;
use super::contents::{Contents, Kind, Listing, Request, Target, not_good};
use super::decode::{Ends, Stretch, decode_group};
use super::index::{Group, Item, LANES, LiveMap};
use super::io;
use crate::base::hash::{HASH_LEAF, hash_combine, hash_leaf};
use crate::base::heap::{self, Roomy, RoomyTable};
use crate::base::pool::{attempt, lock};
use crate::base::{Buffer, Fault, Handed, Res, Sent, trace};
use crate::*;

const LEAF: u64 = HASH_LEAF as u64;

pub struct Own {
    /// Without the items: these are in the list.
    c: Container,
}

pub fn open(path: &Path, password: &str, stop: &StopToken) -> Res<Contents<Own>> {
    let mut c = Container::open(path, password, stop)?;
    let items = core::mem::take(&mut c.index.items);
    let mut info = ArchiveInfo {
        bytes_packed: c.file_size,
        format_version: 1,
        level: c.index.level,
        encrypted: c.header.encrypted,
        created: c.index.created,
        comment: c.index.comment.clone(),
        ..Default::default()
    };
    let mut starts = HashSet::new();
    let mut is_new = |start: u64| {
        starts.make_room();
        starts.insert(start)
    };
    let twice = items.iter().filter(|f| f.size != 0 && !is_new(f.start)).map(|f| f.size).sum::<u64>();
    info.bytes_deduplicated = twice;
    let names: [&str; LANES] = ["Stored", "Text", "Tables", "Programs", "Pictures and sound"];
    let mut shares = names.map(|name| MethodShare { name: name.into(), bytes_in: 0, bytes_packed: 0 });
    for g in &c.index.groups {
        info.bytes_deduplicated += g.repeats.iter().filter(|x| !x.is_hole()).map(|x| x.size).sum::<u64>();
        for b in &g.blocks {
            info.blocks += 1;
            let s = &mut shares[b.lane as usize];
            s.bytes_packed += u64::from(b.size);
            s.bytes_in += b.pieces.iter().map(|p| u64::from(p.size)).sum::<u64>();
        }
    }
    info.methods = shares.into_iter().filter(|s| s.bytes_in != 0).collect();
    let mut list = Listing::new(path.to_path_buf(), items, info);
    share_out(&mut list, &c.index.groups);
    Ok(Contents { list, kind: Own { c } })
}

/// The share of every file in the packed size: by the compression of the data it lies in.
fn share_out(list: &mut Listing, groups: &[Group]) {
    struct Span {
        begin: u64,
        end: u64,
        ratio: f64,
    }
    let mut spans: Vec<Span> = Vec::new();
    for g in groups {
        let live = LiveMap::new(&g.repeats, g.raw_size);
        for b in &g.blocks {
            let raw: u64 = b.pieces.iter().map(|p| u64::from(p.size)).sum();
            let ratio = f64::from(b.size) / raw.max(1) as f64;
            for p in &b.pieces {
                live.each(p.offset, p.size.into(), |at, n| {
                    spans.add(Span { begin: g.start + at, end: g.start + at + n, ratio });
                });
            }
        }
    }
    spans.sort_unstable_by_key(|s| s.begin);
    let mut before = heap::list(spans.len() + 1);
    let mut sum = 0.0;
    before.push(sum);
    for s in &spans {
        sum += s.ratio * (s.end - s.begin) as f64;
        before.push(sum);
    }
    let packed_until = |at: u64| match spans.partition_point(|s| s.begin <= at) {
        0 => 0.0,
        i => before[i - 1] + spans[i - 1].ratio * (at.min(spans[i - 1].end) - spans[i - 1].begin) as f64,
    };
    for (e, &i) in list.entries.iter_mut().zip(&list.order) {
        let f = &list.items[i as usize];
        if f.size != 0 {
            e.packed = (packed_until(f.start + f.size) - packed_until(f.start) + 0.5) as u64;
        }
    }
}

/// The part of an item that lies in one group.
#[derive(Clone, Copy)]
struct Part {
    /// In the group.
    offset: u64,
    size: u64,
    item_offset: u64,
    item: u32,
    /// In the table of states.
    state: usize,
}

/// Who still needs the parts of a big file that is being made: one for every leaf that is still to come, and others who
/// look at them. A part that nobody needs can be let go of.
#[derive(Default)]
struct Needed(Vec<AtomicU32>);
impl Needed {
    /// Makes room for the parts up to a position in a file.
    fn grow(&mut self, until: u64, file_size: u64, part_size: u64) {
        while (self.0.len() as u64 * part_size) < until {
            let left = file_size - self.0.len() as u64 * part_size;
            self.0.add(AtomicU32::new(left.min(part_size).div_ceil(LEAF) as u32));
        }
    }
    /// Whether nobody keeps count, because the file has only one part.
    fn is_empty(&self) -> bool {
        self.0.is_empty()
    }
    /// False if the part has gone already.
    fn hold(&self, part: usize) -> bool {
        let more = |n: u32| if n != 0 { Some(n + 1) } else { None };
        self.0[part].fetch_update(Ordering::AcqRel, Ordering::Relaxed, more).is_ok()
    }
    /// True for the last one.
    fn drop(&self, part: usize) -> bool {
        self.0[part].fetch_sub(1, Ordering::AcqRel) == 1
    }
}

/// An item on its way.
#[derive(Default)]
struct State {
    left: AtomicU64,
    leaves: Vec<AtomicU64>,
    bad: AtomicBool,
    /// Of a file that has several.
    parts: Needed,
}

/// Touches the pages of a mapped file that is being made, before those come who have something to write. When many threads
/// need new pages of a file at the same time, they spend most of it waiting for each other in the system.
unsafe fn bring_in(at: *mut u8, size: u64, enough: &AtomicBool) {
    let _span = trace::span("bring in");
    for i in (0..size as usize).step_by(4096) {
        if enough.load(Ordering::Relaxed) {
            return;
        }
        // others may be writing there already
        let _ = AtomicU8::from_ptr(at.add(i)).compare_exchange(0, 0, Ordering::Relaxed, Ordering::Relaxed);
    }
}
const MANY_THREADS: usize = 8;

/// Memory for a group, made when somebody needs it.
#[derive(Default)]
struct Room {
    at: OnceLock<(Sent<*mut u8>, bool)>,
    making: Mutex<()>,
    memory: Handed<Buffer<u8>>,
}
impl Room {
    /// Where it is, and whether that is the file itself.
    fn get(&self, size: usize, direct: impl FnOnce() -> Res<Option<*mut u8>>) -> Res<(*mut u8, bool)> {
        if let Some((at, direct)) = self.at.get() {
            return Ok((at.get(), *direct));
        }
        let _making = lock(&self.making);
        if self.at.get().is_none() {
            let place = match direct()? {
                Some(at) => (Sent(at), true),
                None => {
                    // only one thread is here
                    let memory = unsafe { self.memory.get() };
                    memory.resize(size);
                    (Sent(memory.mut_ptr()), false)
                }
            };
            let _ = self.at.set(place);
        }
        let (at, direct) = self.at.get().unwrap();
        Ok((at.get(), *direct))
    }
}

impl Kind for Own {
    /// The index has been checked: there is as much content as it says.
    fn sizes_are_certain(&self) -> bool {
        true
    }
    fn decode(&self, list: &Listing, request: Request) -> Res {
        let _span = trace::span("(contents)");
        let Request { items: mut wanted, target, job, status, limit } = request;
        let items = &list.items;
        let item = |i: u32| &items[i as usize];
        wanted.retain(|&i| !item(i).folder && item(i).size != 0);
        wanted.sort_unstable_by_key(|&i| item(i).start);
        let check = limit.is_none();
        let size_of = |f: &Item| f.size.min(limit.unwrap_or(u64::MAX));
        let new = |i: &u32| State { left: AtomicU64::new(size_of(item(*i))), ..Default::default() };
        let mut states: Vec<State> = heap::gather(wanted.iter().map(new));
        let part_size = io::part_size();
        let mut first = 0;
        for g in &self.c.index.groups {
            job.check()?;
            // which stretches of this group are wanted, and by whom
            let g_end = g.start + g.raw_size;
            while wanted.get(first).is_some_and(|&i| item(i).start + size_of(item(i)) <= g.start) {
                first += 1;
            }
            let mut parts: Vec<Part> = Vec::new();
            for (state, &i) in wanted.iter().enumerate().skip(first) {
                let f = item(i);
                if f.start >= g_end {
                    break;
                }
                let (a, b) = (f.start, f.start + size_of(f));
                if b > g.start {
                    let (from, to) = (a.max(g.start), b.min(g_end));
                    parts.add(Part { offset: from - g.start, size: to - from, item_offset: from - a, item: i, state });
                }
            }
            if parts.is_empty() {
                continue;
            }
            for p in &parts {
                // the next group goes on where a leaf begins
                if check && p.item_offset % LEAF != 0 {
                    return Err(Fault::Damaged);
                }
                let (s, f, until) = (&mut states[p.state], item(p.item), p.item_offset + p.size);
                if check && f.size > part_size {
                    s.parts.grow(until, f.size, part_size);
                }
                // room for as many checksums as there is content, not for as many as a file claims to need
                let more = until.div_ceil(LEAF).saturating_sub(s.leaves.len() as u64);
                s.leaves.add_each((0..more as usize).map(|_| AtomicU64::default()));
            }
            let of_group = OfGroup {
                own: self,
                g,
                items,
                target,
                request: Common { job, status, check, part_size },
                states: &states,
                parts: &parts,
            };
            of_group.decode(list.info.level == Level::Maximum)?;
            for p in &parts {
                let s = &mut states[p.state];
                if *s.left.get_mut() == 0 {
                    s.leaves = Vec::new();
                }
            }
        }
        job.pool.trim_memory();
        for (s, &i) in states.iter().zip(&wanted) {
            let path = Path::new(&item(i).path);
            if s.bad.load(Ordering::Relaxed) {
                return Err(not_good(path).into());
            }
            // nobody writes to holes, so a file that lies over one never gets complete
            if s.left.load(Ordering::Relaxed) != 0 {
                return Err(Error::new(Errc::Corrupt, "A part of the content is missing.", path).into());
            }
        }
        Ok(())
    }
}

#[derive(Clone, Copy)]
struct Common<'a> {
    job: super::group::Job<'a>,
    status: &'a super::progress::Status,
    /// Whether checksums are made.
    check: bool,
    part_size: u64,
}
struct OfGroup<'a> {
    own: &'a Own,
    g: &'a Group,
    items: &'a [Item],
    target: &'a dyn Target,
    request: Common<'a>,
    states: &'a [State],
    /// Sorted by offset; they do not overlap.
    parts: &'a [Part],
}
/// How much is still to come of every part of the group, and of every leaf of those that have several.
struct Left {
    parts: Vec<AtomicU64>,
    /// Of every part, its place in `leaves`; and the end.
    first: Vec<usize>,
    leaves: Vec<AtomicU32>,
}
impl Left {
    fn new(parts: &[Part]) -> Self {
        let mut left = Self { parts: heap::list(parts.len()), first: heap::list(parts.len() + 1), leaves: Vec::new() };
        left.first.push(0);
        for p in parts {
            left.parts.push(AtomicU64::new(p.size));
            if p.size > LEAF {
                let sizes = (0..p.size).step_by(HASH_LEAF).map(|at| AtomicU32::new(LEAF.min(p.size - at) as u32));
                left.leaves.add_each(sizes);
            }
            left.first.push(left.leaves.len());
        }
        left
    }
    /// None for small ones.
    fn leaves_of(&self, part: usize) -> Option<&[AtomicU32]> {
        Some(&self.leaves[self.first[part]..self.first[part + 1]]).filter(|x| !x.is_empty())
    }
}

impl OfGroup<'_> {
    fn done_with(&self, p: &Part, part: usize) {
        let needed = &self.states[p.state].parts;
        if !needed.is_empty() && needed.drop(part) {
            self.target.let_go(p.item, part);
        }
    }

    fn decode(&self, chained: bool) -> Res {
        let (g, parts, target) = (self.g, self.parts, self.target);
        let Common { job, status, check, part_size } = self.request;
        let covered: u64 = parts.iter().map(|p| p.size).sum();
        let mut wanted: Vec<Stretch> = Vec::new();
        if covered < g.raw_size {
            wanted.add_each(parts.iter().map(|p| Stretch { offset: p.offset, size: p.size }));
        }
        // Where the group goes: a group that is all one file is decoded straight into that file. To make room for a big file,
        // or to get rid of the one that is in its place, takes a moment, in which the decoding can already begin.
        let one_file = check && parts.len() == 1 && parts[0].size == g.raw_size;
        let room = Room::default();
        let place = || {
            let direct = || if one_file { target.direct(parts[0].item, parts[0].item_offset) } else { Ok(None) };
            room.get(g.raw_size as usize, direct)
        };
        let left = Left::new(parts);
        let enough = AtomicBool::new(false);
        std::thread::scope(|scope| {
            /// Whatever happens, the thread below does not keep others waiting.
            struct Enough<'a>(&'a AtomicBool);
            impl Drop for Enough<'_> {
                fn drop(&mut self) {
                    self.0.store(true, Ordering::Relaxed);
                }
            }
            let _enough = Enough(&enough);
            let early = Mutex::new(None);
            if g.raw_size >= 1 << 20 {
                let begin = || {
                    // whoever needs it will try again if this fails, and report it
                    let _ = attempt(|| {
                        let (at, direct) = place()?;
                        if !direct || job.pool.size() < MANY_THREADS {
                            return Ok(());
                        }
                        let p = &parts[0];
                        let needed = &self.states[p.state].parts;
                        let (mut from, end) = (p.item_offset, p.item_offset + p.size);
                        while from < end {
                            let part = (from / part_size) as usize;
                            let to = end.min((part as u64 + 1) * part_size);
                            if needed.is_empty() || needed.hold(part) {
                                let at = unsafe { at.add((from - p.item_offset) as usize) };
                                let r = attempt(|| {
                                    unsafe { bring_in(at, to - from, &enough) };
                                    Ok(())
                                });
                                self.done_with(p, part);
                                r?;
                            }
                            from = to;
                        }
                        Ok(())
                    });
                };
                let thread = std::thread::Builder::new().name("furl bring in".into()).spawn_scoped(scope, begin);
                *lock(&early) = thread.ok();
            }

            // Every stretch goes out as soon as it is there, by the thread that has it in its cache. Checksums need whole
            // leaves; the thread that brings the last bytes of one computes it. Small files wait until they are complete and are
            // written at once.
            let arrived = |i: usize, at: u64, n: u64| -> Res {
                let (p, s) = (&parts[i], &self.states[parts[i].state]);
                let (raw, direct) = place()?;
                // the stretch is complete, and so is what the counters below say
                let data = |at: u64, n: u64| unsafe {
                    core::slice::from_raw_parts(raw.add((p.offset + at) as usize), n as usize)
                };
                let leaf_at = (p.item_offset / LEAF) as usize;
                let leaves = left.leaves_of(i);
                if let Some(leaves) = leaves {
                    if !direct {
                        // the memory stays until the group is done
                        unsafe { target.write(p.item, p.item_offset + at, data(at, n)) }?;
                    }
                    let mut x = at;
                    while check && x < at + n {
                        let k = x / LEAF;
                        let end = (at + n).min((k + 1) * LEAF);
                        let bytes = (end - x) as u32;
                        if leaves[k as usize].fetch_sub(bytes, Ordering::AcqRel) == bytes {
                            let h = hash_leaf(data(k * LEAF, LEAF.min(p.size - k * LEAF)), 0);
                            s.leaves[leaf_at + k as usize].store(h, Ordering::Relaxed);
                            self.done_with(p, ((p.item_offset + k * LEAF) / part_size) as usize);
                        }
                        x = end;
                    }
                }
                if left.parts[i].fetch_sub(n, Ordering::AcqRel) != n {
                    return Ok(());
                }
                if leaves.is_none() {
                    if check {
                        s.leaves[leaf_at].store(hash_leaf(data(0, p.size), 0), Ordering::Relaxed);
                    }
                    if !direct {
                        unsafe { target.write(p.item, p.item_offset, data(0, p.size)) }?;
                    }
                    if check {
                        self.done_with(p, (p.item_offset / part_size) as usize);
                    }
                }
                if s.left.fetch_sub(p.size, Ordering::AcqRel) == p.size {
                    let _span = trace::span("finish file");
                    let f = &self.items[p.item as usize];
                    let leaves: Vec<u64> = heap::gather(s.leaves.iter().map(|x| x.load(Ordering::Relaxed)));
                    let good = !check || hash_combine(&leaves, f.size) == f.checksum;
                    if direct && let Some(early) = lock(&early).take() {
                        enough.store(true, Ordering::Relaxed);
                        let _ = early.join();
                    }
                    target.close(p.item, good)?;
                    if !good {
                        s.bad.store(true, Ordering::Relaxed);
                    }
                    status.files_done.fetch_add(1, Ordering::Relaxed);
                }
                Ok(())
            };
            let ready = |offset: u64, size: u64| {
                let first = parts.partition_point(|p| p.offset + p.size <= offset);
                for (i, p) in parts.iter().enumerate().skip(first).take_while(|(_, p)| p.offset < offset + size) {
                    job.check()?; // there can be thousands of small files in it
                    let (a, b) = (offset.max(p.offset), (offset + size).min(p.offset + p.size));
                    arrived(i, a - p.offset, b - a)?;
                }
                Ok(())
            };
            // Compressed blocks are read when they are needed, by the thread that needs them. A mapping of the archive would
            // bring more work with it than the copying, and most of that in the end, when nobody else has anything to do.
            let payload = |b: usize| {
                let _span = trace::span("read");
                status.bytes_packed.fetch_add(g.blocks[b].size.into(), Ordering::Relaxed);
                self.own.c.read(g, b)
            };
            // what repeats are copied from is needed until all of them have been made
            let needed = &self.states[parts[0].state].parts;
            let mut sources: Vec<usize> = Vec::new();
            if one_file && !needed.is_empty() {
                let from = parts[0].item_offset;
                let mut is_source = vec![false; ((from + g.raw_size - 1) / part_size + 1) as usize];
                for c in g.repeats.iter().filter(|c| !c.is_hole()) {
                    let (first, last) = ((from + c.from) / part_size, (from + c.from + c.size - 1) / part_size);
                    is_source[first as usize..=last as usize].fill(true);
                }
                sources.extend((0..is_source.len()).filter(|&part| is_source[part] && needed.hold(part)));
            }
            let raw = || place().map(|(at, _)| at);
            decode_group(g, &wanted, Ends { raw: &raw, payload: &payload, ready: &ready }, job, chained)?;
            for part in sources {
                self.done_with(&parts[0], part);
            }
            Ok(())
        })
    }
}
