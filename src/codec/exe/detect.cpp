#include <algorithm>
#include <array>
#include <optional>
#include <type_traits>
#include <utility>

#include "bits.hpp"
#include "exe.hpp"
#include "pe_tables.hpp"
#include "x86_heads.hpp"

namespace furl::exe {
namespace {

using namespace detail;

// Bounds-checked little-endian reads: zero outside the data.
class Bytes {
  public:
    explicit Bytes(std::span<const u8> data) : data_(data) {}
    template <class T>
    [[nodiscard]] T get(u64 at) const noexcept {
        return at <= data_.size() && data_.size() - at >= sizeof(T) ? load<T>(data_.data() + at) : T{};
    }
    [[nodiscard]] u64 size() const noexcept { return data_.size(); }

  private:
    std::span<const u8> data_;
};

struct Image {
    u64 extent = 0;  // bytes of the file that the headers account for; 0: not an executable
    bool managed = false;
};

// Machine numbers of PE and ELF files.
std::optional<Kind> pe_machine(u16 m) {
    switch (m) {
        case 0x014C:
            return Kind::x86;
        case 0x8664:
            return Kind::x64;
        default:
            return std::nullopt;
    }
}
std::optional<Kind> elf_machine(u16 m) {
    switch (m) {
        case 3:
            return Kind::x86;
        case 62:
            return Kind::x64;
        default:
            return std::nullopt;
    }
}

Image parse_pe(const Bytes& in, std::vector<CodeRange>& out) {
    const u64 pe = in.get<u32>(0x3C);
    if (in.get<u32>(pe) != 0x4550) return {};
    const u16 sections = in.get<u16>(pe + 6), optional_size = in.get<u16>(pe + 20);
    const u16 magic = in.get<u16>(pe + 24);
    if (sections == 0 || sections > 96 || (magic != 0x10B && magic != 0x20B)) return {};
    const u64 directories = pe + 24 + (magic == 0x20B ? 112 : 96);
    Image image{.extent = in.get<u32>(pe + 24 + 60)};
    image.managed = in.get<u32>(directories + 14 * 8) != 0;  // .NET: "code" is mostly not machine code
    const auto kind = pe_machine(in.get<u16>(pe + 4));
    for (unsigned i = 0; i < sections; ++i) {
        const u64 s = pe + 24 + optional_size + 40 * u64{i};
        const u32 virtual_size = in.get<u32>(s + 8), address = in.get<u32>(s + 12);
        const u32 size = in.get<u32>(s + 16), offset = in.get<u32>(s + 20), flags = in.get<u32>(s + 36);
        image.extent = std::max(image.extent, u64{offset} + size);
        const u32 used = virtual_size ? std::min(size, virtual_size) : size;
        if ((flags & 0x20000000) && used && kind && !image.managed)
            out.push_back({offset, used, address, *kind});
    }
    return image;
}

Image parse_elf(const Bytes& in, std::vector<CodeRange>& out) {
    const u8 bits = in.get<u8>(4);
    if ((bits != 1 && bits != 2) || in.get<u8>(5) != 1) return {};  // little-endian only
    const bool wide = bits == 2;
    const auto word = [&](u64 at) { return wide ? in.get<u64>(at) : in.get<u32>(at); };
    const auto kind = elf_machine(in.get<u16>(18));
    const u64 segments = word(wide ? 32 : 28), table = word(wide ? 40 : 32);
    const u64 tail = wide ? 54 : 42;  // sizes and numbers of the table entries
    const u16 segment_size = in.get<u16>(tail), segment_count = in.get<u16>(tail + 2);
    const u16 section_size = in.get<u16>(tail + 4), section_count = in.get<u16>(tail + 6);
    if (segment_count > 256) return {};
    Image image{.extent = 64};
    const std::size_t before = out.size();
    // Section headers sit at the end of the file and are more precise; segments are always at hand.
    if (section_size >= 40 && table && table + u64{section_size} * section_count <= in.size()) {
        image.extent = table + u64{section_size} * section_count;
        for (unsigned i = 0; i < section_count; ++i) {
            const u64 s = table + u64{section_size} * i;
            const u32 type = in.get<u32>(s + 4);
            const u64 flags = word(s + 8), address = word(s + (wide ? 16 : 12)),
                      offset = word(s + (wide ? 24 : 16));
            const u64 size = word(s + (wide ? 32 : 20));
            if (type == 1 && (flags & 4) && size && kind)
                out.push_back({offset, size, static_cast<u32>(address), *kind});
        }
    }
    for (unsigned i = 0; i < segment_count; ++i) {
        const u64 s = segments + u64{segment_size} * i;
        const u32 type = in.get<u32>(s), flags = in.get<u32>(s + (wide ? 4 : 24));
        const u64 offset = word(s + (wide ? 8 : 4)), address = word(s + (wide ? 16 : 8)),
                  size = word(s + (wide ? 32 : 16));
        image.extent = std::max(image.extent, offset + size);
        if (type == 1 && (flags & 1) && size && kind && out.size() == before) {
            out.push_back({offset, size, static_cast<u32>(address), *kind});
        }
    }
    return image;
}

Image parse_image(std::span<const u8> data, std::vector<CodeRange>& out) {
    const Bytes in(data);
    if (in.get<u16>(0) == 0x5A4D) return parse_pe(in, out);
    if (in.get<u32>(0) == 0x464C457F) return parse_elf(in, out);
    return {};
}

// -------------------------------------------------------------------------------------------------
// Recognising code by its looks
// -------------------------------------------------------------------------------------------------

// How much more likely something is in code than in other data, made by bench/exe/exe_detect_train.cpp:
//   kEvidence[wide][opcode]: in quarters of a bit, the one-byte opcodes, then those behind 0F
//   kByteEvidence[byte]: in 1/16 bit, for a quick first test that needs no instructions
#include "detect.inc"

constexpr std::size_t kWindow = 4096;
constexpr std::size_t kGlance = 512;  // enough for most windows
constexpr std::size_t kStretch = 16 * kWindow;

// What comes out when a stretch is read as code.
struct Reading {
    std::array<u16, 512> seen{};  // how often each opcode occurs, numbered like kEvidence
    unsigned count = 0;           // instructions
    unsigned rex = 0;             // REX prefixes
    unsigned jumps = 0,
             good = 0;  // jumps to somewhere in the stretch, and those of them that lead to an instruction
};

// Follows the instructions in p[0, size). Reads up to 40 bytes more.
template <bool Wide>
FURL_NOINLINE Reading read_as(const u8* p, unsigned size) {
    static_assert(TokenMap::kSize >= kWindow);
    TokenMap map;
    std::array<u64, kWindow / 64> starts{};
    std::array<u16, kWindow> targets;
    Reading r;
    unsigned last = 0;
    map.build<Wide>(p, size, false);
    for (unsigned at = 0; at < size; ++r.count) {
        unsigned head = map.head(at), shape = map.shape(at);
        if (head == 0) [[unlikely]] {
            const Token t = scan<Wide>(p + at, at - last == 1 && p[last] == 0x66);
            head = t.head();
            shape = shape::of(t);
        }
        starts[at / 64] |= u64{1} << at % 64;
        const bool prefix = Wide && (p[at] & 0xF0) == 0x40;
        r.rex += prefix;
        const u8* const op = p + at + prefix;
        ++r.seen[op[0] == 0x0F ? 256 + op[1] : op[0]];
        const Token& t = shape::kTokens[shape];
        last = at;
        at += head + t.size();
        if (t.imm_kind() >= kRel8 && t.imm_kind() <= kJmp32) {
            const i64 to = i64{at} + (t.imm_kind() == kRel8 ? load<i8>(p + at - 1) : load<i32>(p + at - 4));
            // The first few instructions may be off, and the last ones are not known yet.
            targets[r.jumps] = static_cast<u16>(to);
            r.jumps += to >= 64 && to < static_cast<i64>(size) - 16;
        }
    }
    for (unsigned i = 0; i < r.jumps; ++i)
        r.good += static_cast<unsigned>(starts[targets[i] / 64] >> targets[i] % 64 & 1);
    return r;
}

// The evidence for code per 64 instructions: positive for code, far below 0 for anything else.
template <bool Wide>
int score_of(const Reading& r) {
    // Jumps in code lead to instructions; in other data less than half of them do.
    int sum = 9 * static_cast<int>(r.good) / 2 - 14 * static_cast<int>(r.jumps - r.good);
    // The same instruction over and over is a sign of data, whatever it is.
    const int n = static_cast<int>(r.count), most = std::max(n, 8) / 8;
    int counted = 0;
    for (unsigned i = 0; i < 512; ++i) {
        const int times = std::min<int>(r.seen[i], most);
        sum += kEvidence[Wide][i] * times;
        counted += times;
    }
    sum -= 6 * (n - counted);
    if (Wide) sum += 16 * std::min(static_cast<int>(r.rex), n / 3) - 2 * n;
    return 64 * sum / n;
}

constexpr int kSure = 100, kPossible = -100, kClear = 400, kHopeless = -350;  // scores

// The first test: whether the kGlance bytes at p could be code at all. Most other data ends here.
bool smells_like_code(const u8* p) {
    int sum = 0;
    for (std::size_t i = 0; i < kGlance; ++i) sum += kByteEvidence[p[i]];
    return sum > -static_cast<int>(kGlance) * 16 / 5;
}

struct Opinion {
    int score;
    bool wide;
};
// Whether p[0, size) is code. `known`: what kind it would be. Needs kWindow readable bytes or `size` + 40.
Opinion judge(const u8* p, unsigned size, std::optional<Kind> known) {
    const auto look = [&](unsigned n) -> Opinion {
        int wide = -9999;
        if (known != Kind::x86) {
            const Reading r = read_as<true>(p, n);
            wide = score_of<true>(r);
            // Reading 32-bit code as 64-bit code works too well to tell them apart, but only one has
            // prefixes.
            if (known || r.rex * 12 >= r.count) return {wide, true};
        }
        return {std::max(wide, score_of<false>(read_as<false>(p, n))), false};
    };
    const unsigned glance = std::min<unsigned>(size, kGlance);
    const Opinion first = look(glance);
    return glance == size || first.score > kClear || first.score < kHopeless ? first : look(size);
}

// Adds what looks like code in data[from, to). `known`: the headers say that there is code of this kind;
// still, linkers mix all sorts of data into it. `address` belongs to data[from].
void find_x86(std::span<const u8> data, std::size_t from, std::size_t to, u32 address,
              std::optional<Kind> known, std::vector<Region>& out) {
    // The walk may look a little beyond a window; at the very end of the data it needs a copy.
    std::array<u8, kWindow + kSlack> copy;
    const auto look = [&](std::size_t at, std::size_t size, auto&& how) {
        const u8* p = data.data() + at;
        if (at + size + kSlack > data.size()) {
            std::memcpy(copy.data(), p, size);
            std::memset(copy.data() + size, 0, copy.size() - size);
            p = copy.data();
        }
        return how(p, static_cast<unsigned>(size));
    };
    // Most data without headers has no code in it. A few glances at every stretch of 64 KB tell where a
    // closer look is worth the time, there and next to it.
    const auto promising = [&](std::size_t stretch) {
        const std::size_t begin = from + stretch * kStretch;
        if (begin >= to) return false;
        if (to - begin < 2 * kWindow) return true;  // too short to be skipped
        for (std::size_t at = begin + kWindow; at < begin + kStretch && at + kGlance <= to;
             at += 4 * kWindow) {
            if (!smells_like_code(data.data() + at)) continue;
            if (look(at, kGlance, [](const u8* p, unsigned n) { return judge(p, n, std::nullopt); }).score >
                kPossible)
                return true;
        }
        return false;
    };
    bool before = false, here = !known && promising(0);
    const std::size_t first = out.size();
    std::size_t begin = 0, end = 0;  // the region being built
    unsigned sure = 0, doubts = 0;
    std::size_t votes[2] = {};
    const auto close = [&] {
        // A single window proves little.
        if (sure >= (known ? 1u : 2u)) {
            out.push_back({static_cast<u32>(begin), static_cast<u32>(end - begin),
                           static_cast<u32>(address + (begin - from)), Kind::x64});
        }
        sure = 0;
    };
    for (std::size_t at = from; at < to;) {
        if (!known && (at - from) % kStretch == 0) {
            const bool next = promising((at - from) / kStretch + 1);
            const bool skip = !(before || here || next);
            before = std::exchange(here, next);
            if (skip) {
                if (sure) close();
                at = std::min(at + kStretch, to);
                continue;
            }
        }
        const std::size_t size = std::min(kWindow, to - at);
        Opinion opinion{known || (sure && doubts == 0) ? kClear : kHopeless,
                        known == Kind::x64};  // too little to tell
        if (size >= kGlance) {
            // Inside of code, a window may begin with a table.
            if (known || sure || smells_like_code(data.data() + at) ||
                smells_like_code(data.data() + at + size - kGlance)) {
                opinion = look(at, size, [&](const u8* p, unsigned n) { return judge(p, n, known); });
            } else {
                opinion.score = kHopeless;
            }
        }
        if (opinion.score > kSure) {
            if (sure == 0) begin = at;
            ++sure;
            ++votes[opinion.wide];
            doubts = 0;
            end = at + size;
        } else if (sure && (doubts += opinion.score > kPossible ? 1 : 2) > 3) {
            close();
        }
        at += size;
    }
    close();
    // One file is of one kind.
    const Kind kind = known ? *known : votes[1] * 4 >= votes[0] ? Kind::x64 : Kind::x86;
    for (std::size_t i = first; i < out.size(); ++i) out[i].kind = kind;
}

// -------------------------------------------------------------------------------------------------
// Tables of PE files. They have so much structure that they are recognised by it; headers would seldom be
// at hand, as big files come in pieces.
// -------------------------------------------------------------------------------------------------

// An entry of the exception table that is followed by the one of a later function, or the last one.
bool is_exception_entry(const u8* p, bool last = false) {
    const u32 begin = load<u32>(p), end = load<u32>(p + 4), info = load<u32>(p + 8);
    return begin && end - begin - 1 < 1u << 22 && info && info % 4 == 0 &&
           (last || load<u32>(p + 12) - end < 1u << 18);
}
// An entry of a list of aligned addresses that is followed by a higher one, or the last one.
template <unsigned Stride>
bool is_list_entry(const u8* p, bool last = false) {
    const u32 address = load<u32>(p);
    if (address == 0 || address % 16 != 0 || (Stride == 5 && p[4] >= 16)) return false;
    return last || (load<u32>(p + Stride) % 16 == 0 && load<u32>(p + Stride) - address - 1 < 1u << 22);
}

// The table that has an entry at `at`, in data[from, to). Tolerates a few odd entries.
template <std::size_t Stride, class Check>
std::pair<std::size_t, std::size_t> table_around(const u8* data, std::size_t from, std::size_t at,
                                                 std::size_t to, Check&& check) {
    std::size_t begin = at, end = at;
    while (begin >= from + Stride && check(data + begin - Stride, false)) begin -= Stride;
    unsigned odd = 0;
    for (; at + 2 * Stride <= to && odd < 4; at += Stride) {
        const bool good = check(data + at, false);
        odd = good ? 0 : odd + 1;
        if (good) end = at + Stride;
    }
    // The last entry has no successor.
    if (end + Stride <= to && check(data + end, true)) end += Stride;
    return {begin, end};
}

// Whether most of the 16 words at p look like entries of relocations: the upper four bits are the type.
bool has_relocation_types(const u8* p) {
    const __m256i types = _mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p)),
                                           _mm256_set1_epi16(static_cast<short>(0xF000)));
    const __m256i narrow = _mm256_cmpeq_epi16(types, _mm256_set1_epi16(0x3000));
    const __m256i wide = _mm256_cmpeq_epi16(types, _mm256_set1_epi16(static_cast<short>(0xA000)));
    return std::popcount(static_cast<u32>(_mm256_movemask_epi8(_mm256_or_si256(narrow, wide)))) >= 16;
}

