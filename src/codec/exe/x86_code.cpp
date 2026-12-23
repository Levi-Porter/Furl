#include "x86_code.hpp"

namespace furl::exe::detail {
namespace {

// -------------------------------------------------------------------------------------------------
// Walking
// -------------------------------------------------------------------------------------------------

// Where the fields of a token go, by its shape.
struct Fields {
    u8 disp_list, disp_size, imm_list, imm_size;
};
alignas(64) constexpr std::array<Fields, 128> kFields = [] {
    std::array<Fields, 128> t{};
    constexpr u8 kList[kFieldKinds] = {ChunkMap::kNowhere,  ChunkMap::kDisp8List, ChunkMap::kDisp32List,
                                       ChunkMap::kRipList,  ChunkMap::kImm8List,  ChunkMap::kImm32List,
                                       ChunkMap::kJumpList, ChunkMap::kJumpList,  ChunkMap::kJumpList,
                                       ChunkMap::kCallList};
    for (unsigned i = 0; i < 128; ++i) {
        const Token k = shape::kTokens[i];
        t[i] = {kList[k.disp_kind()], static_cast<u8>(k.disp()), kList[k.imm_kind()],
                static_cast<u8>(k.imm())};
    }
    return t;
}();

// Fills the lists of a ChunkMap, with everything that changes in registers or on the stack.
class Notes {
  public:
    explicit Notes(ChunkMap& map) : map_(map) {
        for (unsigned l = 0; l <= ChunkMap::kNowhere; ++l) next_[l] = map.refs[l].data();
    }
    void close(unsigned count) {
        map_.count = count;
        for (unsigned l = 0; l <= ChunkMap::kNowhere; ++l) {
            map_.refs_count[l] = static_cast<u32>(next_[l] - map_.refs[l].data());
        }
    }
    // Token number `index` has a head of `size` bytes that ends at `head` in the main bytes; its fields begin
    // at `text`. Returns the size of the fields.
    FURL_INLINE unsigned add(unsigned index, unsigned size, unsigned head, unsigned text,
                             unsigned shape) noexcept {
        static_assert(sizeof(Ref) == sizeof(u64) && std::endian::native == std::endian::little);
        const Fields f = kFields[shape];
        const u64 ref = u64{index} | u64{head} << 16 | u64{text} << 32 | u64{size} << 48;
        put(f.disp_list, ref);
        put(f.imm_list, ref + (u64{f.disp_size} << 32));
        return unsigned{f.disp_size} + f.imm_size;
    }

  private:
    FURL_INLINE void put(unsigned list, u64 ref) noexcept {
        store(next_[list], ref);
        next_[list] += list != ChunkMap::kNowhere;
    }

    ChunkMap& map_;
    std::array<Ref*, ChunkMap::kNowhere + 1> next_;
};

// Follows the control flow, to find the places that only a jump can reach and the starts of functions.
class Flow {
  public:
    Flow(ChunkMap& map, Functions& functions) : map_(map), functions_(functions) { map.after_count = 0; }

    // Whether anything has to be done for a token with this shape.
    [[nodiscard]] FURL_INLINE bool matters(unsigned shape) const noexcept {
        return (shape >> 5 | state_) != kRunning;
    }
    [[nodiscard]] FURL_INLINE bool function_starts(unsigned shape) const noexcept {
        return state_ == kPadded && shape >> 5 < shape::kPads;
    }
    // Token number `index`.
    void step(unsigned shape, unsigned index, u32 address) {
        const unsigned end = shape >> 5;
        const bool filler = end >= shape::kPads;
        if (state_ != kRunning && !filler) {
            map_.after[map_.after_count++] = static_cast<u16>(index);
            if (state_ == kPadded || address % 16 == 0) functions_.push_back(address);
        }
        state_ = end == shape::kPads            ? kPadded
                 : end == shape::kStops         ? kStopped
                 : filler && state_ != kRunning ? kPadded
                                                : kRunning;
    }

