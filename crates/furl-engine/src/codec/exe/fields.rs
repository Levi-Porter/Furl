//! Models for the operand fields of x86 / x64 code.
//!
//! Every model works the same way. A few small tables remember the last value seen in some context (the same
//! instruction, the same preceding code, ...). One symbol says which of these guesses is right or, when none is, how
//! the value begins; the rest of it follows in one or more further symbols. Symbols are coded with the average of two
//! adaptive tables, chosen by how trustworthy the guesses are and by what kind of instruction the operand belongs to.
//!
//! Written once over the port (see `coder`): the encoder reads the values from the text, the decoder writes them to it.
use core::arch::x86_64::*;

use super::bits::*;
use super::coder::*;
use crate::base::{Plain, load, store};

/// Most tokens in a chunk.
pub const CHUNK_TOKENS: usize = 8192;
/// Most text bytes in a chunk: positions fit 16 bits.
pub const CHUNK_BYTES: usize = 0xff00;

/// An operand field found while walking a chunk.
#[derive(Clone, Copy)]
#[repr(C)]
pub struct Ref {
    /// Index of its token in the chunk.
    pub token: u16,
    /// End of the head of the token in the main bytes of the chunk.
    pub head: u16,
    /// Position of the field in the text of the chunk.
    pub text: u16,
    /// Bytes in the head.
    pub size: u16,
}

/// A piece of code that is processed as a unit. Jumps are resolved inside a chunk only.
pub struct Chunk<'a> {
    /// Token heads; `MAIN_BEFORE` bytes before it are readable.
    pub main: *const u8,
    /// The code itself: complete in the encoder, which only reads it, only the heads in the decoder.
    pub text: *mut u8,
    /// Virtual address of `text[0]`.
    pub address: u32,
    /// Position of every token in the text, and in the end that of the end of the text.
    pub start: &'a [u16],
    /// Tokens that follow a jump, return, ... and so are probably jump targets.
    pub after: &'a [u16],
}
pub const MAIN_BEFORE: usize = 8;
impl Chunk<'_> {
    #[inline(always)]
    fn count(&self) -> u32 {
        self.start.len() as u32 - 1
    }
    #[inline(always)]
    unsafe fn at(&self, r: &Ref) -> *mut u8 {
        self.text.add(r.text as usize)
    }
}

/// The head of a token, taken apart as far as the models care.
pub struct Head {
    /// All of it, first byte lowest.
    pub bytes: u64,
    /// The four bytes of the main stream that end with it, last byte highest.
    tail: u32,
    /// The byte in front of it.
    before: u8,
    rex_b: bool,
    rex_w: bool,
    /// 0F opcode
    two: bool,
    /// Opcode, or the byte after 0F.
    op: u8,
    /// The byte after that.
    modrm: u8,
}
impl Head {
    #[inline(always)]
    pub unsafe fn new(chunk: &Chunk, r: &Ref) -> Self {
        let end = chunk.main.add(r.head as usize);
        let begin = end.sub(r.size as usize);
        let bytes = _bzhi_u64(load(begin), 8 * r.size as u32);
        let rex = bytes & 0xf0 == 0x40;
        let mut rest = bytes >> (8 * rex as u32);
        let two = rest & 0xff == 0x0f;
        rest >>= 8 * two as u32;
        Self {
            bytes,
            tail: load(end.sub(4)),
            before: *begin.sub(1),
            rex_b: rex & (bytes & 1 != 0),
            rex_w: rex & (bytes >> 3 & 1 != 0),
            two,
            op: rest as u8,
            modrm: (rest >> 8) as u8,
        }
    }
    #[inline(always)]
    fn last(&self) -> u32 {
        self.tail >> 24
    }
}

// ------------------------------------------------------------------------------------------------------------------
// Guesses
// ------------------------------------------------------------------------------------------------------------------

pub trait Value: Plain + PartialEq {
    const ZERO: Self;
    fn wide(self) -> u32;
    fn narrow(v: u32) -> Self;
}
impl Value for u8 {
    const ZERO: u8 = 0;
    #[inline(always)]
    fn wide(self) -> u32 {
        self as u32
    }
    #[inline(always)]
    fn narrow(v: u32) -> u8 {
        v as u8
    }
}
impl Value for u32 {
    const ZERO: u32 = 0;
    #[inline(always)]
    fn wide(self) -> u32 {
        self
    }
    #[inline(always)]
    fn narrow(v: u32) -> u32 {
        v
    }
}

/// The latest value seen in each of a number of contexts, `SIZE` being a power of two. `trust` grows while it keeps
/// being right.
pub struct Guesses<T, const SIZE: usize> {
    value: [T; SIZE],
    trust: [u8; SIZE],
}
impl<T: Value, const SIZE: usize> Guesses<T, SIZE> {
    pub const BITS: u32 = {
        assert!(SIZE.is_power_of_two());
        SIZE.trailing_zeros()
    };
    pub fn reset(&mut self) {
        self.value.fill(T::ZERO);
        self.trust.fill(0);
    }
    #[inline(always)]
    pub fn slot(context: u64) -> u32 {
        hash(context, Self::BITS)
    }
    #[inline(always)]
    pub fn value(&self, slot: u32) -> T {
        debug_assert!((slot as usize) < SIZE);
        unsafe { *self.value.get_unchecked(slot as usize) }
    }
    /// 0: nothing known, 1: seen, 2: proven
    #[inline(always)]
    pub fn level(&self, slot: u32) -> u32 {
        static LEVEL: [u8; 16] = [0, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2];
        debug_assert!((slot as usize) < SIZE);
        unsafe { *LEVEL.get_unchecked(*self.trust.get_unchecked(slot as usize) as usize) as u32 }
    }
    #[inline(always)]
    pub fn learn(&mut self, slot: u32, value: T) {
        /// Next trust after a miss, after a hit.
        static NEXT: [[u8; 16]; 2] =
            [[1, 1, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7], [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 15]];
        debug_assert!((slot as usize) < SIZE);
        unsafe {
            let (v, t) = (self.value.get_unchecked_mut(slot as usize), self.trust.get_unchecked_mut(slot as usize));
            let (old, trust) = (*v, *t);
            let hit = old == value;
            *v = T::narrow(select(mask(trust > 1), old.wide(), value.wide()));
            *t = *NEXT.get_unchecked(hit as usize).get_unchecked(trust as usize);
        }
    }
}

/// Contexts for the choice between two guesses: how well proven they are and whether they agree.
pub const TRUSTS: usize = 18;
#[inline(always)]
pub fn trust_context(level_a: u32, level_b: u32, equal: bool) -> u32 {
    (level_a * 3 + level_b) * 2 + equal as u32
}
const T: u32 = TRUSTS as u32;
const MIX: u64 = 0xd6e8_feb8_6659_fd93;
/// Which of two guesses is meant, without a branch.
#[inline(always)]
fn chosen(symbol: u32, a: u32, b: u32) -> u32 {
    select(mask(symbol != 0), b, a)
}

