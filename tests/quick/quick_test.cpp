// Tests of the quick codec.
//   quick_test [--quick] [--seed N]
// Everything is generated from the seed. Run it under AddressSanitizer to make the damage tests count.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <random>
#include <string_view>
#include <vector>

#include "codec/quick/format.hpp"
#include "codec/quick/quick.hpp"

namespace {

using namespace furl;
using Bytes = std::vector<u8>;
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

constexpr usize kGuard = 64;

// ---- things to compress
// -----------------------------------------------------------------------------------------

enum Kind { random_bytes, constant, periodic, skewed, pairs, text, records, copies, mixed, kKinds };
constexpr const char* kNames[] = {"random", "constant", "periodic", "skewed", "pairs",
                                  "text",   "records",  "copies",   "mixed"};

Bytes make(Rng& rng, usize n, int kind) {
    Bytes b(n);
    switch (kind) {
        case random_bytes:
            for (u8& x : b) x = static_cast<u8>(rng());
            break;
        case constant:
            std::memset(b.data(), static_cast<int>(rng() & 255), n);
            break;
        case periodic: {
            const usize size = 1 + rng() % (rng() % 2 ? 40 : 3000);
            for (usize i = 0; i < n; ++i) b[i] = i < size ? static_cast<u8>(rng()) : b[i - size];
            break;
        }
        case skewed:
            for (u8& x : b) x = static_cast<u8>(std::countr_zero(rng() | 1u << 20));
            break;
        case pairs: {
            // every byte allows only a few others after it
            u8 last = 0;
            const u32 choice = 1 + static_cast<u32>(rng() % 8);
            for (u8& x : b) x = last = static_cast<u8>(last * 37 + 11 + (rng() % choice) * 29);
            break;
        }
        case text: {
            static constexpr const char* kWords[] = {
                "the ", "of ", "and ", "compression ", "int ", "return ", "while ", "(",
                ")",    ";\n", "x",    "buffer ",      "0x",   "std::"};
            for (usize i = 0; i < n;) {
                const char* w = kWords[std::min<u64>(rng() % std::size(kWords), rng() % std::size(kWords))];
                for (; *w && i < n; ++w) b[i++] = static_cast<u8>(*w);
            }
            break;
        }
        case records: {
            const usize size = 1 + rng() % 40;
            for (usize i = 0; i < n; ++i) {
                const usize row = i / size, column = i % size;
                b[i] = static_cast<u8>(column < 4  ? row >> 8 * column
                                       : rng() % 8 ? (row ? b[i - size] : 7)
                                                   : rng());
            }
            break;
        }
        case copies:
            // short pieces copied from anywhere before, with bytes in between
            for (usize i = 0; i < n;) {
                for (usize k = rng() % 40 ? rng() % 6 : rng() % 600; k > 0 && i < n; --k)
                    b[i++] = static_cast<u8>(rng() % 3 ? rng() % 16 * 8 : rng());
                if (i == 0) continue;
                const usize from = rng() % 2 ? rng() % i : i - 1 - rng() % std::min<usize>(i, 300);
                for (usize k = 0, length = 2 + (rng() % 8 ? rng() % 14 : rng() % 600); k < length && i < n;
                     ++k, ++i)
                    b[i] = b[from + k];
            }
            break;
        default:
            for (usize i = 0; i < n;) {
                const usize part = std::min<usize>(n - i, 1 + rng() % (rng() % 4 ? 3000 : 300000));
                const Bytes p = make(rng, part, static_cast<int>(rng() % mixed));
                std::memcpy(b.data() + i, p.data(), part);
                i += part;
            }
    }
    return b;
}

// ---- round trips
// ------------------------------------------------------------------------------------------------

Bytes pack(const Bytes& data, u8 slack, quick::Workspace& ws) {
    Bytes in = data;
    in.resize(data.size() + kSlack, slack);
    Bytes out(quick::bound(data.size()) + kGuard, 0xA5);
    const usize size = quick::encode(in.data(), data.size(), out.data(), ws);
    CHECK(size < std::max<usize>(data.size(), 1), "%zu bytes became %zu", data.size(), size);
    for (usize i = quick::bound(data.size()); i < out.size(); ++i)
        CHECK(out[i] == 0xA5, "wrote past the output of %zu bytes", data.size());
    out.resize(size);
    return out;
}

// Decodes into a buffer with guards on both sides.
bool unpack(const Bytes& packed, usize n, Bytes& back, quick::Workspace& ws) {
    Bytes in = packed;
    in.resize(packed.size() + kSlack, 0x5A);
    back.assign(kGuard + n + kGuard, 0xC3);
    const bool good = quick::decode(in.data(), packed.size(), back.data() + kGuard, n, ws);
    for (usize i = 0; i < kGuard; ++i)
        CHECK(back[i] == 0xC3 && back[kGuard + n + i] == 0xC3, "wrote outside of %zu bytes", n);
    return good;
}

Bytes round_trip(const Bytes& data, const char* what, quick::Workspace& ws) {
    const Bytes packed = pack(data, 0xEE, ws);
    if (packed.empty()) return packed;
    Bytes back;
    CHECK(unpack(packed, data.size(), back, ws), "%s: %zu bytes cannot be decoded", what, data.size());
    CHECK(std::memcmp(back.data() + kGuard, data.data(), data.size()) == 0, "%s: %zu bytes came back wrong",
          what, data.size());
    return packed;
}

void test_sizes(Rng& rng, bool brief) {
    quick::Workspace ws;
    for (usize n = 0; n <= 300; ++n)
        for (int kind = 0; kind < kKinds; ++kind) round_trip(make(rng, n, kind), kNames[kind], ws);
    // around the limits of blocks, segments and whatever the code does in steps
    for (const usize at :
         {usize{2048}, usize{4096}, usize{65536}, quick::kSegment, 2 * quick::kSegment, quick::kMaxBlock})
        for (int d = -20; d <= 20; d += brief ? 5 : 1)
            for (int kind = 0; kind < kKinds; ++kind) {
                const usize n = at + static_cast<usize>(static_cast<std::ptrdiff_t>(d));
                if (n <= quick::kMaxBlock && (at < 100000 || kind % 3 == (d + 20) % 3))
                    round_trip(make(rng, n, kind), kNames[kind], ws);
            }
}

// The match finder works in batches of 2 KB and stops a little before the end of a segment. Here both borders
// lie close together. There is only noise around them, but for a match that repeats the distance of an
// earlier one.
void test_ends(Rng& rng) {
    quick::Workspace ws;
    for (const usize batches : {1, 2, 3})
        for (usize more = 0; more <= 80; ++more)
            for (usize last = 3; last <= 60; ++last) {
                Bytes b(2048 * batches + more);
                for (u8& x : b) x = static_cast<u8>(rng());
                const usize distance = 40 + rng() % 900, early = 1000 + rng() % 500;
                for (usize i = early; i < early + 40; ++i) b[i] = b[i - distance];
                for (usize i = b.size() - last; i < b.size(); ++i) b[i] = b[i - distance];
                round_trip(b, "a match at the end", ws);
            }
}

void test_round_trips(Rng& rng, int rounds) {
    quick::Workspace ws;
    for (int round = 0; round < rounds && failures < 20; ++round) {
        const usize n = 1 + rng() % (round % 4 ? 100000 : quick::kMaxBlock);
        const int kind = static_cast<int>(rng() % kKinds);
        round_trip(make(rng, n, kind), kNames[kind], ws);
    }
}

// Nothing but the data may decide what comes out.
void test_same_output(Rng& rng, int rounds) {
    quick::Workspace used;
    for (int round = 0; round < rounds; ++round) {
        const int kind = static_cast<int>(rng() % kKinds);
        const Bytes data = make(rng, 1 + rng() % 600000, kind);
        quick::Workspace fresh;
        const Bytes a = pack(data, 0x00, fresh);
        pack(make(rng, 1 + rng() % 600000, mixed), 0x11, used);
        const Bytes b = pack(data, static_cast<u8>(rng()), used);
        CHECK(a == b, "%s: %zu bytes depend on the workspace or on what lies behind them", kNames[kind],
              data.size());
    }
}

// Data that does shrink has to: a check that no part of the codec is switched off by mistake.
void test_gain(Rng& rng) {
    quick::Workspace ws;
    const usize n = 300000;
    const auto size = [&](int kind) { return round_trip(make(rng, n, kind), kNames[kind], ws).size(); };
    const usize flat = size(constant), again = size(periodic), few = size(skewed), next = size(text);
    CHECK(flat && flat < 200, "constant data became %zu", flat);
    CHECK(again && again < 6000, "periodic data became %zu", again);
    CHECK(few && few < n * 35 / 100, "skewed data became %zu", few);
    CHECK(next && next < n * 25 / 100, "text became %zu", next);
}

// ---- damage
// -----------------------------------------------------------------------------------------------------

void test_damage(Rng& rng, int rounds) {
    quick::Workspace ws;
    Bytes back;
    for (int round = 0; round < rounds && failures < 20; ++round) {
        const usize n = 64 + rng() % (round % 8 ? 20000 : 400000);
        const Bytes packed =
            round_trip(make(rng, n, static_cast<int>(1 + rng() % (kKinds - 1))), "before damage", ws);
        if (packed.empty()) continue;
        for (int k = 0; k < 30; ++k) {
            Bytes bad = packed;
            switch (rng() % 6) {
                case 0:  // single bits
                    for (u64 i = 1 + rng() % 4; i > 0; --i)
                        bad[rng() % bad.size()] ^= static_cast<u8>(1u << (rng() & 7));
                    break;
                case 1:  // the front, where the numbers and codes are
                    for (u64 i = 1 + rng() % 4; i > 0; --i)
                        bad[rng() % std::min<usize>(bad.size(), 200)] = static_cast<u8>(rng());
                    break;
                case 2:
                    bad.resize(rng() % bad.size());
                    break;
                case 3: {  // the largest numbers there are
                    const usize at = rng() % std::min<usize>(bad.size(), 40);
                    for (usize i = at; i < std::min(bad.size(), at + 6); ++i)
                        bad[i] = rng() % 4 ? 0xff : 0x7f;
                    break;
                }
                case 4: {  // another piece of the same stream
                    const usize size = 1 + rng() % bad.size(), room = bad.size() - size + 1,
                                to = rng() % room;
                    std::memcpy(bad.data() + to, packed.data() + rng() % room, size);
                    break;
                }
                default:
                    bad.push_back(static_cast<u8>(rng()));
            }
            const bool good = unpack(bad, n, back, ws);
            CHECK(!(good && bad.size() != packed.size()), "accepted %zu bytes instead of %zu", bad.size(),
                  packed.size());
            (void)unpack(packed, rng() % 2 ? n + 1 + rng() % 100 : rng() % n, back, ws);  // the wrong size
        }
        for (usize cut = packed.size() > 300 ? packed.size() - 20 : 0; cut < packed.size(); ++cut)
            CHECK(!unpack(Bytes(packed.data(), packed.data() + cut), n, back, ws),
                  "accepted %zu of %zu bytes", cut, packed.size());
    }
    for (int round = 0; round < rounds * 50; ++round) {
        Bytes junk(rng() % 400);
        for (u8& x : junk) x = static_cast<u8>(rng() % 3 ? rng() : rng() % 4);
        (void)unpack(junk, 1 + rng() % 5000, back, ws);
    }
}

}  // namespace

int main(int argc, char** argv) {
    bool brief = false;
    u64 seed = 1;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--quick")
            brief = true;
        else if (a == "--seed" && i + 1 < argc)
            seed = std::strtoull(argv[++i], nullptr, 10);
        else {
            std::printf("quick_test [--quick] [--seed N]\n");
            return 2;
        }
    }
    Rng rng(seed);
    test_sizes(rng, brief);
    test_ends(rng);
    test_round_trips(rng, brief ? 100 : 600);
    test_same_output(rng, brief ? 20 : 100);
    test_gain(rng);
    test_damage(rng, brief ? 60 : 500);
    std::printf(failures ? "%d failures\n" : "quick: all tests passed\n", failures);
    return failures != 0;
}
