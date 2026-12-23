// Models for the operand fields of x86 / x64 code.
//
// Every model works the same way. A few small tables remember the last value seen in some context (the same
// instruction, the same preceding code, ...). One symbol says which of these guesses is right or, when none
// is, how the value begins; the rest of it follows in one or more further symbols. Symbols are coded with the
// average of two adaptive tables, chosen by how trustworthy the guesses are and by what kind of instruction
// the operand belongs to.
//
// Templates over the port (see coder.hpp): the encoder reads the values from the text, the decoder writes
// them to it.
#pragma once

#include <algorithm>
#include <array>
#include <span>
#include <utility>

#include "coder.hpp"

namespace furl::exe::detail {

inline constexpr unsigned kChunkTokens = 8192;   // most tokens in a chunk
inline constexpr unsigned kChunkBytes = 0xFF00;  // most text bytes in a chunk: positions fit 16 bits

// An operand field found while walking a chunk.
struct Ref {
    u16 token;  // index of its token in the chunk
    u16 head;   // end of the head of the token in the main bytes of the chunk
    u16 text;   // position of the field in the text of the chunk
    u16 size;   // bytes in the head
};

// A piece of code that is processed as a unit. Jumps are resolved inside a chunk only.
struct Chunk {
    const u8* main;    // token heads; kMainBefore bytes before it are readable
    u8* text;          // the code itself: complete in the encoder, only the heads in the decoder
    u32 address;       // virtual address of text[0]
    const u16* start;  // start[i]: position of token i in the text, start[count]: end of the text
    unsigned count;
    const u16* after;  // tokens that follow a jump, return, ... and so are probably jump targets
    unsigned after_count;
};
inline constexpr std::size_t kMainBefore = 8;

// The head of a token, taken apart as far as the models care.
struct Head {
    u64 bytes;  // all of it, first byte lowest
    u32 tail;   // the four bytes of the main stream that end with it, last byte highest
    u8 before;  // the byte in front of it
    bool rex_b, rex_w;
    bool two;  // 0F opcode
    u8 op;     // opcode, or the byte after 0F
    u8 modrm;  // the byte after that

    FURL_INLINE Head(const Chunk& chunk, const Ref& ref) noexcept {
        const u8* const end = chunk.main + ref.head;
        const u8* const begin = end - ref.size;
        bytes = _bzhi_u64(load<u64>(begin), 8u * ref.size);
        tail = load<u32>(end - 4);
        before = begin[-1];
        const bool rex = (bytes & 0xF0) == 0x40;
        rex_b = rex & (bytes & 1);
        rex_w = rex & (bytes >> 3 & 1);
        u64 rest = bytes >> 8 * rex;
        two = (rest & 0xFF) == 0x0F;
        rest >>= 8 * two;
        op = static_cast<u8>(rest);
        modrm = static_cast<u8>(rest >> 8);
    }
    [[nodiscard]] FURL_INLINE u8 last() const noexcept { return static_cast<u8>(tail >> 24); }
};

// -------------------------------------------------------------------------------------------------
// Guesses
// -------------------------------------------------------------------------------------------------

// The latest value seen in each of a number of contexts. `trust` grows while it keeps being right.
template <class T, unsigned Bits>
class Guesses {
  public:
    void reset() noexcept {
        value_.fill(0);
        trust_.fill(0);
    }
    [[nodiscard]] static FURL_INLINE u32 slot(u64 context) noexcept { return hash(context, Bits); }
    [[nodiscard]] FURL_INLINE T value(u32 slot) const noexcept { return value_[slot]; }
    // 0: nothing known, 1: seen, 2: proven
    [[nodiscard]] FURL_INLINE unsigned level(u32 slot) const noexcept {
        static constexpr u8 kLevel[16] = {0, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2};
        return kLevel[trust_[slot]];
    }
    FURL_INLINE void learn(u32 slot, T value) noexcept {
        // Next trust after a miss, after a hit.
        static constexpr u8 kNext[2][16] = {{1, 1, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7},
                                            {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 15}};
        const u32 old = value_[slot], trust = trust_[slot];
        const bool hit = old == value;
        value_[slot] = static_cast<T>(select(mask(trust > 1), old, value));
        trust_[slot] = kNext[hit][trust];
    }

  private:
    std::array<T, std::size_t{1} << Bits> value_;
    std::array<u8, std::size_t{1} << Bits> trust_;
};

// Context for the choice between two guesses: how well proven they are and whether they agree.
inline constexpr unsigned kTrusts = 18;
FURL_INLINE unsigned trust_context(unsigned level_a, unsigned level_b, bool equal) noexcept {
    return (level_a * 3 + level_b) * 2 + equal;
}

// Codes one symbol with the average of two tables, or with one.
template <class Cursor, class A, class B>
FURL_INLINE unsigned code_mixed(Cursor& io, A& a, std::size_t i, B& b, std::size_t j,
                                unsigned symbol) noexcept {
    symbol = io.code(average(a.get(i), b.get(j)), symbol);
    a.learn(i, symbol);
    b.learn(j, symbol);
    return symbol;
}
template <class Cursor, class A>
FURL_INLINE unsigned code_single(Cursor& io, A& a, std::size_t i, unsigned symbol) noexcept {
    symbol = io.code(a.get(i), symbol);
    a.learn(i, symbol);
    return symbol;
}

// The latest `N` different values, latest use first.
template <unsigned N>
class RecentValues {
  public:
    static constexpr unsigned kClasses =
        static_cast<unsigned>(std::bit_width(N)) - 1;  // of ranks: 0-1, 2-3, 4-7, ...

    void reset() noexcept { values_.fill(~0u); }
    [[nodiscard]] u32 operator[](unsigned rank) const noexcept { return values_[rank]; }
    // Its rank, or N.
    [[nodiscard]] unsigned find(u32 value) const noexcept {
        const __m256i v = _mm256_set1_epi32(static_cast<int>(value));
        for (unsigned i = 0; i < N; i += 8) {
            const __m256i x = _mm256_load_si256(reinterpret_cast<const __m256i*>(&values_[i]));
            const unsigned m =
                static_cast<unsigned>(_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(x, v))));
            if (m) return i + static_cast<unsigned>(std::countr_zero(m));
        }
        return N;
    }
    // Moves the value at `rank` to the front. For a new value: the last rank.
    void to_front(unsigned rank, u32 value) noexcept {
        std::memmove(&values_[1], &values_[0], rank * sizeof(u32));
        values_[0] = value;
    }
    [[nodiscard]] static unsigned class_of(unsigned rank) noexcept {
        return std::max(bit_width(rank), 1u) - 1;
    }
    // Codes the bits of a rank that its class leaves open.
    template <class Cursor, class Set>
    static unsigned code_rank(Cursor& io, Set& tables, unsigned rank_class, unsigned rank) noexcept {
        if (rank_class == 0) return code_single(io, tables, 0, rank) & 1;
        const unsigned top = std::min(rank_class, 4u), rest = rank_class - top;
        unsigned v =
            code_single(io, tables, rank_class, rank >> rest & ((1u << top) - 1)) & ((1u << top) - 1);
        if (rest) v = v << rest | io.raw(rank & ((1u << rest) - 1), rest);
        return 1u << rank_class | v;
    }

  private:
    static_assert(N % 8 == 0 && std::has_single_bit(N));
    alignas(32) std::array<u32, N> values_;
};

