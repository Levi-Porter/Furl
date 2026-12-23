//! Table-driven x86 / x64 instruction decoder, reduced to what the filter needs.
//!
//! Code is cut into tokens. A token has a head (REX or VEX prefix, opcode, ModRM, SIB and a few rare operands) and up
//! to two operand fields behind it, a displacement and an immediate. Heads stay in the main stream, the fields go
//! elsewhere. Legacy prefixes are tokens of their own; nearly all of them do not change the size of the instruction
//! that follows.
//!
//! `scan()` looks at nothing but the head it returns, so it gives the same answer for the original code and for the
//! main stream, from which the fields are gone. That is what lets the inverse re-derive every decision. An impossible
//! byte sequence is a head without fields, made of exactly the bytes that were examined.

/// Operand fields that leave the main stream.
pub type Field = u32;
pub const NO_FIELD: Field = 0;
/// [reg + disp8]
pub const DISP8: Field = 1;
/// [reg + disp32], or an absolute address in 32-bit code.
pub const DISP32: Field = 2;
/// [rip + disp32]
pub const RIP: Field = 3;
pub const IMM8: Field = 4;
pub const IMM32: Field = 5;
/// Short jump.
pub const REL8: Field = 6;
/// Near conditional jump.
pub const JCC32: Field = 7;
/// Near jump.
pub const JMP32: Field = 8;
/// Near call.
pub const CALL: Field = 9;
pub const FIELD_KINDS: usize = 10;

/// A token, packed into 32 bits.
#[derive(Clone, Copy)]
pub struct Token(u32);
impl Token {
    /// Execution never gets past it: jmp, ret, int3, ...
    pub const STOPS: u32 = 1 << 20;
    /// Possibly the start of padding.
    pub const INT3: u32 = 1 << 21;
    pub const NOP: u32 = 1 << 22;
    const INVALID: u32 = 1 << 23;

    #[inline(always)]
    pub const fn make(head: u32, disp: u32, dk: Field, imm: u32, ik: Field, flags: u32) -> Self {
        Self(head | disp << 5 | imm << 8 | dk << 12 | ik << 16 | flags)
    }
    #[inline(always)]
    pub const fn head(self) -> u32 {
        self.0 & 31
    }
    #[inline(always)]
    pub const fn disp(self) -> u32 {
        self.0 >> 5 & 7
    }
    #[inline(always)]
    pub const fn imm(self) -> u32 {
        self.0 >> 8 & 15
    }
    #[inline(always)]
    pub const fn disp_kind(self) -> Field {
        self.0 >> 12 & 15
    }
    #[inline(always)]
    pub const fn imm_kind(self) -> Field {
        self.0 >> 16 & 15
    }
    #[inline(always)]
    pub const fn size(self) -> u32 {
        self.head() + self.disp() + self.imm()
    }
    #[inline(always)]
    pub const fn is(self, flag: u32) -> bool {
        self.0 & flag != 0
    }
}

/// The longest head is mov eax, [64-bit address] with REX: 10 bytes.
pub const MAX_HEAD: usize = 16;
/// Bytes that must be readable at a scanned position.
pub const SCAN_AHEAD: usize = 16;

pub const MODRM: u16 = 1;
/// imm8
pub const BYTE: u16 = 2;
/// imm16, stays in the head
pub const WORD: u16 = 4;
/// imm32, or imm16 after an operand size prefix (which stays in the head)
pub const FULL: u16 = 8;
/// Like `FULL`, but imm64 with REX.W, which stays in the head.
pub const MOV_IMM: u16 = 16;
/// rel8
pub const SHORT: u16 = 32;
/// rel32
pub const NEAR: u16 = 64;
/// Absolute address of an accumulator move.
pub const MOFFS: u16 = 128;
/// `Token::STOPS`
pub const STOP: u16 = 256;
/// Meaning depends on the ModRM reg field: F6, F7, FE, FF.
pub const GROUP: u16 = 512;
/// 0F: two-byte map, or 0F 38 and 0F 3A.
pub const ESCAPE: u16 = 1024;
/// VEX or EVEX (LES, LDS, BOUND in 32-bit code).
pub const VECTOR: u16 = 2048;
/// Not an instruction.
pub const GONE: u16 = 4096;
/// ptr16:32, stays in the head.
pub const FAR: u16 = 8192;
/// nop: its operands stay in the head.
pub const NOTHING: u16 = 16384;
/// Address size prefix in 32-bit code.
pub const ADDRESS: u16 = 32768;