/// The latest `N` different values, latest use first.
#[repr(C, align(32))]
pub struct RecentValues<const N: usize> {
    values: [u32; N],
}
impl<const N: usize> RecentValues<N> {
    /// Of ranks: 0-1, 2-3, 4-7, ...
    pub const CLASSES: u32 = {
        assert!(N % 8 == 0 && N.is_power_of_two());
        N.trailing_zeros()
    };
    pub fn reset(&mut self) {
        self.values.fill(!0);
    }
    #[inline(always)]
    pub fn get(&self, rank: u32) -> u32 {
        self.values[rank as usize % N]
    }
    /// Its rank, or N.
    pub fn find(&self, value: u32) -> u32 {
        unsafe {
            let v = _mm256_set1_epi32(value as i32);
            for i in (0..N).step_by(8) {
                let x = _mm256_load_si256(self.values.as_ptr().add(i).cast());
                let m = _mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(x, v))) as u32;
                if m != 0 {
                    return i as u32 + m.trailing_zeros();
                }
            }
        }
        N as u32
    }
    /// Moves the value at `rank` to the front. For a new value: the last rank.
    pub fn to_front(&mut self, rank: u32, value: u32) {
        self.values.copy_within(0..rank as usize % N, 1);
        self.values[0] = value;
    }
    #[inline(always)]
    pub fn class_of(rank: u32) -> u32 {
        bit_width(rank).max(1) - 1
    }
    /// Codes the bits of a rank that its class leaves open.
    pub fn code_rank(io: &mut impl Cursor, tables: &mut impl Set, class: u32, rank: u32) -> u32 {
        if class == 0 {
            return code_single(io, tables, 0, rank) & 1;
        }
        let top = class.min(4);
        let rest = class - top;
        let mut v = code_single(io, tables, class, rank >> rest & ((1 << top) - 1)) & ((1 << top) - 1);
        if rest != 0 {
            v = v << rest | io.raw(rank & ((1 << rest) - 1), rest);
        }
        1 << class | v
    }
}

// ------------------------------------------------------------------------------------------------------------------
// One-byte displacements and immediates
// ------------------------------------------------------------------------------------------------------------------

// The first symbol for a byte: which guess is right, or its high digit. The three least likely digits share a symbol
// and are told apart by another one.
const GUESS_A: u32 = 0;
const GUESS_B: u32 = 1;
const RARE: u32 = 15;
static OF_DIGIT: [u8; 16] = [2, 3, 4, 5, 6, 7, 8, 9, 15, 15, 15, 14, 13, 12, 11, 10];
static DIGIT_OF: [u8; 16] = [0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 15, 14, 13, 12, 11, 8];

/// `KINDS`: of registers or instructions, `LOWS`: of contexts for the low digit.
#[derive(Clone, Copy)]
#[repr(C)]
pub struct ByteTables<const KINDS: usize, const LOWS: usize> {
    /// First symbol by trust and a previous value.
    by_value: NibbleSet<16, TRUSTS>,
    /// ... by trust and register or kind of instruction.
    by_kind: NibbleSet<KINDS, TRUSTS>,
    rare: NibbleSet<1>,
    low_by_kind: NibbleSet<LOWS, 16>,
    low_by_value: NibbleSet<16, 16>,
}

pub struct ByteField<const DISPLACEMENT: bool> {
    guess_a: Guesses<u8, 2048>, // same instruction, same last value for the register
    guess_b: Guesses<u8, 2048>, // same instruction
    last: [u8; 16],
}
impl<const DISPLACEMENT: bool> ByteField<DISPLACEMENT> {
    pub fn reset(&mut self) {
        self.guess_a.reset();
        self.guess_b.reset();
        self.last.fill(0);
    }
    pub unsafe fn run<P: Port, const KINDS: usize, const LOWS: usize>(
        &mut self, port: &mut P, tables: &mut ByteTables<KINDS, LOWS>, chunk: &Chunk, refs: &[Ref],
    ) {
        let mut cursor = port.open(refs.len() * 3);
        let io = &mut cursor;
        for r in refs {
            let head = Head::new(chunk, r);
            // The register that the field belongs to: the base of a memory operand, or the operand.
            let slot = head.last() & 7 | (head.rex_b as u32) << 3;
            let last = self.last[slot as usize] as u32;
            let a = Guesses::<u8, 2048>::slot(head.bytes.wrapping_add((last as u64 + 1).wrapping_mul(MIX)));
            let b = Guesses::<u8, 2048>::slot(if DISPLACEMENT {
                head.bytes
            } else {
                head.bytes.wrapping_mul(977).wrapping_add(head.before as u64)
            });
            let (guess_a, guess_b) = (self.guess_a.value(a) as u32, self.guess_b.value(b) as u32);
            let trust = trust_context(self.guess_a.level(a), self.guess_b.level(b), guess_a == guess_b);

            let (mut value, mut symbol) = (0, 0);
            if !P::Cursor::DECODE {
                value = *chunk.at(r) as u32;
                symbol = if value == guess_a {
                    GUESS_A
                } else if value == guess_b {
                    GUESS_B
                } else {
                    OF_DIGIT[value as usize >> 4] as u32
                };
            }
            let kind = if DISPLACEMENT { slot } else { Self::immediate_kind(&head) };
            let near = if DISPLACEMENT { last >> 4 } else { guess_b.min(8 + bit_width(guess_b >> 3)) };
            symbol =
                code_mixed(io, &mut tables.by_value, near * T + trust, &mut tables.by_kind, kind * T + trust, symbol);
            if symbol <= GUESS_B {
                value = chosen(symbol, guess_a, guess_b);
            } else {
                let mut high = DIGIT_OF[symbol as usize & 15] as u32;
                if symbol == RARE {
                    crate::base::cold();
                    high = 8 + (code_single(io, &mut tables.rare, 0, (value >> 4).wrapping_sub(8)) & 7);
                }
                let (c1, c2) = if DISPLACEMENT {
                    (Self::operand_size(&head) * 16 + (last & 15), high * 16 + (last & 7))
                } else {
                    (kind * 16 + high, high * 16 + (guess_b & 15))
                };
                value =
                    high << 4 | code_mixed(io, &mut tables.low_by_kind, c1, &mut tables.low_by_value, c2, value & 15);
            }
            if P::Cursor::DECODE {
                *chunk.at(r) = value as u8;
            }
            self.guess_a.learn(a, value as u8);
            self.guess_b.learn(b, value as u8);
            self.last[slot as usize] = value as u8;
        }
        port.close(cursor);
    }

    /// How many bytes a memory operand has, roughly: it decides how displacements are aligned.
    #[inline(always)]
    fn operand_size(head: &Head) -> u32 {
        const BYTE: u8 = 0;
        const WORD: u8 = 1;
        const DWORD: u8 = 2;
        const QWORD: u8 = 3;
        const VECTOR: u8 = 4;
        const SINGLE: u8 = 5;
        const DOUBLE: u8 = 6;
        static SIZE: [u8; 512] = {
            let mut t = [VECTOR; 512];
            let mut op = 0;
            while op < 256 {
                t[op] = if op % 2 == 0 && op != 0x8d && op != 0xc0 { BYTE } else { DWORD };
                op += 1;
            }
            t[0x1b6] = BYTE; // movzx, movsx
            t[0x1be] = BYTE;
            t[0x1b7] = WORD;
            t[0x1bf] = WORD;
            t
        };
        static PREFIXED: [[u8; 8]; 4] = [
            [BYTE, WORD, DWORD, QWORD, VECTOR, SINGLE, DOUBLE, 0],
            [BYTE, WORD, WORD, QWORD, VECTOR, SINGLE, DOUBLE, 0],
            [BYTE, WORD, DWORD, QWORD, SINGLE, SINGLE, DOUBLE, 0],
            [BYTE, WORD, DWORD, QWORD, DOUBLE, SINGLE, DOUBLE, 0],
        ];
        let size = SIZE[head.op as usize | (head.two as usize) << 8];
        let prefix = match head.before {
            0x66 => 1,
            0xf3 => 2,
            0xf2 => 3,
            _ => 0,
        };
        if head.rex_w { QWORD as u32 } else { PREFIXED[prefix][size as usize & 7] as u32 }
    }

