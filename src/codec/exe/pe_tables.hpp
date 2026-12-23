// Models for the tables that linkers write into PE files: the exception table (.pdata), sorted lists of code
// addresses (control flow guard), base relocations. They describe code from one end to the other, so all
// their addresses go up, and a table is coded as steps from one entry to the next. The main stream gets
// nothing.
//
// Any bytes can be coded, though only real tables get smaller. Templates over the port, like the models in
// fields.hpp.
#pragma once

#include "fields.hpp"

namespace furl::exe::detail {

// The place in a block that a table is read from or written to.
template <class Cursor>
class TableBytes {
  public:
    TableBytes(u8* at, std::size_t size) : at_(at), left_(size) {}
    [[nodiscard]] std::size_t left() const noexcept { return left_; }
    [[nodiscard]] const u8* data() const noexcept { return at_; }
    // The next value: known to the encoder, 0 in the decoder until put() writes it.
    template <class T>
    [[nodiscard]] T peek(std::size_t offset = 0) const noexcept {
        return Cursor::kDecode ? T{} : load<T>(at_ + offset);
    }
    template <class T>
    void put(T value) noexcept {
        if constexpr (Cursor::kDecode) store(at_, value);
        at_ += sizeof(T);
        left_ -= sizeof(T);
    }
    void raw(Cursor& io) {
        while (left_) put(static_cast<u8>(io.raw(peek<u8>(), 8)));
    }

  private:
    u8* at_;
    std::size_t left_;
};

// Up to 32 bits that are not worth modelling.
template <class Cursor>
u32 raw_bits(Cursor& io, u32 value, unsigned n) noexcept {
    u32 v = 0;
    for (; n > 15; n -= 15) v = v << 15 | io.raw(value >> (n - 15) & 0x7FFF, 15);
    return n ? v << n | io.raw(value & ((1u << n) - 1), n) : v;
}

// Any 32-bit number: its width with two tables, the three bits below the leading one, the rest as it is.
template <class Cursor, class A, class B, class Tops>
u32 code_number(Cursor& io, A& a, std::size_t i, B& b, std::size_t j, Tops& tops, u32 value) noexcept {
    const unsigned symbol = code_mixed(io, a, i, b, j, std::min(bit_width(value), 15u));
    const unsigned width = symbol < 15 ? symbol : 15 + std::min(io.raw(bit_width(value) - 15, 5), 17u);
    if (width < 2) return width;
    const unsigned top = std::min(width - 1, 3u), rest = width - 1 - top;
    const u32 v =
        1u << top | (code_single(io, tops, symbol, value >> rest & ((1u << top) - 1)) & ((1u << top) - 1));
    return rest ? v << rest | raw_bits(io, value & ((1u << rest) - 1), rest) : v;
}
FURL_INLINE u32 zigzag(u32 v) noexcept {
    return v << 1 ^ (0u - (v >> 31));
}
FURL_INLINE u32 unzigzag(u32 v) noexcept {
    return v >> 1 ^ (0u - (v & 1));
}

// -------------------------------------------------------------------------------------------------
// Exception table of x64: begin, end and unwind information of every function
// -------------------------------------------------------------------------------------------------

struct ExceptionTables {
    NibbleSet<8 * 16> begin_by_last;  // how the last function began, alignment of its end
    NibbleSet<16> begin_by_end;       // that alignment alone
    NibbleSet<2 * 16> begin_step;
    NibbleSet<16> gap, gap_top;
    NibbleSet<16 * 8> info_by_last;  // the last choice, how the function begins
    NibbleSet<kTrusts * 8> info_by_trust;
    NibbleSet<16> rank;
    NibbleSet<2 * 16> step;  // up or down, size of the last function
    NibbleSet<16> near_by_last;
    NibbleSet<1> near;
    NibbleSet<16> near_top;
    NibbleSet<16 * 16> size_by_info;  // the choice, size of the last function with this information
    NibbleSet<16 * 16> size_by_last;  // the choice, size of the last function
    NibbleSet<16> size_top;
};

class ExceptionTable {
  public:
    static constexpr unsigned kEntry = 12;
    static constexpr unsigned kSymbols = 28;  // most symbols per entry

    void reset() noexcept {
        guess_a_.reset();
        guess_b_.reset();
        recent_.reset();
        size_of_.fill(0);
    }

