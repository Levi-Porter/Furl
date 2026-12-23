// Tests of the executable filter.
//   exe_test [--quick] [files...]
// Everything is generated from a fixed seed; given files are round-tripped in addition.
//   exe_test --freeze file
// writes a new sample for test_frozen(). Only for a change of the format, which archives do not survive.
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <vector>

#include "codec/exe/exe.hpp"
#include "codec/exe/x86_heads.hpp"

namespace {

using namespace furl::exe;
using Bytes = std::vector<std::uint8_t>;
using Rng = std::mt19937_64;

int failures = 0;

#define CHECK(condition, ...)                                           \
    do {                                                                \
        if (!(condition)) {                                             \
            ++failures;                                                 \
            std::printf("%s:%d: %s: ", __FILE__, __LINE__, #condition); \
            std::printf(__VA_ARGS__);                                   \
            std::printf("\n");                                          \
        }                                                               \
    } while (false)

// A copy with the slack that the interface asks for, filled with a value that must not matter.
Bytes padded(std::span<const std::uint8_t> data, std::uint8_t filler) {
    Bytes b(data.size() + kSlack, filler);
    std::memcpy(b.data(), data.data(), data.size());
    return b;
}

struct Coders {
    Encoder encoder;
    Decoder decoder;
    Bytes main, side;
};

// Encodes, decodes and compares. Returns the coded size.
std::size_t round_trip(Coders& c, std::span<const std::uint8_t> data, std::span<const Region> regions,
                       const char* what) {
    const Bytes in = padded(data, 0xE8);
    c.encoder.encode({in.data(), data.size()}, regions, c.main, c.side);
    CHECK(c.main.size() <= data.size(), "%s: main stream grew", what);
    const Bytes main = padded(c.main, 0x48), side = padded(c.side, 0xFF);
    // Guard bytes in front, and slack behind that may be used but not relied on.
    Bytes out(64 + data.size() + kSlack, 0xA5);
    const bool ok = c.decoder.decode({main.data(), c.main.size()}, {side.data(), c.side.size()},
                                     {out.data() + 64, data.size()});
    CHECK(ok, "%s: decode failed", what);
    CHECK(std::memcmp(out.data() + 64, data.data(), data.size()) == 0, "%s: wrong contents", what);
    CHECK(out[63] == 0xA5, "%s: wrote before the block", what);
    return c.main.size() + c.side.size();
}

// Something that looks like compiled code: typical instructions, functions, jumps, calls and padding.
Bytes fake_code(Rng& rng, std::size_t size, bool wide) {
    Bytes b;
    std::vector<std::size_t> functions{0};
    const auto put = [&](std::initializer_list<int> v) {
        for (int x : v) b.push_back(static_cast<std::uint8_t>(x));
    };
    const auto put32 = [&](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) b.push_back(static_cast<std::uint8_t>(v >> 8 * i));
    };
    // Most jumps lead to an instruction: one of the last, or the one that comes after a few more.
    std::vector<std::size_t> starts;
    std::vector<std::pair<std::size_t, std::size_t>>
        open;  // place of a rel8, number of the instruction it leads to
    const auto jump8 = [&](int op) {
        if (rng() % 8 == 0) return put({op, static_cast<int>(rng() % 256)});
        const std::size_t to = starts[starts.size() - 1 - rng() % std::min<std::size_t>(starts.size(), 12)];
        if (rng() % 2) return put({op, static_cast<int>(to - b.size() - 2) & 255});
        put({op, 0});
        open.push_back({b.size() - 1, starts.size() + rng() % 12});
    };
    while (b.size() < size) {
        for (std::size_t i = open.size(); i-- > 0;) {
            if (open[i].second != starts.size()) continue;
            b[open[i].first] = static_cast<std::uint8_t>(b.size() - open[i].first - 1);
            open.erase(open.begin() + static_cast<std::ptrdiff_t>(i));
        }
        starts.push_back(b.size());
        const int r = static_cast<int>(rng() % 8);
        switch (rng() % 20) {
            case 0:
            case 1:
                if (wide) put({0x48});
                put({0x8B, 0x40 | r | r << 3, 0x24, static_cast<int>(rng() % 16 * 8)});
                break;
            case 2:
                if (wide) put({0x48});
                put({0x89, 0xC0 | r});
                break;
            case 3:
                put({0xE8});
                put32(static_cast<std::uint32_t>(functions[rng() % functions.size()] - b.size() - 4));
                break;
            case 4:
                jump8(0x74 + (r & 1));
                break;
            case 5:
                put({0x0F, 0x84});
                put32(static_cast<std::uint32_t>(rng() % 2000));
                break;
            case 6:
                put({0x8D, 0x05 | r << 3});
                put32(static_cast<std::uint32_t>(0x100000 + rng() % 64 * 8 - b.size()));
                break;
            case 7:
                put({0xC7, 0x40 | (r & 3), static_cast<int>(rng() % 64)});
                put32(static_cast<std::uint32_t>(rng() % 9 ? rng() % 16 : rng()));
                break;
            case 8:
                put({0x81, 0xEC});
                put32(static_cast<std::uint32_t>(rng() % 4096));
                break;
            case 9:
                jump8(0xEB);
                break;
            case 10:
                put({0xE9});
                put32(static_cast<std::uint32_t>(0u - rng() % 3000));
                break;
            case 11:
                put({0x66, 0xC7, 0x45, r, 1, 2});
                break;
            case 12:
                put({0xF3, 0x0F, 0x10, 0x05});
                put32(static_cast<std::uint32_t>(rng() % 100000));
                break;
            case 13:
                put({0x83, 0xC0 | r, static_cast<int>(rng() % 32)});
                break;
            case 14:
                if (wide) {
                    put({0x48, 0xB8 | r});
                    put32(static_cast<std::uint32_t>(rng()));
                    put32(static_cast<std::uint32_t>(rng() % 3));
                }
                break;
            case 15:
                put({0x0F, 0x1F, 0x44, 0x00, 0x00});
                break;
            case 16:
            case 17: {
                put({0xC3});
                for (std::size_t end =
                         (b.size() + 6 + (rng() % 2 ? 15 : 3)) & ~std::size_t{rng() % 2 ? 15u : 3u};
                     b.size() < end;)
                    put({0xCC});
                functions.push_back(b.size());
                break;
            }
            default:
                put({0x50 | r});
                break;
        }
    }
    b.resize(size);
    return b;
}

constexpr Kind kKinds[] = {
    Kind::x86, Kind::x64, Kind::exceptions, Kind::targets, Kind::flagged_targets, Kind::relocations};

// A table of the given kind as a linker would write it, of about `size` bytes.
Bytes fake_table(Rng& rng, std::size_t size, Kind kind) {
    Bytes b;
    const auto put = [&](std::uint32_t v, int bytes) {
        for (int i = 0; i < bytes; ++i) b.push_back(static_cast<std::uint8_t>(v >> 8 * i));
    };
    std::uint32_t at = 0x1000, info = 0x80000;
    if (kind == Kind::relocations) {
        const std::uint32_t type = rng() % 2 ? 10 : 3, unit = type == 10 ? 8 : 4;
        while (b.size() < size) {
            const std::size_t header = b.size();
            put(at, 4), put(0, 4);
            for (std::uint32_t offset = rng() % 64 * unit; offset < 4096;
                 offset += static_cast<std::uint32_t>(rng() % 4 ? 1 : 1 + rng() % 30) * unit) {
                put(type << 12 | offset, 2);
            }
            if (b.size() % 4) put(0, 2);
            const auto n = static_cast<std::uint32_t>(b.size() - header);
            std::memcpy(&b[header + 4], &n, 4);
            at += 4096 * static_cast<std::uint32_t>(1 + (rng() % 8 == 0));
        }
        return b;
    }
    while (b.size() < size) {
        if (kind == Kind::exceptions) {
            const auto length = static_cast<std::uint32_t>(1 + rng() % 700);
            put(at, 4), put(at + length, 4);
            if (rng() % 3)
                put(info += static_cast<std::uint32_t>(rng() % 7 + 1) * 4, 4);
            else
                put(info - static_cast<std::uint32_t>(rng() % 40) * 4, 4);
            at += length;
            if (rng() % 4) at = (at + 15) & ~15u;
        } else {
            put(at, 4);
            if (kind == Kind::flagged_targets) put(rng() % 50 == 0, 1);
            at += static_cast<std::uint32_t>(1 + rng() % 60) * 16;
        }
    }
    return b;
}

Bytes random_bytes(Rng& rng, std::size_t size, int kind) {
    Bytes b(size);
    static constexpr std::uint8_t kLively[] = {0x0F, 0x48, 0x66, 0xFF, 0xF6, 0x04, 0x8B, 0x40,
                                               0x24, 0x25, 0xC4, 0x62, 0xCC, 0x90, 0xB8, 0x1F,
                                               0x67, 0xF7, 0xA1, 0xE8, 0xE9, 0x0F};
    for (auto& x : b) {
        x = kind == 0   ? static_cast<std::uint8_t>(rng())
            : kind == 1 ? kLively[rng() % std::size(kLively)]
            : kind == 2 ? static_cast<std::uint8_t>("the quick brown fox\n"[rng() % 20])
            : kind == 3 ? std::uint8_t{0xCC}
                        : std::uint8_t{0};
    }
    return b;
}

// The fast token map must agree with the byte-by-byte scanner wherever it claims to know the answer.
void test_token_map(int rounds) {
    using namespace furl::exe::detail;
    Rng rng(1);
    auto map = std::make_unique<TokenMap>();
    for (int round = 0; round < rounds; ++round) {
        const bool wide = round & 1;
        Bytes b = round % 3 == 0 ? fake_code(rng, 65536, wide) : random_bytes(rng, 65536, round % 3 - 1);
        b.resize(b.size() + 128);
        const unsigned window = 1 + static_cast<unsigned>(rng() % TokenMap::kSize);
        unsigned mapped = 0;
        for (unsigned i = 0; i < 65536; ++i) {
            if (i == 0 || i == mapped + window) {
                mapped = i;
                const unsigned n = std::min(window, 65536 - i);
                if (wide)
                    map->build<true>(&b[i], n, i != 0);
                else
                    map->build<false>(&b[i], n, i != 0);
            }
            const bool small = i && b[i - 1] == 0x66;
            const Token t = wide ? scan<true>(&b[i], small) : scan<false>(&b[i], small);
            CHECK(t.head() >= 1 && t.head() <= kMaxHead, "head of %u bytes", t.head());
            const std::uint32_t expected = t.bits & ~Token::kInvalid;
            const unsigned head = map->head(i - mapped);
            if (head)
                CHECK(shape::kTokens[map->shape(i - mapped)].bits + head == expected,
                      "position %u: %02x %02x %02x %02x", i, b[i], b[i + 1], b[i + 2], b[i + 3]);
            CHECK(shape::kTokens[shape::of(t)].bits + t.head() == expected, "shape of position %u", i);
            if (failures > 20) return;
        }
    }
}

void test_round_trips(int rounds) {
    Rng rng(2);
    Coders c;
    // Every tiny size, to catch tokens that are cut off.
    for (std::uint32_t size = 0; size <= 64; ++size) {
        for (int kind = 0; kind < 5; ++kind) {
            const Bytes b = random_bytes(rng, size, kind);
            for (const Kind k : kKinds) {
                const Region r{0, size, static_cast<std::uint32_t>(rng()), k};
                round_trip(c, b, {&r, size ? 1u : 0u}, "tiny");
            }
        }
    }
    for (int round = 0; round < rounds; ++round) {
        const bool wide = rng() & 1;
        const std::size_t size = rng() % (round % 8 ? 200000 : 2000000);
        const int kind = static_cast<int>(rng() % 8);
        Bytes b = kind < 5 ? random_bytes(rng, size, kind) : fake_code(rng, size, wide);
        for (int i = 0; kind == 7 && size && i < 200; ++i) b[rng() % size] = static_cast<std::uint8_t>(rng());
        // Up to four regions of either kind with gaps of any size, also at the very ends.
        std::vector<Region> regions;
        std::uint32_t at = 0;
        for (int i = 0; i < static_cast<int>(rng() % 5) && at < size; ++i) {
            at += rng() % 3 ? static_cast<std::uint32_t>(rng() % 3000) : 0;
            if (at >= size) break;
            const auto n = static_cast<std::uint32_t>(rng() % 4 ? 1 + rng() % (size - at) : size - at);
            const std::uint32_t address = rng() % 4 ? 0x1000 + at : static_cast<std::uint32_t>(rng());
            regions.push_back(
                {at, n, address,
                 rng() % 4 ? (wide ? Kind::x64 : Kind::x86) : kKinds[rng() % std::size(kKinds)]});
            at += n;
        }
        round_trip(c, b, regions, "random");
        if (failures > 20) return;
    }
}

std::uint64_t fingerprint(std::span<const std::uint8_t> data) {
    std::uint64_t h = 0xCBF29CE484222325;
    for (const std::uint8_t b : data) h = (h ^ b) * 0x100000001B3;
    return h;
}

// Streams as they are in existing archives, with something for every model.
#include "frozen.inc"

void test_frozen() {
    const Bytes main = padded(kFrozenMain, 0), side = padded(kFrozenSide, 0);
    Bytes out(kFrozenSize + kSlack);
    const bool ok = Decoder().decode({main.data(), std::size(kFrozenMain)},
                                     {side.data(), std::size(kFrozenSide)}, {out.data(), kFrozenSize});
    CHECK(ok && fingerprint({out.data(), kFrozenSize}) == kFrozenFingerprint,
          "the format has changed: old archives cannot be read");
}

void write_frozen(const char* path) {
    Rng rng(6);
    Bytes block = random_bytes(rng, 40, 2);
    std::vector<Region> regions;
    const auto add = [&](const Bytes& data, std::uint32_t address, Kind kind) {
        regions.push_back({static_cast<std::uint32_t>(block.size()), static_cast<std::uint32_t>(data.size()),
                           address, kind});
        block.insert(block.end(), data.begin(), data.end());
        block.push_back('.');
    };
    add(fake_code(rng, 6000, true), 0x1000, Kind::x64);
    add(fake_code(rng, 3000, true), 0x3000, Kind::x64);
    add(fake_code(rng, 4000, false), 0x401000, Kind::x86);
    for (const Kind kind : {Kind::exceptions, Kind::targets, Kind::flagged_targets, Kind::relocations})
        add(fake_table(rng, 600, kind), 0, kind);
    Coders c;
    round_trip(c, block, regions, "frozen");
    std::ofstream f(path);
    f << "// Made by exe_test --freeze.\nconstexpr std::size_t kFrozenSize = " << block.size()
      << ";\nconstexpr std::uint64_t kFrozenFingerprint = " << fingerprint(block) << "u;\n";
    const auto put = [&](const char* name, const Bytes& data) {
        f << "constexpr std::uint8_t " << name << "[] = {\n";
        for (std::size_t i = 0; i < data.size(); ++i)
            f << unsigned{data[i]} << (i % 32 == 31 || i + 1 == data.size() ? ",\n" : ",");
        f << "};\n";
    };
    put("kFrozenMain", c.main);
    put("kFrozenSide", c.side);
}

// Tables that are what they claim to be, with and without flaws, and pieces of them.
void test_tables(int rounds) {
    Rng rng(5);
    Coders c;
    for (int round = 0; round < rounds; ++round) {
        const Kind kind = kKinds[2 + rng() % 4];
        Bytes b = fake_table(rng, 100 + rng() % 60000, kind);
        const std::size_t perfect = b.size();
        if (round % 3 == 0) b.erase(b.begin(), b.begin() + static_cast<std::ptrdiff_t>(rng() % b.size()));
        if (round % 3 == 1)
            for (int i = 0; i < 5; ++i) b[rng() % b.size()] ^= static_cast<std::uint8_t>(1 + rng() % 255);
        const Region r{0, static_cast<std::uint32_t>(b.size()), 0, kind};
        const std::size_t coded = round_trip(c, b, {&r, 1}, "table");
        CHECK(round % 3 != 2 || coded < perfect / 2 + 100, "table of kind %d: %zu of %zu bytes",
              static_cast<int>(kind), coded, perfect);
        if (failures > 20) return;
    }
}

// Damaged streams must be survived. Run this under AddressSanitizer to make it count.
void test_damage(int rounds) {
    Rng rng(3);
    Coders c;
    Bytes code = fake_code(rng, 60000, true);
    std::vector<Region> regions{{100, 59000, 0x1000, Kind::x64}};
    for (const Kind kind : {Kind::exceptions, Kind::targets, Kind::flagged_targets, Kind::relocations}) {
        const Bytes table = fake_table(rng, 2000, kind);
        regions.push_back(
            {static_cast<std::uint32_t>(code.size()), static_cast<std::uint32_t>(table.size()), 0, kind});
        code.insert(code.end(), table.begin(), table.end());
    }
    const std::size_t code_size = code.size();
    code = padded(code, 0);
    const std::span<const std::uint8_t> block(code.data(), code_size);
    c.encoder.encode(block, regions, c.main, c.side);
    int noticed = 0;
    for (int round = 0; round < rounds; ++round) {
        Bytes main = c.main, side = c.side;
        std::size_t size = block.size();
        for (int n = 1 + static_cast<int>(rng() % 4); n > 0; --n) {
            switch (rng() % 6) {
                case 0:
                    main[rng() % main.size()] ^= static_cast<std::uint8_t>(1 + rng() % 255);
                    break;
                case 1:
                case 2:
                    side[rng() % side.size()] ^= static_cast<std::uint8_t>(1 + rng() % 255);
                    break;
                case 3:
                    side[rng() % std::min<std::size_t>(side.size(), 60)] ^=
                        static_cast<std::uint8_t>(1 + rng() % 255);
                    break;
                case 4:
                    (rng() & 1 ? main : side).resize(1 + rng() % (rng() & 1 ? main : side).size());
                    break;
                default:
                    size = rng() % 70000;
                    break;
            }
            if (main.empty() || side.empty()) break;
        }
        const std::size_t main_size = main.size(), side_size = side.size();
        main = padded(main, 0);
        side = padded(side, 0);
        Bytes out(size + kSlack);
        noticed += !c.decoder.decode({main.data(), main_size}, {side.data(), side_size}, {out.data(), size});
    }
    std::printf("damage: %d of %d noticed\n", noticed, rounds);
    // The decoder must still work afterwards.
    round_trip(c, block, regions, "after damage");
}

void test_detection() {
    Rng rng(4);
    std::vector<Region> regions;
    for (int kind = 0; kind < 5; ++kind) {
        const Bytes b = random_bytes(rng, 1 << 20, kind);
        find_code(b, 0, regions);
        CHECK(regions.empty(), "found code in random bytes of kind %d", kind);
    }
    Bytes b = random_bytes(rng, 100000, 2);
    const Bytes code = fake_code(rng, 300000, true);
    b.insert(b.end(), code.begin(), code.end());
    const Bytes tail = random_bytes(rng, 100000, 2);
    b.insert(b.end(), tail.begin(), tail.end());
    find_code(b, 0x5000, regions);
    CHECK(regions.size() == 1 && regions[0].kind == Kind::x64, "%zu regions", regions.size());
    if (regions.size() == 1) {
        const Region& r = regions[0];
        CHECK(r.offset > 92000 && r.offset < 108000 && r.size > 280000 && r.size < 312000, "%u + %u",
              r.offset, r.size);
        CHECK(r.address == r.offset + 0x5000, "address %x", r.address);
    }

    // Tables between text, at an odd place of a file.
    for (const Kind kind : {Kind::exceptions, Kind::targets, Kind::flagged_targets, Kind::relocations}) {
        b = random_bytes(rng, 9 + 4 * (rng() % 5000), 2);
        const std::size_t begin = b.size();
        const Bytes table = fake_table(rng, 30000, kind);
        b.insert(b.end(), table.begin(), table.end());
        b.insert(b.end(), tail.begin(), tail.end());
        find_code(b, 3, regions);
        CHECK(regions.size() == 1 && regions[0].kind == kind, "%zu regions for table of kind %d",
              regions.size(), static_cast<int>(kind));
        for (const Region& r : regions) {
            if (regions.size() != 1)
                std::printf("  %u + %u, kind %d\n", r.offset, r.size, static_cast<int>(r.kind));
        }
        if (regions.size() != 1) continue;
        const Region& r = regions[0];
        CHECK(r.offset == begin && r.size >= table.size() - 12 && r.size <= table.size(),
              "kind %d: %u + %u, not %zu + %zu", static_cast<int>(kind), r.offset, r.size, begin,
              table.size());
    }
}

// Programs inside of programs, cut off, with damaged headers: whatever is found has to be in order and
// inside.
void test_nested(const char* program, int rounds) {
    std::ifstream f(program, std::ios::binary);
    const Bytes whole((std::istreambuf_iterator<char>(f)), {});
    CHECK(whole.size() > 10000, "cannot read %s", program);
    if (whole.size() <= 10000) return;
    Rng rng(9);
    Coders c;
    std::vector<Region> regions;
    for (int i = 0; i < rounds; ++i) {
        Bytes b = random_bytes(rng, rng() % 3000, 2);
        for (int k = 1 + static_cast<int>(rng() % 5); k > 0; --k) {
            const std::size_t from = rng() % 3 ? 0 : rng() % whole.size(),
                              size = 1000 + rng() % std::min<std::size_t>(whole.size() - from, 400'000);
            const Bytes part(
                whole.begin() + static_cast<std::ptrdiff_t>(from),
                whole.begin() + static_cast<std::ptrdiff_t>(std::min(from + size, whole.size())));
            b.insert(b.begin() + static_cast<std::ptrdiff_t>(rng() % (b.size() + 1)), part.begin(),
                     part.end());
        }
        for (int k = static_cast<int>(rng() % 20); k > 0; --k)
            b[rng() % std::min<std::size_t>(b.size(), 6000)] ^= static_cast<std::uint8_t>(1u << (rng() % 8));
        find_code(b, static_cast<std::uint32_t>(rng()), regions);
        std::size_t end = 0;
        bool good = true;
        for (const Region& r : regions) {
            good = good && r.size && r.offset >= end && r.offset + std::size_t{r.size} <= b.size();
            end = r.offset + std::size_t{r.size};
        }
        CHECK(good, "nested programs, round %d: regions out of order", i);
        if (good) round_trip(c, b, regions, "nested programs");
        if (failures > 20) return;
    }
}

void test_file(const char* path) {
    std::ifstream f(path, std::ios::binary);
    const Bytes data((std::istreambuf_iterator<char>(f)), {});
    Coders c;
    std::vector<Region> regions;
    std::size_t total = 0, covered = 0;
    constexpr std::size_t kBlock = 5'000'011;
    for (std::size_t at = 0; at < data.size(); at += kBlock) {
        const std::span<const std::uint8_t> block(data.data() + at, std::min(kBlock, data.size() - at));
        find_code(block, static_cast<std::uint32_t>(at), regions);
        for (const Region& r : regions) covered += r.size;
        total += round_trip(c, block, regions, path);
    }
    std::printf("%s: %zu bytes, %zu of them code, main + side %zu\n", path, data.size(), covered, total);
}

}  // namespace

int main(int argc, char** argv) {
    bool quick = false;
    std::vector<const char*> files;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--freeze" && i + 1 < argc) return write_frozen(argv[i + 1]), 0;
        if (std::string(argv[i]) == "--quick")
            quick = true;
        else
            files.push_back(argv[i]);
    }
    test_frozen();
    test_token_map(quick ? 6 : 60);
    test_round_trips(quick ? 60 : 1500);
    test_tables(quick ? 100 : 3000);
    test_damage(quick ? 500 : 20000);
    test_detection();
    test_nested(argv[0], quick ? 300 : 3000);
    for (const char* f : files) test_file(f);
    std::printf(failures ? "%d FAILURES\n" : "all tests passed\n", failures);
    return failures != 0;
}
