//! What an archive knows about its contents: groups of coded blocks, and the files cut out of their data.
//!
//! All file contents together form one long stream, in archive order. The stream is cut into groups that are coded
//! independently of each other, except that long repeats of earlier groups are only referred to. Inside a group, data is
//! sorted into lanes by kind (text, tables, programs, ...), cut into pieces, transformed and packed into blocks. A block
//! lists the pieces it restores.
use super::group::RawBytes;
use crate::Level;
use crate::base::Buffer;
use crate::base::bytes::{ByteReader, ByteWriter};
use crate::base::heap::{self, Roomy};
use crate::codec::{bwt, lz, quick, samples};

#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Debug)]
#[repr(u8)]
pub enum Lane {
    Stored,
    Text,
    Table,
    Code,
    Samples,
}
pub const LANES: usize = 5;
impl Lane {
    pub const ALL: [Lane; LANES] = [Lane::Stored, Lane::Text, Lane::Table, Lane::Code, Lane::Samples];
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
#[repr(u8)]
pub enum Codec {
    /// Pieces as they are.
    Stored,
    /// Block sort and run coder.
    Sorted,
    /// LZ with context-mixed literals; blocks of one lane refer to each other.
    Lz,
    /// Words for the text blocks of the group; restores no pieces.
    Dictionary,
    /// Numbers predicted from their neighbours; always a single piece.
    Samples,
    /// Quick LZ; every block stands alone.
    Quick,
}
impl Codec {
    pub const ALL: [Codec; 6] =
        [Codec::Stored, Codec::Sorted, Codec::Lz, Codec::Dictionary, Codec::Samples, Codec::Quick];
}

// Transforms of a piece. When encoding, text is first made narrow, then its words are replaced, then repeats are removed;
// tables are reversed before that.
/// Last byte first.
pub const REVERSED: u8 = 1;
/// Frequent words replaced by codes.
pub const WORDS: u8 = 2;
/// Long predictable repeats removed.
pub const REPEATS: u8 = 4;
/// Instruction operands separated.
pub const CODE: u8 = 8;
/// UTF-16 turned into UTF-8.
pub const NARROW: u8 = 16;

#[derive(Clone, Copy, PartialEq, Eq, Default, Debug)]
pub struct Piece {
    /// Where its bytes belong, in live bytes of the group (see `LiveMap`).
    pub offset: u64,
    /// Bytes there.
    pub size: u32,
    /// Bytes in the block, after the transforms.
    pub coded: u32,
    pub transform: u8,
    /// Bytes after the first one, if that is `NARROW`.
    pub narrow: u32,
}

#[derive(Clone, Debug)]
pub struct Block {
    pub codec: Codec,
    pub lane: Lane,
    /// Position of the payload, relative to the group's payload.
    pub at: u64,
    /// Payload bytes.
    pub size: u32,
    /// Checksum of the payload.
    pub check: u32,
    pub pieces: Vec<Piece>,
}
impl Default for Block {
    fn default() -> Self {
        Self { codec: Codec::Stored, lane: Lane::Stored, at: 0, size: 0, check: 0, pieces: Vec::new() }
    }
}
impl Block {
    pub fn content(&self) -> u64 {
        self.pieces.iter().map(|p| u64::from(p.coded)).sum()
    }
}

/// A stretch of a group that is not coded because it repeats an earlier one, or because nothing is there: a hole left by a
/// file that could not be read has from == to.
///
/// What comes from another group is there without a third one: a far source never holds what a far copy or a hole fills,
/// and near copies do not begin in far ones. So nobody has to follow chains.
#[derive(Clone, Copy, PartialEq, Eq, Default, Debug)]
pub struct Repeat {
    pub to: u64,
    /// Counted from the beginning of the group as well, so it is negative for what lies in an earlier one.
    pub from: i64,
    pub size: u64,
}
impl Repeat {
    pub const fn is_hole(&self) -> bool {
        self.from == self.to as i64
    }
    /// Whether it repeats something in an earlier group.
    pub const fn is_far(&self) -> bool {
        self.from < 0
    }
    pub const fn end(&self) -> u64 {
        self.to.wrapping_add(self.size)
    }
}

/// Where a list that is sorted and does not overlap has something in [begin, end).
fn any_between(all: &[(u64, u64)], begin: u64, end: u64) -> bool {
    let first = all.partition_point(|x| x.1 <= begin);
    all.get(first).is_some_and(|x| x.0 < end)
}

/// The bytes of a group that repeats leave over, numbered without gaps. Lanes and pieces only know these numbers, so
/// taking out many small repeats does not cut the rest into small pieces.
#[derive(Default)]
pub struct LiveMap {
    segments: Vec<Segment>,
    size: u64,
}
#[derive(Clone, Copy)]
struct Segment {
    live: u64,
    raw: u64,
    size: u64,
}
impl LiveMap {
    /// `repeats` must be sorted by target and lie inside [0, raw_size).
    pub fn new(repeats: &[Repeat], raw_size: u64) -> Self {
        let mut map = Self::default();
        let mut at = 0;
        for r in repeats {
            map.add(at, r.to);
            at = r.to + r.size;
        }
        map.add(at, raw_size);
        map
    }
    fn add(&mut self, begin: u64, end: u64) {
        if end > begin {
            self.segments.add(Segment { live: self.size, raw: begin, size: end - begin });
            self.size += end - begin;
        }
    }
    pub fn size(&self) -> u64 {
        self.size
    }
    /// The segment that holds a live position.
    fn find(&self, live: u64) -> usize {
        self.segments.partition_point(|s| s.live <= live).saturating_sub(1)
    }
    /// Number of live bytes before a raw position.
    pub fn live_at(&self, raw: u64) -> u64 {
        match self.segments.partition_point(|s| s.raw <= raw) {
            0 => 0,
            i => {
                let s = &self.segments[i - 1];
                s.live + (raw - s.raw).min(s.size)
            }
        }
    }
    pub fn raw_at(&self, live: u64) -> u64 {
        self.segments.get(self.find(live)).map_or(0, |s| s.raw + (live - s.live))
    }
    /// Calls f(raw offset, size) for the parts of live [offset, offset + size), one after the other.
    pub fn each(&self, mut offset: u64, mut size: u64, mut f: impl FnMut(u64, u64)) {
        let mut i = self.find(offset);
        while size != 0 && i < self.segments.len() {
            let s = &self.segments[i];
            let skip = offset - s.live;
            let n = size.min(s.size - skip);
            f(s.raw + skip, n);
            offset += n;
            size -= n;
            i += 1;
        }
    }
    /// Where a live stretch lies, if it does in one piece.
    pub fn in_one_piece(&self, offset: u64, size: u64) -> Option<u64> {
        let s = self.segments.get(self.find(offset))?;
        let skip = offset - s.live;
        (size <= s.size - skip).then_some(s.raw + skip)
    }
    /// The live stretch in one piece of memory: directly in the group if it is contiguous there, otherwise gathered in
    /// `aside`. `SLACK` bytes behind it are readable in both cases.
    ///
    /// # Safety
    /// `raw` is a group for which this map was made, and stays for as long as the result is used.
    pub unsafe fn view<'a>(&self, raw: RawBytes, offset: u64, size: usize, aside: &'a mut Buffer<u8>) -> &'a [u8] {
        if size == 0 {
            return &[];
        }
        if let Some(at) = self.in_one_piece(offset, size as u64) {
            return raw.part(at as usize, size);
        }
        aside.resize(size);
        let mut to = 0;
        self.each(offset, size as u64, |at, n| {
            aside[to..to + n as usize].copy_from_slice(raw.part(at as usize, n as usize));
            to += n as usize;
        });
        aside.clear_slack();
        aside
    }
}