// -------------------------------------------------------------------------------------------------
// One-byte displacements and immediates
// -------------------------------------------------------------------------------------------------

// The first symbol for a byte: which guess is right, or its high digit. The three least likely digits share
// a symbol and are told apart by another one.
namespace byte_symbol {
inline constexpr unsigned kGuessA = 0, kGuessB = 1, kRare = 15;
inline constexpr u8 kOfDigit[16] = {2, 3, 4, 5, 6, 7, 8, 9, 15, 15, 15, 14, 13, 12, 11, 10};
inline constexpr u8 kDigitOf[16] = {0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 15, 14, 13, 12, 11, 8};
}  // namespace byte_symbol

enum class ByteKind { displacement, immediate };

template <ByteKind K>
struct ByteTables {
    static constexpr unsigned kNear = 16, kKinds = K == ByteKind::displacement ? 16 : 32;
    NibbleSet<kNear * kTrusts> by_value;  // first symbol by trust and a previous value
    NibbleSet<kKinds * kTrusts> by_kind;  // ... by trust and register or kind of instruction
    NibbleSet<1> rare;
    NibbleSet<(K == ByteKind::displacement ? 8 : 32) * 16> low_by_kind;
    NibbleSet<16 * 16> low_by_value;
};

template <ByteKind K>
class ByteField {
  public:
    static constexpr unsigned kSymbols = 3;

    void reset() noexcept {
        guess_a_.reset();
        guess_b_.reset();
        last_.fill(0);
    }

    template <class Port>
    void run(Port& port, ByteTables<K>& tables, const Chunk& chunk, std::span<const Ref> refs) {
        auto io = port.open(refs.size() * kSymbols);
        for (const Ref& ref : refs) {
            const Head head(chunk, ref);
            // The register that the field belongs to: the base of a memory operand, or the operand.
            const unsigned slot = (head.last() & 7) | unsigned{head.rex_b} << 3;
            const u8 last = last_[slot];
            const u32 a = guess_a_.slot(head.bytes + (u64{last} + 1) * 0xD6E8FEB86659FD93ull);
            const u32 b =
                guess_b_.slot(K == ByteKind::displacement ? head.bytes : head.bytes * 977 + head.before);
            const u8 guess_a = guess_a_.value(a), guess_b = guess_b_.value(b);
            const unsigned trust = trust_context(guess_a_.level(a), guess_b_.level(b), guess_a == guess_b);

            u8 value = 0;
            unsigned symbol = 0;
            if constexpr (!Port::kDecode) {
                value = chunk.text[ref.text];
                symbol = value == guess_a   ? byte_symbol::kGuessA
                         : value == guess_b ? byte_symbol::kGuessB
                                            : unsigned{byte_symbol::kOfDigit[value >> 4]};
            }
            const unsigned kind = K == ByteKind::displacement ? slot : immediate_kind(head);
            const unsigned near = K == ByteKind::displacement
                                      ? last >> 4
                                      : std::min<unsigned>(guess_b, 8u + bit_width(guess_b >> 3));
            symbol = code_mixed(io, tables.by_value, near * kTrusts + trust, tables.by_kind,
                                kind * kTrusts + trust, symbol);
            if (symbol <= byte_symbol::kGuessB) {
                value = static_cast<u8>(select(mask(symbol != 0), guess_b, guess_a));
            } else {
                unsigned high = byte_symbol::kDigitOf[symbol];
                if (symbol == byte_symbol::kRare) [[unlikely]]
                    high = 8 + (code_single(io, tables.rare, 0, (value >> 4) - 8u) & 7);
                const unsigned c1 =
                    K == ByteKind::displacement ? operand_size(head) * 16 + (last & 15) : kind * 16 + high;
                const unsigned c2 =
                    K == ByteKind::displacement ? high * 16 + (last & 7) : high * 16 + (guess_b & 15);
                value = static_cast<u8>(
                    high << 4 | code_mixed(io, tables.low_by_kind, c1, tables.low_by_value, c2, value & 15));
            }
            if constexpr (Port::kDecode) chunk.text[ref.text] = value;
            guess_a_.learn(a, value);
            guess_b_.learn(b, value);
            last_[slot] = value;
        }
        port.close(io);
    }

  private:
    // How many bytes a memory operand has, roughly: it decides how displacements are aligned.
    static FURL_INLINE unsigned operand_size(const Head& head) noexcept {
        enum : u8 { kByte, kWord, kDword, kQword, kVector, kSingle, kDouble };
        static constexpr auto kSize = [] {
            std::array<u8, 512> t{};
            for (unsigned op = 0; op < 256; ++op) {
                t[op] = op % 2 == 0 && op != 0x8D && op != 0xC0 ? kByte : kDword;
                t[256 + op] = kVector;
            }
            t[0x1B6] = t[0x1BE] = kByte;  // movzx, movsx
            t[0x1B7] = t[0x1BF] = kWord;
            return t;
        }();
        static constexpr u8 kPrefixed[4][8] = {{kByte, kWord, kDword, kQword, kVector, kSingle, kDouble, 0},
                                               {kByte, kWord, kWord, kQword, kVector, kSingle, kDouble, 0},
                                               {kByte, kWord, kDword, kQword, kSingle, kSingle, kDouble, 0},
                                               {kByte, kWord, kDword, kQword, kDouble, kSingle, kDouble, 0}};
        const unsigned size = kSize[head.op | unsigned{head.two} << 8];
        const unsigned prefix = head.before == 0x66   ? 1
                                : head.before == 0xF3 ? 2
                                : head.before == 0xF2 ? 3
                                                      : 0;
        return head.rex_w ? unsigned{kQword} : unsigned{kPrefixed[prefix][size]};
    }

