// Table-driven x86 / x64 instruction decoder, reduced to what the filter needs.
//
// Code is cut into tokens. A token has a head (REX or VEX prefix, opcode, ModRM, SIB and a few rare operands)
// and up to two operand fields behind it, a displacement and an immediate. Heads stay in the main stream, the
// fields go elsewhere. Legacy prefixes are tokens of their own; nearly all of them do not change the size of
// the instruction that follows.
//
// scan() looks at nothing but the head it returns, so it gives the same answer for the original code and for
// the main stream, from which the fields are gone. That is what lets the inverse re-derive every decision. An
// impossible byte sequence is a head without fields, made of exactly the bytes that were examined.
#pragma once

#include <array>

#include "bits.hpp"

namespace furl::exe::detail {

// Operand fields that leave the main stream.
enum Field : u8 {
    kNoField,
    kDisp8,   // [reg + disp8]
    kDisp32,  // [reg + disp32], or an absolute address in 32-bit code
    kRip,     // [rip + disp32]
    kImm8,
    kImm32,
    kRel8,   // short jump
    kJcc32,  // near conditional jump
    kJmp32,  // near jump
    kCall,   // near call
    kFieldKinds,
};

// A token, packed into 32 bits.
struct Token {
    static constexpr u32 kStops = 1u << 20;  // execution never gets past it: jmp, ret, int3, ...
    static constexpr u32 kInt3 = 1u << 21;   // possibly the start of padding
    static constexpr u32 kNop = 1u << 22;
    static constexpr u32 kInvalid = 1u << 23;

    u32 bits;

    [[nodiscard]] constexpr unsigned head() const noexcept { return bits & 31; }
    [[nodiscard]] constexpr unsigned disp() const noexcept { return bits >> 5 & 7; }
    [[nodiscard]] constexpr unsigned imm() const noexcept { return bits >> 8 & 15; }
    [[nodiscard]] constexpr Field disp_kind() const noexcept { return static_cast<Field>(bits >> 12 & 15); }
    [[nodiscard]] constexpr Field imm_kind() const noexcept { return static_cast<Field>(bits >> 16 & 15); }
    [[nodiscard]] constexpr unsigned size() const noexcept { return head() + disp() + imm(); }
    [[nodiscard]] constexpr bool is(u32 flag) const noexcept { return (bits & flag) != 0; }

