// Finds instructions fast.
//
// Reading code one instruction at a time puts a load, several table look-ups and a few unpredictable branches
// between one instruction and the next. TokenMap works out instead, for 32 byte positions at once, what the
// token would be if one started there. Walking the code then takes a single load per step.
#pragma once

#include "x86_scan.hpp"

namespace furl::exe::detail {

// Everything but the size of the head of an ordinary token, in one byte.
namespace shape {

enum Imm : u8 { kNone, kI8, kI32, kR8, kJcc, kJmp, kCallTo };
enum End : u8 { kGoesOn, kStops, kPads, kIdles };

// The same in the terms of Token, without the head.
inline constexpr std::array<Token, 128> kTokens = [] {
    std::array<Token, 128> t{};
    constexpr Field kDispKind[4] = {kNoField, kDisp8, kDisp32, kRip};
    constexpr unsigned kDispSize[4] = {0, 1, 4, 4};
    constexpr Field kImmKind[8] = {kNoField, kImm8, kImm32, kRel8, kJcc32, kJmp32, kCall, kNoField};
    constexpr unsigned kImmSize[8] = {0, 1, 4, 1, 4, 4, 4, 0};
    constexpr u32 kFlags[4] = {0, Token::kStops, Token::kStops | Token::kInt3, Token::kNop};
    for (unsigned i = 0; i < 128; ++i) {
        const unsigned d = i & 3, m = i >> 2 & 7;
        t[i] = Token::make(0, kDispSize[d], kDispKind[d], kImmSize[m], kImmKind[m], kFlags[i >> 5]);
    }
    return t;
}();

// The shape of a token that scan() had to look at.
FURL_INLINE unsigned of(Token t) noexcept {
    static_assert(kDisp8 == 1 && kDisp32 == 2 && kRip == 3 && kImm8 - kRip == kI8 && kCall - kRip == kCallTo);
    const Field m = t.imm_kind();
    const unsigned end = t.is(Token::kInt3)    ? kPads
                         : t.is(Token::kStops) ? kStops
                         : t.is(Token::kNop)   ? kIdles
                                               : kGoesOn;
    return unsigned{t.disp_kind()} | (m ? static_cast<unsigned>(m - kRip) : 0u) << 2 | end << 5;
}

}  // namespace shape

namespace x86 {

// A set of byte values as two 16-entry tables: b is in the set when low[b & 15] & high[b >> 4] is not zero.
// Works for up to eight different rows of sixteen values, which is enough for everything needed here.
struct ByteSet {
    alignas(32) std::array<u8, 32> low{}, high{};  // both halves equal, as vpshufb wants them
};
template <class Member>
consteval ByteSet make_set(Member member) {
    ByteSet s{};
    std::array<u16, 8> rows{};
    unsigned used = 0;
    for (unsigned h = 0; h < 16; ++h) {
        u16 row = 0;
        for (unsigned l = 0; l < 16; ++l) row = static_cast<u16>(row | (member(h * 16 + l) ? 1u << l : 0u));
        if (!row) continue;
        unsigned i = 0;
        while (i < used && rows[i] != row) ++i;
        if (i == used) {
            if (used == 8) throw "too many different rows";
            rows[used++] = row;
        }
        s.high[h] = s.high[h + 16] = static_cast<u8>(1u << i);
        for (unsigned l = 0; l < 16; ++l) {
            if (row >> l & 1) s.low[l] = s.low[l + 16] = static_cast<u8>(s.low[l] | 1u << i);
        }
    }
    return s;
}

struct Sets {
    ByteSet modrm1, byte1, full1, short1, stop1, odd1;  // one-byte opcodes
    ByteSet modrm2, byte2, odd2;                        // second byte of 0F opcodes
};
consteval Sets make_sets(bool wide) {
    const auto& one = kMaps.one[wide];
    const auto& two = kMaps.two;
    return {
        .modrm1 = make_set([&](unsigned b) { return (one[b] & kModrm) != 0; }),
        .byte1 = make_set([&](unsigned b) { return (one[b] & kByte) && !(one[b] & kGroup); }),
        .full1 = make_set([&](unsigned b) { return (one[b] & (kFull | kMovImm)) && !(one[b] & kGroup); }),
        .short1 = make_set([&](unsigned b) { return (one[b] & kShort) != 0; }),
        .stop1 =
            make_set([&](unsigned b) { return (one[b] & kStop) && !(one[b] & (kWord | kFar)) && b != 0xCC; }),
        // Left to scan(). 0F never gets here; being in the set keeps the number of different rows small.
        .odd1 = make_set([&](unsigned b) {
            const u16 rare = kVector | kGone | kFar | kWord | kAddress | kEscape;
            return (one[b] & rare) || ((one[b] & kMoffs) && wide) || b == 0x8F;
        }),
        .modrm2 = make_set([&](unsigned b) { return (two[b] & kModrm) != 0; }),
        .byte2 = make_set([&](unsigned b) { return (two[b] & kByte) != 0; }),
        .odd2 =
            make_set([&](unsigned b) { return (two[b] & (kEscape | kGone)) || (b >= 0x20 && b <= 0x23); }),
    };
}
inline constexpr std::array<Sets, 2> kSets = {make_sets(false), make_sets(true)};

// Bytes with their two halves ready for set look-ups.
struct SplitBytes {
    __m256i low, high;
    explicit FURL_INLINE SplitBytes(__m256i v) {
        const __m256i m = _mm256_set1_epi8(15);
        low = _mm256_and_si256(v, m);
        high = _mm256_and_si256(_mm256_srli_epi16(v, 4), m);
    }
    // All ones where the byte is not in the set.
    [[nodiscard]] FURL_INLINE __m256i outside(const ByteSet& s) const {
        const __m256i l =
            _mm256_shuffle_epi8(_mm256_load_si256(reinterpret_cast<const __m256i*>(s.low.data())), low);
        const __m256i h =
            _mm256_shuffle_epi8(_mm256_load_si256(reinterpret_cast<const __m256i*>(s.high.data())), high);
        return _mm256_cmpeq_epi8(_mm256_and_si256(l, h), _mm256_setzero_si256());
    }
};

}  // namespace x86

class TokenMap {
  public:
    static constexpr unsigned kSize = 4096;  // positions at a time: small enough for the first level cache

