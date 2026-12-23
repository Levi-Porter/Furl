//! The adaptive models of the LZ lane and the arithmetic that encoder and decoder share.
//!
//! All contexts are small on purpose. A block leaves some hundred thousand literals and sequences that a match finder
//! could not deal with; large contexts would spend them on learning. Small ones also keep every model in the L1 or L2
//! cache, need no hashing, and make starting a block cheap.
use core::arch::x86_64::*;

use crate::base::{load, log2_floor};
use crate::codec::cdf::{Cdf16, Models, PROB_ONE, WEIGHT_SUM};

// rANS states: one per kind of symbol, so that the symbols of a sequence overlap in the processor.
pub const HIGH: usize = 0;
pub const LOW: usize = 1;
pub const TOKEN_A: usize = 2;
pub const TOKEN_B: usize = 3;
pub const STATES: usize = 4;

/// A literal is coded as two nibbles, each predicted from three sides. "Expected" is the byte that the last match would
/// go on with, "above" the one a stride earlier; every segment names the stride that suits it.
#[repr(C)]
pub struct LiteralModels {
    pub expected_high: [Cdf16; 4 * 16], // place in the literal run (up to 3), expected high nibble
    pub expected_low: [Cdf16; 2 * 64],  // first of the run or not; expected low nibble, or the high one if that differs
    pub before_high: [Cdf16; 256],      // previous byte
    pub before_low: [Cdf16; 16 * 16],   // high nibble, high nibble of the previous byte
    pub above_high: [Cdf16; 4 * 16],    // alignment, high nibble above
    pub above_low: [Cdf16; 4 * 32],     // alignment; low nibble above, or the high one if that differs
}

/// Every symbol of a sequence has two models, whose average counts.
#[repr(C)]
pub struct TokenModels {
    pub head_length: [Cdf16; 16 * 8], // literals (up to 3) and kind of match: last length, last run
    pub head_kind: [Cdf16; 8 * 4],    //   last kind, alignment
    pub run_length: [Cdf16; 8 * 4],   // three literals and more: last length, kind
    pub run_run: [Cdf16; 8 * 4],      //   last run, alignment
    pub older: [Cdf16; 1],            // third or fourth last distance
    pub len_length: [Cdf16; 4 * 8 * 4], // match length: kind, last length, alignment
    pub len_run: [Cdf16; 4 * 8 * 4],  //   kind, run, alignment
    pub slot_class: [Cdf16; 8],       // distance, coarse: length class
    pub slot_length: [Cdf16; 32],     //   length
    pub fine_slot: [Cdf16; 16],       // distance, finer: coarse part
    pub fine_class: [Cdf16; 16 * 8],  //   coarse part, length class
    pub align_class: [Cdf16; 8],      // lowest four bits of the distance: length class
    pub align_place: [Cdf16; 8],      //   position in the block, modulo eight
    pub rest: [Cdf16; 4 * 4],         // short remainders: how many bits, alignment
    pub more: [Cdf16; 3],             // logarithm of what exceeds a table: run, length of a new match, of a repeat
}

/// Lane 0 of a model is always zero here, and the lane behind the last one belongs to the next model. That makes the
/// lower border of symbol 0 come out right without special care; `guard` stands behind the very last model.
#[repr(C)]
pub struct LzModels {
    pub lit: LiteralModels,
    pub tok: TokenModels,
    guard: Cdf16,
}
unsafe impl Models for LzModels {}

/// Small numbers get a class of their own, large ones share: 0, 1, 2, 3-4, 5-8, 9-16, 17-32, more.
#[inline(always)]
pub fn size_class(v: u32) -> u32 {
    if v < 3 {
        v
    } else if v > 32 {
        7
    } else {
        2 + log2_floor(v - 1)
    }
}
/// The same with single steps up to 8: 9-16, 17-32, more.
#[inline(always)]
pub fn length_step(v: u32) -> u32 {
    if v < 9 {
        v
    } else if v > 32 {
        11
    } else {
        6 + log2_floor(v - 1)
    }
}
#[inline(always)]
pub fn length_class(len: u32) -> u32 {
    len.min(6) - 2
}

/// Distances are coded as a slot (logarithm and one more bit), its next two bits, raw bits and four low bits. Takes the
/// distance minus one, returns the slot and how many bits follow.
#[inline(always)]
pub fn slot_of(d: u32) -> (u32, u32) {
    if d < 4 {
        return (d, 0);
    }
    let g = log2_floor(d);
    (2 * g + (d >> (g - 1) & 1), g - 1)
}

// ---- learning

const RATES: usize = 4; // 1/16, 1/32, 1/64, 1/128
#[repr(C, align(64))]
struct MoveTable([[[u16; 16]; 16]; RATES]);
/// A model moves a part of the way to the symbol that came: v = v * (1 - rate) + target * rate. The second product
/// comes from this table.
static MOVE: MoveTable = {
    let mut step = [[[0; 16]; 16]; RATES];
    let mut r = 0;
    while r < RATES {
        let mut s = 0;
        while s < 16 {
            let mut i = 0;
            while i < 16 {
                step[r][s][i] = if i > s { 32767 >> (4 + r) } else { 0 };
                i += 1;
            }
            s += 1;
        }
        r += 1;
    }
    MoveTable(step)
};