    /// Immediates mean very different things: sizes, shift counts, flags, characters, ...
    #[inline(always)]
    fn immediate_kind(head: &Head) -> u32 {
        const BY_REG: u8 = 0x20; // add the ModRM reg field, through REG
        static KIND: [u8; 512] = {
            let mut t = [31; 512];
            t[0x83] = BY_REG;
            t[0xc0] = BY_REG + 8;
            t[0xc1] = BY_REG + 8;
            t[0x80] = BY_REG + 16;
            t[0x1ba] = BY_REG + 24;
            t[0xc6] = 18;
            t[0xf6] = 19;
            t[0xa8] = 20;
            let mut op = 0x04;
            while op < 0x40 {
                t[op] = 21;
                op += 8;
            }
            t[0x3c] = 22;
            t[0x6a] = 23;
            t[0x6b] = 24;
            op = 0xb0;
            while op < 0xb8 {
                t[op] = 25;
                op += 1;
            }
            t[0x170] = 26;
            t[0x171] = 27;
            t[0x172] = 27;
            t[0x173] = 27;
            t[0x1c2] = 28;
            t[0x1c4] = 28;
            t[0x1c5] = 28;
            t[0x1c6] = 28;
            t[0x1a4] = 29;
            t[0x1ac] = 29;
            t[0x13a] = 30;
            t[0xc4] = 30;
            t[0xc5] = 30;
            t[0x62] = 30;
            t
        };
        static REG: [u8; 32] = [
            0, 1, 2, 3, 4, 5, 6, 7, 8, 8, 8, 8, 9, 10, 9, 11, 12, 12, 12, 12, 13, 12, 12, 14, 15, 15, 15, 15, 15, 16,
            17, 17,
        ];
        let k = KIND[head.op as usize | (head.two as usize) << 8];
        if k < BY_REG { k as u32 } else { REG[((k - BY_REG) as usize + (head.modrm >> 3 & 7) as usize) & 31] as u32 }
    }
}

// ------------------------------------------------------------------------------------------------------------------
// Numbers spelled out in hexadecimal digits
// ------------------------------------------------------------------------------------------------------------------

/// Classes of 32-bit numbers by length. 0 to 8: that many digits; 8 + n: a small negative number whose complement has n
/// digits (-1 counts as one digit).
#[inline(always)]
fn number_length(v: u32) -> u32 {
    let negative = (v >> 31).wrapping_neg();
    let n = bit_width(v ^ negative | negative & 1).div_ceil(4);
    if n == 8 { 8 } else { n + (negative & 8) }
}

#[derive(Clone, Copy)]
#[repr(C)]
pub struct DigitTables {
    /// Length and position, digit of a similar number while all before agree.
    by_like: NibbleSet<64, 17>,
    /// Position, digit before.
    by_last: NibbleSet<8, 17>,
}

/// The digits of `value`, whose length is known, from the top. `like` is a number that may resemble it.
#[inline(always)]
fn code_digits(io: &mut impl Cursor, tables: &mut DigitTables, length: u32, value: u32, like: u32) -> u32 {
    /// Where the positions of every length begin among the 64 possible pairs.
    static FIRST: [u8; 16] = [0, 0, 1, 3, 6, 10, 15, 21, 28, 36, 37, 39, 42, 46, 51, 57];
    let flip = mask(length > 8);
    let (bits, model) = (value ^ flip, like ^ flip);
    let mut tight = number_length(like) == length;
    let (mut result, mut previous) = (0, 16);
    let first = FIRST[length as usize & 15] as u32;
    let mut i = if length > 8 { length - 8 } else { length };
    while i > 0 {
        i -= 1;
        let expected = if tight { model >> (4 * i) & 15 } else { 16 };
        let digit = code_mixed(
            io,
            &mut tables.by_like,
            (first + i) * 17 + expected,
            &mut tables.by_last,
            i * 17 + previous,
            bits >> (4 * i) & 15,
        );
        tight = tight && digit == expected;
        previous = digit;
        result = result << 4 | digit;
    }
    result ^ flip
}
const MAX_DIGITS: usize = 8;

// ------------------------------------------------------------------------------------------------------------------
// 32-bit displacements that are not relative to the instruction pointer
// ------------------------------------------------------------------------------------------------------------------

/// Structure members and stack slots, which programs like to visit in order.
#[derive(Clone, Copy)]
#[repr(C)]
pub struct DisplacementTables {
    /// First symbol by trust, operand size and base register.
    by_kind: NibbleSet<16, TRUSTS>,
    /// ... by trust and the last first symbol.
    by_last: NibbleSet<16, TRUSTS>,
    more: NibbleSet<8>,
    digits: DigitTables,
}

pub struct DisplacementField {
    guess_a: Guesses<u32, 1024>, // same instruction, same last value for the base
    guess_b: Guesses<u32, 1024>, // same instruction
    last: [u32; 16],
    symbol: u32,
}
impl DisplacementField {
    pub fn reset(&mut self) {
        self.guess_a.reset();
        self.guess_b.reset();
        self.last.fill(0);
        self.symbol = 0;
    }
    pub unsafe fn run<P: Port>(&mut self, port: &mut P, tables: &mut DisplacementTables, chunk: &Chunk, refs: &[Ref]) {
        let mut cursor = port.open(refs.len() * (3 + MAX_DIGITS));
        let io = &mut cursor;
        for r in refs {
            let head = Head::new(chunk, r);
            let sib = head.modrm & 0xc7 == 0x84;
            let slot = (head.last() & 7 | (sib as u32) << 3) as usize;
            let last = self.last[slot];
            let a = Guesses::<u32, 1024>::slot(head.bytes.wrapping_add(((last as u64) << 8 | 1).wrapping_mul(MIX)));
            let b = Guesses::<u32, 1024>::slot(head.bytes);
            let (guess_a, guess_b) = (self.guess_a.value(a), self.guess_b.value(b));
            let trust = trust_context(self.guess_a.level(a), self.guess_b.level(b), guess_a == guess_b);

            let (mut value, mut symbol) = (0, 0);
            if !P::Cursor::DECODE {
                value = load(chunk.at(r));
                symbol = if value == guess_a {
                    GUESS_A
                } else if value == guess_b {
                    GUESS_B
                } else {
                    Self::describe(value, last)
                };
            }
            // rsp, other SIB, rbp, other
            let base = if sib { (head.last() & 7 != 4) as u32 } else { 2 + (head.modrm & 7 != 5) as u32 };
            let size = if head.rex_w {
                3
            } else if head.two {
                2
            } else {
                (head.op & 1 != 0 || head.op == 0x8d) as u32
            };
            symbol = code_mixed(
                io,
                &mut tables.by_kind,
                (size * 4 + base) * T + trust,
                &mut tables.by_last,
                self.symbol * T + trust,
                symbol,
            );
            self.symbol = symbol;
            if symbol <= GUESS_B {
                value = chosen(symbol, guess_a, guess_b);
            } else if symbol < Self::NEARBY {
                value = last.wrapping_add(Self::STEP[symbol as usize] as u32);
            } else if symbol == Self::NEARBY {
                let step = value.wrapping_sub(last) as i32;
                let count = code_single(io, &mut tables.more, 0, (step.unsigned_abs() / 8).wrapping_sub(1)) + 1;
                let down = code_single(io, &mut tables.more, 1, (step < 0) as u32) != 0;
                value = if down { last.wrapping_sub(8 * count) } else { last.wrapping_add(8 * count) };
            } else {
                let mut length = Self::LENGTH[symbol as usize & 15] as u32;
                if Self::LENGTHS[symbol as usize & 15] > 1 {
                    let more = number_length(value).wrapping_sub(length);
                    length += code_single(io, &mut tables.more, symbol - Self::NEARBY + 1, more);
                }
                length = length.min(15);
                value = code_digits(io, &mut tables.digits, length, value, guess_b);
            }
            if P::Cursor::DECODE {
                store(chunk.at(r), value);
            }
            self.guess_a.learn(a, value);
            self.guess_b.learn(b, value);
            self.last[slot] = value;
        }
        port.close(cursor);
    }