#[derive(Clone, Default, Debug)]
pub struct Group {
    /// Position in the stream.
    pub start: u64,
    /// Bytes of the stream it covers.
    pub raw_size: u64,
    /// Position of its payload in the archive file.
    pub at: u64,
    /// Payload bytes.
    pub size: u64,
    pub blocks: Vec<Block>,
    pub repeats: Vec<Repeat>,
}
impl Group {
    pub fn end(&self) -> u64 {
        self.start + self.raw_size
    }
    pub fn far_copies(&self) -> impl Iterator<Item = &Repeat> {
        self.repeats.iter().filter(|r| r.is_far())
    }
    /// Where the source of a far copy begins in the stream.
    pub fn source_of(&self, r: &Repeat) -> u64 {
        self.start.wrapping_add_signed(r.from)
    }
}
/// The group that a position in the stream belongs to. There may be gaps between groups.
pub fn group_at(groups: &[Group], at: u64) -> Option<usize> {
    let i = groups.partition_point(|g| g.start <= at).checked_sub(1)?;
    (at < groups[i].end()).then_some(i)
}

#[derive(Clone, Default, Debug)]
pub struct Item {
    /// '/' separated
    pub path: String,
    pub folder: bool,
    pub size: u64,
    pub modified: u64,
    pub attributes: u32,
    pub checksum: u64,
    /// Position of its content in the stream.
    pub start: u64,
}