    // Describes the first `size` <= kSize positions of p. `inner`: p[-1] belongs to the same code. Reads up
    // to 40 bytes past p + size.
    template <bool Wide>
    FURL_NOINLINE void build(const u8* p, unsigned size, bool inner) noexcept {
        const auto& sets = x86::kSets[Wide];
        const auto at = [p](unsigned i) {
            return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
        };
        const auto all = [](int v) { return _mm256_set1_epi8(static_cast<char>(v)); };
        const auto is = [&](__m256i v, int value) { return _mm256_cmpeq_epi8(v, all(value)); };
        const auto masked = [&](__m256i v, int mask, int value) {
            return is(_mm256_and_si256(v, all(mask)), value);
        };
        const auto both = [](__m256i a, __m256i b) { return _mm256_and_si256(a, b); };
        const auto either = [](__m256i a, __m256i b) { return _mm256_or_si256(a, b); };
        const auto without = [](__m256i a, __m256i b) { return _mm256_andnot_si256(b, a); };
        const auto pick = [](__m256i mask, __m256i yes, __m256i no) {
            return _mm256_blendv_epi8(no, yes, mask);
        };
        const auto imm_is = [&](shape::Imm v) { return all(v << 2); };
        const auto end_is = [&](shape::End v) { return all(v << 5); };

        for (unsigned i = 0; i < size; i += 32) {
            // The opcode and the bytes behind it, with a REX prefix skipped.
            __m256i op = at(i), b1 = at(i + 1), b2 = at(i + 2), b3 = at(i + 3);
            // An operand size prefix could change the size of an immediate.
            const __m256i before = i || inner
                                       ? _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i - 1))
                                       : _mm256_alignr_epi8(op, _mm256_permute2x128_si256(op, op, 0x08), 15);
            __m256i odd = is(before, 0x66), rex = _mm256_setzero_si256(), rex_w = rex, rex_twice = rex;
            if constexpr (Wide) {
                rex = masked(op, 0xF0, 0x40);
                rex_w = both(rex, masked(op, 0x08, 0x08));
                op = pick(rex, b1, op);
                b1 = pick(rex, b2, b1);
                b2 = pick(rex, b3, b2);
                b3 = pick(rex, at(i + 4), b3);
                rex_twice = masked(op, 0xF0, 0x40);
            }
            const __m256i two = is(op, 0x0F);
            const x86::SplitBytes first(op), second(b1);
            const __m256i no_full = first.outside(sets.full1);
            const __m256i is_f6 = masked(op, 0xFE, 0xF6), is_fe = is(op, 0xFE), is_ff = is(op, 0xFF);
            __m256i sized = either(is_f6, _mm256_xor_si256(no_full, all(-1)));
            if constexpr (!Wide)
                sized = either(sized, either(masked(op, 0xFE, 0xE8), both(two, masked(b1, 0xF0, 0x80))));
            odd = both(odd, sized);
            odd = either(either(odd, rex_twice),
                         pick(two, is(second.outside(sets.odd2), 0), is(first.outside(sets.odd1), 0)));