#[repr(C, align(64))]
pub struct Maps {
    /// `[0]`: 32-bit code, `[1]`: 64-bit code.
    pub one: [[u16; 256]; 2],
    /// 0F xx
    pub two: [u16; 256],
}
const fn fill(t: &mut [u16; 256], from: usize, to: usize, v: u16) {
    let mut i = from;
    while i <= to {
        t[i] = v;
        i += 1;
    }
}
const fn set(t: &mut [u16; 256], at: &[u8], v: u16) {
    let mut i = 0;
    while i < at.len() {
        t[at[i] as usize] = v;
        i += 1;
    }
}
const fn one_byte_map(wide: bool) -> [u16; 256] {
    let mut m = [0; 256];
    let t = &mut m;
    let gone = if wide { GONE } else { 0 }; // instructions that 64-bit mode dropped
    let mut row = 0;
    while row < 0x40 {
        // add, or, adc, sbb, and, sub, xor, cmp
        fill(t, row, row + 3, MODRM);
        t[row + 4] = BYTE;
        t[row + 5] = FULL;
        t[row + 6] = gone;
        t[row + 7] = gone;
        row += 8;
    }
    t[0x0f] = ESCAPE;
    set(t, &[0x26, 0x2e, 0x36, 0x3e], 0);
    fill(t, 0x40, 0x5f, 0); // inc, dec (REX prefixes are handled before the table), push, pop
    set(t, &[0x60, 0x61], gone);
    t[0x62] = VECTOR;
    t[0x63] = MODRM;
    fill(t, 0x64, 0x66, 0); // prefixes
    t[0x67] = if wide { 0 } else { ADDRESS };
    t[0x68] = FULL;
    t[0x69] = MODRM | FULL;
    t[0x6a] = BYTE;
    t[0x6b] = MODRM | BYTE;
    fill(t, 0x6c, 0x6f, 0);
    fill(t, 0x70, 0x7f, SHORT);
    set(t, &[0x80, 0x83], MODRM | BYTE);
    t[0x81] = MODRM | FULL;
    t[0x82] = if wide { GONE } else { MODRM | BYTE };
    fill(t, 0x84, 0x8f, MODRM);
    fill(t, 0x90, 0x9f, 0);
    t[0x90] = NOTHING;
    t[0x9a] = if wide { GONE } else { FAR };
    fill(t, 0xa0, 0xa3, MOFFS);
    fill(t, 0xa4, 0xaf, 0);
    t[0xa8] = BYTE;
    t[0xa9] = FULL;
    fill(t, 0xb0, 0xb7, BYTE);
    fill(t, 0xb8, 0xbf, MOV_IMM);
    set(t, &[0xc0, 0xc1], MODRM | BYTE);
    t[0xc2] = WORD | STOP;
    t[0xc3] = STOP;
    set(t, &[0xc4, 0xc5], VECTOR);
    t[0xc6] = MODRM | BYTE;
    t[0xc7] = MODRM | FULL;
    t[0xc8] = WORD | FAR; // enter imm16, imm8: the only user of this combination
    t[0xc9] = 0;
    t[0xca] = WORD | STOP;
    t[0xcb] = STOP;
    t[0xcc] = STOP;
    t[0xcd] = BYTE;
    t[0xce] = gone;
    t[0xcf] = STOP;
    fill(t, 0xd0, 0xd3, MODRM);
    set(t, &[0xd4, 0xd5], if wide { GONE } else { BYTE });
    t[0xd6] = gone;
    t[0xd7] = 0;
    fill(t, 0xd8, 0xdf, MODRM);
    fill(t, 0xe0, 0xe3, SHORT);
    fill(t, 0xe4, 0xe7, BYTE);
    t[0xe8] = NEAR;
    t[0xe9] = NEAR | STOP;
    t[0xea] = if wide { GONE } else { FAR | STOP };
    t[0xeb] = SHORT | STOP;
    fill(t, 0xec, 0xf5, 0); // in, out, prefixes, hlt, cmc
    t[0xf6] = MODRM | GROUP | BYTE;
    t[0xf7] = MODRM | GROUP | FULL;
    fill(t, 0xf8, 0xfd, 0);
    set(t, &[0xfe, 0xff], MODRM | GROUP);
    m
}
const fn two_byte_map() -> [u16; 256] {
    let mut m = [MODRM; 256];
    let t = &mut m;
    #[rustfmt::skip]
    set(t, &[
        0x05, 0x06, 0x07, 0x08, 0x09, 0x0e, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x37, 0x77,
        0xa0, 0xa1, 0xa2, 0xa8, 0xa9, 0xaa, 0xc8, 0xc9, 0xca, 0xcb, 0xcc, 0xcd, 0xce, 0xcf,
    ], 0);
    #[rustfmt::skip]
    set(t, &[
        0x04, 0x0a, 0x0c, 0x24, 0x25, 0x26, 0x27, 0x36, 0x39, 0x3b, 0x3c, 0x3d, 0x3e, 0x3f, 0x7a, 0x7b, 0xa6, 0xa7,
    ], GONE);
    set(t, &[0x0f, 0x70, 0x71, 0x72, 0x73, 0xa4, 0xac, 0xba, 0xc2, 0xc4, 0xc5, 0xc6], MODRM | BYTE);
    fill(t, 0x80, 0x8f, NEAR);
    t[0x0b] = STOP; // ud2
    t[0x1f] = MODRM | NOTHING;
    set(t, &[0x38, 0x3a], ESCAPE);
    m
}
pub static MAPS: Maps = Maps { one: [one_byte_map(false), one_byte_map(true)], two: two_byte_map() };