    // Immediates mean very different things: sizes, shift counts, flags, characters, ...
    static FURL_INLINE unsigned immediate_kind(const Head& head) noexcept {
        enum : u8 { kByReg = 0x20 };  // add the ModRM reg field, through kReg
        static constexpr auto kKind = [] {
            std::array<u8, 512> t{};
            for (auto& e : t) e = 31;
            t[0x83] = kByReg;
            t[0xC0] = t[0xC1] = kByReg + 8;
            t[0x80] = kByReg + 16;
            t[0x1BA] = kByReg + 24;
            t[0xC6] = 18;
            t[0xF6] = 19;
            t[0xA8] = 20;
            for (unsigned op = 0x04; op < 0x40; op += 8) t[op] = 21;
            t[0x3C] = 22;
            t[0x6A] = 23;
            t[0x6B] = 24;
            for (unsigned op = 0xB0; op < 0xB8; ++op) t[op] = 25;
            t[0x170] = 26;
            t[0x171] = t[0x172] = t[0x173] = 27;
            t[0x1C2] = t[0x1C4] = t[0x1C5] = t[0x1C6] = 28;
            t[0x1A4] = t[0x1AC] = 29;
            t[0x13A] = t[0xC4] = t[0xC5] = t[0x62] = 30;
            return t;
        }();
        static constexpr u8 kReg[32] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  8,  8,  8,  9,  10, 9,  11,
                                        12, 12, 12, 12, 13, 12, 12, 14, 15, 15, 15, 15, 15, 16, 17, 17};
        const unsigned k = kKind[head.op | unsigned{head.two} << 8];
        return k < kByReg ? k : unsigned{kReg[(k - kByReg) + (head.modrm >> 3 & 7)]};
    }

    Guesses<u8, 11> guess_a_;  // same instruction, same last value for the register
    Guesses<u8, 11> guess_b_;  // same instruction
    std::array<u8, 16> last_;
};

// -------------------------------------------------------------------------------------------------
// Numbers spelled out in hexadecimal digits
// -------------------------------------------------------------------------------------------------

// Classes of 32-bit numbers by length. 0 to 8: that many digits; 8 + n: a small negative number whose
// complement has n digits (-1 counts as one digit).
FURL_INLINE unsigned number_length(u32 v) noexcept {
    const u32 negative = 0u - (v >> 31);
    const unsigned n = (bit_width((v ^ negative) | (negative & 1)) + 3) / 4;
    return n == 8 ? 8 : n + (negative & 8);
}

struct DigitTables {
    NibbleSet<64 * 17> by_like;  // length and position, digit of a similar number while all before agree
    NibbleSet<8 * 17> by_last;   // position, digit before
};

// The digits of `value`, whose length is known, from the top. `like` is a number that may resemble it.
template <class Cursor>
FURL_INLINE u32 code_digits(Cursor& io, DigitTables& tables, unsigned length, u32 value, u32 like) noexcept {
    // Where the positions of every length begin among the 64 possible pairs.
    static constexpr u8 kFirst[16] = {0, 0, 1, 3, 6, 10, 15, 21, 28, 36, 37, 39, 42, 46, 51, 57};
    const u32 flip = length > 8 ? ~0u : 0u;
    const u32 bits = value ^ flip, model = like ^ flip;
    bool tight = number_length(like) == length;
    u32 result = 0;
    unsigned previous = 16;
    for (unsigned i = length > 8 ? length - 8 : length; i-- > 0;) {
        const unsigned expected = tight ? model >> 4 * i & 15 : 16;
        const unsigned digit = code_mixed(io, tables.by_like, (kFirst[length] + i) * 17 + expected,
                                          tables.by_last, i * 17 + previous, bits >> 4 * i & 15);
        tight = tight && digit == expected;
        previous = digit;
        result = result << 4 | digit;
    }
    return result ^ flip;
}
inline constexpr unsigned kMaxDigits = 8;

// -------------------------------------------------------------------------------------------------
// 32-bit displacements that are not relative to the instruction pointer
// -------------------------------------------------------------------------------------------------

// Structure members and stack slots, which programs like to visit in order.
struct DisplacementTables {
    NibbleSet<16 * kTrusts> by_kind;  // first symbol by trust, operand size and base register
    NibbleSet<16 * kTrusts> by_last;  // ... by trust and the last first symbol
    NibbleSet<8> more;
    DigitTables digits;
};

class DisplacementField {
  public:
    static constexpr unsigned kSymbols = 3 + kMaxDigits;

    void reset() noexcept {
        guess_a_.reset();
        guess_b_.reset();
        last_.fill(0);
        symbol_ = 0;
    }

    template <class Port>
    void run(Port& port, DisplacementTables& tables, const Chunk& chunk, std::span<const Ref> refs) {
        auto io = port.open(refs.size() * kSymbols);
        for (const Ref& ref : refs) {
            const Head head(chunk, ref);
            const bool sib = (head.modrm & 0xC7) == 0x84;
            const unsigned slot = (head.last() & 7) | unsigned{sib} << 3;
            const u32 last = last_[slot];
            const u32 a = guess_a_.slot(head.bytes + (u64{last} << 8 | 1) * 0xD6E8FEB86659FD93ull);
            const u32 b = guess_b_.slot(head.bytes);
            const u32 guess_a = guess_a_.value(a), guess_b = guess_b_.value(b);
            const unsigned trust = trust_context(guess_a_.level(a), guess_b_.level(b), guess_a == guess_b);

            u32 value = 0;
            unsigned symbol = 0;
            if constexpr (!Port::kDecode) {
                value = load<u32>(chunk.text + ref.text);
                symbol = value == guess_a ? kGuessA : value == guess_b ? kGuessB : describe(value, last);
            }
            const unsigned base =
                sib ? (head.last() & 7) != 4 : 2 + ((head.modrm & 7) != 5);  // rsp, other SIB, rbp, other
            const unsigned size = head.rex_w ? 3 : head.two ? 2 : (head.op & 1) || head.op == 0x8D;
            symbol = code_mixed(io, tables.by_kind, (size * 4 + base) * kTrusts + trust, tables.by_last,
                                symbol_ * kTrusts + trust, symbol);
            symbol_ = symbol;
            if (symbol <= kGuessB) {
                value = select(mask(symbol != 0), guess_b, guess_a);
            } else if (symbol < kNearby) {
                value = last + static_cast<u32>(kStep[symbol]);
            } else if (symbol == kNearby) {
                const i32 step = static_cast<i32>(value - last);
                const unsigned count =
                    code_single(io, tables.more, 0, static_cast<unsigned>(step < 0 ? -step : step) / 8 - 1) +
                    1;
                const bool down = code_single(io, tables.more, 1, step < 0);
                value = down ? last - 8 * count : last + 8 * count;
            } else {
                unsigned length = kLength[symbol];
                if (kLengths[symbol] > 1)
                    length +=
                        code_single(io, tables.more, symbol - kNearby + 1, number_length(value) - length);
                length = std::min(length, 15u);
                value = code_digits(io, tables.digits, length, value, guess_b);
            }
            if constexpr (Port::kDecode) store(chunk.text + ref.text, value);
            guess_a_.learn(a, value);
            guess_b_.learn(b, value);
            last_[slot] = value;
        }
        port.close(io);
    }

