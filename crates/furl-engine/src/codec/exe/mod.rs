//! Filter for executable code.
//!
//! Machine code is hard on an LZ compressor: call targets, jump distances, displacements and immediates cut every
//! repeated instruction sequence into pieces. The encoder walks the code instruction by instruction, keeps only
//! prefixes, opcodes, ModRM and SIB bytes in the main stream, and codes the operands itself, with small adaptive models
//! that know which instruction an operand belongs to. The tables that linkers add to programs (exception table,
//! relocations, ...) are coded completely, with models of their own.
//!
//!   block  --encode-->  main (to be compressed by the caller) + side (already compressed, store as it is)
//!   main + side  --decode-->  block
//!
//! Contract
//!  - Every buffer needs `SLACK` accessible bytes past its end. The input ones are only read there; the ones behind the
//!    output block may be overwritten. `find_code()` and `clip()` need no slack.
//!  - An `Encoder` touches 4 to 5 MB of memory for blocks of 1 MB, a `Decoder` a little more than 1 MB, `find_code()`
//!    about 25 KB of stack. Buffers grow with the block and are kept, so coding more blocks of the same size does not
//!    allocate. Use one per thread.
//!  - `decode()` never touches memory outside the buffers, whatever the input. It returns false when the data cannot
//!    come from `encode()`; damaged data can also decode to garbage with a true result.
//!  - The format is frozen: everything that `decode()` accepts today must decode to the same bytes for ever. That
//!    includes the models and their starting tables (`start`), not `find_code()` and its table (`evidence`). New ideas
//!    need a new `Kind`.
mod bits;
mod code;
mod coder;
mod detect;
mod evidence;
mod fields;
mod heads;
mod scan;
mod start;
mod tables;

use code::{ChunkSize, CodeReader, CodeWriter, STREAMS};
pub use detect::{CodeRange, clip, code_ranges, find_code};

use crate::base::{Buffer, SLACK};

pub const MAX_BLOCK: usize = 1 << 26; // 64 MB

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
#[repr(u8)]
pub enum Kind {
    /// 32-bit code.
    X86,
    X64,
    // Tables of PE files. They go to the side stream completely.
    /// Exception table of 64-bit programs: begin, end and unwind information of each function.
    Exceptions,
    /// Sorted list of code addresses.
    Targets,
    /// The same with a byte of flags behind every address.
    FlaggedTargets,
    /// Base relocations.
    Relocations,
}
impl Kind {
    fn of(v: u32) -> Option<Self> {
        use Kind::*;
        [X86, X64, Exceptions, Targets, FlaggedTargets, Relocations].get(v as usize).copied()
    }
    fn is_code(self) -> bool {
        matches!(self, Kind::X86 | Kind::X64)
    }
}

/// A stretch of a block that holds one kind of content.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Region {
    /// First byte, relative to the block.
    pub offset: u32,
    pub size: u32,
    /// Virtual address (or file position) of the first byte, modulo 2^32.
    pub address: u32,
    pub kind: Kind,
}

/// Memory with nothing but zeros in it, for things that are fine with that. It costs nothing until it is used, and much
/// of what is made here seldom is.
///
/// # Safety
/// All zeros must be a value of T.
unsafe fn zeroed<T>() -> Box<T> {
    let layout = std::alloc::Layout::new::<T>();
    let p = std::alloc::alloc_zeroed(layout);
    if p.is_null() {
        std::alloc::handle_alloc_error(layout);
    }
    Box::from_raw(p.cast())
}

// Layout of the side stream, frozen like the models: varints throughout, then the coded streams.
//   number of regions; for each: gap since the end of the last one, size, kind | new image << 4, address
//   for each chunk of all regions with code: main size, text size
//   sizes of the streams, the streams
const NEW_IMAGE: u32 = 1 << 4;