/// Last position in the stream.
pub const MOST_RAW: u64 = 1 << 60;

// Versions of the format. An archive has the first one that can say all there is to say.
/// What every Furl can read.
pub const FIRST_VERSION: u8 = 1;
/// Copies from earlier groups, from Furl 1.3 on. Their groups may be larger, copies are listed in another order, and
/// packed metadata may consist of parts.
pub const WITH_FAR_COPIES: u8 = 2;

/// Whether a name can stand in an archive: nothing that leaves the destination folder or means something special to
/// Windows. An index with any other name in it is refused as a whole.
pub fn path_is_plain(p: &str) -> bool {
    // counted as Windows does it
    if p.is_empty() || (p.len() > 32000 && p.encode_utf16().count() > 32000) {
        return false;
    }
    p.split('/').all(|part| {
        !matches!(part, "" | "." | "..")
            && !part.bytes().any(|c| c < 32 || matches!(c, b'\\' | b':' | b'*' | b'?' | b'"' | b'<' | b'>' | b'|'))
    })
}

/// What `create()` makes at most: it closes a group at 256 MB, though not within a leaf of a file. Decoding needs up to
/// four times as much memory, whatever the size of the archive.
const MOST_GROUP: u64 = (256 << 20) + (1 << 20);
/// With what is copied from earlier groups, which only takes its place in the group.
const MOST_WITH_COPIES: u64 = 512 << 20;
/// `create()` cuts pieces of at most 4 MB. Threads keep memory for the largest piece they have seen.
const MOST_PIECE: u32 = 16 << 20;
/// All paths together, in bytes. Each may repeat most of the one before, so a few bytes can stand for a long one: what a
/// legitimate archive could need is allowed, a small archive that fills the memory is not.
const fn most_letters(packed: u64) -> u64 {
    (1 << 28) + 4096 * packed
}

#[derive(Clone, Default, Debug)]
pub struct Index {
    pub level: Level,
    pub created: u64,
    pub comment: String,
    pub groups: Vec<Group>,
    /// Sorted by stream position within the order they were added.
    pub items: Vec<Item>,
}

impl Index {
    // In two halves, because the items are known long before the last group is packed. Numbers of one kind are written
    // next to each other, which compresses much better than records. Nothing here minds numbers that make no sense: tests
    // write such archives.