  private:
    // The first symbol: a guess, a step from the last displacement with this base, or a class of lengths.
    enum : unsigned { kGuessA, kGuessB, kNearby = 9 };
    static constexpr i32 kStep[9] = {0, 0, 0, 8, -8, 16, -16, 4, -4};
    static constexpr u8 kLength[16] = {0, 0, 0, 0, 0, 0, 0, 0,
                                       0, 0, 2, 3, 4, 5, 9, 0};  // shortest of the class
    static constexpr u8 kLengths[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 4, 7, 2};  // how many

    static unsigned describe(u32 value, u32 last) noexcept {
        const i32 step = static_cast<i32>(value - last);
        for (unsigned s = 2; s < kNearby; ++s) {
            if (step == kStep[s]) return s;
        }
        if (step >= -128 && step <= 128 && step % 8 == 0) return kNearby;
        static constexpr u8 kSymbol[16] = {15, 15, 10, 11, 12, 13, 13, 13, 13, 14, 14, 14, 14, 14, 14, 14};
        return kSymbol[number_length(value)];
    }

    Guesses<u32, 10> guess_a_;  // same instruction, same last value for the base
    Guesses<u32, 10> guess_b_;  // same instruction
    std::array<u32, 16> last_;
    unsigned symbol_;
};

// -------------------------------------------------------------------------------------------------
// 32-bit immediates
// -------------------------------------------------------------------------------------------------

struct ImmediateTables {
    NibbleSet<26 * kTrusts> by_kind;      // first symbol by trust and kind of instruction
    NibbleSet<16 * 2 * kTrusts> by_last;  // ... by trust and the length of the last immediate
    NibbleSet<3> more;
    DigitTables digits;
};

class ImmediateField {
  public:
    static constexpr unsigned kSymbols = 2 + kMaxDigits;

    void reset() noexcept {
        guess_a_.reset();
        guess_b_.reset();
        last_.fill(0);
        large_.fill(0);
    }

    template <class Port>
    void run(Port& port, ImmediateTables& tables, const Chunk& chunk, std::span<const Ref> refs) {
        auto io = port.open(refs.size() * kSymbols);
        for (const Ref& ref : refs) {
            const Head head(chunk, ref);
            const unsigned slot = head.last() & 7;
            const u32 last = last_[slot];
            const u32 a = guess_a_.slot(head.bytes + (u64{last} << 8 | 2) * 0xD6E8FEB86659FD93ull);
            const u32 b = guess_b_.slot(head.tail);
            const u32 guess_a = guess_a_.value(a), guess_b = guess_b_.value(b);
            const unsigned trust = trust_context(guess_a_.level(a), guess_b_.level(b), guess_a == guess_b);

            u32 value = 0;
            unsigned symbol = 0, rank = 0;
            if constexpr (!Port::kDecode) {
                value = load<u32>(chunk.text + ref.text);
                if (value == guess_a)
                    symbol = kGuessA;
                else if (value == guess_b)
                    symbol = kGuessB;
                else if (is_large(value) && (rank = find(value)) < large_.size())
                    symbol = kLarge;
                else
                    symbol = value == last ? unsigned{kLast} : unsigned{kSymbol[number_length(value)]};
            }
            const unsigned c2 = (number_length(last) * 2 + (guess_a == last)) * kTrusts + trust;
            symbol = code_mixed(io, tables.by_kind, kind(head) * kTrusts + trust, tables.by_last, c2, symbol);
            if (symbol <= kGuessB) {
                value = select(mask(symbol != 0), guess_b, guess_a);
            } else if (symbol == kLast) {
                value = last;
            } else if (symbol == kLarge) {
                rank = code_single(io, tables.more, 0, rank);
                value = large_[rank];
            } else {
                unsigned length = kLength[symbol];
                if (symbol == kLong)
                    length += code_single(io, tables.more, 1, number_length(value) - length) & 1;
                if (symbol == kFarBelow)
                    length = std::min(length + code_single(io, tables.more, 2, number_length(value) - length),
                                      15u);
                value = code_digits(io, tables.digits, length, value, last);
            }
            if constexpr (Port::kDecode) store(chunk.text + ref.text, value);
            guess_a_.learn(a, value);
            guess_b_.learn(b, value);
            last_[slot] = value;
            if (is_large(value)) remember(symbol == kLarge ? rank : find(value), value);
        }
        port.close(io);
    }

  private:
    // The first symbol: a guess, one of the recent large numbers (error codes, flags, ...), the last value
    // for the register, or a length.
    enum : unsigned { kGuessA, kGuessB, kLong = 8, kFarBelow = 13, kLarge = 14, kLast = 15 };
    static constexpr u8 kSymbol[16] = {7, 2, 3, 4, 5, 6, 8, 8, 9, 10, 11, 12, 13, 13, 13, 13};
    static constexpr u8 kLength[16] = {0, 0, 1, 2, 3, 4, 5, 0, 6, 8, 9, 10, 11, 12, 0, 0};

    static FURL_INLINE bool is_large(u32 v) noexcept { return v + 0x8000 >= 0x10000; }
    [[nodiscard]] unsigned find(u32 value) const noexcept {
        return static_cast<unsigned>(std::find(large_.begin(), large_.end(), value) - large_.begin());
    }
    void remember(unsigned rank, u32 value) noexcept {
        for (unsigned i = std::min<unsigned>(rank, static_cast<unsigned>(large_.size()) - 1); i > 0; --i)
            large_[i] = large_[i - 1];
        large_[0] = value;
    }

    static FURL_INLINE unsigned kind(const Head& head) noexcept {
        enum : u8 { kByReg = 32 };
        static constexpr auto kKind = [] {
            std::array<u8, 256> t{};
            for (auto& e : t) e = 25;
            for (unsigned r = 0; r < 8; ++r) t[0xB8 + r] = static_cast<u8>(r);  // mov reg, imm
            t[0x68] = 8;
            t[0xA9] = 9;
            for (unsigned op = 0x05; op < 0x40; op += 8) t[op] = 13;
            t[0x3D] = 10;
            t[0x25] = 11;
            t[0x0D] = 12;
            t[0xC7] = 14;
            t[0xF7] = 15;
            t[0x81] = kByReg;
            t[0x69] = 24;
            return t;
        }();
        const unsigned k = kKind[head.op];
        return k == kByReg ? 16u + (head.modrm >> 3 & 7) : k;
    }

