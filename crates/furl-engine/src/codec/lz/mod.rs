//! LZ77 with context-mixed literals, for programs, tokenised text and other data full of repeats.
//!
//! Data is cut into blocks of about a megabyte that are coded independently, so blocks can be encoded and entropy
//! decoded in parallel. Matches may nevertheless reach back to the start of the whole stream:
//!
//!   Phase 1 (any order)   decode() restores a block except for bytes copied from before the block. Those read as zero
//!   for now,
//!                         also as context for the literals, which the encoder imitates.
//!   Phase 2 (in order)    resolve() repeats the copies of the block once everything before it is complete.
mod coder;
mod far;
mod models;
mod optimal;
mod parse;

pub use coder::{decode, encode, resolve};
pub use far::FarIndex;

use super::cdf::{Cdf16, Coded};
use crate::base::{Buffer, Plain};

pub const MAX_BLOCK: usize = 1 << 22;
pub const MAX_DISTANCE: u32 = (1 << 30) - 1;

/// A repeat of earlier data that the block's own search may miss, found by a global one (far.rs). A list of them is
/// sorted by position.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
#[repr(C)]
pub struct FarMatch {
    pub at: u32,       // position in the block
    pub distance: u32, // from there; may reach before the block
}
unsafe impl Plain for FarMatch {}
/// The parser follows a FarMatch backwards for so many bytes: at least that much of the stream must precede its source.
pub const HINT_REACH: u32 = 32;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
#[repr(C)]
pub struct Sequence {
    pub literals: u32, // coded before the match
    pub length: u32,   // 0 only for the last one of a block
    pub distance: u32,
}
unsafe impl Plain for Sequence {}

#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Debug)]
pub enum Effort {
    /// The search of the quick codec, only within a block and without far matches; for blocks up to `quick::MAX_BLOCK`.
    Quick,
    Fast,
    Normal,
    Thorough,
}

/// Working memory of `encode()` and `decode()`, sized by the block. Keep it for the next one.
#[derive(Default)]
pub struct Workspace {
    coded: Buffer<Coded>,
    stream: Buffer<u8>,
    models: Buffer<Cdf16>,
    known: Buffer<u8>, // the block as the decoder sees it in phase 1
    // the literals of a segment: position, place for their symbols, expected byte
    lit_at: Buffer<u32>,
    lit_event: Buffer<u16>,
    lit_expected: Buffer<u8>,
    /// For `FarIndex::matches()`.
    pub hints: Buffer<FarMatch>,
    literal_prices: Buffer<u8>, // what it costs to code a byte after another one
    parsing: Parsing,
}
#[derive(Default)]
struct Parsing {
    sequences: Vec<Sequence>,
    tables: Buffer<u32>, // of the match finder
    search: Buffer<u8>,  // for the cheapest way through the block, or what the quick search finds
    pairs: Buffer<u32>,  // how often a byte follows another one
}

/// Worst case size of `encode()` output for n input bytes.
pub const fn bound(n: usize) -> usize {
    n + n / 4 + 1024
}