    /// The groups, and what concerns the archive as a whole, as `version` of the format has it.
    pub fn serialize_groups(&self, out: &mut ByteWriter, version: u8) {
        out.byte(self.level as u32);
        out.fixed64(self.created);
        out.sized(self.comment.as_bytes());

        out.number(self.groups.len() as u64);
        for g in &self.groups {
            let pieces = || g.blocks.iter().flat_map(|b| &b.pieces);
            out.number(g.start);
            out.number(g.raw_size);
            out.number(g.at);
            out.number(g.size);
            out.number(g.blocks.len() as u64);
            for b in &g.blocks {
                out.byte(b.codec as u32 | (b.lane as u32) << 4);
            }
            for b in &g.blocks {
                out.number(b.size.into());
            }
            for b in &g.blocks {
                out.bytes(&b.check.to_le_bytes());
            }
            for b in &g.blocks {
                out.number(b.pieces.len() as u64);
            }
            let mut expected = 0;
            for p in pieces() {
                out.number_signed(p.offset.wrapping_sub(expected) as i64);
                expected = p.offset.wrapping_add(p.size.into());
            }
            for p in pieces() {
                out.byte(p.transform.into());
            }
            for p in pieces() {
                out.number(p.size.into());
            }
            for p in pieces().filter(|p| p.transform & !REVERSED != 0) {
                out.number(p.coded.into());
                if p.transform & NARROW != 0 {
                    out.number(p.narrow.into());
                }
            }
            out.number(g.repeats.len() as u64);
            let mut done = 0;
            let gaps = g.repeats.iter().map(|r| r.to.wrapping_sub(core::mem::replace(&mut done, r.end())));
            let distance = |r: &Repeat| r.to.wrapping_sub(r.from as u64);
            if version == FIRST_VERSION {
                for (r, gap) in g.repeats.iter().zip(gaps) {
                    out.number(gap);
                    out.number(distance(r));
                    out.number(r.size);
                }
                continue;
            }
            gaps.for_each(|gap| out.number(gap));
            // what was copied from one place before often goes on there
            let mut last = 0;
            for d in g.repeats.iter().map(distance) {
                out.number_signed(d.wrapping_sub(last) as i64);
                last = d;
            }
            g.repeats.iter().for_each(|r| out.number(r.size));
        }
    }

    pub fn serialize_items(&self, out: &mut ByteWriter) {
        let files = || self.items.iter().filter(|f| !f.folder);
        out.number(self.items.len() as u64);
        // paths: length of the prefix shared with the previous path, then the rest
        let (mut before, mut text): (&[u8], _) = (&[], Vec::new());
        for f in &self.items {
            let p = f.path.as_bytes();
            let same = p.iter().zip(before).take_while(|(a, b)| a == b).count();
            out.number(same as u64);
            out.number((p.len() - same) as u64);
            text.add_all(&p[same..]);
            before = p;
        }
        out.sized(&text);
        for f in &self.items {
            out.number(u64::from(f.attributes) << 1 | u64::from(f.folder));
        }
        let mut time = 0;
        for f in &self.items {
            out.number_signed(f.modified.wrapping_sub(time) as i64);
            time = f.modified;
        }
        for f in files() {
            out.number(f.size);
        }
        let mut expected = 0;
        for f in files().filter(|f| f.size != 0) {
            out.number(f.start.wrapping_sub(expected));
            expected = f.start.wrapping_add(f.size);
        }
        for f in files() {
            out.fixed64(f.checksum);
        }
    }

    /// Checks everything that decoding relies on: ranges, sums and orders, and that memory and time stay in proportion to
    /// the archive. Nothing when anything is off. `packed`: what the items took in the archive.
    pub fn parse(groups: &[u8], items: &[u8], payload_end: u64, packed: u64, version: u8) -> Option<Self> {
        let mut index = Self::default();
        index.parse_groups(groups, payload_end, version)?;
        index.parse_items(items, packed)?;
        Some(index)
    }