    Guesses<u32, 10> guess_a_;  // same instruction, same last value for the register
    Guesses<u32, 10> guess_b_;  // same code just before
    std::array<u32, 8> last_;
    std::array<u32, 16> large_;
};

// -------------------------------------------------------------------------------------------------
// Jumps
// -------------------------------------------------------------------------------------------------

struct JumpTables {
    static constexpr unsigned kKinds = 14;
    NibbleSet<4 * 16> kind_by_waiting;       // type of jump, distance to the target used last
    NibbleSet<4 * kKinds * 6> kind_by_past;  // type of jump, the kinds of the two before
    NibbleSet<256> ahead_by_condition;       // condition, instruction behind the jump
    NibbleSet<256> ahead_by_code;            // instructions in front of and behind the jump
    NibbleSet<16> waiting;
    NibbleSet<8> after;
    NibbleSet<2 * kKinds * 6> again;
    NibbleSet<16 * 16> back_to;
    NibbleSet<16> back;
    NibbleSet<2 * 16> far_ahead;
    NibbleSet<2> far_back;
    NibbleSet<2 * 16> top;
    NibbleSet<2> byte;
};

// The jumps of a chunk, short and near together, in the order of the code. Targets are counted in tokens,
// not bytes, and relative to what is known about the control flow: targets of earlier jumps that are still
// ahead, code that can only be reached by a jump, the place that the current piece of code was entered from.
class JumpField {
  public:
    static constexpr unsigned kSymbols = 4;

    void reset() noexcept {
        waiting_.fill(0);
        source_.fill(0);
        back_.fill(0);
    }

    // `far(ref)` handles a jump that leaves the chunk: its field is an address, coded like that of a call.
    template <class Port, class Far>
    void run(Port& port, JumpTables& tables, const Chunk& chunk, std::span<const Ref> refs, Far&& far) {
        auto io = port.open(refs.size() * kSymbols);
        waiting_count_ = back_count_ = 0;
        origin_ = origin_at_ = 0;
        unsigned after = 0;  // first entry of chunk.after behind the current jump
        unsigned past = 0, past2 = 0;
        for (const Ref& ref : refs) {
            const unsigned from = ref.token;
            const u8 op = chunk.text[ref.text - 1];
            const unsigned next = chunk.start[from + 1];
            const bool near = next - ref.text == 4;
            const unsigned type = op == 0xE9   ? 2
                                  : op == 0xEB ? 3
                                               : near;  // short or near condition, near or short jmp
            while (after < chunk.after_count && chunk.after[after] <= from) ++after;
            arrive(from);

            // A near jump that could have been a short one is unusual, so near ones start counting at the
            // first token out of reach of a short one.
            unsigned base = from + 1, base_after = after;
            if (near) {
                while (base < chunk.count && chunk.start[base] <= next + 127) ++base;
                while (base_after < chunk.after_count && chunk.after[base_after] < base) ++base_after;
            }

            Step step{};
            unsigned to = 0;
            if constexpr (!Port::kDecode) {
                const i32 distance =
                    near ? load<i32>(chunk.text + ref.text) : static_cast<i8>(chunk.text[ref.text]);
                step = plan(chunk, from, next, distance, near, base, base_after, to);
            }
            const unsigned expected = waiting_count_ ? std::min(1 + bit_width(waiting_[0] - from), 15u) : 0;
            const unsigned kinds = past * 6 + past2;
            step.kind = static_cast<Kind>(code_mixed(io, tables.kind_by_waiting, type * 16 + expected,
                                                     tables.kind_by_past,
                                                     type * JumpTables::kKinds * 6 + kinds, step.kind));
            if (step.kind >= kKinds) [[unlikely]]
                step.kind = kFar;  // only in damaged data
            switch (step.kind) {
                case kWaiting2:
                    step.value =
                        code_single(io, tables.waiting, waiting_count_ - (waiting_count_ == 16), step.value);
                    break;
                case kAfter2:
                    step.value =
                        code_single(io, tables.after, std::min(waiting_count_, 3u) * 2 + near, step.value);
                    break;
                case kAhead: {
                    const unsigned before = flavor(chunk, from - (from != 0)),
                                   behind = flavor(chunk, from + 1);
                    const unsigned condition = type < 2 ? op & 15 : 0;
                    step.value = code_mixed(io, tables.ahead_by_condition, condition * 16 + behind,
                                            tables.ahead_by_code, before * 16 + behind, step.value);
                    break;
                }
                case kBackAgain:
                    step.value =
                        code_single(io, tables.again, near * JumpTables::kKinds * 6 + kinds, step.value);
                    break;
                case kReturn: {
                    const unsigned entered = std::min(bit_width(from - origin_at_), 15u);
                    step.value = code_single(io, tables.back_to,
                                             entered * 16 + flavor(chunk, from - (from != 0)), step.value);
                    break;
                }
                case kBack:
                    step.value = code_single(io, tables.back, flavor(chunk, from - (from != 0)), step.value);
                    break;
                case kAheadFar:
                    step.value =
                        number(io, tables.far_ahead, near * 16 + expected, tables.top, 0, step.value);
                    break;
                case kBackFar:
                    step.value = number(io, tables.far_back, near, tables.top, 16, step.value);
                    break;
                case kShort: {
                    const unsigned high = code_single(io, tables.byte, 0, step.value >> 4 & 15);
                    step.value = high << 4 | code_single(io, tables.byte, 1, step.value & 15);
                    break;
                }
                default:
                    break;
            }
            static constexpr u8 kFamily[kKinds] = {0, 0, 0, 1, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5};
            past2 = kFamily[std::exchange(past, step.kind)];

            if (step.kind == kFar) {
                far(ref);
                continue;
            }
            if constexpr (Port::kDecode) {
                i32 distance = static_cast<i8>(step.value);
                if (step.kind != kShort) {
                    to = std::min(resolve(chunk, from, step, base, base_after), chunk.count);
                    distance = static_cast<i32>(chunk.start[to]) - static_cast<i32>(next);
                }
                if (near)
                    store(chunk.text + ref.text, distance);
                else
                    chunk.text[ref.text] = static_cast<u8>(distance);
            }
            if (step.kind == kShort) continue;
            if (to > from)
                wait_for(to, from);
            else if (step.kind == kBackAgain)
                again(step.value);
            else
                remember(to);
        }
        port.close(io);
    }