/// Decodes the token at p. `WIDE`: 64-bit code. `small`: an operand size prefix (66) comes right before it.
/// The reference implementation, one byte at a time; `TokenMap` covers all common cases much faster.
#[inline(never)]
pub unsafe fn scan<const WIDE: bool>(p: *const u8, mut small: bool) -> Token {
    const fn invalid(examined: u32) -> Token {
        Token::make(examined, 0, NO_FIELD, 0, NO_FIELD, Token::INVALID)
    }
    let byte = |i: u32| *p.add(i as usize) as u32;
    let one = &MAPS.one[WIDE as usize];
    let mut at = 0; // index of the byte being looked at
    let mut rex = 0;
    if WIDE && byte(0) & 0xf0 == 0x40 {
        rex = byte(0);
        at = 1;
        if byte(at) & 0xf0 == 0x40 {
            return invalid(2);
        }
    }
    let (mut op, mut map) = (byte(at), 0);
    let mut entry = one[op as usize];
    let mut address16 = false;
    if entry & ADDRESS != 0 {
        address16 = true;
        at += 1;
        op = byte(at);
        entry = one[op as usize];
        if entry & ADDRESS != 0 {
            return invalid(at + 1);
        }
    }
    let mut memory = true; // whether ModRM can name a memory operand
    if entry & VECTOR != 0 && (WIDE || byte(at + 1) >= 0xc0) {
        let lead = op;
        map = if lead == 0xc5 { 1 } else { byte(at + 1) & if lead == 0xc4 { 31 } else { 7 } };
        at += match lead {
            0xc5 => 2,
            0xc4 => 3,
            _ => 4,
        };
        if map == 0 || map == 4 || map > 6 || (lead == 0xc4 && map > 3) {
            return invalid(at);
        }
        op = byte(at);
        entry = MODRM;
        if map == 3 || (map == 1 && MAPS.two[op as usize] & BYTE != 0) {
            entry = MODRM | BYTE;
        }
        if map == 1 && op == 0x77 {
            entry = 0; // vzeroupper
        }
        map |= 8;
        small = false;
    } else if entry & VECTOR != 0 {
        entry = MODRM;
    } else if op == 0x8f && byte(at + 1) & 0x1f >= 8 {
        // XOP
        map = byte(at + 1) & 31;
        at += 3;
        if map > 10 {
            return invalid(at);
        }
        op = byte(at);
        entry = match map {
            8 => MODRM | BYTE,
            9 => MODRM,
            _ => MODRM | FULL,
        };
        map |= 32;
        small = false;
    } else if entry & ESCAPE != 0 {
        at += 1;
        op = byte(at);
        entry = MAPS.two[op as usize];
        map = 1;
        if entry & ESCAPE != 0 {
            map = if op == 0x38 { 2 } else { 3 };
            at += 1;
            op = byte(at);
            entry = if map == 2 { MODRM } else { MODRM | BYTE };
        }
        memory = map != 1 || !(0x20..=0x23).contains(&op); // moves to and from control registers
    }
    at += 1;
    if entry & GONE != 0 {
        return invalid(at);
    }

    let mut flags = if entry & STOP != 0 { Token::STOPS } else { 0 };
    if entry & NOTHING != 0 {
        flags |= Token::NOP;
    }
    let (mut disp, mut disp_kind) = (0, NO_FIELD);
    if entry & MODRM != 0 {
        let modrm = byte(at);
        at += 1;
        let (mode, rm, reg) = (modrm >> 6, modrm & 7, modrm >> 3 & 7);
        if mode != 3 && memory {
            if address16 {
                at += if mode == 1 {
                    1
                } else if mode == 2 || rm == 6 {
                    2
                } else {
                    0
                };
            } else {
                let mut bare = false; // SIB without a base register
                if rm == 4 {
                    bare = byte(at) & 7 == 5 && mode == 0;
                    at += 1;
                }
                if mode == 1 {
                    (disp, disp_kind) = (1, DISP8);
                }
                if mode == 2 || bare {
                    (disp, disp_kind) = (4, DISP32);
                }
                if mode == 0 && rm == 5 {
                    (disp, disp_kind) = (4, if WIDE { RIP } else { DISP32 });
                }
            }
        }
        if entry & NOTHING != 0 {
            at += disp;
            (disp, disp_kind) = (0, NO_FIELD);
        }
        if entry & GROUP != 0 {
            if op < 0xf8 {
                // test has an immediate; not, neg, mul and div have none
                if reg > 1 {
                    entry &= !(BYTE | FULL);
                }
            } else if if op == 0xfe { reg > 1 } else { reg == 7 || ((reg == 3 || reg == 5) && mode == 3) } {
                return invalid(at);
            } else if op == 0xff && (reg == 4 || reg == 5) {
                flags |= Token::STOPS;
            }
        }
    }
    let (mut imm, mut imm_kind) = (0, NO_FIELD);
    if entry & MOFFS != 0 {
        if WIDE {
            at += 8;
        } else if address16 {
            at += 2;
        } else {
            (disp, disp_kind) = (4, DISP32);
        }
    } else if entry & WORD != 0 {
        at += if entry & FAR != 0 { 3 } else { 2 };
    } else if entry & FAR != 0 {
        at += if small { 4 } else { 6 };
    } else if entry & BYTE != 0 {
        (imm, imm_kind) = (1, IMM8);
    } else if entry & (FULL | MOV_IMM) != 0 {
        if entry & MOV_IMM != 0 && rex & 8 != 0 {
            at += 8; // rare, and no two are alike in a way that a model could use
        } else if !small || rex & 8 != 0 {
            (imm, imm_kind) = (4, IMM32);
        } else {
            // imm16 stays in the head, and with it a displacement in front of it
            at += disp + 2;
            (disp, disp_kind) = (0, NO_FIELD);
        }
    } else if entry & SHORT != 0 {
        (imm, imm_kind) = (1, REL8);
    } else if entry & NEAR != 0 {
        if small && !WIDE {
            at += 2;
        } else {
            imm = 4;
            imm_kind = if map == 1 {
                JCC32
            } else if op == 0xe8 {
                CALL
            } else {
                JMP32
            };
        }
    }
    if at == 1 && op == 0xcc {
        flags |= Token::INT3;
    }
    Token::make(at, disp, disp_kind, imm, imm_kind, flags)
}