    fn parse_groups(&mut self, data: &[u8], payload_end: u64, version: u8) -> Option<()> {
        let check = |b: bool| b.then_some(());
        let mut r = ByteReader::new(data);
        self.level = *Level::ALL.get(usize::from(r.byte()))?;
        self.created = r.fixed64();
        self.comment = String::from_utf8_lossy(r.sized()).into_owned();

        // Counts are checked against the bytes that so many things take at least, before there is memory for them.
        let group_count = r.number_up_to(data.len() as u64 / 6);
        let (mut stream_end, mut payloads) = (0, 0);
        // of every group what comes from elsewhere or is not there: nobody may refer to that from another group
        let mut barred: Vec<Vec<(u64, u64)>> = Vec::new();
        for _ in 0..group_count {
            check(r.ok())?;
            let mut g = Group {
                start: r.number_up_to(MOST_RAW),
                raw_size: r.number_up_to(if version == FIRST_VERSION { MOST_GROUP } else { MOST_WITH_COPIES }),
                at: r.number_up_to(payload_end),
                ..Default::default()
            };
            g.size = r.number_up_to(payload_end - g.at);
            // payloads lie one behind the other: shared ones would let a small archive hold any amount of work
            check(g.start >= stream_end && g.at >= payloads)?;
            stream_end = g.start + g.raw_size;
            payloads = g.at + g.size;
            g.blocks.stretch(r.number_up_to(r.left() as u64 / 7) as usize, Block::default());
            for b in &mut g.blocks {
                let v = usize::from(r.byte());
                b.codec = *Codec::ALL.get(v & 15)?;
                b.lane = *Lane::ALL.get(v >> 4)?;
            }
            let mut at = 0;
            for b in &mut g.blocks {
                b.at = at;
                b.size = r.number_up_to(0x7fff_ffff) as u32;
                at += u64::from(b.size);
            }
            check(at == g.size)?;
            for b in &mut g.blocks {
                b.check = r.bytes(4).try_into().map_or(0, u32::from_le_bytes);
            }
            let mut room = r.left() as u64 / 3;
            for b in &mut g.blocks {
                let count = r.number_up_to(room);
                b.pieces.stretch(count as usize, Piece::default());
                room -= count;
            }
            // Offsets were written relative to the end of the piece before, which needs the sizes: they follow.
            let mut expected = 0u64;
            for p in g.blocks.iter_mut().flat_map(|b| &mut b.pieces) {
                p.offset = expected.wrapping_add(r.number_signed() as u64);
                expected = p.offset;
            }
            for p in g.blocks.iter_mut().flat_map(|b| &mut b.pieces) {
                p.transform = r.byte();
            }
            let mut sum = 0;
            for p in g.blocks.iter_mut().flat_map(|b| &mut b.pieces) {
                p.size = r.number_up_to(0x7fff_ffff) as u32;
                p.offset = p.offset.wrapping_add(sum);
                sum += u64::from(p.size);
                check(p.offset <= g.raw_size && u64::from(p.size) <= g.raw_size - p.offset)?;
                check(p.size != 0 && p.size <= MOST_PIECE)?;
            }
            let mut dictionaries = 0;
            for b in &mut g.blocks {
                dictionaries += u32::from(b.codec == Codec::Dictionary);
                // blocks that restore nothing, or that no lane would look at
                check(b.pieces.is_empty() == (b.codec == Codec::Dictionary))?;
                check(b.codec != Codec::Lz || matches!(b.lane, Lane::Text | Lane::Code))?;
                let allowed = match b.codec {
                    Codec::Sorted => REVERSED | WORDS | REPEATS | NARROW,
                    Codec::Lz | Codec::Quick => CODE | WORDS | NARROW,
                    _ => 0,
                };
                let mut content = 0;
                for p in &mut b.pieces {
                    let shorter = p.transform & !REVERSED != 0;
                    p.coded = if shorter { r.number_up_to(0x7fff_ffff) as u32 } else { p.size };
                    check(p.coded <= p.size)?; // transforms that make a piece larger are not used
                    content += p.coded as usize;
                    check(p.transform & !allowed == 0)?;
                    // only text has words, and it is neither turned around nor full of instructions
                    check(p.transform & (WORDS | NARROW) == 0 || p.transform & (REVERSED | CODE) == 0)?;
                    if p.transform & NARROW != 0 {
                        p.narrow = r.number_up_to(p.size.into()) as u32;
                        check(p.narrow >= p.size / 2)?; // a byte becomes two at most
                    }
                }
                check(match b.codec {
                    Codec::Sorted => content <= bwt::MAX_BLOCK,
                    Codec::Lz => content <= lz::MAX_BLOCK,
                    Codec::Quick => content <= quick::MAX_BLOCK,
                    Codec::Stored => content == b.size as usize,
                    Codec::Dictionary => true,
                    Codec::Samples => b.pieces.len() == 1 && content != 0 && content <= samples::MAX_BLOCK,
                })?;
            }
            check(dictionaries <= 1)?;
            g.repeats.stretch(r.number_up_to(r.left() as u64 / 3) as usize, Repeat::default());
            // first the gap, the distance and the size
            if version == FIRST_VERSION {
                for c in &mut g.repeats {
                    c.to = r.number_up_to(g.raw_size);
                    c.from = r.number_up_to(g.raw_size) as i64; // nothing comes from other groups
                    c.size = r.number_up_to(g.raw_size);
                }
            } else {
                g.repeats.iter_mut().for_each(|c| c.to = r.number_up_to(g.raw_size));
                let mut last = 0i64;
                for c in &mut g.repeats {
                    last = last.wrapping_add(r.number_signed());
                    c.from = last;
                }
                g.repeats.iter_mut().for_each(|c| c.size = r.number_up_to(g.raw_size));
            }
            let (mut done, mut far, mut closed) = (0, Vec::new(), Vec::new());
            for c in &mut g.repeats {
                let (gap, distance) = (c.to, c.from);
                check(gap <= g.raw_size - done)?;
                c.to = done + gap;
                check((0..=(g.start + c.to) as i64).contains(&distance))?;
                c.from = c.to as i64 - distance;
                check(c.size != 0 && c.size <= g.raw_size - c.to)?;
                if c.is_far() {
                    let at = g.start.wrapping_add_signed(c.from);
                    let from = group_at(&self.groups, at)?;
                    let begin = at - self.groups[from].start;
                    check(c.size <= self.groups[from].raw_size - begin)?;
                    check(!any_between(&barred[from], begin, begin + c.size))?;
                    far.add((c.to, c.end()));
                } else if !c.is_hole() {
                    let begin = c.from as u64;
                    check(begin + c.size <= c.to && !any_between(&far, begin, begin + c.size))?;
                }
                if c.is_far() || c.is_hole() {
                    closed.add((c.to, c.end()));
                }
                done = c.end();
            }
            check(r.ok() && pieces_fit(&g))?;
            check(g.raw_size - far.iter().map(|x| x.1 - x.0).sum::<u64>() <= MOST_GROUP)?;
            self.groups.add(g);
            barred.add(closed);
        }
        check(r.ok() && r.at_end())
    }

