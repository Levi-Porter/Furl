#include <algorithm>

#include "exe.hpp"
#include "x86_code.hpp"

// Layout of the side stream, frozen like the models: varints throughout, then the coded streams.
//   number of regions; for each: gap since the end of the last one, size, kind | new image << 4, address
//   for each chunk of all regions with code: main size, text size
//   sizes of the streams, the streams
namespace furl::exe {
namespace {

using namespace detail;

void put_varint(std::vector<u8>& out, u32 v) {
    for (; v >= 0x80; v >>= 7) out.push_back(static_cast<u8>(v | 0x80));
    out.push_back(static_cast<u8>(v));
}

class VarintReader {
  public:
    explicit VarintReader(std::span<const u8> data) : at_(data.data()), end_(data.data() + data.size()) {}
    u32 get() noexcept {
        u32 v = 0;
        for (unsigned shift = 0; shift < 35; shift += 7) {
            if (at_ == end_) break;
            const u8 b = *at_++;
            v |= static_cast<u32>(b & 0x7F) << shift;
            if (b < 0x80) return v;
        }
        ok_ = false;
        return 0;
    }
    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] const u8* position() const noexcept { return at_; }
    [[nodiscard]] std::size_t left() const noexcept { return static_cast<std::size_t>(end_ - at_); }

  private:
    const u8* at_;
    const u8* end_;
    bool ok_ = true;
};

constexpr u32 kNewImage = 1u << 4;

constexpr bool is_code(Kind kind) {
    return kind <= Kind::x64;
}

}  // namespace

// -------------------------------------------------------------------------------------------------

struct Encoder::State {
    CodeWriter code;
    Buffer<u8> coded;
};

// Not cleared: every part is set up before it is used, and much of the memory seldom is.
Encoder::Encoder() : state_(std::make_unique_for_overwrite<State>()) {}
Encoder::~Encoder() = default;
Encoder::Encoder(Encoder&&) noexcept = default;
Encoder& Encoder::operator=(Encoder&&) noexcept = default;

void Encoder::encode(std::span<const std::uint8_t> block, std::span<const Region> regions,
                     std::vector<std::uint8_t>& main, std::vector<std::uint8_t>& side) {
    side.clear();
    main.resize(block.size() + kSlack);
    CodeWriter& code = state_->code;
    code.begin();
    std::size_t at = 0, out = 0;  // positions in the block and in main
    const auto copy = [&](std::size_t to) {
        std::memcpy(main.data() + out, block.data() + at, to - at);
        out += to - at;
        at = to;
    };
    u32 last_address = 0;
    if (!regions.empty()) put_varint(side, static_cast<u32>(regions.size()));
    for (const Region& r : regions) {
        put_varint(side, r.offset - static_cast<u32>(at));
        // Function numbers only work while addresses go up.
        const bool new_image =
            is_code(r.kind) && (r.address < last_address || r.address + r.size < r.address);
        if (new_image) code.end_image();
        copy(r.offset);
        put_varint(side, r.size);
        put_varint(side, static_cast<u32>(r.kind) | (new_image ? kNewImage : 0));
        put_varint(side, r.address);
        if (is_code(r.kind)) {
            out += code.write(block.data() + at, r.size, r.address, r.kind == Kind::x64, main.data(), out);
            last_address = r.address + r.size;
        } else {
            code.write_table(r.kind, block.data() + at, r.size);
        }
        at += r.size;
    }
    copy(block.size());
    main.resize(out);  // keeps its capacity
    if (regions.empty()) return;
    code.end_image();
    for (const ChunkSize& c : code.chunks()) {
        put_varint(side, c.main);
        put_varint(side, c.text);
    }
    // Streams are coded backwards, the last one first, so that all of them end up in order and side by side.
    std::size_t room = 0;
    for (unsigned i = 0; i < kStreams; ++i) room += code.stream(i).max_size();
    state_->coded.grow(room, 0);
    u8* const end = state_->coded.data() + state_->coded.capacity();
    std::array<const u8*, kStreams + 1> streams;
    streams[kStreams] = end;
    u8* first = end;
    for (unsigned i = kStreams; i-- > 0;) {
        if (!code.stream(i).empty()) first = code.stream(i).finish(first);
        streams[i] = first;
    }
    for (unsigned i = 0; i < kStreams; ++i) put_varint(side, static_cast<u32>(streams[i + 1] - streams[i]));
    side.reserve(side.size() + static_cast<std::size_t>(end - first) + kSlack);
    side.insert(side.end(), first, end);
}