  private:
    enum Kind : unsigned {
        kWaiting0,  // the target of the latest jump that is still ahead
        kWaiting1,  // the one before
        kWaiting2,  // value: 2 less than which one
        kAfter0,    // the next token that needs a jump to be reached
        kAfter1,
        kAfter2,
        kAhead,  // value: tokens ahead
        kAheadFar,
        kBackAgain,  // value: which recent backward target
        kReturn,     // value: tokens behind the jump that led here
        kBack,       // value: tokens back
        kBackFar,
        kFar,    // outside the chunk
        kShort,  // value: the distance as a byte
        kKinds
    };
    static_assert(kKinds == JumpTables::kKinds);
    struct Step {
        Kind kind;
        unsigned value;
    };
    static constexpr unsigned kWaitingMax = 16, kBackMax = 16;

    // What kind of instruction token i is, in sixteen classes.
    static FURL_INLINE unsigned flavor(const Chunk& chunk, unsigned i) noexcept {
        static constexpr auto kFlavor = [] {
            std::array<u8, 256> t{};
            for (unsigned op = 0; op < 256; ++op) {
                t[op] = op == 0x8B || op == 0x8A                                                           ? 0
                        : op == 0x89 || op == 0x88                                                         ? 1
                        : op == 0x8D                                                                       ? 2
                        : op == 0xE8                                                                       ? 3
                        : op == 0xEB || op == 0xE9                                                         ? 4
                        : op >> 4 == 7                                                                     ? 5
                        : op == 0x0F                                                                       ? 6
                        : op >= 0x80 && op <= 0x83                                                         ? 7
                        : op == 0x84 || op == 0x85 || op == 0xF6 || op == 0xF7 || op == 0xA8 || op == 0xA9 ? 8
                        : (op & 0xF8) == 0x38                                                              ? 9
                        : op < 0x40                ? 10
                        : op == 0xC6 || op == 0xC7 ? 11
                        : op >> 4 == 11            ? 12
                        : op == 0xFE || op == 0xFF ? 13
                        : op >> 4 == 5             ? 14
                                                   : 15;
            }
            return t;
        }();
        if (i >= chunk.count) return 15;
        const u8* const token = chunk.text + chunk.start[i];
        // In 32-bit code 40 to 4F are inc and dec, which are flavours of their own in effect.
        return kFlavor[(token[0] & 0xF0) == 0x40 && chunk.start[i + 1] - chunk.start[i] > 1 ? token[1]
                                                                                            : token[0]];
    }

    // Drops the waiting targets that have been reached and notes where the latest of them was entered from.
    void arrive(unsigned token) noexcept {
        unsigned kept = 0;
        for (unsigned i = 0; i < waiting_count_; ++i) {
            if (waiting_[i] <= token) {
                if (waiting_[i] >= origin_at_) origin_at_ = waiting_[i], origin_ = source_[i];
            } else {
                waiting_[kept] = waiting_[i];
                source_[kept++] = source_[i];
            }
        }
        waiting_count_ = kept;
    }
    void wait_for(unsigned to, unsigned from) noexcept {
        unsigned i = 0;
        while (i < waiting_count_ && waiting_[i] != to) ++i;
        const u16 source = i < waiting_count_ ? source_[i] : static_cast<u16>(from);
        if (i == waiting_count_ && waiting_count_ < kWaitingMax) ++waiting_count_;
        for (i = std::min(i, kWaitingMax - 1); i > 0; --i)
            waiting_[i] = waiting_[i - 1], source_[i] = source_[i - 1];
        waiting_[0] = static_cast<u16>(to);
        source_[0] = source;
    }
    void remember(unsigned to) noexcept {
        if (back_count_ < kBackMax) ++back_count_;
        for (unsigned i = back_count_ - 1; i > 0; --i) back_[i] = back_[i - 1];
        back_[0] = static_cast<u16>(to);
    }
    void again(unsigned i) noexcept {
        const u16 to = back_[i];
        for (; i > 0; --i) back_[i] = back_[i - 1];
        back_[0] = to;
    }

    // Encoder: how to describe a jump.
    Step plan(const Chunk& chunk, unsigned from, unsigned next, i32 distance, bool near, unsigned base,
              unsigned base_after, unsigned& to) const noexcept {
        const i64 target = i64{next} + distance;
        const Step out = near ? Step{kFar, 0} : Step{kShort, static_cast<u8>(distance)};
        if (near && distance >= -128 && distance < 128) return {kShort, static_cast<u8>(distance)};
        if (target < 0 || target > chunk.start[chunk.count]) return out;
        const u16* found =
            std::lower_bound(chunk.start, chunk.start + chunk.count + 1, static_cast<u16>(target));
        if (*found != target) return out;
        to = static_cast<unsigned>(found - chunk.start);
        if (to > from) {
            for (unsigned i = 0; i < waiting_count_; ++i) {
                if (waiting_[i] == to)
                    return i < 2 ? Step{static_cast<Kind>(kWaiting0 + i), 0} : Step{kWaiting2, i - 2};
            }
            for (unsigned i = base_after; i < chunk.after_count && i < base_after + 18; ++i) {
                if (chunk.after[i] < to) continue;
                if (chunk.after[i] > to) break;
                const unsigned n = i - base_after;
                return n < 2 ? Step{static_cast<Kind>(kAfter0 + n), 0} : Step{kAfter2, n - 2};
            }
            const unsigned n = to - base;
            return n < 16 ? Step{kAhead, n} : Step{kAheadFar, n - 16};
        }
        for (unsigned i = 0; i < back_count_; ++i) {
            if (back_[i] == to) return {kBackAgain, i};
        }
        if (to > origin_ && to - origin_ <= 16) return {kReturn, to - origin_ - 1};
        const unsigned n = from - to;
        return n < 16 ? Step{kBack, n} : Step{kBackFar, n - 16};
    }

    // Decoder: the token meant by `step`. The result can be nonsense for damaged input, but everything that
    // is indexed here is checked.
    unsigned resolve(const Chunk& chunk, unsigned from, Step step, unsigned base,
                     unsigned base_after) const noexcept {
        const auto after = [&](unsigned n) {
            const unsigned i = base_after + n;
            return i < chunk.after_count ? unsigned{chunk.after[i]} : chunk.count;
        };
        const auto waiting = [&](unsigned i) {
            return i < waiting_count_ ? unsigned{waiting_[i]} : chunk.count;
        };
        switch (step.kind) {
            case kWaiting0:
                return waiting(0);
            case kWaiting1:
                return waiting(1);
            case kWaiting2:
                return waiting(step.value + 2);
            case kAfter0:
                return after(0);
            case kAfter1:
                return after(1);
            case kAfter2:
                return after(step.value + 2);
            case kAhead:
                return base + step.value;
            case kAheadFar:
                return base + 16 + step.value;
            case kBackAgain:
                return back_[step.value & (kBackMax - 1)];
            case kReturn:
                return origin_ + 1u + step.value;
            case kBack:
                return from - std::min(step.value, from);
            case kBackFar:
                return from - std::min(step.value + 16, from);
            default:
                return chunk.count;
        }
    }

