//! Finds instructions fast.
//!
//! Reading code one instruction at a time puts a load, several table look-ups and a few unpredictable branches between
//! one instruction and the next. `TokenMap` works out instead, for 32 byte positions at once, what the token would be
//! if one started there. Walking the code then takes a single load per step.
use core::arch::x86_64::*;
use core::mem::MaybeUninit;

use super::scan::*;

/// Everything but the size of the head of an ordinary token, in one byte: displacement, immediate << 2, end << 5.
pub mod shape {
    use super::*;

    pub const I8: u32 = 1;
    pub const I32: u32 = 2;
    pub const R8: u32 = 3;
    pub const JCC: u32 = 4;
    pub const JMP: u32 = 5;
    pub const CALL_TO: u32 = 6;

    pub const GOES_ON: u32 = 0;
    pub const STOPS: u32 = 1;
    pub const PADS: u32 = 2;
    pub const IDLES: u32 = 3;

    /// The same in the terms of `Token`, without the head.
    pub static TOKENS: [Token; 128] = {
        let disp_kind = [NO_FIELD, DISP8, DISP32, RIP];
        let disp_size = [0, 1, 4, 4];
        let imm_kind = [NO_FIELD, IMM8, IMM32, REL8, JCC32, JMP32, CALL, NO_FIELD];
        let imm_size = [0, 1, 4, 1, 4, 4, 4, 0];
        let flags = [0, Token::STOPS, Token::STOPS | Token::INT3, Token::NOP];
        let mut t = [Token::make(0, 0, 0, 0, 0, 0); 128];
        let mut i = 0;
        while i < 128 {
            let (d, m) = (i & 3, i >> 2 & 7);
            t[i] = Token::make(0, disp_size[d], disp_kind[d], imm_size[m], imm_kind[m], flags[i >> 5]);
            i += 1;
        }
        t
    };

    const _: () = assert!(DISP8 == 1 && DISP32 == 2 && RIP == 3 && IMM8 - RIP == I8 && CALL - RIP == CALL_TO);
    /// The shape of a token that `scan()` had to look at.
    pub fn of(t: Token) -> u32 {
        let m = t.imm_kind();
        let end = if t.is(Token::INT3) {
            PADS
        } else if t.is(Token::STOPS) {
            STOPS
        } else if t.is(Token::NOP) {
            IDLES
        } else {
            GOES_ON
        };
        t.disp_kind() | if m != NO_FIELD { m - RIP } else { 0 } << 2 | end << 5
    }
}

/// A set of byte values as two 16-entry tables: b is in the set when `low[b & 15] & high[b >> 4]` is not zero.
/// Works for up to eight different rows of sixteen values, which is enough for everything needed here.
#[repr(C, align(32))]
struct ByteSet {
    low: [u8; 32], // both halves equal, as vpshufb wants them
    high: [u8; 32],
}
const fn byte_set(member: &[bool; 256]) -> ByteSet {
    let mut s = ByteSet { low: [0; 32], high: [0; 32] };
    let mut rows = [0u16; 8];
    let mut used = 0;
    let mut h = 0;
    while h < 16 {
        let mut row = 0;
        let mut l = 0;
        while l < 16 {
            row |= (member[h * 16 + l] as u16) << l;
            l += 1;
        }
        if row != 0 {
            let mut i = 0;
            while i < used && rows[i] != row {
                i += 1;
            }
            if i == used {
                assert!(used < 8, "too many different rows");
                rows[used] = row;
                used += 1;
            }
            s.high[h] = 1 << i;
            s.high[h + 16] = 1 << i;
            let mut l = 0;
            while l < 16 {
                if row >> l & 1 != 0 {
                    s.low[l] |= 1 << i;
                    s.low[l + 16] = s.low[l];
                }
                l += 1;
            }
        }
        h += 1;
    }
    s
}