  private:
    enum State : unsigned { kRunning, kStopped, kPadded };
    ChunkMap& map_;
    Functions& functions_;
    State state_ = kPadded;
};

// -------------------------------------------------------------------------------------------------
// Models
// -------------------------------------------------------------------------------------------------

enum CallGroup : unsigned { kCallGroup, kJmpGroup, kJccGroup };

// How a token uses [rip + x]: things of one kind tend to live close together.
FURL_INLINE unsigned data_group(const u8* head_end, unsigned head_size) {
    enum : u8 { kPointerCall, kLea, kLoad64, kLoad32, kStore, kTwoByteOpcode, kOther, kByteSized };
    static constexpr auto kGroup = [] {
        std::array<u8, 256> t{};
        for (unsigned op = 0; op < 256; ++op) t[op] = op % 2 ? kOther : kByteSized;
        t[0xFF] = kPointerCall;
        t[0x8D] = kLea;
        t[0x8B] = kLoad32;
        t[0x89] = kStore;
        return t;
    }();
    if (head_size < 3) return kGroup[head_end[-2]];
    if (head_end[-3] == 0x0F) return kTwoByteOpcode;
    const bool rex_w = (head_end[-3] & 0xF8) == 0x48;
    return head_end[-2] == 0x8B && rex_w ? unsigned{kLoad64} : unsigned{kGroup[head_end[-2]]};
}

// Finds the function that contains an address, for addresses that go up from call to call.
class Locator {
  public:
    Locator(const Functions& functions, std::size_t from) : functions_(&functions), next_(from) {}
    FURL_INLINE u32 operator()(u32 address) noexcept {
        while (next_ < functions_->size() && (*functions_)[next_] <= address) ++next_;
        return static_cast<u32>(next_ - (next_ != 0));
    }