    // The first symbol: a guess, a step from the last displacement with this base, or a class of lengths.
    const NEARBY: u32 = 9;
    const STEP: [i32; 9] = [0, 0, 0, 8, -8, 16, -16, 4, -4];
    /// Shortest of the class.
    const LENGTH: [u8; 16] = [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 3, 4, 5, 9, 0];
    /// How many.
    const LENGTHS: [u8; 16] = [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 4, 7, 2];

    fn describe(value: u32, last: u32) -> u32 {
        let step = value.wrapping_sub(last) as i32;
        for s in 2..Self::NEARBY {
            if step == Self::STEP[s as usize] {
                return s;
            }
        }
        if (-128..=128).contains(&step) && step % 8 == 0 {
            return Self::NEARBY;
        }
        static SYMBOL: [u8; 16] = [15, 15, 10, 11, 12, 13, 13, 13, 13, 14, 14, 14, 14, 14, 14, 14];
        SYMBOL[number_length(value) as usize & 15] as u32
    }
}

// ------------------------------------------------------------------------------------------------------------------
// 32-bit immediates
// ------------------------------------------------------------------------------------------------------------------

#[derive(Clone, Copy)]
#[repr(C)]
pub struct ImmediateTables {
    /// First symbol by trust and kind of instruction.
    by_kind: NibbleSet<26, TRUSTS>,
    /// ... by trust and the length of the last immediate.
    by_last: NibbleSet<32, TRUSTS>,
    more: NibbleSet<3>,
    digits: DigitTables,
}

pub struct ImmediateField {
    guess_a: Guesses<u32, 1024>, // same instruction, same last value for the register
    guess_b: Guesses<u32, 1024>, // same code just before
    last: [u32; 8],
    large: [u32; 16],
}
impl ImmediateField {
    pub fn reset(&mut self) {
        self.guess_a.reset();
        self.guess_b.reset();
        self.last.fill(0);
        self.large.fill(0);
    }
    pub unsafe fn run<P: Port>(&mut self, port: &mut P, tables: &mut ImmediateTables, chunk: &Chunk, refs: &[Ref]) {
        let mut cursor = port.open(refs.len() * (2 + MAX_DIGITS));
        let io = &mut cursor;
        for r in refs {
            let head = Head::new(chunk, r);
            let slot = (head.last() & 7) as usize;
            let last = self.last[slot];
            let a = Guesses::<u32, 1024>::slot(head.bytes.wrapping_add(((last as u64) << 8 | 2).wrapping_mul(MIX)));
            let b = Guesses::<u32, 1024>::slot(head.tail as u64);
            let (guess_a, guess_b) = (self.guess_a.value(a), self.guess_b.value(b));
            let trust = trust_context(self.guess_a.level(a), self.guess_b.level(b), guess_a == guess_b);

            let (mut value, mut symbol, mut rank) = (0, 0, 0);
            if !P::Cursor::DECODE {
                value = load(chunk.at(r));
                if value == guess_a {
                    symbol = GUESS_A;
                } else if value == guess_b {
                    symbol = GUESS_B;
                } else {
                    rank = if Self::is_large(value) { self.find(value) } else { 16 };
                    symbol = if rank < 16 {
                        Self::LARGE
                    } else if value == last {
                        Self::LAST
                    } else {
                        Self::SYMBOL[number_length(value) as usize & 15] as u32
                    };
                }
            }
            let c2 = (number_length(last) * 2 + (guess_a == last) as u32) * T + trust;
            let kind = Self::kind(&head);
            symbol = code_mixed(io, &mut tables.by_kind, kind * T + trust, &mut tables.by_last, c2, symbol);
            if symbol <= GUESS_B {
                value = chosen(symbol, guess_a, guess_b);
            } else if symbol == Self::LAST {
                value = last;
            } else if symbol == Self::LARGE {
                rank = code_single(io, &mut tables.more, 0, rank);
                value = self.large[rank as usize & 15];
            } else {
                let mut length = Self::LENGTH[symbol as usize & 15] as u32;
                let more = number_length(value).wrapping_sub(length);
                if symbol == Self::LONG {
                    length += code_single(io, &mut tables.more, 1, more) & 1;
                }
                if symbol == Self::FAR_BELOW {
                    length = (length + code_single(io, &mut tables.more, 2, more)).min(15);
                }
                value = code_digits(io, &mut tables.digits, length, value, last);
            }
            if P::Cursor::DECODE {
                store(chunk.at(r), value);
            }
            self.guess_a.learn(a, value);
            self.guess_b.learn(b, value);
            self.last[slot] = value;
            if Self::is_large(value) {
                let rank = if symbol == Self::LARGE { rank } else { self.find(value) };
                self.remember(rank, value);
            }
        }
        port.close(cursor);
    }

    // The first symbol: a guess, one of the recent large numbers (error codes, flags, ...), the last value for the
    // register, or a length.
    const LONG: u32 = 8;
    const FAR_BELOW: u32 = 13;
    const LARGE: u32 = 14;
    const LAST: u32 = 15;
    const SYMBOL: [u8; 16] = [7, 2, 3, 4, 5, 6, 8, 8, 9, 10, 11, 12, 13, 13, 13, 13];
    const LENGTH: [u8; 16] = [0, 0, 1, 2, 3, 4, 5, 0, 6, 8, 9, 10, 11, 12, 0, 0];

