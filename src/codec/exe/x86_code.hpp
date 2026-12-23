// Walks x86 / x64 code: splits it into heads and operand fields, and puts it back together.
#pragma once

#include <cstddef>
#include <utility>
#include <vector>

#include "exe.hpp"
#include "fields.hpp"
#include "pe_tables.hpp"
#include "x86_heads.hpp"

namespace furl::exe::detail {

// One entropy coded stream per model, so that each can be decoded in its own loop.
enum Stream : unsigned {
    kPadStream,
    kDisp8Stream,
    kImm8Stream,
    kDisp32Stream,
    kImm32Stream,
    kJumpStream,
    kCallStream,
    kDataStream,
    kTableStream,
    kStreams
};

// All adaptive tables. Nothing but Nibbles, so that they can be copied and trained as one array.
struct Tables {
    PadTables pads;
    ByteTables<ByteKind::displacement> disp8;
    ByteTables<ByteKind::immediate> imm8;
    DisplacementTables disp32;
    ImmediateTables imm32;
    JumpTables jumps;
    AddressTables<AddressKind::code> calls;  // calls and jumps out of a chunk
    AddressTables<AddressKind::data> data;   // [rip + x]
    PeTables pe;
};
inline constexpr std::size_t kNibbles = sizeof(Tables) / sizeof(Nibble);
static_assert(sizeof(Tables) == kNibbles * sizeof(Nibble));

// What the tables contain at the start of a block: typical statistics of compiled code.
[[nodiscard]] const Tables& start_tables();
[[nodiscard]] Nibble expand_start(u64 code);  // one table from its compact form

class Models {
  public:
    Tables tables;
    PadField pads;
    ByteField<ByteKind::displacement> disp8;
    ByteField<ByteKind::immediate> imm8;
    DisplacementField disp32;
    ImmediateField imm32;
    JumpField jumps;
    AddressField<AddressKind::code> calls;
    AddressField<AddressKind::data> data;
    ExceptionTable exceptions;

    // Code and tables are seldom in the same block, so each part is only made ready when it is needed.
    void reset() noexcept { code_ready_ = pe_ready_ = false; }
    void prepare_code() noexcept {
        if (std::exchange(code_ready_, true)) return;
        static_assert(offsetof(Tables, pe) + sizeof(PeTables) == sizeof(Tables));
        std::memcpy(&tables, &start_tables(), offsetof(Tables, pe));
        pads.reset();
        disp8.reset();
        imm8.reset();
        disp32.reset();
        imm32.reset();
        jumps.reset();
        calls.reset();
        data.reset();
    }

    // Codes a whole table.
    template <class Port>
    void run_table(Port& port, Kind kind, u8* data, std::size_t size) {
        if (!std::exchange(pe_ready_, true)) {
            tables.pe = start_tables().pe;
            exceptions.reset();
        }
        if (kind == Kind::exceptions)
            exceptions.run(port, tables.pe.exceptions, data, size);
        else if (kind == Kind::relocations)
            RelocationTable{}.run(port, tables.pe.relocations, data, size);
        else
            AddressList{}.run(port, tables.pe.lists, data, size, kind == Kind::flagged_targets);
    }

  private:
    bool code_ready_ = false, pe_ready_ = false;
};

// The tokens of a chunk and their operand fields, by kind.
struct ChunkMap {
    enum List : u8 {
        kDisp8List,
        kDisp32List,
        kRipList,
        kImm8List,
        kImm32List,
        kJumpList,
        kCallList,
        kNowhere
    };

    std::array<u16, kChunkTokens + 1> start;
    std::array<u16, kChunkTokens + 1> after;
    std::array<std::array<Ref, kChunkTokens + 1>, kNowhere + 1> refs;
    std::array<u32, kNowhere + 1> refs_count;
    unsigned count, after_count;

    [[nodiscard]] std::span<const Ref> list(List l) const noexcept { return {refs[l].data(), refs_count[l]}; }
};

struct ChunkSize {
    u16 main, text;
};

// Addresses of the functions of an image, as far as they can be told from the code: whatever follows the
// padding or the aligned end of other code. Both sides see the same ones.
using Functions = std::vector<u32>;

// The models look at up to eight bytes in front of a token. This supplies them for the very start of the
// main stream.
class HeadCopy {
  public:
    // `offset`: position of the chunk in the main stream.
    const u8* get(const u8* main, std::size_t offset, std::size_t size) {
        if (offset >= kMainBefore) return main;
        bytes_.assign(kMainBefore + size + kScanAhead + 40, 0);
        std::memcpy(bytes_.data() + kMainBefore - offset, main - offset, offset + size);
        return bytes_.data() + kMainBefore;
    }

  private:
    std::vector<u8> bytes_;
};

class CodeWriter {
  public:
    [[nodiscard]] const Tables& tables() const noexcept { return models_.tables; }
    void begin();  // a new block
    // Writes the heads of `size` bytes of code to main[offset], which must have room for as many bytes and
    // kMaxHead more. Returns how many it wrote.
    std::size_t write(const u8* text, std::size_t size, u32 address, bool wide, u8* main, std::size_t offset);
    void end_image();  // the next code has nothing to do with the last
    void write_table(Kind kind, const u8* data, std::size_t size) {
        models_.run_table(sinks_[kTableStream], kind, const_cast<u8*>(data), size);  // only read
    }
    [[nodiscard]] const std::vector<ChunkSize>& chunks() const noexcept { return chunks_; }
    [[nodiscard]] SymbolSink& stream(unsigned i) noexcept { return sinks_[i]; }

  private:
    // Targets can only be named once all functions are known.
    struct Pending {
        Site site;
        u32 target;
    };
    struct PendingList {
        Buffer<Pending> items;
        std::size_t size = 0;
        void push(const Pending& p) {
            if (size == items.capacity()) items.grow(std::max<std::size_t>(2 * size, 4096), size);
            items.data()[size++] = p;
        }
    };
    template <bool Wide>
    unsigned split(const u8* text, std::size_t size, u32 address, u8* main);

    Models models_;
    TokenMap tokens_;
    ChunkMap map_;
    std::array<SymbolSink, kStreams> sinks_;
    std::vector<ChunkSize> chunks_;
    Functions functions_;
    std::vector<u32> pages_;  // number of the first function in or after every 256 bytes
    PendingList calls_, data_;
    HeadCopy copy_;
    u32 origin_ = 0;  // address of the first code of the image
    bool fresh_ = true;
};

class CodeReader {
  public:
    // A new block. The streams must have been started.
    void begin();
    // Rebuilds one chunk whose heads are at main[offset]. Returns false when the data is damaged.
    [[nodiscard]] bool read(const u8* main, std::size_t offset, u8* text, ChunkSize size, u32 address,
                            bool wide);
    [[nodiscard]] bool end_image();
    void read_table(Kind kind, u8* data, std::size_t size) {
        models_.run_table(sources_[kTableStream], kind, data, size);
    }
    [[nodiscard]] SymbolSource& stream(unsigned i) noexcept { return sources_[i]; }

  private:
    // A field that holds a function number until all functions of the image are known.
    struct Fixup {
        u8* place;
        u32 end;  // address of the next instruction
    };
    template <bool Wide>
    [[nodiscard]] bool join(const u8* main, u8* text, ChunkSize size, u32 address);

    Models models_;
    TokenMap tokens_;
    ChunkMap map_;
    std::array<SymbolSource, kStreams> sources_;
    Functions functions_;
    std::vector<Fixup> fixups_;
    HeadCopy copy_;
    u32 origin_ = 0;
    bool fresh_ = true;
};

}  // namespace furl::exe::detail