struct Table {
    std::size_t begin = 0, end = 0;
    Kind kind{};
    [[nodiscard]] std::size_t size() const { return end - begin; }
};

// Relocations whose first page header is in data[at, stop), with all that follow up to `to`.
Table find_relocations(const u8* p, std::size_t at, std::size_t stop, std::size_t to, std::size_t smallest) {
    for (; at < stop && at + 40 <= to; at += 32) {
        // Places where an address of a page is followed by a plausible size.
        const __m256i page = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + at));
        const __m256i size = _mm256_sub_epi32(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + at + 4)), _mm256_set1_epi32(12));
        const __m256i aligned = _mm256_cmpeq_epi32(_mm256_slli_epi32(page, 20), _mm256_setzero_si256());
        const __m256i small = _mm256_cmpeq_epi32(_mm256_srli_epi32(size, 13), _mm256_setzero_si256());
        auto hits =
            static_cast<unsigned>(_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_and_si256(aligned, small))));
        for (; hits; hits &= hits - 1) {
            const std::size_t begin = at + 4 * static_cast<std::size_t>(std::countr_zero(hits));
            std::size_t end = begin;
            u32 last = 0;
            while (end + 12 <= to && load<u32>(p + end) > last && RelocationTable::check(p + end, to - end)) {
                last = load<u32>(p + end);
                end += load<u32>(p + end + 4);
            }
            if (end - begin >= smallest) return {begin, end, Kind::relocations};
        }
    }
    return {};
}

