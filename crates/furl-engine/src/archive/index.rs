//! What an archive knows about its contents: groups of coded blocks, and the files cut out of their data.
//!
//! All file contents together form one long stream, in archive order. The stream is cut into groups that are coded
//! independently of each other. Inside a group, data is sorted into lanes by kind (text, tables, programs, ...), cut into
//! pieces, transformed and packed into blocks. A block lists the pieces it restores.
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
#[derive(Clone, Copy, PartialEq, Eq, Default, Debug)]
pub struct Repeat {
    pub to: u64,
    pub from: u64,
    pub size: u64,
}
impl Repeat {
    pub const fn is_hole(&self) -> bool {
        self.from == self.to
    }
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

    /// The groups, and what concerns the archive as a whole.
    pub fn serialize_groups(&self, out: &mut ByteWriter) {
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
            for r in &g.repeats {
                out.number(r.to.wrapping_sub(done));
                out.number(r.to.wrapping_sub(r.from));
                out.number(r.size);
                done = r.to.wrapping_add(r.size);
            }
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
    pub fn parse(groups: &[u8], items: &[u8], payload_end: u64, packed: u64) -> Option<Self> {
        let mut index = Self::default();
        index.parse_groups(groups, payload_end)?;
        index.parse_items(items, packed)?;
        Some(index)
    }

    fn parse_groups(&mut self, data: &[u8], payload_end: u64) -> Option<()> {
        let check = |b: bool| b.then_some(());
        let mut r = ByteReader::new(data);
        self.level = *Level::ALL.get(usize::from(r.byte()))?;
        self.created = r.fixed64();
        self.comment = String::from_utf8_lossy(r.sized()).into_owned();

        // Counts are checked against the bytes that so many things take at least, before there is memory for them.
        let group_count = r.number_up_to(data.len() as u64 / 6);
        let (mut stream_end, mut payloads) = (0, 0);
        for _ in 0..group_count {
            check(r.ok())?;
            let mut g = Group {
                start: r.number_up_to(MOST_RAW),
                raw_size: r.number_up_to(MOST_GROUP),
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
            let mut done = 0;
            for c in &mut g.repeats {
                c.to = done + r.number_up_to(g.raw_size - done);
                c.from = c.to - r.number_up_to(c.to);
                c.size = r.number_up_to(g.raw_size - c.to);
                check(c.size != 0 && (c.is_hole() || c.from + c.size <= c.to))?;
                done = c.to + c.size;
            }
            check(r.ok() && pieces_fit(&g))?;
            self.groups.add(g);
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
        let repeat = |to, from, size| Repeat { to, from, size };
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