    fn parse_items(&mut self, data: &[u8], packed: u64) -> Option<()> {
        let check = |b: bool| b.then_some(());
        let stream_end = self.groups.last().map_or(0, |g| g.start + g.raw_size);
        let mut r = ByteReader::new(data);
        self.items.stretch(r.number_up_to(r.left() as u64 / 4) as usize, Item::default());
        let mut spans = heap::filled((0usize, 0usize), self.items.len());
        for (same, more) in &mut spans {
            *same = r.number_up_to(1 << 20) as usize;
            *more = r.number_up_to(1 << 20) as usize;
        }
        let mut text = r.sized();
        check(r.ok())?;
        let mut path: Vec<u8> = Vec::new();
        let mut letters = 0;
        for (f, (same, more)) in self.items.iter_mut().zip(spans) {
            check(same <= path.len())?;
            let (rest, after) = text.split_at_checked(more)?;
            text = after;
            path.truncate(same);
            path.add_all(rest);
            letters += path.len() as u64;
            check(letters <= most_letters(packed))?;
            // version 1.1 kept halves of characters, which some programs leave in names
            f.path = String::from_utf8_lossy(&path).into_owned();
            check(path_is_plain(&f.path))?;
        }
        check(text.is_empty())?;
        for f in &mut self.items {
            let v = r.number();
            f.folder = v & 1 != 0;
            f.attributes = (v >> 1) as u32;
        }
        let mut time = 0u64;
        for f in &mut self.items {
            time = time.wrapping_add(r.number_signed() as u64);
            f.modified = time;
        }
        for f in self.items.iter_mut().filter(|f| !f.folder) {
            f.size = r.number_up_to(MOST_RAW);
        }
        let mut expected = 0;
        let mut groups = self.groups.iter().peekable();
        for f in self.items.iter_mut().filter(|f| !f.folder && f.size != 0) {
            f.start = expected + r.number_up_to(MOST_RAW);
            check(f.start <= stream_end && f.size <= stream_end - f.start)?;
            expected = f.start + f.size;
            // no part of a file may lie between groups
            while groups.next_if(|g| g.start + g.raw_size <= f.start).is_some() {}
            let mut at = f.start;
            loop {
                let g = groups.peek()?;
                check(g.start <= at)?;
                at = g.start + g.raw_size;
                if at >= expected {
                    break; // the next file may begin here
                }
                groups.next();
            }
        }
        for f in self.items.iter_mut().filter(|f| !f.folder) {
            f.checksum = r.fixed64();
        }
        check(r.ok() && r.at_end())
    }
}

