// Cutting a group into pieces, and putting finished blocks in order: what the two ways of packing a group
// have in common. The thorough one (group_encoder.cpp) passes all data of a kind through a chain of steps,
// the direct one (direct_encoder.cpp) makes every block in one go.
#pragma once

#include <algorithm>
#include <array>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>

#include "archive/classify.hpp"
#include "archive/group.hpp"
#include "codec/exe/exe.hpp"
#include "core/aside.hpp"

namespace furl::archive {

// Errors of threads that a function starts for itself travel as exception pointers.
template <class F>
void guard(std::exception_ptr& e, F&& f) noexcept {
    try {
        f();
    } catch (...) {
        e = std::current_exception();
    }
}

// A stretch of the group's live bytes that is all of one kind.
struct Extent {
    u64 offset;
    u64 size;
    Look look;
    u64 prose = 0;  // how much of the text is prose
};

// A piece on its way through the transforms.
struct Work {
    static constexpr u32 kNoLeaf = ~u32{0};
    Piece piece;
    Look look = Look::binary;
    bool wide = false;        // text, some of it in UTF-16
    bool separators = false;  // to be replaced like words
    bool dense = false;       // binary, for the most part packed already
    u8 percent = 25;          // so much is probably going to be left
    ByteSpan data;  // its bytes: in the group's own memory if they lie there in one piece, else in `own`
    Buffer<u8> own;
    std::shared_ptr<const void> owner;  // of the group's memory, as long as `data` lies there
    std::vector<u8> side;               // operands taken out of code
    std::vector<exe::Region> regions;
    u32 leaf = kNoLeaf;                   // of a file's checksum: is made when the piece is read
    std::optional<samples::Shape> shape;  // when it could be a picture or sound

    void release() noexcept {
        own.release();
        owner.reset();
        data = {};
    }
};

// Puts finished blocks into the order they have in the group, whenever they are done, and passes them on as
// soon as everything before them is there.
class Sequence {
  public:
    enum Slot : u8 { dictionary, text, matched_text, table, samples, code, dense, stored, kSlots };

    Sequence(Group& group, const BlockSink& sink, Pool& pool) : group_(group), sink_(sink), pool_(pool) {}

    // How many blocks a slot will have. Needed once for every slot before anything behind it can go on.
    void expect(Slot slot, usize count);
    void put(Slot slot, usize index, Block block, Buffer<u8> payload);

  private:
    struct Done {
        Block block;
        Buffer<u8> payload;
    };
    void pass_on(std::unique_lock<std::mutex> lock);

    Group& group_;
    const BlockSink& sink_;
    Pool& pool_;
    std::mutex mutex_;
    std::array<std::vector<std::optional<Done>>, kSlots> slots_;
    std::array<bool, kSlots> known_{};
    usize slot_ = 0, next_ = 0;
};

// The group and its division into pieces.
struct Pieces {
    const ByteSpan raw;
    const std::span<const FilePart> files;
    const LiveMap live;
    const Job& job;
    Sequence& sequence;            // where finished blocks go
    std::span<const Copy> left{};  // repeats that were not taken out

    // What is left between the copies, neighbours of the same kind joined.
    [[nodiscard]] std::vector<Extent> extents(const Survey& survey) const;
    // Tells what kind of text every piece is, and which binary ones are dense: neighbours of all kinds have
    // been joined. Separators are not decided on here, because pieces only have contexts in common if they
    // are treated alike.
    void look_closer(std::vector<Work>& works, const Survey& survey) const;
    // Pieces of about `size` bytes, or up to that with `at_most`.
    static void cut(const Extent& e, usize size, std::vector<Work>& out, bool at_most = false);
    // Cuts binary data where big files begin and end: neighbours rarely have the same alignment.
    [[nodiscard]] std::vector<Extent> end_at_files(std::span<const Extent> extents) const;
    // Whether distant repeats make up more than a few percent of neighbouring pieces.
    [[nodiscard]] bool repeats_much(std::span<const Work> works) const;
    // The place of a piece in the file it begins in, which keeps addresses in programs consistent between
    // pieces.
    [[nodiscard]] u32 place_in_file(const Piece& p) const;
    // Looks for machine code. What the filter gets is in order, whatever the guesses about the data were.
    static void find_code(ByteSpan bytes, u32 place, std::vector<exe::Region>& regions);

