#include "codec/deflate/inflate.hpp"

namespace furl::deflate {

// ---- input

bool BitSource::next_portion() {
    while (at_ == end_ && !ended_) {
        const ByteSpan b = read_();
        ended_ = b.empty();
        before_ += static_cast<u64>(at_ - begin_);
        begin_ = at_ = b.data();
        end_ = at_ + b.size();
    }
    return at_ != end_;
}

void BitSource::fill_slowly() {
    while (count_ <= 56 && next_portion()) {
        bits_ |= u64{*at_++} << count_;
        count_ += 8;
    }
}

ByteSpan BitSource::bytes(usize most) {
    if (count_) {  // what has been taken out of the input already
        const usize n = std::min<usize>(most, count_ / 8);
        for (usize i = 0; i < n; ++i) single_[i] = static_cast<u8>(take(8));
        return {single_.data(), n};
    }
    bits_ = 0;  // above the count there may be bits of bytes that are now taken from here
    if (!next_portion()) return {};
    const usize n = std::min(most, static_cast<usize>(end_ - at_));
    const ByteSpan b{at_, n};
    at_ += n;
    return b;
}

// ---- codes

namespace {

struct Range {
    u16 base;
    u8 bits;
};
constexpr std::array<Range, 32> kLengths{
    {{3, 0},  {4, 0},   {5, 0},   {6, 0},   {7, 0},   {8, 0},   {9, 0},   {10, 0}, {11, 1}, {13, 1}, {15, 1},
     {17, 1}, {19, 2},  {23, 2},  {27, 2},  {31, 2},  {35, 3},  {43, 3},  {51, 3}, {59, 3}, {67, 4}, {83, 4},
     {99, 4}, {115, 4}, {131, 5}, {163, 5}, {195, 5}, {227, 5}, {258, 0}, {0, 0},  {0, 0},  {0, 0}}};
constexpr std::array<Range, 32> kDistances{
    {{1, 0},     {2, 0},     {3, 0},     {4, 0},      {5, 1},      {7, 1},      {9, 2},      {13, 2},
     {17, 3},    {25, 3},    {33, 4},    {49, 4},     {65, 5},     {97, 5},     {129, 6},    {193, 6},
     {257, 7},   {385, 7},   {513, 8},   {769, 8},    {1025, 9},   {1537, 9},   {2049, 10},  {3073, 10},
     {4097, 11}, {6145, 11}, {8193, 12}, {12289, 12}, {16385, 13}, {24577, 13}, {32769, 14}, {49153, 14}}};

[[nodiscard]] constexpr u32 reversed(u32 code, u32 bits) noexcept {
    u32 r = 0;
    for (; bits; --bits, code >>= 1) r = r << 1 | (code & 1);
    return r;
}

}  // namespace

// Codes come with their first bit in the lowest place, so tables are indexed by reversed codes. Those longer
// than `primary` bits go on in further tables behind the first one.
template <usize Size>
bool Inflater::build(std::array<Entry, Size>& table, u32 primary, const u8* lengths, u32 n, bool distances) {
    std::array<u32, kLongest + 1> count{}, next{};
    for (u32 i = 0; i < n; ++i) ++count[lengths[i]];
    count[0] = 0;
    u32 code = 0, used = 0;
    u64 space = 0;  // of 2^15 that all codes take together
    for (u32 b = 1; b <= kLongest; ++b) {
        code = (code + count[b - 1]) << 1;
        next[b] = code;
        used += count[b];
        space += u64{count[b]} << (kLongest - b);
    }
    // Too many codes make no sense. Too few are allowed if there is just one, of one bit, or none at all
    // because there are no matches.
    if (space > (1u << kLongest) || (space < (1u << kLongest) && used && (used > 1 || !count[1])))
        return false;
    const Entry nothing{0, 0, kNothing};
    std::fill_n(table.begin(), usize{1} << primary, nothing);
    usize end = usize{1} << primary;  // of what is used of the table
    // the longest code with the same first bits decides on the size of a further table
    std::array<u8, 1u << kLiteralBits> longest{};
    {
        auto c = next;
        for (u32 i = 0; i < n; ++i)
            if (const u32 b = lengths[i]; b) {
                const u32 r = reversed(c[b]++, b);
                if (b > primary) {
                    u8& most = longest[r & ((1u << primary) - 1)];
                    most = std::max(most, static_cast<u8>(b));
                }
            }
    }
    for (u32 i = 0; i < n; ++i) {
        const u32 b = lengths[i];
        if (!b) continue;
        Entry e{static_cast<u16>(i), static_cast<u8>(b), kLiteral};
        if (distances) {
            e = i < (large_ ? 32u : 30u) ? Entry{kDistances[i].base, static_cast<u8>(b), kDistances[i].bits}
                                         : nothing;
        } else if (i == 256) {
            e.kind = kEnd;
        } else if (i > 256) {
            const Range r = large_ && i == 285 ? Range{3, 16} : kLengths[i - 257];
            e = r.base ? Entry{r.base, static_cast<u8>(b), r.bits} : nothing;
        }
        const u32 r = reversed(next[b]++, b);
        if (b <= primary) {
            for (usize k = r; k < usize{1} << primary; k += usize{1} << b) table[k] = e;
            continue;
        }
        const u32 low = r & ((1u << primary) - 1), more = longest[low] - primary;
        Entry& link = table[low];
        if (link.kind != kTable) {
            if (end + (usize{1} << more) > Size) return false;
            link = {static_cast<u16>(end), static_cast<u8>(more), kTable};
            std::fill_n(table.begin() + static_cast<std::ptrdiff_t>(end), usize{1} << more, nothing);
            end += usize{1} << more;
        }
        if (e.kind != kNothing) e.bits = static_cast<u8>(b - primary);
        for (usize k = r >> primary; k < usize{1} << more; k += usize{1} << (b - primary))
            table[link.value + k] = e;
    }
    return true;
}

// ---- blocks

Inflater::Inflater(BitSource& in, bool large) : in_(&in), large_(large) {
    out_.resize(kRoom + kSlack);
}

bool Inflater::begin_block() {
    if (!in_->need(3)) return false;
    last_at_ = in_->position();
    last_ = in_->take(1);
    switch (in_->take(2)) {
        case 0: {
            in_->to_byte_border();
            if (!in_->need(32)) return false;
            const u32 n = in_->take(16);
            if ((n ^ in_->take(16)) != 0xffff) return false;
            stored_left_ = n;
            state_ = State::stored;
            return true;
        }
        case 1: {
            std::array<u8, 288> lengths;
            for (u32 i = 0; i < 288; ++i) lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
            std::array<u8, 32> all;
            all.fill(5);
            state_ = State::coded;
            return build(literals_, kLiteralBits, lengths.data(), 288, false) &&
                   build(distances_, kDistanceBits, all.data(), 32, true);
        }
        case 2:
            state_ = State::coded;
            return read_codes();
        default:
            return false;
    }
}

bool Inflater::read_codes() {
    if (!in_->need(14)) return false;
    const u32 literals = in_->take(5) + 257, distances = in_->take(5) + 1, n = in_->take(4) + 4;
    if (literals > 286 || (distances > 30 && !large_)) return false;
    static constexpr std::array<u8, 19> kOrder{16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                               11, 4,  12, 3, 13, 2, 14, 1, 15};
    std::array<u8, 19> code_lengths{};
    for (u32 i = 0; i < n; ++i) {
        if (!in_->need(3)) return false;
        code_lengths[kOrder[i]] = static_cast<u8>(in_->take(3));
    }
    // these codes have seven bits at most
    std::array<u8, 128> symbol;
    symbol.fill(0xff);
    u32 code = 0, space = 0;
    for (u32 b = 1; b <= 7; ++b, code <<= 1)
        for (u32 s = 0; s < 19; ++s) {
            if (code_lengths[s] != b) continue;
            if (code >= 1u << b) return false;
            for (u32 k = reversed(code, b); k < 128; k += 1u << b) symbol[k] = static_cast<u8>(s);
            ++code;
            space += 128u >> b;
        }
    if (space != 128) return false;
    std::array<u8, 286 + 32> lengths{};
    for (u32 i = 0; i < literals + distances;) {
        in_->fill();
        const u32 s = symbol[in_->peek() & 127];
        if (s == 0xff || in_->count() < code_lengths[s]) return false;
        in_->drop(code_lengths[s]);
        if (s < 16) {
            lengths[i++] = static_cast<u8>(s);
            continue;
        }
        const u32 bits = s == 16 ? 2 : s == 17 ? 3 : 7;
        if (!in_->need(bits) || (s == 16 && i == 0)) return false;
        const u32 times = in_->take(bits) + (s == 18 ? 11 : 3);
        if (times > literals + distances - i) return false;
        const u8 v = s == 16 ? lengths[i - 1] : 0;
        for (u32 k = 0; k < times; ++k) lengths[i++] = v;
    }
    if (!lengths[256]) return false;  // the block would have no end
    return build(literals_, kLiteralBits, lengths.data(), literals, false) &&
           build(distances_, kDistanceBits, lengths.data() + literals, distances, true);
}

bool Inflater::stored() {
    while (stored_left_ && at_ < kRoom) {
        const ByteSpan b = in_->bytes(std::min(stored_left_, kRoom - at_));
        if (b.empty()) return false;
        std::memcpy(out_.data() + at_, b.data(), b.size());
        at_ += b.size();
        stored_left_ -= b.size();
    }
    if (!stored_left_) state_ = State::between;
    return true;
}

// Copies as much of a match as there is room for.
void Inflater::copy_match() {
    const usize n = std::min(match_left_, kRoom - at_);
    u8* to = out_.data() + at_;
    const u8* from = to - distance_;
    at_ += n;
    match_left_ -= n;
    if (distance_ >= 16) {  // there is slack behind the buffer
        for (usize k = 0; k < n; k += 16) store(to + k, load<__m128i>(from + k));
    } else {
        for (usize k = 0; k < n; ++k) to[k] = from[k];
    }
}

bool Inflater::coded() {
    constexpr u32 kLiteralMask = (1u << kLiteralBits) - 1, kDistanceMask = (1u << kDistanceBits) - 1;
    u8* const out = out_.data();
    while (at_ < kRoom) {
        // Up to 48 bits are needed for a length and a distance, 63 in the variant. Where the input ends they
        // are zeros, and the count shows it.
        in_->fill();
        Entry e = literals_[in_->peek() & kLiteralMask];
        if (e.kind == kTable) {
            const u32 more = e.bits;
            e = literals_[e.value + (in_->peek() >> kLiteralBits & ((1u << more) - 1))];
            if (in_->count() < kLiteralBits) return false;
            in_->drop(kLiteralBits);
        }
        if (e.kind == kNothing || in_->count() < e.bits) return false;
        in_->drop(e.bits);
        if (e.kind == kLiteral) {
            out[at_++] = static_cast<u8>(e.value);
            continue;
        }
        if (e.kind == kEnd) {
            state_ = State::between;
            return true;
        }
        if (!in_->need(e.kind)) return false;
        const usize length = usize{e.value} + in_->take(e.kind);
        in_->fill();
        Entry d = distances_[in_->peek() & kDistanceMask];
        if (d.kind == kTable) {
            const u32 more = d.bits;
            d = distances_[d.value + (in_->peek() >> kDistanceBits & ((1u << more) - 1))];
            if (in_->count() < kDistanceBits) return false;
            in_->drop(kDistanceBits);
        }
        if (d.kind == kNothing || in_->count() < u32{d.bits} + d.kind) return false;
        in_->drop(d.bits);
        distance_ = usize{d.value} + in_->take(d.kind);
        if (distance_ > at_)
            return false;  // the buffer always holds as much of what came before as is allowed
        match_left_ = length;
        copy_match();
        if (match_left_) return true;  // the buffer is full
    }
    return true;
}

std::optional<ByteSpan> Inflater::next() {
    if (at_ == kRoom) {  // what later matches can refer to stays
        std::memmove(out_.data(), out_.data() + kRoom - kWindow, kWindow);
        at_ = kWindow;
    }
    const usize from = at_;
    while (match_left_ && at_ < kRoom) copy_match();
    while (at_ < kRoom && state_ != State::done) {
        bool good = true;
        if (state_ == State::between) {
            if (last_)
                state_ = State::done;
            else
                good = begin_block();
        } else {
            good = state_ == State::stored ? stored() : coded();
        }
        if (!good) return {};
    }
    return ByteSpan{out_.data() + from, at_ - from};
}

}  // namespace furl::deflate