    template <class Port>
    void run(Port& port, ExceptionTables& tables, u8* data, std::size_t size) {
        auto io = port.open(size / kEntry * kSymbols + kEntry);
        TableBytes<decltype(io)> bytes(data, size);
        u32 last_end = 0, info1 = 0, info2 = 0, last_new = 0;
        unsigned last_way = 0, last_choice = 0, last_size = 0;
        while (bytes.left() >= kEntry) {
            // Where the function begins: right behind the last one, or where the padding ends.
            const u32 begin = bytes.template peek<u32>();
            const unsigned way =
                code_mixed(io, tables.begin_by_last, last_way * 16 + last_end % 16, tables.begin_by_end,
                           last_end % 16, Port::kDecode ? 0u : begins(begin, last_end)) &
                7;
            u32 start = 0;
            if (way < kSteps)
                start = aligned(way, last_end);
            else if (way == kSteps)
                start = aligned(1, last_end) + 16 * code_single(io, tables.begin_step, last_end % 16,
                                                                (begin - aligned(1, last_end)) / 16);
            else if (way == kBytes)
                start = last_end + code_single(io, tables.begin_step, 16 + last_end % 16, begin - last_end);
            else
                start = last_end + code_number(io, tables.gap, last_way, tables.gap, 8 + last_way,
                                               tables.gap_top, begin - last_end);
            bytes.put(start);

            // Unwind information. Many functions share theirs; the rest is mostly in the order of the
            // functions.
            const u32 info = bytes.template peek<u32>(4);
            const u32 a = guess_a_.slot(u64{info1} << 8 | 3),
                      b = guess_b_.slot((u64{info1} << 32 | info2) * 0xD6E8FEB86659FD93ull);
            const u32 guess_a = guess_a_.value(a), guess_b = guess_b_.value(b);
            const unsigned trust = trust_context(guess_a_.level(a), guess_b_.level(b), guess_a == guess_b);
            unsigned choice = 0, rank = 0;
            if constexpr (!Port::kDecode) {
                const u32 step = info - last_new;
                choice = info == guess_a ? 0 : info == guess_b ? 1 : 2;
                if (choice == 2) {
                    rank = recent_.find(info);
                    choice = rank < kRecent                             ? kRecent0 + recent_.class_of(rank)
                             : step % 4 == 0 && step - 4 < 64           ? unsigned{kUp}
                             : step % 4 == 0 && 0u - step - 4 < 64      ? unsigned{kDown}
                             : step % 4 == 0 && zigzag(step) < 1u << 20 ? unsigned{kNear}
                                                                        : unsigned{kFar};
                }
            }
            choice = code_mixed(io, tables.info_by_last, last_choice * 8 + way, tables.info_by_trust,
                                trust * 8 + way, choice);
            u32 to = info;
            if (choice < kRecent0) {
                to = choice ? guess_b : guess_a;
            } else {
                if (choice < kUp) {
                    rank = recent_.code_rank(io, tables.rank, choice - kRecent0, rank);
                    to = recent_[rank];
                } else {
                    rank = kRecent - 1;
                    if (choice == kUp)
                        to = last_new + 4 +
                             4 * code_single(io, tables.step, last_size, (info - last_new) / 4 - 1);
                    else if (choice == kDown)
                        to = last_new - 4 -
                             4 * code_single(io, tables.step, 16 + last_size, (last_new - info) / 4 - 1);
                    else if (choice == kNear)
                        to = last_new +
                             4 * unzigzag(code_number(
                                     io, tables.near_by_last, last_choice, tables.near, 0, tables.near_top,
                                     zigzag(static_cast<u32>(static_cast<i32>(info - last_new) >> 2))));
                    else
                        to = raw_bits(io, info, 32);
                    last_new = to;
                }
                recent_.to_front(rank, to);
            }
            guess_a_.learn(a, to);
            guess_b_.learn(b, to);

            u8& usual = size_of_[hash(to, 10)];
            const u32 length =
                code_number(io, tables.size_by_info, choice * 16 + usual, tables.size_by_last,
                            choice * 16 + last_size, tables.size_top, bytes.template peek<u32>() - start);
            last_end = start + length;
            last_size = std::min(bit_width(length), 15u);
            usual = static_cast<u8>(last_size);
            bytes.put(last_end);
            bytes.put(to);
            info2 = std::exchange(info1, to);
            last_way = way;
            last_choice = choice;
        }
        bytes.raw(io);
        port.close(io);
    }