fn put_varint(out: &mut Vec<u8>, mut v: u32) {
    while v >= 0x80 {
        out.push(v as u8 | 0x80);
        v >>= 7;
    }
    out.push(v as u8);
}
struct VarintReader<'a> {
    data: &'a [u8],
}
impl VarintReader<'_> {
    fn get(&mut self) -> Option<u32> {
        let mut v = 0;
        for shift in (0..35).step_by(7) {
            let (&b, rest) = self.data.split_first()?;
            self.data = rest;
            v |= ((b & 0x7f) as u32).wrapping_shl(shift);
            if b < 0x80 {
                return Some(v);
            }
        }
        None
    }
}

pub struct Encoder {
    code: CodeWriter,
    coded: Buffer<u8>,
}
impl Default for Encoder {
    fn default() -> Self {
        Self { code: CodeWriter::new(), coded: Buffer::new() }
    }
}
impl Encoder {
    /// Replaces the contents of `main` and `side`. `regions` must be sorted and must not overlap; everything between
    /// them is copied to `main` as it is. Without regions `side` stays empty and main equals block. `main` never gets
    /// larger than the block. There are `SLACK` accessible bytes behind both.
    pub unsafe fn encode(&mut self, block: &[u8], regions: &[Region], main: &mut Buffer<u8>, side: &mut Vec<u8>) {
        side.clear();
        main.resize(block.len());
        let code = &mut self.code;
        code.begin();
        let (mut at, mut out) = (0, 0); // positions in the block and in main
        // Copies what is in front of `to`, returns the new end of main.
        let copy = |main: *mut u8, out: usize, at: usize, to: usize| {
            core::ptr::copy_nonoverlapping(block.as_ptr().add(at), main.add(out), to - at);
            out + to - at
        };
        let mut last_address = 0;
        if !regions.is_empty() {
            put_varint(side, regions.len() as u32);
        }
        for r in regions {
            assert!(r.offset as usize >= at && r.size as usize <= block.len() - r.offset as usize);
            put_varint(side, r.offset - at as u32);
            // Function numbers only work while addresses go up.
            let end = r.address.wrapping_add(r.size);
            let new_image = r.kind.is_code() && (r.address < last_address || end < r.address);
            if new_image {
                code.end_image();
            }
            out = copy(main.mut_ptr(), out, at, r.offset as usize);
            at = r.offset as usize;
            put_varint(side, r.size);
            put_varint(side, r.kind as u32 | if new_image { NEW_IMAGE } else { 0 });
            put_varint(side, r.address);
            let from = block.as_ptr().add(at);
            if r.kind.is_code() {
                out += code.write(from, r.size as usize, r.address, r.kind == Kind::X64, main.mut_ptr(), out);
                last_address = end;
            } else {
                code.write_table(r.kind, from, r.size as usize);
            }
            at += r.size as usize;
        }
        out = copy(main.mut_ptr(), out, at, block.len());
        main.resize(out); // keeps its capacity
        if regions.is_empty() {
            return;
        }
        code.end_image();
        for c in code.chunks() {
            put_varint(side, c.main as u32);
            put_varint(side, c.text as u32);
        }
        // Streams are coded backwards, the last one first, so that all of them end up in order and side by side.
        let room = code.streams().iter().map(|s| s.max_size()).sum();
        if self.coded.capacity() < room {
            self.coded.resize(room + room / 2);
        }
        let end = self.coded.mut_ptr().add(self.coded.capacity());
        let mut starts = [end; STREAMS + 1];
        for i in (0..STREAMS).rev() {
            let s = &code.streams()[i];
            starts[i] = if s.is_empty() { starts[i + 1] } else { s.finish(starts[i + 1]) };
        }
        for i in 0..STREAMS {
            put_varint(side, starts[i + 1].offset_from(starts[i]) as u32);
        }
        let all = core::slice::from_raw_parts(starts[0], end.offset_from(starts[0]) as usize);
        side.reserve(all.len() + SLACK);
        side.extend_from_slice(all);
    }
}