    // What becomes of neighbouring pieces of binary data. Programs go to LZ without questions, for the others
    // a sample is tried in different ways.
    enum class Fate : u8 {
        matched,
        table,    // sorted
        samples,  // pictures and sound
        dense,  // Shrinks by a few percent, like pictures by cameras, mostly where little is to be seen. Not
                // worth more than the quickest way, but that much it is.
        stored
    };
    struct Party {
        usize first, last;
        Fate fate = Fate::matched;
        u8 percent = 40;     // what is probably going to be left
        bool code = false;   // contains machine code
        bool asked = false;  // a sample had to be tried
        bool small = false;  // but only to see whether it is worth strong coding
    };
    // `sample` brings bytes from the middle of a piece, or all of them; for code no more than `seen` bytes of
    // each have been looked at. Pieces that look like pictures agree on their rows. Sorting is only
    // considered for `least` neighbouring bytes and more.
    using Sample = std::function<ByteSpan(const Work&, Buffer<u8>& room)>;
    static constexpr u64 kNever = ~u64{0};
    // `certain` gets all of them before any sample is tried. What happens to those that are not `asked` is
    // clear by then, and their pieces are not needed here any more.
    using Certain = std::function<void(std::span<const Party>)>;
    [[nodiscard]] std::vector<Party> decide(std::span<Work> works, const Sample& sample, usize seen,
                                            u64 least, lz::Effort effort, Stock<memory::Arena>& arenas,
                                            const Certain& certain = {}) const;
    // Without its position in the group.
    [[nodiscard]] static Block finish(Codec codec, Lane lane, std::vector<Piece> pieces,
                                      const Buffer<u8>& payload);
};

// The payload of a sorted block: the symbols in their new order, coded in parts that can be decoded side by
// side. `parts` cut them as evenly as possible; an empty one goes out as it is.
[[nodiscard]] Buffer<u8> sorted_payload(ByteSpan symbols, std::span<const u32> starts,
                                        std::span<const ByteSpan> parts);
[[nodiscard]] constexpr usize part_begin(usize symbols, usize part, usize parts) noexcept {
    return symbols * part / parts;
}
// How many places the restoring can begin at: enough for a whole team of threads, each following many at
// once.
[[nodiscard]] u32 lanes_for(usize symbols) noexcept;

// The payload of a block of matches: size of the coded data (0: the content follows as it is), data, operands
// of every filtered piece.
[[nodiscard]] Buffer<u8> matched_payload(ByteSpan content, ByteSpan coded, const ByteWriter& sides);

[[nodiscard]] Buffer<u8> samples_payload(const samples::Shape& shape, ByteSpan coded);

// Codes the words of the group's text, if there are any.
void put_dictionary(const text::Dictionary& words, Sequence& sequence);

// Packs what hardly shrinks in the quickest way, once more from the group's memory. `owner` keeps that.
void encode_dense(const Pieces& pieces, std::vector<Work>& works, std::shared_ptr<const void> owner);

// Text gains a good deal from larger blocks and from repeats far away. As long as there is only little of it,
// not all threads would have something to do anyway if every block was a task of its own; here they share the
// steps of each. read(w) brings the bytes of a piece.
void encode_little_text(const Pieces& pieces, std::vector<Work> works, const text::Dictionary& words,
                        std::function<void(Work&)> read);

// How often a word has to occur in so much text to be worth a code: the more there is, the more words lie in
// passages that repeat others, where they cost next to nothing anyway.
[[nodiscard]] constexpr u32 least_count(u64 text) noexcept {
    return static_cast<u32>(std::clamp<u64>(text >> 22, 8, 16));
}
// Finds the words of a group's text that are worth a code. Looks at samples, repeats included.
[[nodiscard]] text::Dictionary choose_words(ByteSpan raw, const Survey& survey, const Job& job);

// Everything as it is.
void store_all(const Pieces& pieces, bool scratch, std::shared_ptr<const void> owner);
// The two ways. `words`: for the text of the group.
void encode_directly(const Pieces& pieces, RawGroup from, const Survey& survey, Level level,
                     Aside<text::Dictionary>& words);
void encode_thoroughly(const Pieces& pieces, bool scratch, const Survey& survey, Level level,
                       const text::Dictionary& words, std::shared_ptr<const void> owner);

}  // namespace furl::archive