// -------------------------------------------------------------------------------------------------

struct Decoder::State {
    // A region as it is described in the side stream.
    struct Piece {
        u32 gap, size, kind, address;
    };
    CodeReader code;
    std::vector<Piece> pieces;
    std::vector<ChunkSize> chunks;
};

Decoder::Decoder() : state_(std::make_unique_for_overwrite<State>()) {}
Decoder::~Decoder() = default;
Decoder::Decoder(Decoder&&) noexcept = default;
Decoder& Decoder::operator=(Decoder&&) noexcept = default;

bool Decoder::decode(std::span<const std::uint8_t> main, std::span<const std::uint8_t> side,
                     std::span<std::uint8_t> block) {
    if (side.empty()) {
        if (main.size() != block.size()) return false;
        std::memcpy(block.data(), main.data(), main.size());
        return true;
    }
    VarintReader header(side);
    const u32 count = header.get();
    if (count > header.left() / 4) return false;
    auto& pieces = state_->pieces;
    pieces.resize(count);
    std::size_t total = 0;
    for (State::Piece& p : pieces) {
        p = {header.get(), header.get(), header.get(), header.get()};
        total += std::size_t{p.gap} + p.size;
        if (total > block.size()) return false;
    }
    auto& chunks = state_->chunks;
    chunks.clear();
    for (const State::Piece& p : pieces) {
        if ((p.kind & 15) > static_cast<u32>(Kind::relocations)) return false;
        for (u32 left = is_code(static_cast<Kind>(p.kind & 15)) ? p.size : 0; left;) {
            const u32 main_size = header.get(), text_size = header.get();
            if (!header.ok() || text_size == 0 || text_size > left || text_size > kChunkBytes ||
                main_size > text_size)
                return false;
            chunks.push_back({static_cast<u16>(main_size), static_cast<u16>(text_size)});
            left -= text_size;
        }
    }
    CodeReader& code = state_->code;
    std::array<u32, kStreams> sizes;
    for (u32& s : sizes) s = header.get();
    if (!header.ok()) return false;
    const u8* data = header.position();
    std::size_t left = header.left();
    static constexpr u8 kEmpty[8 + kSlack] = {0, 0, 1, 0};  // a stream without symbols
    for (unsigned i = 0; i < kStreams; ++i) {
        if (sizes[i] > left) return false;
        if (!(sizes[i] ? code.stream(i).start(data, sizes[i]) : code.stream(i).start(kEmpty, 4)))
            return false;
        data += sizes[i];
        left -= sizes[i];
    }
    if (left) return false;

    code.begin();
    std::size_t in = 0, out = 0;
    const auto copy = [&](std::size_t n) {
        if (main.size() - in < n) return false;
        std::memcpy(block.data() + out, main.data() + in, n);
        in += n;
        out += n;
        return true;
    };
    auto chunk = chunks.begin();
    for (const State::Piece& p : pieces) {
        if (!copy(p.gap)) return false;
        const auto kind = static_cast<Kind>(p.kind & 15);
        if (!is_code(kind)) {
            code.read_table(kind, block.data() + out, p.size);
            out += p.size;
            continue;
        }
        if ((p.kind & kNewImage) && !code.end_image()) return false;
        for (u32 done = 0; done < p.size; ++chunk) {
            if (main.size() - in < chunk->main) return false;
            if (!code.read(main.data(), in, block.data() + out, *chunk, p.address + done, kind == Kind::x64))
                return false;
            in += chunk->main;
            out += chunk->text;
            done += chunk->text;
        }
    }
    if (!code.end_image() || main.size() - in != block.size() - out || !copy(block.size() - out))
        return false;
    for (unsigned i = 0; i < kStreams; ++i) {
        if (!code.stream(i).finished()) return false;
    }
    return true;
}

}  // namespace furl::exe