    static constexpr Token make(unsigned head, unsigned disp, Field dk, unsigned imm, Field ik, u32 flags) {
        return {head | disp << 5 | imm << 8 | static_cast<u32>(dk) << 12 | static_cast<u32>(ik) << 16 |
                flags};
    }
};

inline constexpr unsigned kMaxHead = 16;    // longest head is mov eax, [64-bit address] with REX: 10 bytes
inline constexpr unsigned kScanAhead = 16;  // bytes that must be readable at a scanned position

namespace x86 {

enum : u16 {
    kModrm = 1,
    kByte = 2,         // imm8
    kWord = 4,         // imm16, stays in the head
    kFull = 8,         // imm32, or imm16 after an operand size prefix (which stays in the head)
    kMovImm = 16,      // like kFull, but imm64 with REX.W, which stays in the head
    kShort = 32,       // rel8
    kNear = 64,        // rel32
    kMoffs = 128,      // absolute address of an accumulator move
    kStop = 256,       // Token::kStops
    kGroup = 512,      // meaning depends on the ModRM reg field: F6, F7, FE, FF
    kEscape = 1024,    // 0F: two-byte map, or 0F 38 and 0F 3A
    kVector = 2048,    // VEX or EVEX (LES, LDS, BOUND in 32-bit code)
    kGone = 4096,      // not an instruction
    kFar = 8192,       // ptr16:32, stays in the head
    kNothing = 16384,  // nop: its operands stay in the head
    kAddress = 32768,  // address size prefix in 32-bit code
};

struct Maps {
    std::array<u16, 256> one[2];  // [0]: 32-bit code, [1]: 64-bit code
    std::array<u16, 256> two;     // 0F xx
};

consteval Maps make_maps() {
    Maps m{};
    for (int wide = 0; wide < 2; ++wide) {
        auto& t = m.one[wide];
        const u16 gone = wide ? kGone : 0;  // instructions that 64-bit mode dropped
        const auto fill = [&](int from, int to, u16 v) {
            for (int i = from; i <= to; ++i) t[i] = v;
        };
        for (int row = 0; row < 0x40; row += 8) {  // add, or, adc, sbb, and, sub, xor, cmp
            fill(row, row + 3, kModrm);
            t[row + 4] = kByte;
            t[row + 5] = kFull;
            t[row + 6] = t[row + 7] = gone;
        }
        t[0x0F] = kEscape;
        for (int prefix : {0x26, 0x2E, 0x36, 0x3E}) t[prefix] = 0;
        fill(0x40, 0x5F, 0);  // inc, dec (REX prefixes are handled before the table), push, pop
        t[0x60] = t[0x61] = gone;
        t[0x62] = kVector;
        t[0x63] = kModrm;
        fill(0x64, 0x66, 0);  // prefixes
        t[0x67] = wide ? u16{0} : u16{kAddress};
        t[0x68] = kFull;
        t[0x69] = kModrm | kFull;
        t[0x6A] = kByte;
        t[0x6B] = kModrm | kByte;
        fill(0x6C, 0x6F, 0);
        fill(0x70, 0x7F, kShort);
        t[0x80] = t[0x83] = kModrm | kByte;
        t[0x81] = kModrm | kFull;
        t[0x82] = wide ? u16{kGone} : u16{kModrm | kByte};
        fill(0x84, 0x8F, kModrm);
        fill(0x90, 0x9F, 0);
        t[0x90] = kNothing;
        t[0x9A] = wide ? kGone : kFar;
        fill(0xA0, 0xA3, kMoffs);
        fill(0xA4, 0xAF, 0);
        t[0xA8] = kByte;
        t[0xA9] = kFull;
        fill(0xB0, 0xB7, kByte);
        fill(0xB8, 0xBF, kMovImm);
        t[0xC0] = t[0xC1] = kModrm | kByte;
        t[0xC2] = kWord | kStop;
        t[0xC3] = kStop;
        t[0xC4] = t[0xC5] = kVector;
        t[0xC6] = kModrm | kByte;
        t[0xC7] = kModrm | kFull;
        t[0xC8] = kWord | kFar;  // enter imm16, imm8: the only user of this combination
        t[0xC9] = 0;
        t[0xCA] = kWord | kStop;
        t[0xCB] = kStop;
        t[0xCC] = kStop;
        t[0xCD] = kByte;
        t[0xCE] = gone;
        t[0xCF] = kStop;
        fill(0xD0, 0xD3, kModrm);
        t[0xD4] = t[0xD5] = wide ? kGone : kByte;
        t[0xD6] = gone;
        t[0xD7] = 0;
        fill(0xD8, 0xDF, kModrm);
        fill(0xE0, 0xE3, kShort);
        fill(0xE4, 0xE7, kByte);
        t[0xE8] = kNear;
        t[0xE9] = kNear | kStop;
        t[0xEA] = wide ? u16{kGone} : u16{kFar | kStop};
        t[0xEB] = kShort | kStop;
        fill(0xEC, 0xF5, 0);  // in, out, prefixes, hlt, cmc
        t[0xF6] = kModrm | kGroup | kByte;
        t[0xF7] = kModrm | kGroup | kFull;
        fill(0xF8, 0xFD, 0);
        t[0xFE] = t[0xFF] = kModrm | kGroup;
    }
    auto& t = m.two;
    for (auto& e : t) e = kModrm;
    for (int i : {0x05, 0x06, 0x07, 0x08, 0x09, 0x0E, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x37, 0x77,
                  0xA0, 0xA1, 0xA2, 0xA8, 0xA9, 0xAA, 0xC8, 0xC9, 0xCA, 0xCB, 0xCC, 0xCD, 0xCE, 0xCF}) {
        t[i] = 0;
    }
    for (int i : {0x04, 0x0A, 0x0C, 0x24, 0x25, 0x26, 0x27, 0x36, 0x39, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F, 0x7A,
                  0x7B, 0xA6, 0xA7}) {
        t[i] = kGone;
    }
    for (int i : {0x0F, 0x70, 0x71, 0x72, 0x73, 0xA4, 0xAC, 0xBA, 0xC2, 0xC4, 0xC5, 0xC6})
        t[i] = kModrm | kByte;
    for (int i = 0x80; i < 0x90; ++i) t[i] = kNear;
    t[0x0B] = kStop;  // ud2
    t[0x1F] = kModrm | kNothing;
    t[0x38] = t[0x3A] = kEscape;
    return m;
}
alignas(64) inline constexpr Maps kMaps = make_maps();

}  // namespace x86

// Decodes the token at p. `Wide`: 64-bit code. `small`: an operand size prefix (66) comes right before it.
// The reference implementation, one byte at a time; InsnMap covers all common cases much faster.
template <bool Wide>
FURL_NOINLINE Token scan(const u8* p, bool small) noexcept {
    using namespace x86;
    const auto invalid = [](unsigned examined) {
        return Token::make(examined, 0, kNoField, 0, kNoField, Token::kInvalid);
    };
    unsigned at = 0;  // index of the byte being looked at
    unsigned rex = 0;
    if (Wide && (p[0] & 0xF0) == 0x40) {
        rex = p[at++];
        if ((p[at] & 0xF0) == 0x40) return invalid(2);
    }
    unsigned op = p[at], map = 0;
    u16 entry = kMaps.one[Wide][op];
    bool address16 = false;
    if (entry & kAddress) {
        address16 = true;
        op = p[++at];
        entry = kMaps.one[Wide][op];
        if (entry & kAddress) return invalid(at + 1);
    }
    bool memory = true;  // whether ModRM can name a memory operand
    if ((entry & kVector) && (Wide || p[at + 1] >= 0xC0)) {
        const unsigned lead = op;
        map = lead == 0xC5 ? 1 : p[at + 1] & (lead == 0xC4 ? 31 : 7);
        at += lead == 0xC5 ? 2 : lead == 0xC4 ? 3 : 4;
        if (map == 0 || map == 4 || map > 6 || (lead == 0xC4 && map > 3)) return invalid(at);
        op = p[at];
        entry = kModrm;
        if (map == 3 || (map == 1 && (kMaps.two[op] & kByte))) entry = kModrm | kByte;
        if (map == 1 && op == 0x77) entry = 0;  // vzeroupper
        map |= 8;
        small = false;
    } else if (entry & kVector) {
        entry = kModrm;
    } else if (op == 0x8F && (p[at + 1] & 0x1F) >= 8) {  // XOP
        map = p[at + 1] & 31;
        at += 3;
        if (map > 10) return invalid(at);
        op = p[at];
        entry = map == 8 ? u16{kModrm | kByte} : map == 9 ? u16{kModrm} : u16{kModrm | kFull};
        map |= 32;
        small = false;
    } else if (entry & kEscape) {
        op = p[++at];
        entry = kMaps.two[op];
        map = 1;
        if (entry & kEscape) {
            map = op == 0x38 ? 2 : 3;
            op = p[++at];
            entry = map == 2 ? u16{kModrm} : u16{kModrm | kByte};
        }
        memory = map != 1 || op < 0x20 || op > 0x23;  // moves to and from control registers
    }
    ++at;
    if (entry & kGone) return invalid(at);

    u32 flags = entry & kStop ? Token::kStops : 0;
    if (entry & kNothing) flags |= Token::kNop;
    unsigned disp = 0;
    Field disp_kind = kNoField;
    if (entry & kModrm) {
        const unsigned modrm = p[at++], mod = modrm >> 6, rm = modrm & 7, reg = modrm >> 3 & 7;
        if (mod != 3 && memory) {
            if (address16) {
                at += mod == 1 ? 1 : mod == 2 || rm == 6 ? 2 : 0;
            } else {
                const bool bare = rm == 4 && (p[at++] & 7) == 5 && mod == 0;  // SIB without a base register
                if (mod == 1) disp = 1, disp_kind = kDisp8;
                if (mod == 2 || bare) disp = 4, disp_kind = kDisp32;
                if (mod == 0 && rm == 5) disp = 4, disp_kind = Wide ? kRip : kDisp32;
            }
        }
        if (entry & kNothing) {
            at += disp;
            disp = 0;
            disp_kind = kNoField;
        }
        if (entry & kGroup) {
            if (op < 0xF8) {  // test has an immediate; not, neg, mul and div have none
                if (reg > 1) entry &= static_cast<u16>(~(kByte | kFull));
            } else if (op == 0xFE ? reg > 1 : reg == 7 || ((reg == 3 || reg == 5) && mod == 3)) {
                return invalid(at);
            } else if (op == 0xFF && (reg == 4 || reg == 5)) {
                flags |= Token::kStops;
            }
        }
    }
    unsigned imm = 0;
    Field imm_kind = kNoField;
    if (entry & kMoffs) {
        if (Wide)
            at += 8;
        else if (address16)
            at += 2;
        else
            disp = 4, disp_kind = kDisp32;
    } else if (entry & kWord) {
        at += entry & kFar ? 3 : 2;
    } else if (entry & kFar) {
        at += small ? 4 : 6;
    } else if (entry & kByte) {
        imm = 1, imm_kind = kImm8;
    } else if (entry & (kFull | kMovImm)) {
        if ((entry & kMovImm) && (rex & 8)) {
            at += 8;  // rare, and no two are alike in a way that a model could use
        } else if (!small || (rex & 8)) {
            imm = 4, imm_kind = kImm32;
        } else {  // imm16 stays in the head, and with it a displacement in front of it
            at += disp + 2;
            disp = 0;
            disp_kind = kNoField;
        }
    } else if (entry & kShort) {
        imm = 1, imm_kind = kRel8;
    } else if (entry & kNear) {
        if (small && !Wide)
            at += 2;
        else
            imm = 4, imm_kind = map == 1 ? kJcc32 : op == 0xE8 ? kCall : kJmp32;
    }
    if (at == 1 && op == 0xCC) flags |= Token::kInt3;
    return Token::make(at, disp, disp_kind, imm, imm_kind, flags);
}

}  // namespace furl::exe::detail