/// The pieces of a group must cover its live bytes exactly once.
fn pieces_fit(g: &Group) -> bool {
    let pieces = g.blocks.iter().flat_map(|b| &b.pieces);
    let mut all: Vec<(u64, u64)> = heap::gather(pieces.map(|p| (p.offset, p.offset + u64::from(p.size))));
    all.sort_unstable();
    let mut at = 0;
    for (begin, end) in all {
        if begin != at {
            return false;
        }
        at = end;
    }
    at == LiveMap::new(&g.repeats, g.raw_size).size()
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::base::SLACK;

    #[test]
    fn live_positions() {
        let repeat = |to: u64, from: i64, size| Repeat { to, from, size };
        let map = LiveMap::new(&[repeat(10, 0, 5), repeat(20, 20, 10), repeat(30, 1, 5)], 100);
        assert_eq!(map.size(), 80);
        for (raw, live) in [(0, 0), (9, 9), (10, 10), (14, 10), (15, 10), (19, 14), (25, 15), (35, 15), (99, 79)] {
            assert_eq!(map.live_at(raw), live, "{raw}");
        }
        for (live, raw) in [(0, 0), (9, 9), (10, 15), (14, 19), (15, 35), (79, 99)] {
            assert_eq!(map.raw_at(live), raw, "{live}");
        }
        let mut parts = Vec::new();
        map.each(8, 10, |at, n| parts.push((at, n)));
        assert_eq!(parts, [(8, 2), (15, 5), (35, 3)]);
        let raw: Vec<u8> = (0..100 + SLACK as u8).collect();
        let mut aside = Buffer::new();
        unsafe {
            let raw = RawBytes::new(raw.as_ptr(), 100);
            assert_eq!(map.view(raw, 8, 10, &mut aside), [8, 9, 15, 16, 17, 18, 19, 35, 36, 37]);
            assert_eq!(map.view(raw, 20, 3, &mut aside), [40, 41, 42]);
        }
        assert_eq!(LiveMap::new(&[repeat(0, 0, 7)], 7).size(), 0);
    }

    /// Both versions of the format say the same, and nobody gets around the rules for copies.
    #[test]
    fn copies_in_the_index() {
        let block = |size: u32| Block {
            size,
            pieces: vec![Piece { size, coded: size, ..Default::default() }],
            ..Default::default()
        };
        let group = |start: u64, own: u32, at: u64, repeats: &[(u64, i64, u64)]| Group {
            start,
            raw_size: u64::from(own) + repeats.iter().map(|r| r.2).sum::<u64>(),
            at,
            size: own.into(),
            blocks: vec![block(own)],
            repeats: repeats.iter().map(|&(to, from, size)| Repeat { to, from, size }).collect(),
        };
        let read = |groups: &[Group], version: u8| {
            let index = Index { groups: groups.to_vec(), created: 7, ..Default::default() };
            let (mut first, mut second) = (ByteWriter::new(), ByteWriter::new());
            index.serialize_groups(&mut first, version);
            index.serialize_items(&mut second);
            Index::parse(first.data(), second.data(), 1 << 40, 1000, version).map(|x| x.groups)
        };
        let near = [group(0, 100, 64, &[(20, 0, 10), (50, 50, 5), (60, 10, 30)]), group(200, 100, 164, &[])];
        for version in [FIRST_VERSION, WITH_FAR_COPIES] {
            let back = read(&near, version).unwrap();
            assert!(back.iter().zip(&near).all(|(a, b)| a.repeats == b.repeats && a.raw_size == b.raw_size));
        }
        // the group before this one lies at [1000, 1160): its own, 20 from elsewhere, 10 of nothing, 30 from itself
        let first = group(0, 100, 64, &[]);
        let second = group(1000, 100, 164, &[(100, -990, 20), (120, 120, 10), (130, 0, 30)]);
        let with = |repeats: &[(u64, i64, u64)]| [first.clone(), second.clone(), group(2000, 100, 264, repeats)];
        let good = with(&[(10, -2000, 100), (200, -1000, 100), (300, 0, 10), (310, -870, 30)]);
        assert_eq!(read(&good, WITH_FAR_COPIES).unwrap()[2].repeats, good[2].repeats);
        assert!(read(&good, FIRST_VERSION).is_none(), "the first version knows nothing of that");
        for (bad, why) in [
            ((100, -2001, 10), "from before everything"),
            ((100, -1901, 10), "on into a gap"),
            ((100, -1500, 10), "from a gap"),
            ((100, -900, 1), "what was copied there from elsewhere"),
            ((100, -910, 11), "with the beginning of that"),
            ((100, -875, 1), "from a hole"),
            ((100, -840, 1), "from behind a group"),
            ((100, -10, 5), "from right before the group"),
            ((100, -1000, 0), "of nothing"),
        ] {
            assert!(read(&with(&[bad]), WITH_FAR_COPIES).is_none(), "{why}");
        }
        let chain = with(&[(100, -2000, 50), (150, 120, 10)]);
        assert!(read(&chain, WITH_FAR_COPIES).is_none(), "within the group from what comes from elsewhere");
        // more than the first version allows, but no more than there is memory for
        let copies: Vec<_> = (0..3).map(|i| (100 + i * (200 << 20), -(300 << 20), 200 << 20)).collect();
        for (n, fits) in [(2, true), (3, false)] {
            let mut large = group(300 << 20, 100, 200 << 20, &copies[..n]);
            large.repeats.iter_mut().enumerate().for_each(|(i, r)| r.from -= 100 + i as i64 * (200 << 20) - 100);
            let mut source = group(0, 0, 64, &[]);
            source.blocks = vec![block(1 << 20); 200];
            source.blocks.iter_mut().enumerate().for_each(|(i, b)| b.pieces[0].offset = (i as u64) << 20);
            (source.raw_size, source.size) = (200 << 20, 200 << 20);
            large.at = 64 + source.size;
            large.repeats.iter_mut().for_each(|r| r.from = -(300 << 20));
            assert_eq!(read(&[source, large], WITH_FAR_COPIES).is_some(), fits, "{n} copies of 200 MB");
        }
    }

    #[test]
    fn names_for_windows() {
        for good in ["a", "a/b", "a.b/c d/ü", "...", "a/.b", "a ", "con"] {
            assert!(path_is_plain(good), "{good}");
        }
        for bad in ["", "/", "a/", "/a", "a//b", ".", "..", "a/..", "../a", "a\\b", "c:", "a\n", "x?", "\"", "a|b"] {
            assert!(!path_is_plain(bad), "{bad}");
        }
        assert!(path_is_plain(&"ü".repeat(32000)) && !path_is_plain(&"ü".repeat(32001)));
    }
}