  private:
    // How a function begins. Compilers align functions and often leave room for a hot patch in front of them.
    enum : unsigned { kSteps = 4, kBytes, kElsewhere };
    static constexpr u32 aligned(unsigned way, u32 end) noexcept {
        constexpr u8 kSpare[4] = {0, 0, 6, 6}, kAlign[4] = {0, 15, 15, 3};
        return (end + kSpare[way] + kAlign[way]) & ~u32{kAlign[way]};
    }
    static unsigned begins(u32 begin, u32 end) noexcept {
        for (unsigned way = 0; way < kSteps; ++way) {
            if (aligned(way, end) == begin) return way;
        }
        const u32 steps = begin - aligned(1, end);
        return steps % 16 == 0 && steps < 256 ? unsigned{kSteps}
               : begin - end < 16             ? unsigned{kBytes}
                                              : unsigned{kElsewhere};
    }

    // The choice for unwind information: two guesses, classes of ranks among the recent ones, a step of up to
    // 64 bytes from the last new one, a bigger step, anything.
    static constexpr unsigned kRecent = 1024;
    enum : unsigned { kRecent0 = 2, kUp = kRecent0 + RecentValues<kRecent>::kClasses, kDown, kNear, kFar };
    static_assert(kFar == 15);

    Guesses<u32, 11> guess_a_;  // what followed the last information
    Guesses<u32, 11> guess_b_;  // ... the last two
    RecentValues<kRecent> recent_;
    std::array<u8, 1024> size_of_;  // width of the size of the last function with this information
};

// -------------------------------------------------------------------------------------------------
// Sorted lists of code addresses, each followed by a byte of flags or not
// -------------------------------------------------------------------------------------------------

struct ListTables {
    NibbleSet<16> low;
    NibbleSet<16 * 16> step_by_two;  // widths of the last two steps
    NibbleSet<16> step_by_one;
    NibbleSet<16> step_top;
    NibbleSet<16 * 16> flags;
    NibbleSet<16> flags_high;
};

class AddressList {
  public:
    template <class Port>
    void run(Port& port, ListTables& tables, u8* data, std::size_t size, bool flagged) {
        const std::size_t entry = 4 + flagged;
        auto io = port.open(size / entry * 10 + entry);
        TableBytes<decltype(io)> bytes(data, size);
        u32 last = 0;
        unsigned step1 = 0, step2 = 0, flags1 = 0, flags2 = 0;
        while (bytes.left() >= entry) {
            const u32 address = bytes.template peek<u32>();
            const u32 low = code_single(io, tables.low, last % 16, address % 16);
            const u32 step = code_number(io, tables.step_by_two, step1 * 16 + step2, tables.step_by_one,
                                         step1, tables.step_top, ((address >> 4) - (last >> 4)) & 0x0FFFFFFF);
            last = ((last >> 4) + step) << 4 | low;
            bytes.put(last);
            step2 = std::exchange(step1, std::min(bit_width(step), 15u));
            if (!flagged) continue;
            const u8 flags = bytes.template peek<u8>();
            const unsigned f = code_single(io, tables.flags, flags1 * 16 + flags2, flags % 16);
            bytes.put(static_cast<u8>(code_single(io, tables.flags_high, f, flags >> 4) << 4 | f));
            flags2 = std::exchange(flags1, f);
        }
        bytes.raw(io);
        port.close(io);
    }
};

// -------------------------------------------------------------------------------------------------
// Base relocations: for every page with pointers in it a header, then their offsets in the page
// -------------------------------------------------------------------------------------------------

struct RelocationTables {
    NibbleSet<16> page, page_top;
    NibbleSet<2> type;
    NibbleSet<2 * 16 * 16> step_by_two;   // width of the pointers, the last two steps
    NibbleSet<2 * 16 * 4> step_by_place;  // ..., the last step, distance to the end of the page
    NibbleSet<2 * 16> rest;
};

class RelocationTable {
  public:
    template <class Port>
    void run(Port& port, RelocationTables& tables, u8* data, std::size_t size) {
        auto io = port.open(size * 4 + 64);
        TableBytes<decltype(io)> bytes(data, size);
        u32 last_page = 0;
        unsigned last_type = 0, last_width = 0, step1 = 0, step2 = 0;
        while (bytes.left() >= 8) {
            // Type 0 says that the rest is something else.
            unsigned type = 0;
            if constexpr (!Port::kDecode) type = check(bytes.data(), bytes.left());
            type = code_single(io, tables.type, last_type != 0, type);
            if (type == 0) break;
            const u32 page = bytes.template peek<u32>();
            const u32 pages = code_number(io, tables.page, last_width, tables.page, last_width,
                                          tables.page_top, ((page - last_page) >> 12) & 0xFFFFF);
            last_page += pages << 12;
            last_width = std::min(bit_width(pages), 15u);
            const std::size_t limit = std::min<std::size_t>(bytes.left() - 8, 2 * 4096) / 2;
            const u32 block_size = bytes.template peek<u32>(4);
            const std::size_t entries = (block_size - 8) / 2;  // encoder only
            u8* const header = const_cast<u8*>(bytes.data());
            bytes.put(last_page);
            bytes.put(u32{0});

            const unsigned wide = type == 10;
            const int unit = wide ? 8 : 4;
            int offset = -unit;
            std::size_t n = 0;
            while (true) {
                unsigned symbol = kEnd, rest = 0;
                if constexpr (!Port::kDecode) {
                    const u16 e = n < entries ? bytes.template peek<u16>() : u16{0};
                    if (e != 0) {
                        const unsigned step = static_cast<unsigned>((e & 0xFFF) - offset);
                        symbol = classify(step);
                        rest = step - kFirst[symbol];
                    }
                }
                const unsigned place = offset < 4096 - 256        ? 0
                                       : offset < 4096 - 64       ? 1
                                       : offset < 4096 - 2 * unit ? 2
                                                                  : 3;
                symbol = code_mixed(io, tables.step_by_two, (wide * 16 + step1) * 16 + step2,
                                    tables.step_by_place, (wide * 16 + step1) * 4 + place, symbol);
                step2 = std::exchange(step1, symbol);
                if (symbol >= kEnd || n >= limit) break;
                unsigned bits = kBits[symbol];
                unsigned v = 0;
                if (bits > 4) v = io.raw(rest >> 4, bits - 4) << 4, bits = 4;
                if (bits) v |= code_single(io, tables.rest, wide * 16 + symbol, rest & 15);
                offset += static_cast<int>(kFirst[symbol] + v);
                bytes.put(static_cast<u16>(type << 12 | (offset & 0xFFF)));
                ++n;
            }
            if (n % 2 != 0 && bytes.left() >= 2) bytes.put(u16{0}), ++n;
            if constexpr (Port::kDecode) store(header + 4, static_cast<u32>(8 + 2 * n));
            last_type = type;
        }
        bytes.raw(io);
        port.close(io);
    }