    // A number below 2^15 - 1: its width, the next three bits, the rest.
    template <class Cursor, class Widths, class Tops>
    static unsigned number(Cursor& io, Widths& widths, unsigned c, Tops& tops, unsigned t,
                           unsigned value) noexcept {
        const unsigned plus = value + 1;
        const unsigned width = code_single(io, widths, c, bit_width(plus) - 1);
        if (width == 0) return 0;
        const unsigned top = std::min(width, 3u), rest = width - top;
        unsigned v = code_single(io, tops, t + width, plus >> rest & ((1u << top) - 1));
        v |= 1u << top;
        if (rest) v = v << rest | io.raw(plus & ((1u << rest) - 1), rest);
        return v - 1;
    }

    std::array<u16, kWaitingMax> waiting_, source_;  // forward targets not reached yet, latest use first
    std::array<u16, kBackMax> back_;                 // recent backward targets, latest use first
    unsigned waiting_count_, back_count_;
    unsigned origin_, origin_at_;
};

// -------------------------------------------------------------------------------------------------
// Addresses: calls, far jumps, [rip + x]
// -------------------------------------------------------------------------------------------------

// What an address refers to: a function, by its number in the image, or a plain address below 2^31.
// Anything else is coded as kRawTarget and then 32 plain bits.
using Target = u32;
inline constexpr Target kFunctionTarget = 1u << 31;
inline constexpr Target kRawTarget = ~0u;

enum class AddressKind { code, data };

// A place in the code that holds an address.
struct Site {
    static constexpr unsigned kSlotBits = 11;

    u32 function;        // number of the function it is in
    u16 slot_a, slot_c;  // where the guesses for the code before it are
    u8 group;            // kind of instruction, below AddressTables<K>::kGroups

    Site() = default;
    // Two contexts from the code before the address: more and less of it.
    Site(u64 context_a, u64 context_c, unsigned instruction, u32 in_function) noexcept
        : function(in_function),
          slot_a(static_cast<u16>(hash(context_a, kSlotBits))),
          slot_c(static_cast<u16>(hash(context_c, kSlotBits))),
          group(static_cast<u8>(instruction)) {}
};

template <AddressKind K>
struct AddressTables {
    static constexpr unsigned kGroups = K == AddressKind::code ? 3 : 8;
    static constexpr unsigned kTrusts = 27 * 5;
    static constexpr unsigned kLast = 8;    // classes of choices
    NibbleSet<kGroups * kTrusts> by_group;  // choice by trust and kind of instruction
    NibbleSet<kLast * 9 * 5> by_last;       // ... by trust and the last choice
    NibbleSet<16> rank;
    NibbleSet<kGroups * 8> area_by_group;  // kind of instruction, how the last new address was coded
    NibbleSet<kGroups * kLast> area_by_last;
    NibbleSet<8 * kGroups> width_by_area;
    NibbleSet<2 * kGroups> width_by_group;
    NibbleSet<8> wide;
    NibbleSet<2 * 32> top;
    NibbleSet<kGroups> low;
    NibbleSet<3> spelled;
};

template <AddressKind K>
class AddressField {
  public:
    static constexpr unsigned kSymbols = 12;  // most symbols per address

    void reset() noexcept {
        guess_a_.reset();
        guess_b_.reset();
        guess_c_.reset();
        recent_.reset();
        areas_.fill(0);
        previous_ = 0;
        last_choice_ = 0;
        last_way_ = 0;
    }

    template <class Cursor>
    FURL_INLINE Target code(Cursor& io, AddressTables<K>& tables, const Site& site, Target value) {
        const u32 a = site.slot_a;
        const u32 b = guess_b_.slot(u64{previous_} * 8 + site.group + 1);
        const u32 c = site.slot_c;
        const u32 guess[3] = {guess_a_.value(a), guess_b_.value(b), guess_c_.value(c)};
        // Which guesses are equal: none, a = b, a = c, b = c, all.
        static constexpr u8 kSame[8] = {0, 1, 2, 4, 3, 4, 4, 4};
        const unsigned same = kSame[u32{guess[0] == guess[1]} | u32{guess[0] == guess[2]} << 1 |
                                    u32{guess[1] == guess[2]} << 2];
        const unsigned ab = guess_a_.level(a) * 3 + guess_b_.level(b);
        const unsigned c1 = ((site.group * 9 + ab) * 3 + guess_c_.level(c)) * 5 + same,
                       c2 = (last_choice_ * 9 + ab) * 5 + same;

        unsigned choice = 0, rank = 0;
        if constexpr (!Cursor::kDecode) {
            choice = value == guess[0] ? 0 : value == guess[1] ? 1 : value == guess[2] ? 2 : 3;
            if (choice == 3) {
                rank = recent_.find(value);
                choice = rank < kRecent            ? kRecent0 + recent_.class_of(rank)
                         : value == kRawTarget     ? unsigned{kRaw}
                         : value & kFunctionTarget ? unsigned{kFunction}
                                                   : unsigned{kPlain};
            }
        }
        choice = code_mixed(io, tables.by_group, c1, tables.by_last, c2, choice);
        if (choice < kRecent0) {
            value = guess[choice];
        } else {
            // Only values that the guesses missed go through the list of recent ones.
            if (choice < kFunction) {
                rank = recent_.code_rank(io, tables.rank, choice - kRecent0, rank);
                value = recent_[rank];
            } else {
                rank = kRecent - 1;
                value = choice == kFunction ? function(io, tables, value, site)
                        : choice == kPlain  ? plain(io, tables, value, site)
                                            : kRawTarget;
            }
            recent_.to_front(rank, value);
        }
        guess_a_.learn(a, value);
        guess_b_.learn(b, value);
        guess_c_.learn(c, value);
        previous_ = value;
        static constexpr u8 kClass[16] = {0, 1, 2, 3, 3, 3, 4, 4, 4, 5, 5, 5, 5, 6, 7, 7};
        last_choice_ = kClass[choice];
        return value;
    }