  private:
    const Functions* functions_;
    std::size_t next_;
};

// Runs all models over a chunk. `address(stream, ref, site)` handles a field that holds an address.
template <class Port, class Address>
void run_models(std::array<Port, kStreams>& ports, Models& models, const Chunk& chunk, const ChunkMap& map,
                const Functions& functions, std::size_t first_function, Address&& address) {
    Tables& tables = models.tables;
    models.disp8.run(ports[kDisp8Stream], tables.disp8, chunk, map.list(ChunkMap::kDisp8List));
    models.imm8.run(ports[kImm8Stream], tables.imm8, chunk, map.list(ChunkMap::kImm8List));
    models.disp32.run(ports[kDisp32Stream], tables.disp32, chunk, map.list(ChunkMap::kDisp32List));
    models.imm32.run(ports[kImm32Stream], tables.imm32, chunk, map.list(ChunkMap::kImm32List));

    // Calls look at six and at four bytes of code up to and including their own opcode.
    Locator locate(functions, first_function);
    const auto code_site = [&](const Ref& ref, const u8* end, unsigned group) {
        const u64 before = load<u64>(end - 8);
        return Site{before >> 16, before >> 32, group, locate(chunk.address + ref.text)};
    };
    models.jumps.run(
        ports[kJumpStream], tables.jumps, chunk, map.list(ChunkMap::kJumpList), [&](const Ref& ref) {
            const u8* const end = chunk.main + ref.head;
            address(kCallStream, ref, code_site(ref, end, end[-1] == 0xE9 ? kJmpGroup : kJccGroup));
        });
    locate = Locator(functions, first_function);
    for (const Ref& ref : map.list(ChunkMap::kCallList))
        address(kCallStream, ref, code_site(ref, chunk.main + ref.head, kCallGroup));
    locate = Locator(functions, first_function);
    for (const Ref& ref : map.list(ChunkMap::kRipList)) {
        const u8* const end = chunk.main + ref.head;
        address(kDataStream, ref,
                Site{load<u64>(end - 8) >> 16, Head(chunk, ref).bytes, data_group(end, ref.size),
                     locate(chunk.address + ref.text)});
    }
}

// Plain addresses are relative to the origin of the image, which sits in the middle of their range.
constexpr u32 kPlainBias = 1u << 30;

}  // namespace

// -------------------------------------------------------------------------------------------------
// Encoder
// -------------------------------------------------------------------------------------------------

void CodeWriter::begin() {
    models_.reset();
    for (auto& s : sinks_) s.clear();
    chunks_.clear();
    functions_.clear();
    calls_.size = data_.size = 0;
    fresh_ = true;
}

// Takes one chunk off the front of the text. Fills map_ and writes the heads; returns their size.
template <bool Wide>
unsigned CodeWriter::split(const u8* text, std::size_t size, u32 address, u8* main) {
    const unsigned limit = static_cast<unsigned>(std::min<std::size_t>(size, kChunkBytes));
    Notes notes(map_);
    Flow flow(map_, functions_);
    auto pads = sinks_[kPadStream].open(kChunkTokens * PadField::kSymbols);
    unsigned at = 0, count = 0, out = 0, mapped = 0, map_end = 0, last = 0;
    while (at < limit && count < kChunkTokens) {
        if (at >= map_end) {
            mapped = at;
            map_end = mapped + TokenMap::kSize;
            tokens_.build<Wide>(text + mapped, std::min(TokenMap::kSize, limit - mapped), mapped != 0);
        }
        unsigned head = tokens_.head(at - mapped), shape = tokens_.shape(at - mapped);
        if (head == 0) [[unlikely]] {
            const Token t = scan<Wide>(text + at, at - last == 1 && text[last] == 0x66);
            head = t.head();
            shape = shape::of(t);
        }
        map_.start[count] = static_cast<u16>(at);
        unsigned length = head + shape::kTokens[shape].size();
        if (length > limit - at) [[unlikely]] {
            if (limit < size) break;  // this token opens the next chunk
            // The code ends inside a token: keep what there is of it.
            std::memcpy(main + out, text + at, limit - at);
            out += limit - at;
            at = limit;
            ++count;
            break;
        }
        std::memcpy(main + out, text + at, kMaxHead);
        if (flow.matters(shape)) [[unlikely]] {
            // The start of a function is the best place for a cut: few jumps lead across it.
            if (count > kChunkTokens * 3 / 4 && flow.function_starts(shape)) break;
            flow.step(shape, count, address + at);
            if (shape >> 5 == shape::kPads) {
                while (at + length < limit && text[at + length] == 0xCC && length < PadField::kMaxRun)
                    ++length;
                models_.pads.code(pads, models_.tables.pads, address + at, count ? text[last] : u8{0},
                                  length);
            }
        }
        out += head;
        notes.add(count, head, out, at + head, shape);
        last = at;
        at += length;
        ++count;
    }
    map_.start[count] = static_cast<u16>(at);
    notes.close(count);
    sinks_[kPadStream].close(pads);
    return out;
}

std::size_t CodeWriter::write(const u8* text, std::size_t size, u32 address, bool wide, u8* main,
                              std::size_t offset) {
    models_.prepare_code();
    if (std::exchange(fresh_, false)) origin_ = address;
    const std::size_t begin = offset;
    while (size) {
        const std::size_t first_function = functions_.size();
        const unsigned main_size = wide ? split<true>(text, size, address, main + offset)
                                        : split<false>(text, size, address, main + offset);
        const unsigned text_size = map_.start[map_.count];
        chunks_.push_back({static_cast<u16>(main_size), static_cast<u16>(text_size)});

        const Chunk chunk{.main = copy_.get(main + offset, offset, main_size),
                          .text = const_cast<u8*>(text),  // only read
                          .address = address,
                          .start = map_.start.data(),
                          .count = map_.count,
                          .after = map_.after.data(),
                          .after_count = map_.after_count};
        run_models(
            sinks_, models_, chunk, map_, functions_, first_function,
            [&](Stream stream, const Ref& ref, const Site& site) {
                const u32 end = address + map_.start[ref.token + 1];
                (stream == kCallStream ? calls_ : data_).push({site, end + load<u32>(text + ref.text)});
            });
        offset += main_size;
        text += text_size;
        address += text_size;
        size -= text_size;
    }
    return offset - begin;
}

void CodeWriter::end_image() {
    // An index for finding functions by address.
    pages_.clear();
    const u32 base = functions_.empty() ? 0 : functions_.front() & ~0xFFu;
    for (std::size_t i = 0; i < functions_.size(); ++i) {
        const std::size_t page = (functions_[i] - base) >> 8;
        if (page >= pages_.size()) pages_.resize(page + 1, static_cast<u32>(i));
    }
    const auto name = [&](u32 address) -> Target {
        const std::size_t page = (address - base) >> 8;
        if (page < pages_.size()) {
            std::size_t i = pages_[page];
            while (i < functions_.size() && functions_[i] < address) ++i;
            if (i < functions_.size() && functions_[i] == address)
                return kFunctionTarget | static_cast<u32>(i);
        }
        const u32 plain = address - origin_ + kPlainBias;
        return plain & kFunctionTarget ? kRawTarget : plain;
    };
    const auto resolve = [&](PendingList& sites, auto& model, auto& tables, SymbolSink& sink) {
        for (const Pending *p = sites.items.data(), *const end = p + sites.size; p != end;) {
            const Pending* const stop = p + std::min<std::ptrdiff_t>(end - p, 1024);
            auto io = sink.open(1024 * (model.kSymbols + 4));
            for (; p != stop; ++p) {
                if (model.code(io, tables, p->site, name(p->target)) == kRawTarget) {
                    for (int shift = 24; shift >= 0; shift -= 8) io.raw(p->target >> shift & 0xFF, 8);
                }
            }
            sink.close(io);
        }
        sites.size = 0;
    };
    resolve(calls_, models_.calls, models_.tables.calls, sinks_[kCallStream]);
    resolve(data_, models_.data, models_.tables.data, sinks_[kDataStream]);
    functions_.clear();
    fresh_ = true;
}

// -------------------------------------------------------------------------------------------------
// Decoder
// -------------------------------------------------------------------------------------------------

void CodeReader::begin() {
    models_.reset();
    functions_.clear();
    fixups_.clear();
    fresh_ = true;
}

// Puts the heads of a chunk in their places and fills map_. Mirrors CodeWriter::split().
template <bool Wide>
bool CodeReader::join(const u8* main, u8* text, ChunkSize size, u32 address) {
    Notes notes(map_);
    Flow flow(map_, functions_);
    auto pads = sources_[kPadStream].open(0);
    const unsigned main_size = size.main, limit = size.text;
    unsigned at = 0, count = 0, in = 0, mapped = 0, map_end = 0, last = 0, last_at = 0;
    while (at < limit) {
        if (in >= map_end) {
            if (in >= main_size) return false;
            mapped = in;
            map_end = std::min(mapped + TokenMap::kSize, main_size);
            tokens_.build<Wide>(main + mapped, map_end - mapped, mapped != 0);
        }
        if (count == kChunkTokens) [[unlikely]]
            return false;
        unsigned head = tokens_.head(in - mapped), shape = tokens_.shape(in - mapped);
        if (head == 0) [[unlikely]] {
            const Token t = scan<Wide>(main + in, in - last == 1 && main[last] == 0x66);
            head = t.head();
            shape = shape::of(t);
        }
        map_.start[count] = static_cast<u16>(at);
        unsigned length = head + shape::kTokens[shape].size();
        if (length > limit - at) [[unlikely]] {
            if (main_size - in != limit - at) return false;
            std::memcpy(text + at, main + in, limit - at);
            in = main_size;
            at = limit;
            ++count;
            break;
        }
        std::memcpy(text + at, main + in, kMaxHead);
        if (flow.matters(shape)) [[unlikely]] {
            flow.step(shape, count, address + at);
            if (shape >> 5 == shape::kPads) {
                length = models_.pads.code(pads, models_.tables.pads, address + at,
                                           count ? text[last_at] : u8{0}, 0);
                if (length == 0 || length > limit - at) return false;
                std::memset(text + at, 0xCC, length);
            }
        }
        last = in;
        last_at = at;
        in += head;
        notes.add(count, head, in, at + head, shape);
        at += length;
        ++count;
    }
    map_.start[count] = static_cast<u16>(at);
    notes.close(count);
    sources_[kPadStream].close(pads);
    return in == main_size;
}

bool CodeReader::read(const u8* main, std::size_t offset, u8* text, ChunkSize size, u32 address, bool wide) {
    models_.prepare_code();
    if (std::exchange(fresh_, false)) origin_ = address;
    const std::size_t first_function = functions_.size();
    const u8* const heads = copy_.get(main + offset, offset, size.main);
    if (!(wide ? join<true>(heads, text, size, address) : join<false>(heads, text, size, address)))
        return false;
    const Chunk chunk{.main = heads,
                      .text = text,
                      .address = address,
                      .start = map_.start.data(),
                      .count = map_.count,
                      .after = map_.after.data(),
                      .after_count = map_.after_count};
    run_models(sources_, models_, chunk, map_, functions_, first_function,
               [&](Stream stream, const Ref& ref, const Site& site) {
                   auto io = sources_[stream].open(0);
                   u8* const place = text + ref.text;
                   const u32 end = address + map_.start[ref.token + 1];
                   const Target target = stream == kCallStream
                                             ? models_.calls.code(io, models_.tables.calls, site, 0)
                                             : models_.data.code(io, models_.tables.data, site, 0);
                   if (target == kRawTarget) {
                       u32 raw = 0;
                       for (int i = 0; i < 4; ++i) raw = raw << 8 | io.raw(0, 8);
                       store(place, raw - end);
                   } else if (target & kFunctionTarget) {
                       store(place, target & ~kFunctionTarget);
                       fixups_.push_back({place, end});
                   } else {
                       store(place, target - kPlainBias + origin_ - end);
                   }
                   sources_[stream].close(io);
               });
    return true;
}

bool CodeReader::end_image() {
    for (const Fixup& f : fixups_) {
        const u32 number = load<u32>(f.place);
        if (number >= functions_.size()) return false;
        store(f.place, functions_[number] - f.end);
    }
    fixups_.clear();
    functions_.clear();
    fresh_ = true;
    return true;
}

}  // namespace furl::exe::detail