    // The type of pointers in a well-formed block at `p`, or 0.
    [[nodiscard]] static unsigned check(const u8* p, std::size_t left) noexcept {
        const u32 page = load<u32>(p), size = load<u32>(p + 4);
        if (page % 4096 != 0 || size % 4 != 0 || size < 12 || size > left || size > 8 + 2 * 4096) return 0;
        const unsigned type = load<u16>(p + 8) >> 12;
        if (type != 3 && type != 10) return 0;
        int last = -1;
        for (u32 at = 8; at < size; at += 2) {
            const u16 e = load<u16>(p + at);
            const int offset = e & 0xFFF;
            if (e == 0 && at == size - 2 && at > 8) break;  // padding
            if (unsigned{e} >> 12 != type || offset <= last) return 0;
            last = offset;
        }
        return type;
    }

  private:
    // Steps from one entry to the next.
    enum : unsigned { kEnd = 14 };
    static constexpr u16 kFirst[16] = {4, 8, 12, 16, 0, 9, 17, 25, 33, 49, 65, 97, 129, 257, 0, 0};
    static constexpr u8 kBits[16] = {0, 0, 0, 0, 3, 3, 3, 3, 4, 4, 5, 5, 7, 12, 0, 0};
    static unsigned classify(unsigned step) noexcept {
        if (step == 4 || step == 8 || step == 12 || step == 16) return step / 4 - 1;
        unsigned s = 4;
        while (s < 13 && step >= kFirst[s + 1]) ++s;
        return s;
    }
};

struct PeTables {
    ExceptionTables exceptions;
    ListTables lists;
    RelocationTables relocations;
};

}  // namespace furl::exe::detail