// Finds tables in data[from, to). `align`: where multiples of 4 of the file are.
void find_tables(std::span<const u8> data, std::size_t from, std::size_t to, u32 align,
                 std::vector<Region>& out) {
    constexpr std::size_t kStep = 1024;     // how far apart the looks are
    constexpr std::size_t kSmallest = 256;  // not worth it below
    constexpr unsigned kProof = 6;          // entries in a row
    const u8* const p = data.data();
    std::size_t at = from + ((align - from) & 3);
    std::size_t searched = 0;  // no relocations start before this

    // Tries one kind of table at a place. Follows it only if it is longer than what was found before: with
    // some alignments, the bytes of an address and its neighbours look like an address as well.
    const auto attempt = [&]<std::size_t Stride>(std::integral_constant<std::size_t, Stride>, Table& best,
                                                 std::size_t place, Kind kind, auto&& check) {
        for (unsigned i = 0; i < kProof; ++i) {
            if (!check(p + place + i * Stride, false)) return;
        }
        const auto [begin, end] = table_around<Stride>(p, from, place, to, check);
        if (end - begin > best.size()) best = {begin, end, kind};
    };
    const auto target = [](const u8* q, bool last) { return is_list_entry<4>(q, last); };
    const auto flagged = [](const u8* q, bool last) { return is_list_entry<5>(q, last); };
    const auto exception = [](const u8* q, bool last) { return is_exception_entry(q, last); };

    while (at + kSmallest <= to) {
        Table found;
        // Relocations first: pairs of them can look like an address.
        if (has_relocation_types(p + at)) {
            // The table began somewhere since the last look, or its first pages were too odd to be noticed.
            const std::size_t begin = std::max({from, searched, at > 2 * kStep ? at - 2 * kStep : 0});
            const std::size_t stop = std::min(at + 8 * kStep, to);
            found = find_relocations(p, begin + ((align - begin) & 3), stop, to, kSmallest);
            searched = stop;
        }
        if (found.size() == 0) {
            attempt(std::integral_constant<std::size_t, 4>{}, found, at, Kind::targets, target);
            for (std::size_t i = 0; i < 5; ++i)
                attempt(std::integral_constant<std::size_t, 5>{}, found, at + i, Kind::flagged_targets,
                        flagged);
        }
        // Three addresses in order can look like an entry of the exception table.
        for (std::size_t i = 0; i < 12 && found.size() == 0; i += 4)
            attempt(std::integral_constant<std::size_t, 12>{}, found, at + i, Kind::exceptions, exception);
        if (found.size() >= kSmallest) {
            out.push_back({static_cast<u32>(found.begin), static_cast<u32>(found.size()), 0, found.kind});
            from = found.end;
            at = from + ((align - from) & 3);
        } else {
            at += kStep;
        }
    }
}