    #[inline(always)]
    fn is_large(v: u32) -> bool {
        v.wrapping_add(0x8000) >= 0x10000
    }
    fn find(&self, value: u32) -> u32 {
        self.large.iter().position(|&x| x == value).unwrap_or(16) as u32
    }
    fn remember(&mut self, rank: u32, value: u32) {
        self.large.copy_within(0..rank.min(15) as usize, 1);
        self.large[0] = value;
    }
    #[inline(always)]
    fn kind(head: &Head) -> u32 {
        const BY_REG: u8 = 32;
        static KIND: [u8; 256] = {
            let mut t = [25; 256];
            let mut r = 0;
            while r < 8 {
                t[0xb8 + r] = r as u8; // mov reg, imm
                r += 1;
            }
            t[0x68] = 8;
            t[0xa9] = 9;
            let mut op = 0x05;
            while op < 0x40 {
                t[op] = 13;
                op += 8;
            }
            t[0x3d] = 10;
            t[0x25] = 11;
            t[0x0d] = 12;
            t[0xc7] = 14;
            t[0xf7] = 15;
            t[0x81] = BY_REG;
            t[0x69] = 24;
            t
        };
        let k = KIND[head.op as usize];
        if k == BY_REG { 16 + (head.modrm >> 3 & 7) as u32 } else { k as u32 }
    }
}

// ------------------------------------------------------------------------------------------------------------------
// Jumps
// ------------------------------------------------------------------------------------------------------------------

/// The target of the latest jump that is still ahead.
const WAITING0: u32 = 0;
/// The one before.
const WAITING1: u32 = 1;
/// Value: 2 less than which one.
const WAITING2: u32 = 2;
/// The next token that needs a jump to be reached.
const AFTER0: u32 = 3;
const AFTER1: u32 = 4;
const AFTER2: u32 = 5;
/// Value: tokens ahead.
const AHEAD: u32 = 6;
const AHEAD_FAR: u32 = 7;
/// Value: which recent backward target.
const BACK_AGAIN: u32 = 8;
/// Value: tokens behind the jump that led here.
const RETURN: u32 = 9;
/// Value: tokens back.
const BACK: u32 = 10;
const BACK_FAR: u32 = 11;
/// Outside the chunk.
const FAR: u32 = 12;
/// Value: the distance as a byte.
const SHORT: u32 = 13;
const JUMP_KINDS: usize = 14;

#[derive(Clone, Copy)]
#[repr(C)]
pub struct JumpTables {
    /// Type of jump, distance to the target used last.
    kind_by_waiting: NibbleSet<4, 16>,
    /// Type of jump, the kinds of the two before.
    kind_by_past: NibbleSet<{ 4 * JUMP_KINDS }, 6>,
    /// Condition, instruction behind the jump.
    ahead_by_condition: NibbleSet<256>,
    /// Instructions in front of and behind the jump.
    ahead_by_code: NibbleSet<256>,
    waiting: NibbleSet<16>,
    after: NibbleSet<8>,
    again: NibbleSet<{ 2 * JUMP_KINDS }, 6>,
    back_to: NibbleSet<16, 16>,
    back: NibbleSet<16>,
    far_ahead: NibbleSet<2, 16>,
    far_back: NibbleSet<2>,
    top: NibbleSet<2, 16>,
    byte: NibbleSet<2>,
}

#[derive(Clone, Copy)]
struct Step {
    kind: u32,
    value: u32,
}
const WAITING_MAX: usize = 16;
const BACK_MAX: usize = 16;

/// The jumps of a chunk, short and near together, in the order of the code. Targets are counted in tokens, not bytes,
/// and relative to what is known about the control flow: targets of earlier jumps that are still ahead, code that can
/// only be reached by a jump, the place that the current piece of code was entered from.
pub struct JumpField {
    // Forward targets not reached yet, latest use first.
    waiting: [u16; WAITING_MAX],
    source: [u16; WAITING_MAX],
    /// Recent backward targets, latest use first.
    back: [u16; BACK_MAX],
    waiting_count: u32,
    back_count: u32,
    origin: u32,
    origin_at: u32,
}
impl JumpField {
    pub fn reset(&mut self) {
        self.waiting.fill(0);
        self.source.fill(0);
        self.back.fill(0);
    }

    /// `far(ref)` handles a jump that leaves the chunk: its field is an address, coded like that of a call.
    pub unsafe fn run<P: Port>(
        &mut self, port: &mut P, tables: &mut JumpTables, chunk: &Chunk, refs: &[Ref], mut far: impl FnMut(&Ref),
    ) {
        let mut cursor = port.open(refs.len() * 4);
        let io = &mut cursor;
        (self.waiting_count, self.back_count) = (0, 0);
        (self.origin, self.origin_at) = (0, 0);
        let count = chunk.count();
        let after_count = chunk.after.len();
        let mut after = 0; // first entry of chunk.after behind the current jump
        let (mut past, mut past2) = (0u32, 0u32);
        for r in refs {
            let from = r.token as u32;
            let op = *chunk.at(r).sub(1);
            let next = chunk.start[from as usize + 1] as u32;
            let near = next.wrapping_sub(r.text as u32) == 4;
            // Short or near condition, near or short jmp.
            let kind_of_jump = match op {
                0xe9 => 2,
                0xeb => 3,
                _ => near as u32,
            };
            while after < after_count && chunk.after[after] as u32 <= from {
                after += 1;
            }
            self.arrive(from);

            // A near jump that could have been a short one is unusual, so near ones start counting at the first token
            // out of reach of a short one.
            let (mut base, mut base_after) = (from + 1, after);
            if near {
                while base < count && chunk.start[base as usize] as u32 <= next + 127 {
                    base += 1;
                }
                while base_after < after_count && (chunk.after[base_after] as u32) < base {
                    base_after += 1;
                }
            }

            let (mut step, mut to) = (Step { kind: 0, value: 0 }, 0);
            if !P::Cursor::DECODE {
                let distance = if near { load(chunk.at(r)) } else { *chunk.at(r) as i8 as i32 };
                (step, to) = self.plan(chunk, from, next, distance, near, base, base_after);
            }
            let expected =
                if self.waiting_count != 0 { (1 + bit_width(self.waiting[0] as u32 - from)).min(15) } else { 0 };
            let kinds = past * 6 + past2;
            step.kind = code_mixed(
                io,
                &mut tables.kind_by_waiting,
                kind_of_jump * 16 + expected,
                &mut tables.kind_by_past,
                kind_of_jump * JUMP_KINDS as u32 * 6 + kinds,
                step.kind,
            );
            if step.kind >= JUMP_KINDS as u32 {
                crate::base::cold();
                step.kind = FAR; // only in damaged data
            }
            let in_front = || Self::flavor(chunk, from - (from != 0) as u32);
            match step.kind {
                WAITING2 => {
                    let c = self.waiting_count - (self.waiting_count == 16) as u32;
                    step.value = code_single(io, &mut tables.waiting, c, step.value);
                }
                AFTER2 => {
                    let c = self.waiting_count.min(3) * 2 + near as u32;
                    step.value = code_single(io, &mut tables.after, c, step.value);
                }
                AHEAD => {
                    let (before, behind) = (in_front(), Self::flavor(chunk, from + 1));
                    let condition = if kind_of_jump < 2 { op as u32 & 15 } else { 0 };
                    step.value = code_mixed(
                        io,
                        &mut tables.ahead_by_condition,
                        condition * 16 + behind,
                        &mut tables.ahead_by_code,
                        before * 16 + behind,
                        step.value,
                    );
                }
                BACK_AGAIN => {
                    let c = near as u32 * JUMP_KINDS as u32 * 6 + kinds;
                    step.value = code_single(io, &mut tables.again, c, step.value);
                }
                RETURN => {
                    let entered = bit_width(from - self.origin_at).min(15);
                    step.value = code_single(io, &mut tables.back_to, entered * 16 + in_front(), step.value);
                }
                BACK => step.value = code_single(io, &mut tables.back, in_front(), step.value),
                AHEAD_FAR => {
                    let c = near as u32 * 16 + expected;
                    step.value = Self::number(io, &mut tables.far_ahead, c, &mut tables.top, 0, step.value);
                }
                BACK_FAR => {
                    step.value = Self::number(io, &mut tables.far_back, near as u32, &mut tables.top, 16, step.value);
                }
                SHORT => {
                    let high = code_single(io, &mut tables.byte, 0, step.value >> 4 & 15);
                    step.value = high << 4 | code_single(io, &mut tables.byte, 1, step.value & 15);
                }
                _ => {}
            }
            static FAMILY: [u8; JUMP_KINDS] = [0, 0, 0, 1, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5];
            past2 = FAMILY[past as usize] as u32;
            past = step.kind;

            if step.kind == FAR {
                far(r);
                continue;
            }
            if P::Cursor::DECODE {
                let mut distance = step.value as i8 as i32;
                if step.kind != SHORT {
                    to = self.resolve(chunk, from, step, base, base_after).min(count);
                    distance = chunk.start[to as usize] as i32 - next as i32;
                }
                if near {
                    store(chunk.at(r), distance);
                } else {
                    *chunk.at(r) = distance as u8;
                }
            }
            if step.kind == SHORT {
                continue;
            }
            if to > from {
                self.wait_for(to, from);
            } else if step.kind == BACK_AGAIN {
                self.again(step.value as usize);
            } else {
                self.remember(to);
            }
        }
        port.close(cursor);
    }

