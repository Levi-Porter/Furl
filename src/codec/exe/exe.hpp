// Filter for executable code.
//
// Machine code is hard on an LZ compressor: call targets, jump distances, displacements and immediates cut
// every repeated instruction sequence into pieces. The encoder walks the code instruction by instruction,
// keeps only prefixes, opcodes, ModRM and SIB bytes in the main stream, and codes the operands itself, with
// small adaptive models that know which instruction an operand belongs to. The tables that linkers add to
// programs (exception table, relocations, ...) are coded completely, with models of their own.
//
//   block  --encode-->  main (to be compressed by the caller) + side (already compressed, store as it is)
//   main + side  --decode-->  block
//
// Contract
//  - Every buffer needs kSlack accessible bytes past its end. The input ones are only read there; the ones
//    behind the output block may be overwritten. find_code() and clip() need no slack.
//  - An Encoder touches 4 to 5 MB of memory for blocks of 1 MB, a Decoder a little more than 1 MB,
//    find_code() about 25 KB of stack. Buffers grow with the block and are kept, so coding more blocks of
//    the same size does not allocate. Use one per thread.
//  - decode() never touches memory outside the buffers, whatever the input. It returns false when the data
//    cannot come from encode(); damaged data can also decode to garbage with a true result.
//  - The format is frozen: everything that decode() accepts today must decode to the same bytes for ever.
//    That includes the models and their starting tables (start.inc), not find_code() and its table
//    (detect.inc). New ideas need a new Kind.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace furl::exe {

inline constexpr std::size_t kSlack = 64;
inline constexpr std::size_t kMaxBlock = std::size_t{1} << 26;  // 64 MB

enum class Kind : std::uint8_t {
    x86,  // 32-bit code
    x64,
    // Tables of PE files. They go to the side stream completely.
    exceptions,  // exception table of 64-bit programs: begin, end and unwind information of each function
    targets,     // sorted list of code addresses
    flagged_targets,  // the same with a byte of flags behind every address
    relocations,      // base relocations
};

// A stretch of a block that holds one kind of content.
struct Region {
    std::uint32_t offset = 0;  // first byte, relative to the block
    std::uint32_t size = 0;
    std::uint32_t address = 0;  // virtual address (or file position) of the first byte, modulo 2^32
    Kind kind = Kind::x64;
};

// -------------------------------------------------------------------------------------------------
// Finding code
// -------------------------------------------------------------------------------------------------

// Code and tables in a block of anything: files that are concatenated, or a piece from the middle of a file.
// PE and ELF headers are used where the block contains them. Everything else is recognised by its looks, and
// gets addresses that start at `position` for the first byte of the block; for a piece that should be its
// position in the file, as tables are aligned there. Replaces the contents of `regions`. Data without code
// takes about 0.1 ns per byte.
void find_code(std::span<const std::uint8_t> block, std::uint32_t position, std::vector<Region>& regions);

// What the headers say, for callers that know where files begin: read the ranges of code once from the first
// bytes of a file (4 KB is plenty, though ELF files are described better by the whole file) ...
struct CodeRange {
    std::uint64_t offset = 0;  // relative to the file
    std::uint64_t size = 0;
    std::uint32_t address = 0;
    Kind kind = Kind::x64;
};
[[nodiscard]] std::vector<CodeRange> code_ranges(std::span<const std::uint8_t> file_begin);
// ... and append the regions of every block that holds bytes [begin, begin + size) of the file at offset
// `at`.
void clip(std::span<const CodeRange> ranges, std::uint64_t begin, std::uint32_t size,
          std::vector<Region>& regions, std::uint32_t at = 0);

// -------------------------------------------------------------------------------------------------
// Filtering
// -------------------------------------------------------------------------------------------------

class Encoder {
  public:
    Encoder();
    ~Encoder();
    Encoder(Encoder&&) noexcept;
    Encoder& operator=(Encoder&&) noexcept;

    // Replaces the contents of `main` and `side`. `regions` must be sorted and must not overlap; everything
    // between them is copied to `main` as it is. Without regions `side` stays empty and main equals block.
    // `main` never gets larger than the block. Returned vectors have kSlack accessible bytes past their end.
    void encode(std::span<const std::uint8_t> block, std::span<const Region> regions,
                std::vector<std::uint8_t>& main, std::vector<std::uint8_t>& side);

  private:
    struct State;
    std::unique_ptr<State> state_;
};

class Decoder {
  public:
    Decoder();
    ~Decoder();
    Decoder(Decoder&&) noexcept;
    Decoder& operator=(Decoder&&) noexcept;

    // Rebuilds exactly block.size() bytes.
    [[nodiscard]] bool decode(std::span<const std::uint8_t> main, std::span<const std::uint8_t> side,
                              std::span<std::uint8_t> block);

  private:
    struct State;
    std::unique_ptr<State> state_;
};

}  // namespace furl::exe