  private:
    static constexpr unsigned kRecent = 1024;
    static constexpr unsigned kAreas = 14, kNoArea = 15;
    static constexpr unsigned kUnit =
        K == AddressKind::code ? 2 : 3;      // functions and data are mostly aligned
    static constexpr u32 kReach = 1u << 12;  // in units
    // Three guesses, classes of ranks in the list of recent addresses (0-1, 2-3, 4-7, ...), new addresses.
    enum : unsigned { kRecent0 = 3, kFunction = kRecent0 + RecentValues<kRecent>::kClasses, kPlain, kRaw };

    template <class Cursor>
    Target function(Cursor& io, AddressTables<K>& tables, Target value, const Site& site) {
        const i32 d =
            offset(io, tables, static_cast<i32>((value & ~kFunctionTarget) - site.function), 0, site.group);
        last_way_ = 1;
        return kFunctionTarget | ((site.function + static_cast<u32>(d)) & (kFunctionTarget / 2 - 1));
    }

    // An address near one of the areas used lately, or spelled out.
    template <class Cursor>
    Target plain(Cursor& io, AddressTables<K>& tables, Target value, const Site& site) {
        const u32 high = value >> kUnit;
        unsigned area = 0;
        if constexpr (!Cursor::kDecode) {
            while (area < kAreas && high - areas_[area] + kReach >= 2 * kReach) ++area;
            if (area == kAreas) area = kNoArea;
        }
        area = code_mixed(io, tables.area_by_group, site.group * 8 + last_way_, tables.area_by_last,
                          site.group * AddressTables<K>::kLast + last_choice_, area);
        const unsigned low =
            code_single(io, tables.low, site.group, value & ((1u << kUnit) - 1)) & ((1u << kUnit) - 1);
        u32 to;
        if (area == kNoArea) {
            to = spelled(io, tables, high);
            area = kAreas - 1;
            last_way_ = 0;
        } else {
            area = std::min(area, kAreas - 1);
            last_way_ = 2 + std::min(area, 3u);
            to = areas_[area] + static_cast<u32>(offset(io, tables, static_cast<i32>(high - areas_[area]),
                                                        1 + std::min(area, 3u), site.group));
        }
        std::memmove(&areas_[1], &areas_[0], area * sizeof(u32));
        areas_[0] = to;
        return (to << kUnit | low) & ~kFunctionTarget;
    }

    // Signed distance: sign and width in one symbol, then the bits below the leading one. `from`: 0 for
    // function numbers, otherwise 1 + the area.
    template <class Cursor>
    i32 offset(Cursor& io, AddressTables<K>& tables, i32 value, unsigned from, unsigned group) {
        const u32 size = value < 0 ? 0u - static_cast<u32>(value) : static_cast<u32>(value);
        unsigned width = bit_width(size), negative = value < 0;
        unsigned s = width == 0 ? 0 : width < 8 ? 2 * width - 1 + negative : 15;
        s = code_mixed(io, tables.width_by_area, from * AddressTables<K>::kGroups + group,
                       tables.width_by_group, (from != 0) * AddressTables<K>::kGroups + group, s);
        if (s == 0) return 0;
        if (s < 15) {
            width = (s + 1) / 2;
            negative = (s + 1) & 1;
        } else {
            width = 8 + code_single(io, tables.wide, from, width - 8);
            negative = io.raw(negative, 1);
        }
        u32 v = 1;
        if (width > 1) {
            const unsigned top = std::min(width - 1, 3u), rest = width - 1 - top;
            v = 1u << top |
                code_single(io, tables.top, (from != 0) * 32 + width, size >> rest & ((1u << top) - 1));
            if (rest > 12) v = v << (rest - 12) | io.raw(size >> 12 & ((1u << (rest - 12)) - 1), rest - 12);
            const unsigned last = std::min(rest, 12u);
            if (last) v = v << last | io.raw(size & ((1u << last) - 1), last);
        }
        return static_cast<i32>(negative ? 0u - v : v);
    }

    // 29 bits from the top; the leading ones are often the same.
    template <class Cursor>
    static u32 spelled(Cursor& io, AddressTables<K>& tables, u32 value) {
        u32 v = code_single(io, tables.spelled, 0, value >> 25 & 15);
        v = v << 4 | code_single(io, tables.spelled, 1, value >> 21 & 15);
        v = v << 4 | code_single(io, tables.spelled, 2, value >> 17 & 15);
        v = v << 8 | io.raw(value >> 9 & 0xFF, 8);
        return v << 9 | io.raw(value & 0x1FF, 9);
    }

    Guesses<u32, Site::kSlotBits> guess_a_;  // the same code before it
    Guesses<u32, 11> guess_b_;               // the same previous address
    Guesses<u32, Site::kSlotBits> guess_c_;  // less of the code before it
    RecentValues<kRecent> recent_;
    std::array<u32, kAreas> areas_;  // new addresses in the units, latest first
    u32 previous_;
    unsigned last_choice_;  // its class
    unsigned last_way_;     // how the last new address was coded: 0 spelled out, 1 as a function, 2 + area
};

// -------------------------------------------------------------------------------------------------
// Padding
// -------------------------------------------------------------------------------------------------

struct PadTables {
    NibbleSet<64> rule;
    NibbleSet<4> size;
};

// Length of a run of int3 bytes. Compilers fill up to an aligned address, often leaving room for a hot patch.
class PadField {
  public:
    static constexpr unsigned kMaxRun = 0x7FFF;
    static constexpr unsigned kSymbols = 5;

    void reset() noexcept { previous_ = 0; }

    // `after`: first byte of the token before the run. 1 <= run <= kMaxRun.
    template <class Cursor>
    unsigned code(Cursor& io, PadTables& tables, u32 address, u8 after, unsigned run) {
        const unsigned c = after == 0xC3 ? 0 : after == 0xE9 || after == 0xEB ? 1 : after == 0xE8 ? 2 : 3;
        unsigned rule = 0;
        if constexpr (!Cursor::kDecode) {
            while (rule < kSpelled && length(rule, address) != run) ++rule;
        }
        rule = code_single(io, tables.rule, c * 16 + previous_, rule);
        previous_ = rule;
        if (rule < kSpelled) return length(rule, address);
        unsigned v = 0;
        for (unsigned i = 0; i < 4; ++i)
            v = v << 4 | code_single(io, tables.size, i, run >> (12 - 4 * i) & 15);
        return v;
    }

  private:
    static constexpr unsigned kSpelled = 15;

    static unsigned length(unsigned rule, u32 address) noexcept {
        constexpr u8 kSpare[5] = {6, 6, 7, 7, 1}, kAlign[5] = {15, 3, 15, 3, 15};
        if (rule < 5) return ((address + kSpare[rule] + kAlign[rule]) & ~u32{kAlign[rule]}) - address;
        return rule - 4;
    }

    unsigned previous_;
};

}  // namespace furl::exe::detail