    /// What kind of instruction token i is, in sixteen classes.
    #[inline(always)]
    unsafe fn flavor(chunk: &Chunk, i: u32) -> u32 {
        static FLAVOR: [u8; 256] = {
            let mut t = [0; 256];
            let mut op = 0;
            while op < 256 {
                t[op] = match op {
                    0x8a | 0x8b => 0,
                    0x88 | 0x89 => 1,
                    0x8d => 2,
                    0xe8 => 3,
                    0xe9 | 0xeb => 4,
                    0x70..=0x7f => 5,
                    0x0f => 6,
                    0x80..=0x83 => 7,
                    0x84 | 0x85 | 0xf6 | 0xf7 | 0xa8 | 0xa9 => 8,
                    0x38..=0x3f => 9,
                    0x00..=0x37 => 10,
                    0xc6 | 0xc7 => 11,
                    0xb0..=0xbf => 12,
                    0xfe | 0xff => 13,
                    0x50..=0x5f => 14,
                    _ => 15,
                };
                op += 1;
            }
            t
        };
        if i >= chunk.count() {
            return 15;
        }
        let (at, end) = (chunk.start[i as usize] as usize, chunk.start[i as usize + 1] as usize);
        let token = chunk.text.add(at);
        // In 32-bit code 40 to 4F are inc and dec, which are flavours of their own in effect.
        let op = if *token & 0xf0 == 0x40 && end.wrapping_sub(at) as i32 > 1 { *token.add(1) } else { *token };
        FLAVOR[op as usize] as u32
    }

    /// Drops the waiting targets that have been reached and notes where the latest of them was entered from.
    #[inline(always)]
    fn arrive(&mut self, token: u32) {
        let mut kept = 0;
        for i in 0..(self.waiting_count as usize).min(WAITING_MAX) {
            let (to, source) = (self.waiting[i], self.source[i]);
            if to as u32 <= token {
                if to as u32 >= self.origin_at {
                    (self.origin_at, self.origin) = (to as u32, source as u32);
                }
            } else {
                self.waiting[kept] = to;
                self.source[kept] = source;
                kept += 1;
            }
        }
        self.waiting_count = kept as u32;
    }
    fn wait_for(&mut self, to: u32, from: u32) {
        let n = self.waiting_count as usize;
        let mut i = 0;
        while i < n && self.waiting[i] as u32 != to {
            i += 1;
        }
        let source = if i < n { self.source[i] } else { from as u16 };
        if i == n && n < WAITING_MAX {
            self.waiting_count += 1;
        }
        i = i.min(WAITING_MAX - 1);
        while i > 0 {
            self.waiting[i] = self.waiting[i - 1];
            self.source[i] = self.source[i - 1];
            i -= 1;
        }
        self.waiting[0] = to as u16;
        self.source[0] = source;
    }
    fn remember(&mut self, to: u32) {
        if self.back_count < BACK_MAX as u32 {
            self.back_count += 1;
        }
        for i in (1..self.back_count as usize).rev() {
            self.back[i] = self.back[i - 1];
        }
        self.back[0] = to as u16;
    }
    fn again(&mut self, i: usize) {
        let i = i % BACK_MAX;
        let to = self.back[i];
        for i in (1..=i).rev() {
            self.back[i] = self.back[i - 1];
        }
        self.back[0] = to;
    }

    /// Encoder: how to describe a jump, and the token that it leads to.
    #[allow(clippy::too_many_arguments)]
    fn plan(
        &self, chunk: &Chunk, from: u32, next: u32, distance: i32, near: bool, base: u32, base_after: usize,
    ) -> (Step, u32) {
        let step = |kind, value| Step { kind, value };
        let target = next as i64 + distance as i64;
        let out = if near { step(FAR, 0) } else { step(SHORT, distance as u8 as u32) };
        if near && (-128..128).contains(&distance) {
            return (step(SHORT, distance as u8 as u32), 0);
        }
        if target < 0 || target > chunk.start[chunk.count() as usize] as i64 {
            return (out, 0);
        }
        let Ok(to) = chunk.start.binary_search(&(target as u16)) else { return (out, 0) };
        let to = to as u32;
        if to > from {
            for i in 0..self.waiting_count {
                if self.waiting[i as usize] as u32 == to {
                    return (if i < 2 { step(WAITING0 + i, 0) } else { step(WAITING2, i - 2) }, to);
                }
            }
            for n in 0..18 {
                let Some(&after) = chunk.after.get(base_after + n as usize) else { break };
                if (after as u32) < to {
                    continue;
                }
                if after as u32 > to {
                    break;
                }
                return (if n < 2 { step(AFTER0 + n, 0) } else { step(AFTER2, n - 2) }, to);
            }
            let n = to.wrapping_sub(base);
            return (if n < 16 { step(AHEAD, n) } else { step(AHEAD_FAR, n.wrapping_sub(16)) }, to);
        }
        for i in 0..self.back_count {
            if self.back[i as usize] as u32 == to {
                return (step(BACK_AGAIN, i), to);
            }
        }
        if to > self.origin && to - self.origin <= 16 {
            return (step(RETURN, to - self.origin - 1), to);
        }
        let n = from - to;
        (if n < 16 { step(BACK, n) } else { step(BACK_FAR, n - 16) }, to)
    }

