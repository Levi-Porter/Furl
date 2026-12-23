// Tests of the LZ codec.
//   lz_test [--quick] [files...]
// Everything is generated from fixed seeds; given files are round-tripped in addition. Run it under
// AddressSanitizer to make the damage tests count.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <new>
#include <optional>
#include <random>
#include <ranges>
#include <string>
#include <vector>

#include "codec/lz/far.hpp"
#include "codec/lz/lz.hpp"
#include "codec/quick/quick.hpp"

static std::atomic<long> g_allocations{0};
void* operator new(std::size_t n) {
    ++g_allocations;
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept {
    std::free(p);
}
void operator delete(void* p, std::size_t) noexcept {
    std::free(p);
}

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

constexpr lz::Effort kEfforts[] = {lz::Effort::quick, lz::Effort::fast, lz::Effort::normal,
                                   lz::Effort::thorough};
constexpr usize kGuard = 64;

// ---- things to compress
// ----------------------------------------------------------------------------------------

enum Kind { random_bytes, zeros, skewed, text, records, periodic, code, mixed, kKinds };

Bytes make(Rng& rng, usize n, int kind) {
    Bytes b(n);
    static constexpr const char* kWords[] = {"the ",   "of ",  "and ", "compression ", "int ", "return ",
                                             "while ", "(",    ")",    ";\n",          "x",    "buffer ",
                                             "0x",     "std::"};
    switch (kind) {
        case random_bytes:
            for (u8& x : b) x = static_cast<u8>(rng());
            break;
        case zeros:
            break;
        case skewed:
            for (u8& x : b) x = static_cast<u8>(std::countr_zero(rng() | 1u << 20));
            break;
        case text:
            for (usize i = 0; i < n;) {
                const char* w = kWords[std::min<u64>(rng() % std::size(kWords), rng() % std::size(kWords))];
                for (; *w && i < n; ++w) b[i++] = static_cast<u8>(*w);
            }
            break;
        case records: {
            const usize size = 1 + rng() % 40;
            for (usize i = 0; i < n; ++i)
                b[i] = static_cast<u8>(i % size == 0  ? i / size
                                       : i % size < 4 ? i / size >> 8 * (i % size)
                                       : rng() % 8    ? (i >= size ? b[i - size] : 7)
                                                      : rng());
            break;
        }
        case periodic: {
            const usize size = 1 + rng() % 20;
            for (usize i = 0; i < n; ++i) b[i] = i < size ? static_cast<u8>(rng()) : b[i - size];
            break;
        }
        case code: {
            // short pieces copied from anywhere before, with bytes in between
            for (usize i = 0; i < n;) {
                for (usize k = rng() % 6; k > 0 && i < n; --k)
                    b[i++] = static_cast<u8>(rng() % 3 ? rng() % 16 * 8 : rng());
                if (i == 0) continue;
                const usize from = rng() % 2 ? rng() % i : i - 1 - rng() % std::min<usize>(i, 300);
                for (usize k = 0, len = 2 + (rng() % 8 ? rng() % 14 : rng() % 400); k < len && i < n; ++k) {
                    b[i] = b[from + k];
                    ++i;
                }
            }
            break;
        }
        default:
            for (usize i = 0; i < n;) {
                const usize part = std::min<usize>(n - i, 1 + rng() % 30000);
                const Bytes p = make(rng, part, static_cast<int>(rng() % mixed));
                std::memcpy(b.data() + i, p.data(), part);
                i += part;
            }
    }
    return b;
}

// ---- round trips
// -----------------------------------------------------------------------------------------------

struct Packed {
    Bytes data;  // with kSlack bytes behind
    usize size = 0;
};

// Compresses a stream block by block, restores the blocks in random order and completes them in the right
// one.
usize round_trip(Rng& rng, const Bytes& stream, const std::vector<usize>& borders, lz::Effort effort,
                 Pool& pool, lz::Workspace& ws, const char* what, std::vector<Packed>* keep = nullptr) {
    const usize n = stream.size(), blocks = borders.size() - 1;
    // the quickest way only looks within a block, which must not be large
    const bool alone = effort == lz::Effort::quick;
    if (alone) {
        std::vector<usize> finer{borders.front()};
        for (const usize b : borders | std::views::drop(1)) {
            while (b - finer.back() > quick::kMaxBlock) finer.push_back(finer.back() + quick::kMaxBlock);
            finer.push_back(b);
        }
        if (finer.size() != borders.size())
            return round_trip(rng, stream, finer, effort, pool, ws, what, keep);
    }
    Bytes in(n + kSlack, 0xEE);
    std::memcpy(in.data(), stream.data(), n);
    std::optional<lz::FarIndex> far;
    if (!alone) far.emplace(ByteSpan{in.data(), n}, borders, effort, pool, Priority::normal);
    std::vector<Packed> packed(blocks);
    usize total = 0;
    for (usize b = 0; b < blocks; ++b) {
        const usize size = borders[b + 1] - borders[b];
        Bytes out(lz::bound(size) + kGuard, 0xA5);
        const usize k = lz::encode(in.data(), borders[b], borders[b + 1],
                                   alone ? std::span<const lz::FarMatch>{} : far->matches(b, ws.hints),
                                   effort, out.data(), ws);
        CHECK(k <= lz::bound(size), "%s: %zu bytes became %zu", what, size, k);
        for (usize i = lz::bound(size); i < out.size(); ++i)
            CHECK(out[i] == 0xA5, "%s: wrote past the output", what);
        packed[b].size = k;
        packed[b].data.assign(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(k));
        packed[b].data.resize(k + kSlack, 0x5A);
        total += k ? k : size;
    }
    Bytes back(kGuard + n + kGuard, 0xC3);
    u8* const to = back.data() + kGuard;
    std::vector<usize> order(blocks);
    for (usize b = 0; b < blocks; ++b) order[b] = b;
    std::ranges::shuffle(order, rng);
    std::vector<std::vector<lz::Sequence>> copies(blocks);
    std::vector<char> open(blocks);
    for (usize b : order) {
        const usize size = borders[b + 1] - borders[b];
        if (packed[b].size == 0 && size) {
            std::memcpy(to + borders[b], stream.data() + borders[b], size);
            continue;
        }
        bool needs = false;
        const bool ok = lz::decode(packed[b].data.data(), packed[b].size, to + borders[b], size, borders[b],
                                   copies[b], needs, ws);
        CHECK(ok, "%s: block %zu of %zu bytes cannot be decoded", what, b, size);
        open[b] = needs;
        CHECK(borders[b + 1] < n || back[kGuard + n] == 0xC3, "%s: wrote past the block", what);
    }
    for (usize b = 0; b < blocks; ++b)
        if (open[b]) lz::resolve(to + borders[b], borders[b + 1] - borders[b], copies[b]);
    CHECK(n == 0 || std::memcmp(to, stream.data(), n) == 0, "%s: wrong contents", what);
    for (usize i = 0; i < kGuard; ++i)
        CHECK(back[i] == 0xC3 && back[kGuard + n + i] == 0xC3, "%s: wrote outside", what);
    if (keep) *keep = std::move(packed);
    return total;
}

void test_sizes(Pool& pool, bool quick) {
    Rng rng(1);
    lz::Workspace ws;
    for (usize n = 0; n <= 300; n += quick ? 7 : 1)
        for (int kind = 0; kind < kKinds; ++kind)
            for (lz::Effort e : kEfforts) round_trip(rng, make(rng, n, kind), {0, n}, e, pool, ws, "tiny");
}

void test_round_trips(Pool& pool, int rounds) {
    Rng rng(2);
    lz::Workspace ws;
    for (int round = 0; round < rounds && failures < 20; ++round) {
        const usize n = 1 + rng() % (round % 10 ? 200000 : 3000000);
        const Bytes b = make(rng, n, static_cast<int>(rng() % kKinds));
        std::vector<usize> borders{0};
        while (borders.back() < n)
            borders.push_back(std::min(n, borders.back() + 1 + rng() % (rng() % 3 ? n : n / 8 + 1)));
        char what[64];
        std::snprintf(what, sizeof what, "round %d", round);
        round_trip(rng, b, borders, kEfforts[rng() % 3], pool, ws, what);
    }
    // Repeats across blocks must be found and pay off.
    Bytes b = make(rng, 400000, random_bytes);
    const Bytes copy = b;
    b.insert(b.end(), copy.begin(), copy.end());
    const usize size =
        round_trip(rng, b, {0, 200000, 400000, 600000, 800000}, lz::Effort::normal, pool, ws, "repeat");
    CHECK(size < 404000, "a repeat of 400000 bytes took %zu", size - 400000);
}

// The result must not depend on what a workspace was used for before, and nothing may be allocated once it
// has grown.
void test_workspace(Pool& pool) {
    (void)pool;
    Rng rng(3);
    const Bytes data = [&] {
        Bytes b = make(rng, 300000, mixed);
        b.resize(b.size() + kSlack);
        return b;
    }();
    const usize n = data.size() - kSlack;
    for (lz::Effort e : kEfforts) {
        lz::Workspace used, fresh;
        Bytes a(lz::bound(n)), b(lz::bound(n) + kSlack), back(n);
        std::vector<lz::Sequence> copies;
        bool open = false;
        for (int kind = 0; kind < kKinds; ++kind) {
            Bytes other = make(rng, n, kind);
            other.resize(n + kSlack);
            lz::encode(other.data(), 0, n, {}, e, a.data(), used);
        }
        const usize size = lz::encode(data.data(), 0, n, {}, e, a.data(), fresh);
        CHECK(lz::decode(a.data(), size, back.data(), n, 0, copies, open, used), "a good block was refused");
        const long before = g_allocations;
        const usize again = lz::encode(data.data(), 0, n, {}, e, b.data(), used);
        CHECK(lz::decode(b.data(), again, back.data(), n, 0, copies, open, used), "a good block was refused");
        CHECK(g_allocations == before, "%ld allocations", g_allocations - before);
        CHECK(size == again && std::memcmp(a.data(), b.data(), size) == 0,
              "results differ: %zu and %zu bytes", size, again);
    }
}

// Nothing may depend on the bytes behind the data, which can be anything.
void test_slack(Pool& pool, int rounds) {
    Rng rng(8);
    lz::Workspace ws;
    for (int round = 0; round < rounds; ++round) {
        const usize n = 1 + rng() % (round % 8 ? 3000 : 200000);
        const Bytes b = make(rng, n, static_cast<int>(rng() % 2 ? text : rng() % kKinds));
        const std::vector<usize> borders{0, n / 3, n};
        // a place where the last few bytes were seen before
        const usize same = std::min<usize>(n, 3 + rng() % 5);
        usize place = 0;
        for (usize i = 0; i + same < n; ++i)
            if (std::memcmp(&b[i], &b[n - same], same) == 0 && (place == 0 || rng() % 4 == 0))
                place = i + same;
        for (lz::Effort e : kEfforts) {
            Bytes first;
            for (int variant = 0; variant < 3; ++variant) {
                // zeros, random bytes, or what followed the last time
                Bytes in(b);
                for (usize k = 0; k < kSlack; ++k)
                    in.push_back(variant == 0   ? u8{0}
                                 : variant == 1 ? static_cast<u8>(rng())
                                                : b[(place + k) % n]);
                const lz::FarIndex index({in.data(), n}, borders, e, pool, Priority::normal);
                Bytes all;
                for (usize x = 0; x < 2; ++x) {
                    Bytes out(lz::bound(borders[x + 1] - borders[x]) + kSlack);
                    out.resize(lz::encode(in.data(), borders[x], borders[x + 1], index.matches(x, ws.hints),
                                          e, out.data(), ws));
                    all.insert(all.end(), out.begin(), out.end());
                }
                if (variant == 0) first = all;
                CHECK(all == first,
                      "round %d, %zu bytes, effort %d: the result depends on what follows the data", round, n,
                      static_cast<int>(e));
            }
        }
    }
}

// Working memory is sized by the block, so blocks that take the most symbols per byte must not write past it.
// All buffers are given far more room than they will ask for, and the rest must stay as it was.
void test_working_memory(int rounds) {
    Rng rng(6);
    lz::Workspace ws;
    constexpr usize kRoom = usize{1} << 20;
    constexpr int kMark = 0xA7;
    const auto each = [&](auto&& f) {
        f("coded", ws.coded);
        f("stream", ws.stream);
        f("models", ws.models);
        f("known", ws.known);
        f("lit_at", ws.lit_at);
        f("lit_event", ws.lit_event);
        f("lit_expected", ws.lit_expected);
        f("hints", ws.hints);
        f("tables", ws.tables);
        f("search", ws.search);
        f("pairs", ws.pairs);
        f("literal_prices", ws.literal_prices);
    };
    for (int round = 0; round < rounds && failures < 20; ++round) {
        const usize n = round % 4 ? 1000 + rng() % 30000 : 1 + rng() % 1000;
        Bytes b = make(rng, n, random_bytes);
        // nearly incompressible, with as many short matches as possible: two or three bytes from not far away
        const usize gap = rng() % 5, most = 2 + rng() % 3, window = usize{16} << rng() % 11;
        for (usize i = 8; i + 8 < n;) {
            i += gap ? rng() % (gap + 1) : 0;
            const usize len = 2 + rng() % most, from = i - 1 - rng() % std::min(i, window);
            for (usize k = 0; k < len && i < n; ++k, ++i) b[i] = b[from + k];
        }
        b.resize(n + kSlack);
        each([&](const char*, auto& buffer) {
            buffer.resize(kRoom);
            std::memset(static_cast<void*>(buffer.data()), kMark, kRoom * sizeof *buffer.data());
        });
        const lz::Effort effort = kEfforts[static_cast<usize>(round) % std::size(kEfforts)];
        Bytes out(lz::bound(n) + kGuard, 0xA5), back(n);
        const usize size = lz::encode(b.data(), 0, n, {}, effort, out.data(), ws);
        each([&](const char* name, auto& buffer) {
            const u8* const p = reinterpret_cast<const u8*>(buffer.data());
            usize dirty = 0;
            for (usize i = buffer.size() * sizeof *buffer.data() + kSlack; i < kRoom * sizeof *buffer.data();
                 ++i)
                dirty += p[i] != kMark;
            CHECK(dirty == 0, "round %d, %zu bytes: %zu bytes written past %s", round, n, dirty, name);
        });
        for (usize i = lz::bound(n); i < out.size(); ++i)
            CHECK(out[i] == 0xA5, "round %d: wrote past the output", round);
        if (size == 0) continue;
        out.resize(size + kSlack);
        std::vector<lz::Sequence> copies;
        bool open = false;
        CHECK(lz::decode(out.data(), size, back.data(), n, 0, copies, open, ws) &&
                  std::memcmp(back.data(), b.data(), n) == 0,
              "round %d: %zu bytes come back wrong", round, n);
    }
}

// Records made of the same few words, each with a number that belongs to it alone, in random order. The words
// were all seen a moment ago, so only the number tells which record comes back; from there the parser has to
// follow it back to where it begins.
void test_long_matches(Pool& pool) {
    Rng rng(9);
    lz::Workspace ws;
    std::vector<Bytes> records(200);
    for (Bytes& r : records) {
        r = make(rng, 120, text);
        for (int k = 0; k < 8; ++k) r.push_back(static_cast<u8>(rng()));
    }
    Bytes b;
    for (const Bytes& r : records) b.insert(b.end(), r.begin(), r.end());
    const usize once = b.size();
    constexpr usize kRepeats = 1500;
    for (usize i = 0; i < kRepeats; ++i) {
        const Bytes& r = records[rng() % records.size()];
        b.insert(b.end(), r.begin(), r.end());
    }
    for (lz::Effort e : {lz::Effort::normal, lz::Effort::thorough}) {
        const usize first = round_trip(rng, Bytes(b.begin(), b.begin() + static_cast<std::ptrdiff_t>(once)),
                                       {0, once}, e, pool, ws, "records once");
        const usize all = round_trip(rng, b, {0, b.size()}, e, pool, ws, "records");
        CHECK(all - first < kRepeats * 7 / 2, "%zu records that came back took %zu bytes", kRepeats,
              all - first);
    }
}

// Of two matches that both cover more than sixteen bytes, the longer one has to win although the other one is
// nearer.
void test_longer_matches(Pool& pool) {
    Rng rng(11);
    lz::Workspace ws;
    constexpr usize kPieces = 1000, kRounds = 2000, kSize = 60;
    Bytes b = make(rng, kPieces * kSize, random_bytes);
    const Bytes pieces = b;
    usize fresh = b.size();
    for (usize i = 0; i < kRounds; ++i) {
        // the beginning of a piece, some other bytes, and all of it
        const auto piece = pieces.begin() + static_cast<std::ptrdiff_t>(rng() % kPieces * kSize);
        b.insert(b.end(), piece, piece + 17 + static_cast<std::ptrdiff_t>(rng() % 30));
        for (usize k = 1 + rng() % 20; k > 0; --k, ++fresh) b.push_back(static_cast<u8>(rng()));
        b.insert(b.end(), piece, piece + kSize);
    }
    for (lz::Effort e : {lz::Effort::normal, lz::Effort::thorough}) {
        const usize all = round_trip(rng, b, {0, b.size()}, e, pool, ws, "longer matches");
        CHECK(all - fresh < kRounds * 15 / 2, "%zu rounds took %zu bytes", kRounds, all - fresh);
    }
}

// Lengths around the limits of the parser, which moves in hops of sixteen, takes matches of 64 bytes at once
// and decides about two thousand positions at a time.
void test_lengths(Pool& pool, int rounds) {
    Rng rng(12);
    lz::Workspace ws;
    static constexpr usize kLengths[] = {2,  3,  15, 16, 17, 31, 32, 33, 47,  48,   49,
                                         62, 63, 64, 65, 66, 79, 80, 81, 128, 1984, 2048};
    for (int round = 0; round < rounds; ++round) {
        const usize n = 1 + rng() % (round % 4 ? 5000 : 60000), letters = 1 + rng() % 256,
                    most = 1 + rng() % 4000;
        Bytes b(n);
        for (usize i = 0; i < n;) {
            for (usize k = rng() % 4; k > 0 && i < n; --k) b[i++] = static_cast<u8>(rng() % letters);
            if (i == 0) continue;
            const usize distance = 1 + rng() % std::min(i, most);
            for (usize k = kLengths[rng() % std::size(kLengths)]; k > 0 && i < n; --k, ++i)
                b[i] = b[i - distance];
        }
        for (lz::Effort e : {lz::Effort::normal, lz::Effort::thorough})
            round_trip(rng, b, {0, n / 3, n}, e, pool, ws, "lengths");
    }
}

// Some tables of the parser hold positions modulo 65536: repeats at such distances and around them, and
// blocks that begin with a repeat of the very first bytes of the stream.
void test_distances(Pool& pool, int rounds) {
    Rng rng(10);
    lz::Workspace ws;
    static constexpr usize kDistances[] = {1,    2,     3,     4,     7,     8,     2047,  2048,
                                           2049, 32768, 65532, 65535, 65536, 65537, 65540, 131072};
    for (int round = 0; round < rounds; ++round) {
        const usize n = 1 + rng() % 300000, letters = 1 + rng() % 200;
        Bytes b(n);
        for (usize i = 0; i < n;) {
            const usize distance = kDistances[rng() % std::size(kDistances)];
            for (usize k = 1 + rng() % (rng() % 4 ? 40 : 5000); k > 0 && i < n; --k, ++i)
                b[i] = i < distance || rng() % 64 == 0 ? static_cast<u8>(rng() % letters) : b[i - distance];
        }
        const usize cut = rng() % (n + 1), same = std::min({cut, n - cut, usize{1} + rng() % 200});
        std::memmove(b.data() + cut, b.data(), same);
        round_trip(rng, b, cut && cut < n ? std::vector<usize>{0, cut, n} : std::vector<usize>{0, n},
                   kEfforts[static_cast<usize>(round) % std::size(kEfforts)], pool, ws, "distances");
    }
}

// ---- the search over the whole stream
// --------------------------------------------------------------------------

// What it reports must be sorted, lie inside the stream and be real but for rare accidents; long repeats must
// be found.
void test_far(Pool& pool, int rounds) {
    Rng rng(7);
    for (int round = 0; round < rounds; ++round) {
        const usize n = 1 + rng() % 900000;
        Bytes b = make(rng, n, round % 3 ? random_bytes : mixed);
        const usize len = std::min<usize>(n / 3, 40 + rng() % 200), from = rng() % (n / 3 + 1),
                    to = n - len - rng() % (n / 3 + 1);
        for (usize k = 0; k < len; ++k) b[to + k] = b[from + k];
        b.resize(n + kSlack);
        std::vector<usize> borders{0};
        while (borders.back() < n) borders.push_back(std::min(n, borders.back() + 1 + rng() % 400000));
        const lz::Effort effort = kEfforts[1 + static_cast<usize>(round) % 3];  // not the quickest
        const lz::FarIndex index({b.data(), n}, borders, effort, pool, Priority::normal);
        std::vector<std::vector<lz::FarMatch>> lists;
        if (effort == lz::Effort::normal) lz::find_far({b.data(), n}, borders, pool, Priority::normal, lists);
        Buffer<lz::FarMatch> room;
        bool found = false;
        usize real = 0, all = 0;
        for (usize x = 0; x + 1 < borders.size(); ++x) {
            const auto list = index.matches(x, room);
            const auto same = [](const lz::FarMatch& p, const lz::FarMatch& q) {
                return p.at == q.at && p.distance == q.distance;
            };
            CHECK(lists.empty() || std::ranges::equal(list, lists[x], same), "round %d: lists differ", round);
            u32 last = 0;
            for (const lz::FarMatch& m : list) {
                const usize place = borders[x] + m.at;
                CHECK(m.at >= last && place < borders[x + 1] && m.distance > 0 &&
                          place >= usize{m.distance} + lz::kHintReach,
                      "round %d: impossible match", round);
                last = m.at;
                real += std::memcmp(&b[place], &b[place - m.distance], 6) == 0;
                ++all;
                found |= place >= to && place < to + len && m.distance == to - from;
            }
        }
        // places are compared by 29 bits of a hash, every one with all before it
        CHECK(all - real <= n / 500 + 10, "round %d, %zu bytes: only %zu of %zu matches are real", round, n,
              real, all);
        if (round % 3 && from >= lz::kHintReach && to - from > 40000)
            CHECK(found, "round %d: a repeat of %zu bytes at distance %zu was missed", round, len, to - from);
    }
}

// ---- damage
// ----------------------------------------------------------------------------------------------------

void test_damage(Pool& pool, int rounds) {
    Rng rng(4);
    lz::Workspace ws;
    const Bytes data = make(rng, 150000, mixed);
    const std::vector<usize> borders{0, 40000, 100000, 150000};
    std::vector<Packed> packed;
    round_trip(rng, data, borders, lz::Effort::normal, pool, ws, "before damage", &packed);
    int noticed = 0;
    std::vector<lz::Sequence> copies;
    for (int round = 0; round < rounds; ++round) {
        const usize b = rng() % packed.size();
        if (packed[b].size == 0) continue;
        Bytes in(packed[b].data.begin(),
                 packed[b].data.begin() + static_cast<std::ptrdiff_t>(packed[b].size));
        usize n = borders[b + 1] - borders[b];
        const usize before = borders[b];
        for (int k = 1 + static_cast<int>(rng() % 4); k > 0; --k) {
            switch (rng() % 6) {
                case 0:
                    in[rng() % in.size()] ^= static_cast<u8>(1 + rng() % 255);
                    break;
                case 1:
                    in[rng() % in.size()] = static_cast<u8>(rng());
                    break;
                case 2:
                    in[rng() % std::min<usize>(in.size(), 40)] ^= static_cast<u8>(1 + rng() % 255);
                    break;
                case 3:
                    in.resize(1 + rng() % in.size());
                    break;
                case 4:
                    n = rng() % 90000;
                    break;
                default:
                    for (usize i = rng() % in.size(), stop = std::min(in.size(), i + rng() % 200); i < stop;
                         ++i)
                        in[i] = static_cast<u8>(rng());
            }
        }
        const usize size = in.size();
        in.resize(size + kSlack, 0xFF);
        in.shrink_to_fit();
        // everything before the block is there, as in a real stream; not a byte more behind it
        Bytes stream(before + n);
        bool open = false;
        const bool ok = lz::decode(in.data(), size, stream.data() + before, n, before, copies, open, ws);
        if (ok && open) lz::resolve(stream.data() + before, n, copies);
        noticed += !ok;
    }
    std::printf("damage: %d of %d noticed\n", noticed, rounds);
    // garbage from the start
    for (int round = 0; round < rounds; ++round) {
        const usize size = rng() % 3000;
        Bytes in = make(rng, size, round % 3 ? random_bytes : skewed);
        in.resize(size + kSlack);
        Bytes out(rng() % 5000);
        bool open = false;
        if (lz::decode(in.data(), size, out.data(), out.size(), 0, copies, open, ws) && open)
            lz::resolve(out.data(), out.size(), copies);
    }
    round_trip(rng, data, borders, lz::Effort::normal, pool, ws, "after damage");
}

void test_file(Pool& pool, const char* path) {
    std::ifstream f(path, std::ios::binary);
    const Bytes data((std::istreambuf_iterator<char>(f)), {});
    std::vector<usize> borders{0};
    while (borders.back() < data.size()) borders.push_back(std::min(data.size(), borders.back() + 1000003));
    if (borders.size() < 2) borders.push_back(0);
    Rng rng(5);
    lz::Workspace ws;
    std::printf("%s: %zu bytes", path, data.size());
    for (lz::Effort e : kEfforts) std::printf(", %zu", round_trip(rng, data, borders, e, pool, ws, path));
    std::printf(" (fast, normal, thorough)\n");
}

}  // namespace

int main(int argc, char** argv) {
    bool quick = false;
    std::vector<const char*> files;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--quick")
            quick = true;
        else
            files.push_back(argv[i]);
    }
    Pool pool(4);
    test_sizes(pool, quick);
    test_round_trips(pool, quick ? 40 : 600);
    test_workspace(pool);
    test_working_memory(quick ? 300 : 4000);
    test_long_matches(pool);
    test_longer_matches(pool);
    test_lengths(pool, quick ? 100 : 2000);
    test_distances(pool, quick ? 60 : 600);
    test_far(pool, quick ? 60 : 600);
    test_slack(pool, quick ? 60 : 600);
    test_damage(pool, quick ? 1000 : 20000);
    for (const char* f : files) test_file(pool, f);
    std::printf(failures ? "%d FAILURES\n" : "all tests passed\n", failures);
    return failures != 0;
}
