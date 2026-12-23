#include "archive/index.hpp"

#include <algorithm>

#include "archive/io.hpp"
#include "codec/bwt/bwt.hpp"
#include "codec/lz/lz.hpp"
#include "codec/quick/quick.hpp"
#include "codec/samples/samples.hpp"

namespace furl::archive {

LiveMap::LiveMap(std::span<const Copy> copies, u64 raw_size) {
    u64 at = 0;
    const auto add = [&](u64 end) {
        if (end <= at) return;
        segments_.push_back({size_, at, end - at});
        size_ += end - at;
    };
    for (const Copy& c : copies) {
        add(c.to);
        at = c.to + c.size;
    }
    add(raw_size);
}
usize LiveMap::find(u64 live) const noexcept {
    const auto it = std::ranges::upper_bound(segments_, live, {}, &Segment::live);
    return it == segments_.begin() ? 0 : static_cast<usize>(it - segments_.begin()) - 1;
}
u64 LiveMap::live_at(u64 raw) const noexcept {
    const auto it = std::ranges::upper_bound(segments_, raw, {}, &Segment::raw);
    if (it == segments_.begin()) return 0;
    const Segment& s = *std::prev(it);
    return s.live + std::min(raw - s.raw, s.size);
}
u64 LiveMap::raw_at(u64 live) const noexcept {
    if (segments_.empty()) return 0;
    const Segment& s = segments_[find(live)];
    return s.raw + (live - s.live);
}
ByteSpan LiveMap::view(const u8* raw, u64 offset, u64 size, Buffer<u8>& aside) const {
    if (size == 0) return {};
    const Segment& s = segments_[find(offset)];
    const u64 skip = offset - s.live;
    if (size <= s.size - skip) return {raw + s.raw + skip, static_cast<usize>(size)};
    aside.resize(static_cast<usize>(size) + kSlack);
    u8* to = aside.data();
    each(offset, size, [&](u64 at, u64 n) {
        std::memcpy(to, raw + at, static_cast<usize>(n));
        to += n;
    });
    std::memset(to, 0, kSlack);
    return {aside.data(), static_cast<usize>(size)};
}

// What create() makes at most: it closes a group at 256 MB, though not within a leaf of a file. Decoding
// needs up to four times as much memory, whatever the size of the archive.
inline constexpr u64 kMostGroup = (u64{256} << 20) + (u64{1} << 20);
// create() cuts pieces of at most 4 MB. Threads keep memory for the largest piece they have seen.
inline constexpr u32 kMostPiece = u32{16} << 20;
// All paths together, in characters. Each may repeat most of the one before, so a few bytes can stand for a
// long one: what a legitimate archive could need is allowed, a small archive that fills the memory is not.
[[nodiscard]] constexpr u64 most_letters(u64 packed) noexcept {
    return (u64{1} << 28) + 4096 * packed;
}

// Numbers of one kind are written next to each other, which compresses much better than records.
void Index::serialize_groups(ByteWriter& out) const {
    out.byte(static_cast<u32>(level));
    out.fixed64(created);
    const std::string note = io::to_utf8(comment);
    out.sized({reinterpret_cast<const u8*>(note.data()), note.size()});

    out.number(groups.size());
    for (const Group& g : groups) {
        out.number(g.start);
        out.number(g.raw_size);
        out.number(g.at);
        out.number(g.size);
        out.number(g.blocks.size());
        for (const Block& b : g.blocks) out.byte(static_cast<u32>(b.codec) | static_cast<u32>(b.lane) << 4);
        for (const Block& b : g.blocks) out.number(b.size);
        for (const Block& b : g.blocks)
            for (int i = 0; i < 4; ++i) out.byte(b.check >> (8 * i) & 0xff);
        for (const Block& b : g.blocks) out.number(b.pieces.size());
        u64 expected = 0;
        for (const Block& b : g.blocks)
            for (const Piece& p : b.pieces) {
                out.number_signed(static_cast<i64>(p.offset - expected));
                expected = p.offset + p.size;
            }
        for (const Block& b : g.blocks)
            for (const Piece& p : b.pieces) out.byte(p.transform);
        for (const Block& b : g.blocks)
            for (const Piece& p : b.pieces) out.number(p.size);
        for (const Block& b : g.blocks)
            for (const Piece& p : b.pieces)
                if (p.transform & ~kReversed) {
                    out.number(p.coded);
                    if (p.transform & kNarrow) out.number(p.narrow);
                }
        out.number(g.copies.size());
        u64 copied = 0;
        for (const Copy& c : g.copies) {
            out.number(c.to - copied);
            out.number(c.to - c.from);
            out.number(c.size);
            copied = c.to + c.size;
        }
    }
}

void Index::serialize_items(ByteWriter& out) const {
    out.number(items.size());
    // paths: length of the prefix shared with the previous path, then the rest
    std::string before;
    std::vector<u8> text;
    for (const Item& f : items) {
        const std::string p = io::to_utf8(f.path);
        usize same = 0;
        while (same < p.size() && same < before.size() && p[same] == before[same]) ++same;
        out.number(same);
        out.number(p.size() - same);
        text.insert(text.end(), p.begin() + static_cast<std::ptrdiff_t>(same), p.end());
        before = p;
    }
    out.sized(text);
    for (const Item& f : items) out.number(static_cast<u64>(f.attributes) << 1 | (f.folder ? 1 : 0));
    u64 time = 0;
    for (const Item& f : items) {
        out.number_signed(static_cast<i64>(f.modified - time));
        time = f.modified;
    }
    for (const Item& f : items)
        if (!f.folder) out.number(f.size);
    u64 expected = 0;
    for (const Item& f : items)
        if (!f.folder && f.size) {
            out.number(f.start - expected);
            expected = f.start + f.size;
        }
    for (const Item& f : items)
        if (!f.folder) out.fixed64(f.checksum);
}

namespace {

// The pieces of a group must cover its live bytes exactly once.
[[nodiscard]] bool pieces_fit(const Group& g) {
    std::vector<std::pair<u64, u64>> r;
    for (const Block& b : g.blocks)
        for (const Piece& p : b.pieces) r.emplace_back(p.offset, p.offset + p.size);
    std::ranges::sort(r);
    u64 at = 0;
    for (const auto& [begin, end] : r) {
        if (begin != at) return false;
        at = end;
    }
    return at == LiveMap(g.copies, g.raw_size).size();
}

}  // namespace

bool path_is_plain(std::wstring_view p) noexcept {
    if (p.empty() || p.size() > 32000) return false;
    usize i = 0;
    while (i <= p.size()) {
        const usize j = std::min(p.find(L'/', i), p.size());
        const std::wstring_view part = p.substr(i, j - i);
        if (part.empty() || part == L"." || part == L"..") return false;
        for (wchar_t c : part)
            if (c < 32 || c == L'\\' || c == L':' || c == L'*' || c == L'?' || c == L'"' || c == L'<' ||
                c == L'>' || c == L'|')
                return false;
        i = j + 1;
    }
    return true;
}

bool Index::parse(ByteSpan g, ByteSpan i, u64 payload_end, u64 packed) {
    *this = Index{};
    return parse_groups(g, payload_end) && parse_items(i, packed);
}

bool Index::parse_groups(ByteSpan in, u64 payload_end) {
    ByteReader r(in);
    const u32 lv = r.byte();
    if (lv > static_cast<u32>(Level::maximum)) return false;
    level = static_cast<Level>(lv);
    created = r.fixed64();
    const ByteSpan note = r.sized();
    comment = io::to_wide({reinterpret_cast<const char*>(note.data()), note.size()});

    // Counts are checked against the bytes that so many things take at least, before there is memory for
    // them.
    const u64 group_count = r.number(in.size() / 6);
    u64 stream_end = 0, payloads = 0;
    for (u64 k = 0; k < group_count && r.ok(); ++k) {
        Group g;
        g.start = r.number(kMostRaw);
        g.raw_size = r.number(kMostGroup);
        g.at = r.number(payload_end);
        g.size = r.number(payload_end - g.at);
        // payloads lie one behind the other: shared ones would let a small archive hold any amount of work
        if (g.start < stream_end || g.at < payloads) return false;
        stream_end = g.start + g.raw_size;
        payloads = g.at + g.size;
        g.blocks.resize(r.number(r.left() / 7));
        for (Block& b : g.blocks) {
            const u32 v = r.byte();
            if ((v & 15) > static_cast<u32>(Codec::quick) || v >> 4 >= kLanes) return false;
            b.codec = static_cast<Codec>(v & 15);
            b.lane = static_cast<Lane>(v >> 4);
        }
        u64 at = 0;
        for (Block& b : g.blocks) {
            b.at = at;
            b.size = static_cast<u32>(r.number(0x7fffffff));
            at += b.size;
        }
        if (at != g.size) return false;
        for (Block& b : g.blocks)
            for (int i = 0; i < 4; ++i) b.check |= static_cast<u32>(r.byte()) << (8 * i);
        u64 room = r.left() / 3;
        for (Block& b : g.blocks) {
            b.pieces.resize(r.number(room));
            room -= b.pieces.size();
        }
        u64 expected = 0;
        for (Block& b : g.blocks)
            for (Piece& p : b.pieces) {
                p.offset = expected + static_cast<u64>(r.number_signed());
                // sizes follow later; keep the running position consistent with serialize()
                expected = p.offset;
            }
        // offsets were written relative to the end of the piece before, which needs the sizes: fix up below
        for (Block& b : g.blocks)
            for (Piece& p : b.pieces) p.transform = r.byte();
        for (Block& b : g.blocks)
            for (Piece& p : b.pieces) p.size = static_cast<u32>(r.number(0x7fffffff));
        u64 sum = 0;
        for (Block& b : g.blocks)
            for (Piece& p : b.pieces) {
                p.offset += sum;
                sum += p.size;
                if (p.offset > g.raw_size || p.size > g.raw_size - p.offset || p.size == 0 ||
                    p.size > kMostPiece)
                    return false;
            }
        usize dictionaries = 0;
        for (Block& b : g.blocks) {
            dictionaries += b.codec == Codec::dictionary;
            // blocks that restore nothing, or that no lane would look at
            if (b.pieces.empty() != (b.codec == Codec::dictionary)) return false;
            if (b.codec == Codec::lz && b.lane != Lane::text && b.lane != Lane::code) return false;
            u64 content = 0;
            for (Piece& p : b.pieces) {
                p.coded = p.transform & ~kReversed ? static_cast<u32>(r.number(0x7fffffff)) : p.size;
                if (p.coded > p.size) return false;  // transforms that make a piece larger are not used
                content += p.coded;
                const u32 allowed = b.codec == Codec::sorted ? kReversed | kWords | kRepeats | kNarrow
                                    : b.codec == Codec::lz || b.codec == Codec::quick
                                        ? kCode | kWords | kNarrow
                                        : 0;
                if (p.transform & ~allowed) return false;
                // only text has words, and it is neither turned around nor full of instructions
                if (p.transform & (kWords | kNarrow) && p.transform & (kReversed | kCode)) return false;
                if (p.transform & kNarrow) {
                    p.narrow = static_cast<u32>(r.number(p.size));
                    if (p.narrow < p.size / 2) return false;  // a byte becomes two at most
                }
            }
            if (b.codec == Codec::sorted && content > bwt::kMaxBlock) return false;
            if (b.codec == Codec::lz && content > lz::kMaxBlock) return false;
            if (b.codec == Codec::quick && content > quick::kMaxBlock) return false;
            if (b.codec == Codec::stored && content != b.size) return false;
            if (b.codec == Codec::dictionary && !b.pieces.empty()) return false;
            if (b.codec == Codec::samples &&
                (b.pieces.size() != 1 || content == 0 || content > samples::kMaxBlock))
                return false;
        }
        if (dictionaries > 1) return false;
        g.copies.resize(r.number(r.left() / 3));
        u64 copied = 0;
        for (Copy& c : g.copies) {
            c.to = copied + r.number(g.raw_size - copied);
            c.from = c.to - r.number(c.to);
            c.size = r.number(g.raw_size - c.to);
            if (c.size == 0 || (!c.is_hole() && c.from + c.size > c.to)) return false;
            copied = c.to + c.size;
        }
        if (!r.ok() || !pieces_fit(g)) return false;
        groups.push_back(std::move(g));
    }
    return r.ok() && r.at_end();
}

bool Index::parse_items(ByteSpan in, u64 packed) {
    const u64 stream_end = groups.empty() ? 0 : groups.back().start + groups.back().raw_size;
    ByteReader r(in);
    items.resize(r.number(r.left() / 4));
    std::vector<std::pair<u64, u64>> spans(items.size());
    for (auto& [same, more] : spans) {
        same = r.number(1u << 20);
        more = r.number(1u << 20);
    }
    const ByteSpan text = r.sized();
    if (!r.ok()) return false;
    std::string path;
    usize used = 0;
    u64 letters = 0;
    for (usize i = 0; i < items.size(); ++i) {
        const auto [same, more] = spans[i];
        if (same > path.size() || more > text.size() - used) return false;
        path.resize(same);
        path.append(reinterpret_cast<const char*>(text.data()) + used, more);
        used += more;
        letters += path.size();
        if (letters > most_letters(packed)) return false;
        items[i].path = io::to_wide(path);
        if (!path_is_plain(items[i].path)) return false;
    }
    if (used != text.size()) return false;
    for (Item& f : items) {
        const u64 v = r.number();
        f.folder = v & 1;
        f.attributes = static_cast<u32>(v >> 1);
    }
    u64 time = 0;
    for (Item& f : items) f.modified = time += static_cast<u64>(r.number_signed());
    for (Item& f : items)
        if (!f.folder) f.size = r.number(kMostRaw);
    u64 expected = 0;
    auto group = groups.begin();
    for (Item& f : items)
        if (!f.folder && f.size) {
            f.start = expected + r.number(kMostRaw);
            if (f.start > stream_end || f.size > stream_end - f.start) return false;
            expected = f.start + f.size;
            // no part of a file may lie between groups
            while (group != groups.end() && group->start + group->raw_size <= f.start) ++group;
            for (u64 at = f.start; at < expected; ++group) {
                if (group == groups.end() || group->start > at) return false;
                at = group->start + group->raw_size;
                if (at >= expected) break;  // the next file may begin here
            }
        }
    for (Item& f : items)
        if (!f.folder) f.checksum = r.fixed64();
    return r.ok() && r.at_end();
}

}  // namespace furl::archive