#[derive(Clone, Copy)]
pub struct Mover {
    keep: __m256i,
    step: *const [u16; 16],
}
impl Mover {
    #[inline(always)]
    pub fn new(rate: u32) -> Self {
        let keep = _mm256_set1_epi16_of(65536 - (4096 >> rate));
        Self { keep, step: MOVE.0[rate as usize].as_ptr() }
    }
    #[inline(always)]
    pub unsafe fn learn(&self, m: *mut Cdf16, s: u32) {
        let target = _mm256_load_si256(self.step.add(s as usize).cast());
        (*m).set(_mm256_add_epi16(_mm256_mulhi_epu16((*m).vec(), self.keep), target));
    }
}
#[inline(always)]
fn _mm256_set1_epi16_of(v: u32) -> __m256i {
    unsafe { _mm256_set1_epi16(v as u16 as i16) }
}

/// Everything learns fast at the beginning of a block and slows down in steps, at the same time for all models: the
/// number of literals or sequences from which on a step applies.
pub const SCHEDULE: [u32; 5] = [0, 2048, 6144, 14336, u32::MAX];
#[inline(always)]
pub fn expected_rate(step: u32) -> u32 {
    step.min(1)
}
#[inline(always)]
pub fn literal_rate(step: u32) -> u32 {
    step
}
#[inline(always)]
pub fn token_rate(step: u32) -> u32 {
    step.min(2)
}

// ---- mixing weights of the literal models
//
// One step of expectation maximisation, as in Weights in cdf.rs: every weight moves towards the share its model had in
// the probability of the symbol that came. The two sides keep the result in different shapes: the decoder multiplies
// whole models, the encoder only the two numbers around a symbol it knows.
pub const WEIGHT_EVERY: u32 = 8; // literals between two such steps

/// c[s] and c[s + 1] of the models, one 32-bit lane each.
#[inline(always)]
pub unsafe fn borders(a: *const Cdf16, b: *const Cdf16, c: *const Cdf16, s: u32) -> __m128i {
    let at = |m: *const Cdf16| load::<i32>(m.cast::<u8>().add(2 * s as usize));
    _mm_unpacklo_epi64(_mm_insert_epi32::<1>(_mm_cvtsi32_si128(at(a)), at(b)), _mm_cvtsi32_si128(at(c)))
}
#[inline(always)]
pub unsafe fn equal_weights() -> __m128 {
    _mm_setr_ps(1.0 / 3.0, 1.0 / 3.0, 1.0 / 3.0, 0.0)
}

/// w' = (1 - 1/16) w + 1/16 posterior, with a small uniform share that keeps every model alive.
#[inline(always)]
pub unsafe fn learned(w: __m128, x: __m128i, s: u32) -> __m128 {
    const RATE: f32 = 1.0 / 16.0;
    const SHARE: f32 = 0.02;
    let mut high = _mm_srli_epi32::<16>(x);
    if s == 15 {
        high = _mm_setr_epi32(PROB_ONE as i32, PROB_ONE as i32, PROB_ONE as i32, 0);
    }
    let p = _mm_cvtepi32_ps(_mm_sub_epi32(high, _mm_and_si128(x, _mm_set1_epi32(0xffff))));
    let share = _mm_mul_ps(w, p);
    let mut sum = _mm_add_ps(share, _mm_movehl_ps(share, share));
    sum = _mm_add_ss(_mm_add_ss(sum, _mm_shuffle_ps::<1>(sum, sum)), _mm_set_ss(0.01));
    let gain = _mm_div_ss(_mm_set_ss(RATE * (1.0 - SHARE)), sum);
    _mm_add_ps(
        _mm_add_ps(_mm_mul_ps(w, _mm_set1_ps(1.0 - RATE)), _mm_mul_ps(share, _mm_shuffle_ps::<0>(gain, gain))),
        _mm_mul_ps(equal_weights(), _mm_set1_ps(RATE * SHARE)),
    )
}
/// As 16-bit factors, truncated so that their sum stays at or below WEIGHT_SUM.
#[inline(always)]
pub unsafe fn factors(w: __m128) -> __m128i {
    let q = _mm_cvttps_epi32(_mm_mul_ps(w, _mm_set1_ps((WEIGHT_SUM - 8) as f32)));
    _mm_packus_epi32(q, q)
}

// ---- a block is a series of segments
//
// Every segment has a rANS stream of its own:
//   size of the stream (3 bytes), number of sequences (2), literals that follow them (2), stride (1), stream
// A sequence is a literal run, the literals and a match. Runs that do not fit are continued in the next segment.
pub const SEGMENT_HEAD: usize = 8;
pub const SEGMENT_EVENTS: usize = 48 * 1024; // symbols in a segment, at most
pub const SEQUENCE_EVENTS: usize = 24; // symbols a sequence takes at most, apart from its literals
pub const MAX_STRIDE: u32 = 32;

pub const MIN_MATCH: u32 = 2;