struct Sets {
    // One-byte opcodes.
    modrm1: ByteSet,
    byte1: ByteSet,
    full1: ByteSet,
    short1: ByteSet,
    stop1: ByteSet,
    odd1: ByteSet,
    // Second byte of 0F opcodes.
    modrm2: ByteSet,
    byte2: ByteSet,
    odd2: ByteSet,
}
const fn sets(wide: bool) -> Sets {
    let (one, two) = (&MAPS.one[wide as usize], &MAPS.two);
    let none = [false; 256];
    let (mut modrm1, mut byte1, mut full1, mut short1, mut stop1, mut odd1) = (none, none, none, none, none, none);
    let (mut modrm2, mut byte2, mut odd2) = (none, none, none);
    let rare = VECTOR | GONE | FAR | WORD | ADDRESS | ESCAPE;
    let mut b = 0;
    while b < 256 {
        let (o, t) = (one[b], two[b]);
        modrm1[b] = o & MODRM != 0;
        byte1[b] = o & BYTE != 0 && o & GROUP == 0;
        full1[b] = o & (FULL | MOV_IMM) != 0 && o & GROUP == 0;
        short1[b] = o & SHORT != 0;
        stop1[b] = o & STOP != 0 && o & (WORD | FAR) == 0 && b != 0xcc;
        // Left to scan(). 0F never gets here; being in the set keeps the number of different rows small.
        odd1[b] = o & rare != 0 || (o & MOFFS != 0 && wide) || b == 0x8f;
        modrm2[b] = t & MODRM != 0;
        byte2[b] = t & BYTE != 0;
        odd2[b] = t & (ESCAPE | GONE) != 0 || (b >= 0x20 && b <= 0x23);
        b += 1;
    }
    Sets {
        modrm1: byte_set(&modrm1),
        byte1: byte_set(&byte1),
        full1: byte_set(&full1),
        short1: byte_set(&short1),
        stop1: byte_set(&stop1),
        odd1: byte_set(&odd1),
        modrm2: byte_set(&modrm2),
        byte2: byte_set(&byte2),
        odd2: byte_set(&odd2),
    }
}
static SETS: [Sets; 2] = [sets(false), sets(true)];

/// Bytes with their two halves ready for set look-ups.
#[derive(Clone, Copy)]
struct SplitBytes {
    low: __m256i,
    high: __m256i,
}
impl SplitBytes {
    #[inline(always)]
    unsafe fn new(v: __m256i) -> Self {
        let m = _mm256_set1_epi8(15);
        Self { low: _mm256_and_si256(v, m), high: _mm256_and_si256(_mm256_srli_epi16::<4>(v), m) }
    }
    /// All ones where the byte is not in the set.
    #[inline(always)]
    unsafe fn outside(self, s: &ByteSet) -> __m256i {
        let l = _mm256_shuffle_epi8(_mm256_load_si256(s.low.as_ptr().cast()), self.low);
        let h = _mm256_shuffle_epi8(_mm256_load_si256(s.high.as_ptr().cast()), self.high);
        _mm256_cmpeq_epi8(_mm256_and_si256(l, h), _mm256_setzero_si256())
    }
}

/// Positions at a time: small enough for the first level cache.
pub const MAP_SIZE: usize = 4096;