    /// Decoder: the token meant by `step`. The result can be nonsense for damaged input, but everything that is indexed
    /// here is checked.
    #[inline(always)]
    fn resolve(&self, chunk: &Chunk, from: u32, step: Step, base: u32, base_after: usize) -> u32 {
        let count = chunk.count();
        let after = |n: u32| chunk.after.get(base_after + n as usize).map_or(count, |&x| x as u32);
        let waiting = |i: u32| if i < self.waiting_count { self.waiting[i as usize] as u32 } else { count };
        match step.kind {
            WAITING0 => waiting(0),
            WAITING1 => waiting(1),
            WAITING2 => waiting(step.value + 2),
            AFTER0 => after(0),
            AFTER1 => after(1),
            AFTER2 => after(step.value + 2),
            AHEAD => base + step.value,
            AHEAD_FAR => base + 16 + step.value,
            BACK_AGAIN => self.back[step.value as usize % BACK_MAX] as u32,
            RETURN => self.origin + 1 + step.value,
            BACK => from - step.value.min(from),
            BACK_FAR => from - (step.value + 16).min(from),
            _ => count,
        }
    }

    /// A number below 2^15 - 1: its width, the next three bits, the rest.
    fn number(io: &mut impl Cursor, widths: &mut impl Set, c: u32, tops: &mut impl Set, t: u32, value: u32) -> u32 {
        let plus = value.wrapping_add(1);
        let width = code_single(io, widths, c, bit_width(plus).wrapping_sub(1));
        if width == 0 {
            return 0;
        }
        let top = width.min(3);
        let rest = width - top;
        let mut v = code_single(io, tops, t + width, plus >> rest & ((1 << top) - 1));
        v |= 1 << top;
        if rest != 0 {
            v = v << rest | io.raw(plus & ((1 << rest) - 1), rest);
        }
        v - 1
    }
}

// ------------------------------------------------------------------------------------------------------------------
// Addresses: calls, far jumps, [rip + x]
// ------------------------------------------------------------------------------------------------------------------

/// What an address refers to: a function, by its number in the image, or a plain address below 2^31. Anything else is
/// coded as `RAW_TARGET` and then 32 plain bits.
pub type Target = u32;
pub const FUNCTION_TARGET: Target = 1 << 31;
pub const RAW_TARGET: Target = !0;

/// Kinds of instructions with the address of code: calls, jumps, conditional jumps.
pub const CODE_GROUPS: usize = 3;
/// Kinds of instructions with the address of data.
pub const DATA_GROUPS: usize = 8;

/// A place in the code that holds an address.
#[derive(Clone, Copy)]
#[repr(C)]
pub struct Site {
    /// Number of the function it is in.
    function: u32,
    // Where the guesses for the code before it are.
    slot_a: u16,
    slot_c: u16,
    /// Kind of instruction, below `GROUPS` of the field.
    group: u8,
}
const SITE_SLOTS: usize = 2048;
impl Site {
    /// Two contexts from the code before the address: more and less of it.
    #[inline(always)]
    pub fn new(context_a: u64, context_c: u64, instruction: u32, in_function: u32) -> Self {
        Self {
            function: in_function,
            slot_a: Guesses::<u32, SITE_SLOTS>::slot(context_a) as u16,
            slot_c: Guesses::<u32, SITE_SLOTS>::slot(context_c) as u16,
            group: instruction as u8,
        }
    }
}

const ADDRESS_TRUSTS: usize = 27 * 5;
/// Classes of choices.
const CHOICES: usize = 8;
#[derive(Clone, Copy)]
#[repr(C)]
pub struct AddressTables<const GROUPS: usize> {
    /// Choice by trust and kind of instruction.
    by_group: NibbleSet<GROUPS, ADDRESS_TRUSTS>,
    /// ... by trust and the last choice.
    by_last: NibbleSet<CHOICES, 45>,
    rank: NibbleSet<16>,
    /// Kind of instruction, how the last new address was coded.
    area_by_group: NibbleSet<GROUPS, 8>,
    area_by_last: NibbleSet<GROUPS, CHOICES>,
    width_by_area: NibbleSet<8, GROUPS>,
    width_by_group: NibbleSet<2, GROUPS>,
    wide: NibbleSet<8>,
    top: NibbleSet<2, 32>,
    low: NibbleSet<GROUPS>,
    spelled: NibbleSet<3>,
}

const RECENT: usize = 1024;
const AREAS: usize = 14;
const NO_AREA: u32 = 15;
/// In units.
const REACH: u32 = 1 << 12;
// Three guesses, classes of ranks in the list of recent addresses (0-1, 2-3, 4-7, ...), new addresses.
const RECENT0: u32 = 3;
const FUNCTION: u32 = RECENT0 + RecentValues::<RECENT>::CLASSES;
const PLAIN: u32 = FUNCTION + 1;
const RAW: u32 = FUNCTION + 2;

/// `GROUPS`: `CODE_GROUPS` or `DATA_GROUPS`.
pub struct AddressField<const GROUPS: usize> {
    guess_a: Guesses<u32, SITE_SLOTS>, // the same code before it
    guess_b: Guesses<u32, 2048>,       // the same previous address
    guess_c: Guesses<u32, SITE_SLOTS>, // less of the code before it
    recent: RecentValues<RECENT>,
    areas: [u32; AREAS], // new addresses in the units, latest first
    previous: u32,
    last_choice: u32, // its class
    last_way: u32,    // how the last new address was coded: 0 spelled out, 1 as a function, 2 + area
}
impl<const GROUPS: usize> AddressField<GROUPS> {
    /// Most symbols per address.
    pub const SYMBOLS: usize = 12;
    /// Functions and data are mostly aligned.
    const UNIT: u32 = if GROUPS == CODE_GROUPS { 2 } else { 3 };

    pub fn reset(&mut self) {
        self.guess_a.reset();
        self.guess_b.reset();
        self.guess_c.reset();
        self.recent.reset();
        self.areas.fill(0);
        self.previous = 0;
        self.last_choice = 0;
        self.last_way = 0;
    }

    #[inline(always)]
    pub fn code<C: Cursor>(
        &mut self, io: &mut C, tables: &mut AddressTables<GROUPS>, site: &Site, mut value: Target,
    ) -> Target {
        let group = site.group as u32;
        let (a, c) = (site.slot_a as u32, site.slot_c as u32);
        let b = Guesses::<u32, 2048>::slot(self.previous as u64 * 8 + group as u64 + 1);
        let guess = [self.guess_a.value(a), self.guess_b.value(b), self.guess_c.value(c)];
        /// Which guesses are equal: none, a = b, a = c, b = c, all.
        static SAME: [u8; 8] = [0, 1, 2, 4, 3, 4, 4, 4];
        let same = SAME[(guess[0] == guess[1]) as usize
            | ((guess[0] == guess[2]) as usize) << 1
            | ((guess[1] == guess[2]) as usize) << 2] as u32;
        let ab = self.guess_a.level(a) * 3 + self.guess_b.level(b);
        let c1 = ((group * 9 + ab) * 3 + self.guess_c.level(c)) * 5 + same;
        let c2 = (self.last_choice * 9 + ab) * 5 + same;

        let (mut choice, mut rank) = (0, 0);
        if !C::DECODE {
            choice = if value == guess[0] {
                0
            } else if value == guess[1] {
                1
            } else if value == guess[2] {
                2
            } else {
                rank = self.recent.find(value);
                if rank < RECENT as u32 {
                    RECENT0 + RecentValues::<RECENT>::class_of(rank)
                } else if value == RAW_TARGET {
                    RAW
                } else if value & FUNCTION_TARGET != 0 {
                    FUNCTION
                } else {
                    PLAIN
                }
            };
        }
        choice = code_mixed(io, &mut tables.by_group, c1, &mut tables.by_last, c2, choice);
        if choice < RECENT0 {
            value = guess[choice as usize];
        } else {
            // Only values that the guesses missed go through the list of recent ones.
            if choice < FUNCTION {
                rank = RecentValues::<RECENT>::code_rank(io, &mut tables.rank, choice - RECENT0, rank);
                value = self.recent.get(rank);
            } else {
                rank = RECENT as u32 - 1;
                value = match choice {
                    FUNCTION => self.function(io, tables, value, site),
                    PLAIN => self.plain(io, tables, value, site),
                    _ => RAW_TARGET,
                };
            }
            self.recent.to_front(rank, value);
        }
        self.guess_a.learn(a, value);
        self.guess_b.learn(b, value);
        self.guess_c.learn(c, value);
        self.previous = value;
        static CLASS: [u8; 16] = [0, 1, 2, 3, 3, 3, 4, 4, 4, 5, 5, 5, 5, 6, 7, 7];
        self.last_choice = CLASS[choice as usize & 15] as u32;
        value
    }