/// A region as it is described in the side stream.
#[derive(Clone, Copy)]
struct Piece {
    gap: u32,
    size: u32,
    kind: Kind,
    new_image: bool,
    address: u32,
}
pub struct Decoder {
    code: CodeReader,
    pieces: Vec<Piece>,
    chunks: Vec<ChunkSize>,
}
impl Default for Decoder {
    fn default() -> Self {
        Self { code: CodeReader::new(), pieces: Vec::new(), chunks: Vec::new() }
    }
}
impl Decoder {
    /// Rebuilds exactly `size` bytes at `block`.
    #[must_use]
    pub unsafe fn decode(&mut self, main: &[u8], side: &[u8], block: *mut u8, size: usize) -> bool {
        self.try_decode(main, side, block, size).is_some()
    }
    unsafe fn try_decode(&mut self, main: &[u8], side: &[u8], block: *mut u8, size: usize) -> Option<()> {
        let check = |b: bool| b.then_some(());
        if side.is_empty() {
            check(main.len() == size)?;
            core::ptr::copy_nonoverlapping(main.as_ptr(), block, size);
            return Some(());
        }
        let mut header = VarintReader { data: side };
        let count = header.get()? as usize;
        check(count <= header.data.len() / 4)?;
        self.pieces.clear();
        let mut total = 0;
        for _ in 0..count {
            let [gap, length, kind, address] = [header.get()?, header.get()?, header.get()?, header.get()?];
            total += gap as usize + length as usize;
            check(total <= size)?;
            let (kind, new_image) = (Kind::of(kind & 15)?, kind & NEW_IMAGE != 0);
            self.pieces.push(Piece { gap, size: length, kind, new_image, address });
        }
        self.chunks.clear();
        for p in self.pieces.iter().filter(|p| p.kind.is_code()) {
            let mut left = p.size;
            while left != 0 {
                let (main, text) = (header.get()?, header.get()?);
                check(text != 0 && text <= left && text as usize <= fields::CHUNK_BYTES && main <= text)?;
                self.chunks.push(ChunkSize { main: main as u16, text: text as u16 });
                left -= text;
            }
        }
        let code = &mut self.code;
        let mut sizes = [0; STREAMS];
        for s in &mut sizes {
            *s = header.get()? as usize;
        }
        let mut data = header.data;
        static EMPTY: [u8; 8 + SLACK] = {
            let mut e = [0; 8 + SLACK];
            e[2] = 1; // a stream without symbols
            e
        };
        for (s, size) in code.streams().iter_mut().zip(sizes) {
            let (coded, rest) = data.split_at_checked(size)?;
            check(if size != 0 { s.start(coded.as_ptr(), size) } else { s.start(EMPTY.as_ptr(), 4) })?;
            data = rest;
        }
        check(data.is_empty())?;

        code.begin();
        let (mut at, mut out) = (0, 0); // positions in main and in the block
        let copy = |at: &mut usize, out: &mut usize, n: usize| {
            check(main.len() - *at >= n)?;
            core::ptr::copy_nonoverlapping(main.as_ptr().add(*at), block.add(*out), n);
            *at += n;
            *out += n;
            Some(())
        };
        let mut chunks = self.chunks.iter();
        for p in &self.pieces {
            copy(&mut at, &mut out, p.gap as usize)?;
            if !p.kind.is_code() {
                code.read_table(p.kind, block.add(out), p.size as usize);
                out += p.size as usize;
                continue;
            }
            check(!p.new_image || code.end_image())?;
            let mut done = 0;
            while done < p.size {
                let chunk = *chunks.next()?;
                check(main.len() - at >= chunk.main as usize)?;
                let address = p.address.wrapping_add(done);
                let from = main.as_ptr().add(at);
                check(code.read(from, at, block.add(out), chunk, address, p.kind == Kind::X64))?;
                at += chunk.main as usize;
                out += chunk.text as usize;
                done += chunk.text as u32;
            }
        }
        check(code.end_image() && main.len() - at == size - out)?;
        let left = size - out;
        copy(&mut at, &mut out, left)?;
        check(code.streams().iter().all(|s| s.finished()))
    }
}