            // Displacement.
            const __m256i modrm = pick(two, b2, b1), sib = pick(two, b3, b2);
            const __m256i has = is(pick(two, second.outside(sets.modrm2), first.outside(sets.modrm1)), 0);
            const __m256i mem = without(has, _mm256_cmpeq_epi8(_mm256_max_epu8(modrm, all(0xC0)), modrm));
            const __m256i has_sib = both(mem, masked(modrm, 7, 4));
            const __m256i direct = both(mem, masked(modrm, 0xC7, 0x05));
            const __m256i bare = both(both(has, masked(modrm, 0xC7, 0x04)), masked(sib, 7, 5));
            __m256i disp = both(both(_mm256_srli_epi16(modrm, 6), all(3)), mem);
            disp = either(disp, both(direct, all(Wide ? 3 : 2)));
            disp = pick(bare, all(2), disp);
            if constexpr (!Wide)
                disp = either(disp, both(masked(op, 0xFC, 0xA0), all(2)));  // mov eax, [address]

            // Immediate.
            const __m256i reg = both(_mm256_srli_epi16(modrm, 3), all(7));
            const __m256i test = both(is_f6, masked(reg, 6, 0));
            __m256i imm = without(imm_is(shape::kI8), first.outside(sets.byte1));
            imm = either(imm, without(imm_is(shape::kI32), no_full));
            imm = either(imm, without(imm_is(shape::kR8), first.outside(sets.short1)));
            imm = either(imm, both(is(op, 0xE8), imm_is(shape::kCallTo)));
            imm = either(imm, both(is(op, 0xE9), imm_is(shape::kJmp)));
            imm = either(imm, both(test, pick(is(op, 0xF7), imm_is(shape::kI32), imm_is(shape::kI8))));
            __m256i long_imm = _mm256_setzero_si256();
            if constexpr (Wide) {  // mov reg, imm64
                long_imm = both(rex_w, masked(op, 0xF8, 0xB8));
                imm = without(imm, long_imm);
            }
            const __m256i imm2 = either(without(imm_is(shape::kI8), second.outside(sets.byte2)),
                                        both(masked(b1, 0xF0, 0x80), imm_is(shape::kJcc)));

            // What becomes of the control flow. FF /3, /5 and /7, FE /2 to /7: rare or impossible.
            __m256i end = without(end_is(shape::kStops), first.outside(sets.stop1));
            end = either(end, both(is(op, 0xCC), pick(rex, end_is(shape::kStops), end_is(shape::kPads))));
            end = either(end, both(is(op, 0x90), end_is(shape::kIdles)));
            end = either(end, both(both(is_ff, is(reg, 4)), end_is(shape::kStops)));
            const __m256i long_nop = both(two, is(b1, 0x1F));
            const __m256i end2 =
                either(both(is(b1, 0x0B), end_is(shape::kStops)), both(long_nop, end_is(shape::kIdles)));
            odd = either(odd, either(both(is_ff, without(masked(reg, 1, 1), is(reg, 1))),
                                     without(is_fe, masked(reg, 6, 0))));

            // The opcode, plus one byte for every mask that applies (they are -1), plus operands that stay.
            const __m256i extra = _mm256_add_epi8(_mm256_add_epi8(rex, two), _mm256_add_epi8(has, has_sib));
            const __m256i disp_size =
                _mm256_shuffle_epi8(_mm256_broadcastsi128_si256(_mm_cvtsi32_si128(0x04040100)), disp);
            const __m256i kept = either(both(disp_size, long_nop), both(long_imm, all(8)));
            const __m256i head = _mm256_add_epi8(_mm256_sub_epi8(all(1), extra), kept);
            disp = without(disp, long_nop);
            const __m256i kind = either(disp, pick(two, either(imm2, end2), either(imm, end)));
            _mm256_store_si256(reinterpret_cast<__m256i*>(&head_[i]), without(head, odd));
            _mm256_store_si256(reinterpret_cast<__m256i*>(&shape_[i]), kind);
        }
    }

    // Bytes in the head of a token that starts at position i; 0 when only scan() can tell.
    [[nodiscard]] FURL_INLINE unsigned head(unsigned i) const noexcept { return head_[i]; }
    // The rest of what there is to know, an index for shape::kTokens.
    [[nodiscard]] FURL_INLINE unsigned shape(unsigned i) const noexcept { return shape_[i]; }

  private:
    alignas(32) std::array<u8, kSize + 32> head_, shape_;
};

}  // namespace furl::exe::detail