    fn function<C: Cursor>(
        &mut self, io: &mut C, tables: &mut AddressTables<GROUPS>, value: Target, site: &Site,
    ) -> Target {
        let distance = (value & !FUNCTION_TARGET).wrapping_sub(site.function) as i32;
        let d = Self::offset(io, tables, distance, 0, site.group as u32);
        self.last_way = 1;
        FUNCTION_TARGET | (site.function.wrapping_add(d as u32) & (FUNCTION_TARGET / 2 - 1))
    }

    /// An address near one of the areas used lately, or spelled out.
    fn plain<C: Cursor>(
        &mut self, io: &mut C, tables: &mut AddressTables<GROUPS>, value: Target, site: &Site,
    ) -> Target {
        let group = site.group as u32;
        let high = value >> Self::UNIT;
        let mut area = 0;
        if !C::DECODE {
            area = self
                .areas
                .iter()
                .position(|&x| high.wrapping_sub(x).wrapping_add(REACH) < 2 * REACH)
                .map_or(NO_AREA, |x| x as u32);
        }
        area = code_mixed(
            io,
            &mut tables.area_by_group,
            group * 8 + self.last_way,
            &mut tables.area_by_last,
            group * CHOICES as u32 + self.last_choice,
            area,
        );
        let unit = (1 << Self::UNIT) - 1;
        let low = code_single(io, &mut tables.low, group, value & unit) & unit;
        let to;
        if area == NO_AREA {
            to = Self::spelled(io, tables, high);
            area = AREAS as u32 - 1;
            self.last_way = 0;
        } else {
            area = area.min(AREAS as u32 - 1);
            self.last_way = 2 + area.min(3);
            let from = self.areas[area as usize];
            let d = Self::offset(io, tables, high.wrapping_sub(from) as i32, 1 + area.min(3), group);
            to = from.wrapping_add(d as u32);
        }
        self.areas.copy_within(0..area as usize, 1);
        self.areas[0] = to;
        (to << Self::UNIT | low) & !FUNCTION_TARGET
    }

    /// Signed distance: sign and width in one symbol, then the bits below the leading one. `from`: 0 for function
    /// numbers, otherwise 1 + the area.
    fn offset(io: &mut impl Cursor, tables: &mut AddressTables<GROUPS>, value: i32, from: u32, group: u32) -> i32 {
        let size = value.unsigned_abs();
        let (mut width, mut negative) = (bit_width(size), (value < 0) as u32);
        let mut s = match width {
            0 => 0,
            1..8 => 2 * width - 1 + negative,
            _ => 15,
        };
        let plain = (from != 0) as u32;
        s = code_mixed(
            io,
            &mut tables.width_by_area,
            from * GROUPS as u32 + group,
            &mut tables.width_by_group,
            plain * GROUPS as u32 + group,
            s,
        );
        if s == 0 {
            return 0;
        }
        if s < 15 {
            width = s.div_ceil(2);
            negative = (s + 1) & 1;
        } else {
            width = 8 + code_single(io, &mut tables.wide, from, width.wrapping_sub(8));
            negative = io.raw(negative, 1);
        }
        let mut v = 1;
        if width > 1 {
            let top = (width - 1).min(3);
            let rest = width - 1 - top;
            v = 1 << top | code_single(io, &mut tables.top, plain * 32 + width, size >> rest & ((1 << top) - 1));
            if rest > 12 {
                v = v << (rest - 12) | io.raw(size >> 12 & ((1 << (rest - 12)) - 1), rest - 12);
            }
            let last = rest.min(12);
            if last != 0 {
                v = v << last | io.raw(size & ((1 << last) - 1), last);
            }
        }
        if negative != 0 { (v as i32).wrapping_neg() } else { v as i32 }
    }

    /// 29 bits from the top; the leading ones are often the same.
    fn spelled(io: &mut impl Cursor, tables: &mut AddressTables<GROUPS>, value: u32) -> u32 {
        let mut v = code_single(io, &mut tables.spelled, 0, value >> 25 & 15);
        v = v << 4 | code_single(io, &mut tables.spelled, 1, value >> 21 & 15);
        v = v << 4 | code_single(io, &mut tables.spelled, 2, value >> 17 & 15);
        v = v << 8 | io.raw(value >> 9 & 0xff, 8);
        v << 9 | io.raw(value & 0x1ff, 9)
    }
}

// ------------------------------------------------------------------------------------------------------------------
// Padding
// ------------------------------------------------------------------------------------------------------------------

#[derive(Clone, Copy)]
#[repr(C)]
pub struct PadTables {
    rule: NibbleSet<64>,
    size: NibbleSet<4>,
}

/// Length of a run of int3 bytes. Compilers fill up to an aligned address, often leaving room for a hot patch.
pub struct PadField {
    previous: u32,
}
impl PadField {
    pub const MAX_RUN: u32 = 0x7fff;
    pub const SYMBOLS: usize = 5;
    const SPELLED: u32 = 15;

    pub fn reset(&mut self) {
        self.previous = 0;
    }
    /// `after`: first byte of the token before the run. 1 <= run <= `MAX_RUN`.
    pub fn code<C: Cursor>(&mut self, io: &mut C, tables: &mut PadTables, address: u32, after: u8, run: u32) -> u32 {
        let c = match after {
            0xc3 => 0,
            0xe9 | 0xeb => 1,
            0xe8 => 2,
            _ => 3,
        };
        let mut rule = 0;
        if !C::DECODE {
            while rule < Self::SPELLED && Self::length(rule, address) != run {
                rule += 1;
            }
        }
        rule = code_single(io, &mut tables.rule, c * 16 + self.previous, rule);
        self.previous = rule;
        if rule < Self::SPELLED {
            return Self::length(rule, address);
        }
        (0..4).fold(0, |v, i| v << 4 | code_single(io, &mut tables.size, i, run >> (12 - 4 * i) & 15))
    }
    fn length(rule: u32, address: u32) -> u32 {
        const SPARE: [u8; 5] = [6, 6, 7, 7, 1];
        const ALIGN: [u8; 5] = [15, 3, 15, 3, 15];
        if rule < 5 {
            let (spare, align) = (SPARE[rule as usize] as u32, ALIGN[rule as usize] as u32);
            return (address.wrapping_add(spare + align) & !align).wrapping_sub(address);
        }
        rule - 4
    }
}