#[repr(C, align(32))]
pub struct TokenMap {
    head: [MaybeUninit<u8>; MAP_SIZE + 32],
    shape: [MaybeUninit<u8>; MAP_SIZE + 32],
}
impl TokenMap {
    pub const fn new() -> Self {
        Self { head: [MaybeUninit::uninit(); MAP_SIZE + 32], shape: [MaybeUninit::uninit(); MAP_SIZE + 32] }
    }
    /// Describes the first `size` <= `MAP_SIZE` positions of p. `inner`: p[-1] belongs to the same code. Reads up to 40
    /// bytes past p + size.
    #[inline(never)]
    pub unsafe fn build<const WIDE: bool>(&mut self, p: *const u8, size: usize, inner: bool) {
        debug_assert!(size <= MAP_SIZE);
        let sets = &SETS[WIDE as usize];
        let at = |i: usize| _mm256_loadu_si256(p.add(i).cast());
        let all = |v: u32| _mm256_set1_epi8(v as i8);
        let zero = _mm256_setzero_si256();
        let is = |v, value| _mm256_cmpeq_epi8(v, all(value));
        let masked = |v, mask, value| is(_mm256_and_si256(v, all(mask)), value);
        let both = |a, b| _mm256_and_si256(a, b);
        let either = |a, b| _mm256_or_si256(a, b);
        let without = |a, b| _mm256_andnot_si256(b, a);
        let pick = |mask, yes, no| _mm256_blendv_epi8(no, yes, mask);
        let imm_is = |v: u32| all(v << 2);
        let end_is = |v: u32| all(v << 5);

        let mut i = 0;
        while i < size {
            // The opcode and the bytes behind it, with a REX prefix skipped.
            let (mut op, mut b1, mut b2, mut b3) = (at(i), at(i + 1), at(i + 2), at(i + 3));
            // An operand size prefix could change the size of an immediate.
            let before = if i != 0 || inner {
                _mm256_loadu_si256(p.add(i).sub(1).cast())
            } else {
                _mm256_alignr_epi8::<15>(op, _mm256_permute2x128_si256::<0x08>(op, op))
            };
            let mut odd = is(before, 0x66);
            let (mut rex, mut rex_w, mut rex_twice) = (zero, zero, zero);
            if WIDE {
                rex = masked(op, 0xf0, 0x40);
                rex_w = both(rex, masked(op, 0x08, 0x08));
                op = pick(rex, b1, op);
                b1 = pick(rex, b2, b1);
                b2 = pick(rex, b3, b2);
                b3 = pick(rex, at(i + 4), b3);
                rex_twice = masked(op, 0xf0, 0x40);
            }
            let two = is(op, 0x0f);
            let (first, second) = (SplitBytes::new(op), SplitBytes::new(b1));
            let no_full = first.outside(&sets.full1);
            let (is_f6, is_fe, is_ff) = (masked(op, 0xfe, 0xf6), is(op, 0xfe), is(op, 0xff));
            let mut sized = either(is_f6, _mm256_xor_si256(no_full, all(0xff)));
            if !WIDE {
                sized = either(sized, either(masked(op, 0xfe, 0xe8), both(two, masked(b1, 0xf0, 0x80))));
            }
            odd = both(odd, sized);
            odd = either(
                either(odd, rex_twice),
                pick(two, is(second.outside(&sets.odd2), 0), is(first.outside(&sets.odd1), 0)),
            );

            // Displacement.
            let (modrm, sib) = (pick(two, b2, b1), pick(two, b3, b2));
            let has = is(pick(two, second.outside(&sets.modrm2), first.outside(&sets.modrm1)), 0);
            let mem = without(has, _mm256_cmpeq_epi8(_mm256_max_epu8(modrm, all(0xc0)), modrm));
            let has_sib = both(mem, masked(modrm, 7, 4));
            let direct = both(mem, masked(modrm, 0xc7, 0x05));
            let bare = both(both(has, masked(modrm, 0xc7, 0x04)), masked(sib, 7, 5));
            let mut disp = both(both(_mm256_srli_epi16::<6>(modrm), all(3)), mem);
            disp = either(disp, both(direct, all(if WIDE { 3 } else { 2 })));
            disp = pick(bare, all(2), disp);
            if !WIDE {
                disp = either(disp, both(masked(op, 0xfc, 0xa0), all(2))); // mov eax, [address]
            }

            // Immediate.
            let reg = both(_mm256_srli_epi16::<3>(modrm), all(7));
            let test = both(is_f6, masked(reg, 6, 0));
            let mut imm = without(imm_is(shape::I8), first.outside(&sets.byte1));
            imm = either(imm, without(imm_is(shape::I32), no_full));
            imm = either(imm, without(imm_is(shape::R8), first.outside(&sets.short1)));
            imm = either(imm, both(is(op, 0xe8), imm_is(shape::CALL_TO)));
            imm = either(imm, both(is(op, 0xe9), imm_is(shape::JMP)));
            imm = either(imm, both(test, pick(is(op, 0xf7), imm_is(shape::I32), imm_is(shape::I8))));
            let mut long_imm = zero;
            if WIDE {
                // mov reg, imm64
                long_imm = both(rex_w, masked(op, 0xf8, 0xb8));
                imm = without(imm, long_imm);
            }
            let imm2 = either(
                without(imm_is(shape::I8), second.outside(&sets.byte2)),
                both(masked(b1, 0xf0, 0x80), imm_is(shape::JCC)),
            );

            // What becomes of the control flow. FF /3, /5 and /7, FE /2 to /7: rare or impossible.
            let mut end = without(end_is(shape::STOPS), first.outside(&sets.stop1));
            end = either(end, both(is(op, 0xcc), pick(rex, end_is(shape::STOPS), end_is(shape::PADS))));
            end = either(end, both(is(op, 0x90), end_is(shape::IDLES)));
            end = either(end, both(both(is_ff, is(reg, 4)), end_is(shape::STOPS)));
            let long_nop = both(two, is(b1, 0x1f));
            let end2 = either(both(is(b1, 0x0b), end_is(shape::STOPS)), both(long_nop, end_is(shape::IDLES)));
            odd = either(
                odd,
                either(both(is_ff, without(masked(reg, 1, 1), is(reg, 1))), without(is_fe, masked(reg, 6, 0))),
            );

            // The opcode, plus one byte for every mask that applies (they are -1), plus operands that stay.
            let extra = _mm256_add_epi8(_mm256_add_epi8(rex, two), _mm256_add_epi8(has, has_sib));
            let disp_size = _mm256_shuffle_epi8(_mm256_broadcastsi128_si256(_mm_cvtsi32_si128(0x0404_0100)), disp);
            let kept = either(both(disp_size, long_nop), both(long_imm, all(8)));
            let head = _mm256_add_epi8(_mm256_sub_epi8(all(1), extra), kept);
            disp = without(disp, long_nop);
            let kind = either(disp, pick(two, either(imm2, end2), either(imm, end)));
            _mm256_store_si256(self.head.as_mut_ptr().add(i).cast(), without(head, odd));
            _mm256_store_si256(self.shape.as_mut_ptr().add(i).cast(), kind);
            i += 32;
        }
    }
    /// Bytes in the head of a token that starts at position i, one of those described; 0 when only `scan()` can tell.
    #[inline(always)]
    pub fn head(&self, i: usize) -> u32 {
        debug_assert!(i < MAP_SIZE);
        unsafe { self.head.get_unchecked(i).assume_init() as u32 }
    }
    /// The rest of what there is to know, an index for `shape::TOKENS`.
    #[inline(always)]
    pub fn shape(&self, i: usize) -> u32 {
        debug_assert!(i < MAP_SIZE);
        unsafe { self.shape.get_unchecked(i).assume_init() as u32 }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// The map must agree with the scanner that goes byte by byte wherever it claims to know the answer.
    #[test]
    fn the_map_agrees_with_the_scanner() {
        const N: usize = 65536;
        const LIVELY: [u8; 22] = [
            0x0f, 0x48, 0x66, 0xff, 0xf6, 0x04, 0x8b, 0x40, 0x24, 0x25, 0xc4, 0x62, 0xcc, 0x90, 0xb8, 0x1f, 0x67, 0xf7,
            0xa1, 0xe8, 0xe9, 0x0f,
        ];
        let program = std::fs::read(std::env::current_exe().unwrap()).unwrap();
        let mut seed = 1u64;
        let mut below = |n: usize| {
            seed = seed.wrapping_mul(0x5851_f42d_4c95_7f2d).wrapping_add(0x1405_7b7e_f767_814f);
            ((seed >> 33) % n as u64) as usize
        };
        let mut map = Box::new(TokenMap::new());
        for round in 0..12 {
            let mut b: Vec<u8> = match round % 3 {
                0 => {
                    let at = below(program.len() - N);
                    program[at..at + N].to_vec()
                }
                1 => (0..N).map(|_| below(256) as u8).collect(),
                _ => (0..N).map(|_| LIVELY[below(LIVELY.len())]).collect(),
            };
            b.resize(N + 128, 0);
            let window = 1 + below(MAP_SIZE);
            let wide = round % 2 != 0;
            for i in 0..N {
                let p = &b[i..];
                let mapped = i / window * window;
                let small = i != 0 && b[i - 1] == 0x66;
                let t = unsafe {
                    if i == mapped {
                        let n = window.min(N - i);
                        if wide {
                            map.build::<true>(p.as_ptr(), n, i != 0);
                        } else {
                            map.build::<false>(p.as_ptr(), n, i != 0);
                        }
                    }
                    if wide { scan::<true>(p.as_ptr(), small) } else { scan::<false>(p.as_ptr(), small) }
                };
                assert!((1..=MAX_HEAD as u32).contains(&t.head()));
                let same = |shape: u32, head: u32| {
                    let s = shape::TOKENS[shape as usize];
                    (s.disp(), s.imm(), s.disp_kind(), s.imm_kind(), s.is(Token::STOPS), s.is(Token::NOP), head)
                        == (
                            t.disp(),
                            t.imm(),
                            t.disp_kind(),
                            t.imm_kind(),
                            t.is(Token::STOPS),
                            t.is(Token::NOP),
                            t.head(),
                        )
                        && s.is(Token::INT3) == t.is(Token::INT3)
                };
                let head = map.head(i - mapped);
                assert!(head == 0 || same(map.shape(i - mapped), head), "position {i}: {:02x?}", &p[..8]);
                assert!(same(shape::of(t), t.head()), "shape of position {i}: {:02x?}", &p[..8]);
            }
        }
    }
}
