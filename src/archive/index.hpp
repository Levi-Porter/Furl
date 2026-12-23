// What an archive knows about its contents: groups of coded blocks, and the files cut out of their data.
//
// All file contents together form one long stream, in archive order. The stream is cut into groups that are
// coded independently of each other. Inside a group, data is sorted into lanes by kind (text, tables,
// programs, ...), cut into pieces, transformed and packed into blocks. A block lists the pieces it restores.
#pragma once

#include <algorithm>
#include <string>
#include <vector>

#include "core/bytes.hpp"
#include "furl/furl.hpp"

namespace furl::archive {

enum class Lane : u8 { stored, text, table, code, samples };
inline constexpr usize kLanes = 5;

enum class Codec : u8 {
    stored,      // pieces as they are
    sorted,      // block sort and run coder
    lz,          // LZ with context-mixed literals; blocks of one lane refer to each other
    dictionary,  // words for the text blocks of the group; restores no pieces
    samples,     // numbers predicted from their neighbours; always a single piece
    quick,       // quick LZ; every block stands alone
};

// Transforms of a piece. When encoding, text is first made narrow, then its words are replaced, then repeats
// are removed; tables are reversed before that.
enum Transform : u8 {
    kReversed = 1,  // last byte first
    kWords = 2,     // frequent words replaced by codes
    kRepeats = 4,   // long predictable repeats removed
    kCode = 8,      // instruction operands separated
    kNarrow = 16,   // UTF-16 turned into UTF-8
};

struct Piece {
    u64 offset = 0;  // where its bytes belong, in live bytes of the group (see LiveMap)
    u32 size = 0;    // bytes there
    u32 coded = 0;   // bytes in the block, after the transforms
    u8 transform = 0;
    u32 narrow = 0;  // bytes after the first one, if that is kNarrow
};

struct Block {
    Codec codec = Codec::stored;
    Lane lane = Lane::stored;
    u64 at = 0;     // position of the payload, relative to the group's payload
    u32 size = 0;   // payload bytes
    u32 check = 0;  // checksum of the payload
    std::vector<Piece> pieces;

    [[nodiscard]] u64 content() const noexcept {
        u64 n = 0;
        for (const Piece& p : pieces) n += p.coded;
        return n;
    }
};

// A stretch of a group that is not coded because it repeats an earlier one, or because nothing is there: a
// hole left by a file that could not be read has from == to.
struct Copy {
    u64 to = 0, from = 0, size = 0;

    [[nodiscard]] constexpr bool is_hole() const noexcept { return from == to; }
};

// The bytes of a group that copies leave over, numbered without gaps. Lanes and pieces only know these
// numbers, so taking out many small repeats does not cut the rest into small pieces.
class LiveMap {
  public:
    struct Segment {
        u64 live, raw, size;
    };
    // `copies` must be sorted by target and lie inside [0, raw_size).
    LiveMap(std::span<const Copy> copies, u64 raw_size);

    [[nodiscard]] u64 size() const noexcept { return size_; }
    // Number of live bytes before a raw position.
    [[nodiscard]] u64 live_at(u64 raw) const noexcept;
    [[nodiscard]] u64 raw_at(u64 live) const noexcept;
    // Calls f(raw offset, size, offset within the stretch) for the parts of live [offset, offset + size).
    template <class F>
    void each(u64 offset, u64 size, F&& f) const {
        for (usize i = find(offset); size && i < segments_.size(); ++i) {
            const Segment& s = segments_[i];
            const u64 skip = offset - s.live;
            const u64 n = std::min(size, s.size - skip);
            f(s.raw + skip, n);
            offset += n;
            size -= n;
        }
    }
    // The live stretch in one piece of memory: directly in `raw` if it is contiguous there and so are the
    // kSlack bytes behind it, otherwise gathered in `aside`.
    [[nodiscard]] ByteSpan view(const u8* raw, u64 offset, u64 size, Buffer<u8>& aside) const;

  private:
    [[nodiscard]] usize find(u64 live) const noexcept;  // segment that holds a live position
    std::vector<Segment> segments_;
    u64 size_ = 0;
};

struct Group {
    u64 start = 0;     // position in the stream
    u64 raw_size = 0;  // bytes of the stream it covers
    u64 at = 0;        // position of its payload in the archive file
    u64 size = 0;      // payload bytes
    std::vector<Block> blocks;
    std::vector<Copy> copies;
};

struct Item {
    std::wstring path;  // '/' separated
    bool folder = false;
    u64 size = 0;
    u64 modified = 0;
    u32 attributes = 0;
    u64 checksum = 0;
    u64 start = 0;  // position of its content in the stream
};

inline constexpr u64 kMostRaw = u64{1} << 60;  // last position in the stream

// Whether a name can stand in an archive: nothing that leaves the destination folder or means something
// special to Windows. An index with any other name in it is refused as a whole.
[[nodiscard]] bool path_is_plain(std::wstring_view path) noexcept;

struct Index {
    Level level = Level::balanced;
    u64 created = 0;
    std::wstring comment;
    std::vector<Group> groups;
    std::vector<Item> items;  // sorted by stream position within the order they were added

    // In two halves, because the items are known long before the last group is packed.
    void serialize_groups(ByteWriter& out) const;  // and what concerns the archive as a whole
    void serialize_items(ByteWriter& out) const;
    // Checks everything that decoding relies on: ranges, sums and orders, and that memory and time stay in
    // proportion to the archive. False when anything is off. `packed`: what the items took in the archive.
    [[nodiscard]] bool parse(ByteSpan groups, ByteSpan items, u64 payload_end, u64 packed);

  private:
    [[nodiscard]] bool parse_groups(ByteSpan in, u64 payload_end);
    [[nodiscard]] bool parse_items(ByteSpan in, u64 packed);
};

}  // namespace furl::archive
