//! The quick codec: LZ77 with static entropy coding, for the fastest level.
//!
//! Blocks stand alone. A block is cut into segments of 256 KB. The matches of a segment are found first, then
//! everything is counted and coded with Huffman codes that hold for the segment. Codes for literals depend on the byte
//! before, which matters most where bytes stand for whole words.
mod decode;
mod encode;
mod lists;
#[cfg(feature = "testing")]
pub mod odd;
pub(super) mod search;

pub use decode::decode;
pub use encode::encode;

use crate::base::{Buffer, log2_floor};

pub const MAX_BLOCK: usize = 1 << 20;
pub(super) const SEGMENT: usize = 1 << 18;

/// Working memory of `encode()` and `decode()`. Keep it for the next block.
#[derive(Default)]
pub struct Workspace {
    finder: Buffer<u32>, // where strings were last seen
    parts: Buffer<u8>,   // literals, tokens and so on of a segment
    pairs: Buffer<u16>,  // how often a byte follows another one
    tables: Buffer<u16>, // for decoding
}

/// Worst case size of `encode()` output for n input bytes.
pub const fn bound(n: usize) -> usize {
    n + n / 16 + 4096
}

// ---- sequences
//
// A segment is a list of sequences: some literals, then a copy of earlier data. One byte, the token, holds both lengths
// if they are short, and where the distance comes from: a new one or one of the last three.

pub(super) const NEW: u32 = 0;
pub(super) const LAST: u32 = 1;
pub(super) const SECOND: u32 = 2;

const MIN_MATCH: u8 = 3; // with a new distance
const MIN_REPEAT: u8 = 2; // with an old one

#[derive(Clone, Copy)]
#[repr(C)]
struct Token {
    literals: u8,
    length: u8,
    source: u8,
    more: u8, // 1: more literals, 2: longer; the rests are in lists of their own
}

/// Tokens by source: how many literals and lengths have a code of their own; the last of each means "more".
struct TokenGroup {
    first: u8,
    literals: u8,
    lengths: u8,
    shortest: u8,
}
static GROUPS: [TokenGroup; 4] = [
    TokenGroup { first: 0, literals: 8, lengths: 16, shortest: MIN_MATCH },
    TokenGroup { first: 128, literals: 8, lengths: 8, shortest: MIN_REPEAT },
    TokenGroup { first: 192, literals: 4, lengths: 8, shortest: MIN_REPEAT },
    TokenGroup { first: 224, literals: 4, lengths: 8, shortest: MIN_REPEAT },
];
static TOKENS: [Token; 256] = {
    let mut t = [Token { literals: 0, length: 0, source: 0, more: 0 }; 256];
    let mut s = 0;
    while s < 4 {
        let g = &GROUPS[s];
        let mut m = 0;
        while m < g.lengths {
            let mut l = 0;
            while l < g.literals {
                let more = (l + 1 == g.literals) as u8 | ((m + 1 == g.lengths) as u8) << 1;
                t[(g.first + m * g.literals + l) as usize] =
                    Token { literals: l, length: g.shortest + m, source: s as u8, more };
                l += 1;
            }
            m += 1;
        }
        s += 1;
    }
    t
};

/// Rests of lengths take one byte. This value means that three more follow with the real one.
const LONG_REST: u32 = 255;

/// Distances: the lowest two bits and the number of bits above them make a class, the bits below the top one follow as
/// they are. Distances in tables and programs are often multiples of four.
#[derive(Clone, Copy)]
#[repr(C)]
struct Distance {
    base: u32,
    bits: u32,
}
const DISTANCE_CLASSES: usize = 4 + 18 * 4;
#[inline(always)]
fn distance_class(d: u32) -> u32 {
    let high = d >> 2;
    if high != 0 { 4 + log2_floor(high) * 4 + (d & 3) } else { d }
}
static DISTANCES: [Distance; 256] = {
    let mut t = [Distance { base: 0, bits: 0 }; 256]; // base 0, an impossible distance, for classes that do not exist
    let mut c = 0;
    while c < DISTANCE_CLASSES {
        let k = c as u32;
        t[c] = if c < 4 {
            Distance { base: k, bits: 0 }
        } else {
            Distance { base: 4 << ((k - 4) / 4) | (k & 3), bits: (k - 4) / 4 }
        };
        c += 1;
    }
    t
};