// Files can lie inside of each other, and headers can say anything: brings regions into order and cuts what
// overlaps.
void untangle(std::vector<Region>& regions) {
    std::ranges::stable_sort(regions, {}, &Region::offset);
    std::size_t kept = 0, end = 0;
    for (Region r : regions) {
        const std::size_t stop = std::size_t{r.offset} + r.size;
        if (stop <= end) continue;
        if (r.offset < end) {
            if (r.kind != Kind::x86 && r.kind != Kind::x64)
                continue;  // a table without its beginning is none
            const u32 cut = static_cast<u32>(end - r.offset);
            r.offset += cut;
            r.address += cut;
            r.size -= cut;
        }
        regions[kept++] = r;
        end = stop;
    }
    regions.resize(kept);
}

}  // namespace

std::vector<CodeRange> code_ranges(std::span<const std::uint8_t> file_begin) {
    std::vector<CodeRange> ranges;
    parse_image(file_begin, ranges);
    std::ranges::sort(ranges, {}, &CodeRange::offset);
    return ranges;
}

void clip(std::span<const CodeRange> ranges, std::uint64_t begin, std::uint32_t size,
          std::vector<Region>& out, std::uint32_t at) {
    for (const CodeRange& r : ranges) {
        const u64 from = std::max(r.offset, begin), to = std::min(r.offset + r.size, begin + size);
        const u64 last = out.empty() ? 0 : u64{out.back().offset} + out.back().size;
        if (from >= to || from - begin + at < last) continue;  // outside, or overlapping sections
        out.push_back({static_cast<u32>(from - begin + at), static_cast<u32>(to - from),
                       static_cast<u32>(r.address + (from - r.offset)), r.kind});
    }
}

void find_code(std::span<const std::uint8_t> block, std::uint32_t position, std::vector<Region>& out) {
    out.clear();
    std::vector<CodeRange> ranges;
    // Parts of the block that belong to the same file, and the place in the block where that file begins.
    struct Part {
        std::size_t from, to;
        u32 origin;
    };
    std::vector<Part> parts;
    std::size_t done = 0;  // everything before is settled
    const u8* const p = block.data();
    std::size_t i = 0;
    const auto at_header = [&](std::size_t from) {
        // Next position where a PE or ELF file could start.
        const __m256i m = _mm256_set1_epi8('M'), z = _mm256_set1_epi8('Z');
        const __m256i del = _mm256_set1_epi8(0x7F), e = _mm256_set1_epi8('E');
        for (; from + 33 <= block.size(); from += 32) {
            const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + from));
            const __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + from + 1));
            const __m256i hit =
                _mm256_or_si256(_mm256_and_si256(_mm256_cmpeq_epi8(a, m), _mm256_cmpeq_epi8(b, z)),
                                _mm256_and_si256(_mm256_cmpeq_epi8(a, del), _mm256_cmpeq_epi8(b, e)));
            if (const auto bits = static_cast<u32>(_mm256_movemask_epi8(hit)))
                return from + std::countr_zero(bits);
        }
        return block.size();
    };
    for (i = at_header(0); i < block.size(); i = at_header(i)) {
        ranges.clear();
        const Image image = parse_image(block.subspan(i), ranges);
        if (image.extent < 64) {
            ++i;
            continue;
        }
        find_x86(block, done, i, static_cast<u32>(position + done), std::nullopt, out);
        parts.push_back({done, i, 0u - position});
        std::ranges::sort(ranges, {}, &CodeRange::offset);
        const std::size_t left = block.size() - i;
        std::size_t after = i;  // end of the last range: sections should not overlap, but who knows
        for (const CodeRange& r : ranges) {
            const std::size_t from = i + static_cast<std::size_t>(std::min<u64>(r.offset, left));
            const std::size_t to = i + static_cast<std::size_t>(std::min<u64>(r.offset + r.size, left));
            if (from < after || from >= to) continue;
            find_x86(block, from, to, r.address, r.kind, out);
            after = to;
        }
        const std::size_t end = i + static_cast<std::size_t>(std::min<u64>(image.extent, left));
        parts.push_back({i, end, static_cast<u32>(i)});
        done = std::max(done, end);  // a file inside of another one ends before that
        // Look for more files behind this one's code: installers carry programs in their resources.
        i = out.empty() ? i + 64
                        : std::max<std::size_t>(i + 64, out.back().offset + std::size_t{out.back().size});
    }
    find_x86(block, done, block.size(), static_cast<u32>(position + done), std::nullopt, out);
    parts.push_back({done, block.size(), 0u - position});

    // Tables are between the code.
    untangle(out);
    const std::size_t code = out.size();
    std::size_t next = 0, covered = 0;
    for (const Part& part : parts) {
        std::size_t from = std::max(part.from, covered);
        if (from >= part.to) continue;
        covered = part.to;
        for (; next < code && out[next].offset < part.to; ++next) {
            if (from < out[next].offset) find_tables(block, from, out[next].offset, part.origin, out);
            from = std::max(from, std::size_t{out[next].offset} + out[next].size);
        }
        if (from < part.to) find_tables(block, from, part.to, part.origin, out);
    }
    untangle(out);
}

}  // namespace furl::exe
