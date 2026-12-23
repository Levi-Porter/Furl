// Tests of the smaller codecs: run coder, repeat remover, word substitution, UTF-16, samples, DEFLATE.
//   codec_test [--quick] [--seed N] [files with real data...]
// Every buffer has exactly the promised slack and guard bytes behind it. Damaged input must be survived:
// decoders may fail or return garbage, but never touch memory outside their buffers and never take forever.
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "codec/deflate/inflate.hpp"
#include "codec/runs/run_coder.hpp"
#include "codec/samples/samples.hpp"
#include "codec/text/lzp.hpp"
#include "codec/text/wide.hpp"
#include "codec/text/words.hpp"

namespace {

using namespace furl;
using Bytes = std::vector<u8>;

std::mt19937_64 g_rng;
int g_failures = 0;
long long g_checks = 0;

bool check(bool ok, const char* what, usize n) {
    ++g_checks;
    if (ok) return true;
    std::printf("FAILED: %s, %zu bytes\n", what, n);
    std::fflush(stdout);
    if (++g_failures >= 20) std::_Exit(1);
    return false;
}

// `size` bytes that may be written and `slack` more that may only be written if the codec says so, then a
// guard.
class Guarded {
  public:
    explicit Guarded(usize size, usize slack = 0)
        : size_(size), slack_(slack), data_(kGuard + size + slack + kGuard, kFill) {}
    Guarded(const Bytes& content, usize slack) : Guarded(content.size(), slack) {
        std::copy(content.begin(), content.end(), get());
    }
    [[nodiscard]] u8* get() { return data_.data() + kGuard; }
    [[nodiscard]] bool intact() const {
        for (usize i = 0; i < kGuard; ++i)
            if (data_[i] != kFill || data_[kGuard + size_ + slack_ + i] != kFill) return false;
        return true;
    }

  private:
    static constexpr usize kGuard = 128;
    static constexpr u8 kFill = 0xA7;
    usize size_, slack_;
    Bytes data_;
};

usize below(usize n) {
    return n ? g_rng() % n : 0;
}

Bytes make(usize n) {
    Bytes b;
    b.reserve(n + 64);
    static const std::vector<std::string> words = [] {
        std::vector<std::string> w;
        for (int i = 0; i < 400; ++i) {
            std::string s;
            for (usize k = 1 + g_rng() % 12; k; --k) s += static_cast<char>('a' + g_rng() % 26);
            w.push_back(s);
        }
        return w;
    }();
    switch (g_rng() % 7) {
        case 0:
            while (b.size() < n) b.push_back(static_cast<u8>(g_rng()));
            break;
        case 1:  // runs of all lengths
            while (b.size() < n)
                b.insert(b.end(), 1 + (g_rng() % 40 ? below(9) : below(200'000)),
                         static_cast<u8>(below(7) * 37));
            break;
        case 2:
        case 3:  // text, sometimes with bytes that need escapes
            while (b.size() < n) {
                std::string w = words[below(1 + below(words.size()))];
                const usize how = below(12);
                if (how == 0) w[0] = static_cast<char>(w[0] - 32);
                if (how == 1)
                    for (char& c : w) c = static_cast<char>(c - 32);
                w += below(9) ? " " : below(3) ? ", " : "\r\n";
                b.insert(b.end(), w.begin(), w.end());
                if (below(300) == 0) b.push_back(static_cast<u8>(g_rng()));
            }
            break;
        case 4:  // long repeats
            while (b.size() < n) {
                if (b.size() > 100 && below(3)) {
                    const usize from = below(b.size() - 50),
                                len = std::min<usize>(50 + below(3000), b.size() - from);
                    for (usize i = 0; i < len; ++i) b.push_back(b[from + i]);
                } else {
                    for (usize i = 1 + below(200); i; --i) b.push_back(static_cast<u8>(g_rng() % 90));
                }
            }
            break;
        case 5: {  // waves
            double phase = 0;
            while (b.size() < n) {
                phase += 0.02 + 0.00001 * static_cast<double>(b.size() % 1000);
                const i32 v = static_cast<i32>(9000 * std::sin(phase)) + static_cast<i32>(below(60));
                b.push_back(static_cast<u8>(v));
                b.push_back(static_cast<u8>(v >> 8));
            }
            break;
        }
        default:
            b.assign(n, static_cast<u8>(g_rng()));
    }
    b.resize(n);
    return b;
}

Bytes damaged(Bytes b) {
    if (b.empty()) return b;
    switch (below(4)) {
        case 0:
            b.resize(below(b.size()));
            break;
        case 1:
            for (int k = 0; k < 8; ++k) b[below(b.size())] = static_cast<u8>(g_rng());
            break;
        case 2:
            std::fill_n(b.begin() + static_cast<std::ptrdiff_t>(below(b.size())),
                        std::min<usize>(b.size() / 3, 1), u8{0xff});
            break;
        default:
            b[below(b.size())] ^= static_cast<u8>(1u << below(8));
    }
    return b;
}

void test_runs(const Bytes& in) {
    static runs::Workspace ws;
    const usize n = in.size();
    Guarded from(in, kSlack), out(runs::bound(n));
    const usize size = runs::encode(from.get(), n, out.get(), ws);
    check(out.intact() && size <= runs::bound(n), "runs: encoder stays inside", n);
    if (n == 0 || !check(size != 0, "runs: encodes", n)) return;
    const Bytes coded(out.get(), out.get() + size);
    Guarded code(coded, kSlack), back(n);
    check(runs::decode(code.get(), size, back.get(), n, ws) && !std::memcmp(back.get(), in.data(), n),
          "runs: round trip", n);
    check(back.intact(), "runs: decoder stays inside", n);
    const Bytes bad = damaged(coded);
    const usize wrong = below(3) ? n : below(2 * n + 1);
    Guarded code2(bad, kSlack), back2(wrong);
    (void)runs::decode(code2.get(), bad.size(), back2.get(), wrong, ws);
    check(back2.intact(), "runs: damaged input", n);
}

void test_repeats(const Bytes& in) {
    static text::LzpWorkspace ws;
    const usize n = in.size();
    if (n == 0) return;
    Guarded from(in, kSlack), out(text::lzp_bound(n), kSlack);
    const u32 shortest = 8 * (4 + static_cast<u32>(below(60)));
    const usize size = text::lzp_encode(from.get(), n, shortest, out.get(), ws);
    check(out.intact() && size <= text::lzp_bound(n), "repeats: encoder stays inside", n);
    const Bytes coded(out.get(), out.get() + size);
    Guarded code(coded, kSlack), back(n, kSlack);
    check(
        text::lzp_decode(code.get(), size, back.get(), n, ws) == n && !std::memcmp(back.get(), in.data(), n),
        "repeats: round trip", n);
    check(back.intact(), "repeats: decoder stays inside", n);
    const Bytes bad = damaged(coded);
    const usize room = below(3) ? n : below(2 * n + 1);
    Guarded code2(bad, kSlack), back2(room, kSlack);
    const usize got = text::lzp_decode(code2.get(), bad.size(), back2.get(), room, ws);
    check(back2.intact() && (got == SIZE_MAX || got <= room), "repeats: damaged input", n);
}

void test_words(const Bytes& in, Pool& pool) {
    const usize n = in.size();
    Guarded from(in, kSlack);
    std::vector<text::WordCounter> counts(1 + below(3));
    for (usize at = 0; at < n; at += text::WordCounter::kMost)
        counts[below(counts.size())].add({from.get() + at, std::min(n - at, text::WordCounter::kMost)},
                                         below(2));
    const text::Dictionary words = text::Dictionary::build(
        counts, 1 + static_cast<u32>(below(3)), static_cast<u32>(1 + below(below(2) ? 12 : 80)), pool);
    std::vector<u8> plain;
    words.serialize(plain);
    text::Dictionary again;
    if (!check(again.parse(plain), "words: dictionary round trip", n) || words.empty()) return;
    Guarded out(text::Dictionary::bound(n), kSlack);
    const usize size = words.encode({from.get(), n}, below(2), out.get());
    check(out.intact() && size <= text::Dictionary::bound(n), "words: encoder stays inside", n);
    const Bytes coded(out.get(), out.get() + size);
    Guarded code(coded, kSlack), back(n);
    check(again.decode({code.get(), size}, back.get(), n) && !std::memcmp(back.get(), in.data(), n),
          "words: round trip", n);
    check(back.intact(), "words: decoder stays inside", n);
    const Bytes bad = damaged(coded), bad_words = damaged(plain);
    const usize wrong = below(3) ? n : below(2 * n + 1);
    Guarded code2(bad, kSlack), back2(wrong);
    (void)again.decode({code2.get(), bad.size()}, back2.get(), wrong);
    text::Dictionary strange;
    if (strange.parse(bad_words) && !strange.empty())
        (void)strange.decode({code2.get(), bad.size()}, back2.get(), wrong);
    check(back2.intact(), "words: damaged input", n);
}

void test_samples(const Bytes& in) {
    static samples::Workspace ws;
    const usize n = in.size();
    if (n == 0) return;
    samples::Shape s;
    s.width = static_cast<u8>(1 + below(2));
    s.big = below(2);
    s.negative = below(2);
    s.channels = static_cast<u8>(1 + below(samples::kMaxChannels));
    s.row = below(2) ? 0
                     : static_cast<u32>(samples::kMinRow +
                                        below(below(8) ? 700 : samples::kMaxRow - samples::kMinRow));
    s.skip = static_cast<u32>(below(64));
    if (below(3) == 0) (void)samples::guess(in, s);
    if (!check(s.valid(), "samples: shape", n)) return;
    Guarded from(in, 0), out(samples::bound(n));
    const usize size = samples::encode(from.get(), n, s, out.get(), ws);
    check(out.intact(), "samples: encoder stays inside", n);
    if (!check(size != 0 && size <= samples::bound(n), "samples: encodes", n)) return;
    const Bytes coded(out.get(), out.get() + size);
    Guarded code(coded, kSlack), back(n);
    check(samples::decode(code.get(), size, back.get(), n, s, ws) && !std::memcmp(back.get(), in.data(), n),
          "samples: round trip", n);
    check(back.intact(), "samples: decoder stays inside", n);
    const Bytes bad = damaged(coded);
    const usize wrong = below(3) ? n : 1 + below(2 * n);
    Guarded code2(bad, kSlack), back2(wrong);
    (void)samples::decode(code2.get(), bad.size(), back2.get(), wrong, s, ws);
    check(back2.intact(), "samples: damaged input", n);
}

// UTF-16 as programs write it, with other things in between and letters of all kinds.
void test_wide(const Bytes& in) {
    Bytes wide;
    const auto letter = [&](u32 c) {
        wide.push_back(static_cast<u8>(c));
        wide.push_back(static_cast<u8>(c >> 8));
    };
    const int kind = static_cast<int>(below(5));
    for (usize at = 0; at < in.size() && wide.size() < 300'000;) {
        const usize n = std::min(in.size() - at, 1 + below(5000));
        if (below(6) == 0) {  // something else
            wide.insert(wide.end(), in.begin() + static_cast<std::ptrdiff_t>(at),
                        in.begin() + static_cast<std::ptrdiff_t>(at + n));
        } else {
            for (usize k = 0; k < n; ++k) {
                const u32 c = in[at + k];
                if (kind == 0 || below(20)) {
                    letter(kind == 1 ? 0x400 + c : kind == 2 ? 0x4e00 + c * 7 : c);
                } else if (below(3)) {  // a pair, or half of one
                    letter(0xd800 + static_cast<u32>(below(0x400)));
                    if (below(8)) letter(0xdc00 + static_cast<u32>(below(0x400)));
                } else {
                    letter(static_cast<u32>(g_rng() & 0xffff));
                }
            }
        }
        at += n;
    }
    const usize n = wide.size();
    Guarded from(wide, kSlack), packed(text::narrow_bound(n));
    std::vector<u32> runs;
    const usize size = text::narrow({from.get(), n}, packed.get(), runs);
    if (!check(size <= text::narrow_bound(n) && packed.intact(), "UTF-16: packed size", n) || !size) return;
    const Bytes stream(packed.get(), packed.get() + size);
    Guarded to(n);
    check(text::widen(Guarded(stream, 0).get() ? ByteSpan(stream) : ByteSpan(), to.get(), n) &&
              std::equal(wide.begin(), wide.end(), to.get()) && to.intact(),
          "UTF-16", n);
    for (int i = 0; i < 3; ++i) {
        const Bytes bad = damaged(stream);
        Guarded out(n);
        (void)text::widen(bad, out.get(), n);
        check(out.intact(), "UTF-16: damaged input", n);
    }
}

// ---- DEFLATE: streams of all shapes, made here

class BitSink {
  public:
    Bytes bytes;
    void put(u64 v, u32 n) {
        for (; n; --n, v >>= 1) {
            if (free_ == 0) bytes.push_back(0), free_ = 8;
            bytes.back() = static_cast<u8>(bytes.back() | (v & 1) << (8 - free_));
            --free_;
        }
    }
    void code(u32 v, u32 n) {  // codes come with their first bit in front
        while (n) put(v >> --n & 1, 1);
    }
    void border() { free_ = 0; }

  private:
    u32 free_ = 0;
};

struct Code {
    std::vector<u8> bits;
    std::vector<u32> value;
};
// A complete code for the symbols that occur, of any shape.
Code make_code(const std::vector<u32>& count, u32 longest) {
    Code c{std::vector<u8>(count.size()), std::vector<u32>(count.size())};
    std::vector<u32> used;
    for (u32 i = 0; i < count.size(); ++i)
        if (count[i]) used.push_back(i);
    if (used.empty()) return c;
    std::vector<u8> leaves{static_cast<u8>(used.size() == 1)};
    const bool steep = below(2);
    while (leaves.size() < used.size()) {
        usize k = steep && below(4) ? leaves.size() - 1 : below(leaves.size());
        while (leaves[k] >= longest) k = (k + 1) % leaves.size();
        ++leaves[k];
        leaves.push_back(leaves[k]);
    }
    std::shuffle(leaves.begin(), leaves.end(), g_rng);
    for (usize i = 0; i < used.size(); ++i) c.bits[used[i]] = leaves[i];
    u32 next = 0;
    for (u32 b = 1; b <= longest; ++b, next <<= 1)
        for (u32 i = 0; i < count.size(); ++i)
            if (c.bits[i] == b) c.value[i] = next++;
    return c;
}

struct Token {
    u32 length, distance;  // no distance: a literal
};

// Which code stands for a length or distance, and what follows it.
struct Place {
    u32 code, bits, rest;
};
Place place_of_length(u32 length, bool large) {
    if (large ? length > 257 || (length > 2 && below(50) == 0) : length == 258)
        return {285, large ? 16u : 0u, large ? length - 3 : 0};
    for (u32 code = 257, base = 3;; ++code) {
        const u32 bits = code < 265 ? 0 : (code - 261) / 4;
        if (length < base + (1u << bits)) return {code, bits, length - base};
        base += 1u << bits;
    }
}
Place place_of_distance(u32 distance) {
    for (u32 code = 0, base = 1;; ++code) {
        const u32 bits = code < 4 ? 0 : code / 2 - 1;
        if (distance < base + (1u << bits)) return {code, bits, distance - base};
        base += 1u << bits;
    }
}

void put_block(BitSink& out, const std::vector<Token>& tokens, bool last, bool fixed, bool large) {
    out.put(last, 1);
    out.put(fixed ? 1 : 2, 2);
    std::vector<Place> lengths, distances;
    std::vector<u32> literal_count(fixed ? 288 : 286), distance_count(fixed || large ? 32 : 30);
    literal_count[256] = 1;
    for (const Token& t : tokens) {
        lengths.push_back(t.distance ? place_of_length(t.length, large) : Place{t.length, 0, 0});
        distances.push_back(t.distance ? place_of_distance(t.distance) : Place{});
        ++literal_count[lengths.back().code];
        if (t.distance) ++distance_count[distances.back().code];
    }
    Code literal, distance;
    if (fixed) {
        literal.bits.resize(288);
        literal.value.resize(288);
        for (u32 i = 0; i < 288; ++i) {
            literal.bits[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
            literal.value[i] = i < 144   ? 0x30 + i
                               : i < 256 ? 0x190 + i - 144
                               : i < 280 ? i - 256
                                         : 0xc0 + i - 280;
        }
        distance.bits.assign(32, 5);
        for (u32 i = 0; i < 32; ++i) distance.value.push_back(i);
    } else {
        literal = make_code(literal_count, 15);
        distance = make_code(distance_count, 15);
        u32 n = 286, d = static_cast<u32>(distance_count.size());
        while (n > 257 && !literal.bits[n - 1] && below(20)) --n;
        while (d > 1 && !distance.bits[d - 1] && below(20)) --d;
        std::vector<u8> all(literal.bits.begin(), literal.bits.begin() + n);
        all.insert(all.end(), distance.bits.begin(), distance.bits.begin() + d);
        // how the lengths of the codes are written: 16 repeats the last one, 17 and 18 are zeros
        std::vector<Place> words;
        std::vector<u32> count(19);
        for (usize i = 0; i < all.size();) {
            usize same = 1;
            while (i + same < all.size() && all[i + same] == all[i]) ++same;
            Place w{all[i], 0, 0};
            usize n1 = 1;
            if (!all[i] && same >= 11 && below(9)) {
                n1 = std::min<usize>(same, 11 + below(128));
                w = {18, 7, static_cast<u32>(n1 - 11)};
            } else if (!all[i] && same >= 3 && below(9)) {
                n1 = std::min<usize>(same, 3 + below(8));
                w = {17, 3, static_cast<u32>(n1 - 3)};
            } else if (i && all[i] == all[i - 1] && same >= 3 && below(9)) {
                n1 = std::min<usize>(same, 3 + below(4));
                w = {16, 2, static_cast<u32>(n1 - 3)};
            }
            words.push_back(w);
            ++count[w.code];
            i += n1;
        }
        if (std::ranges::count(count, 0u) == 18) ++count[count[0] ? 1 : 0];  // this code must be complete
        const Code code = make_code(count, 7);
        constexpr u8 order[] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
        u32 m = 19;
        while (m > 4 && !code.bits[order[m - 1]]) --m;
        out.put(n - 257, 5);
        out.put(d - 1, 5);
        out.put(m - 4, 4);
        for (u32 i = 0; i < m; ++i) out.put(code.bits[order[i]], 3);
        for (const Place& w : words) {
            out.code(code.value[w.code], code.bits[w.code]);
            out.put(w.rest, w.bits);
        }
    }
    for (usize i = 0; i < tokens.size(); ++i) {
        out.code(literal.value[lengths[i].code], literal.bits[lengths[i].code]);
        out.put(lengths[i].rest, lengths[i].bits);
        if (!tokens[i].distance) continue;
        out.code(distance.value[distances[i].code], distance.bits[distances[i].code]);
        out.put(distances[i].rest, distances[i].bits);
    }
    out.code(literal.value[256], literal.bits[256]);
}

// What comes out, or nothing if the stream is damaged. `rest`: the four bytes behind it.
std::optional<Bytes> inflated(const Bytes& stream, bool large, usize most, Bytes* rest = nullptr) {
    usize at = 0;
    Bytes portion;  // of its own, so that every byte behind its end is somebody else's
    const usize step = below(3) ? 1 + below(100'000) : 1 + below(20);
    deflate::BitSource in([&]() -> ByteSpan {
        const usize n = std::min(stream.size() - at, 1 + below(step));
        portion.assign(stream.begin() + static_cast<std::ptrdiff_t>(at),
                       stream.begin() + static_cast<std::ptrdiff_t>(at + n));
        portion.shrink_to_fit();
        at += n;
        return portion;
    });
    deflate::Inflater inflate(in, large);
    Bytes out;
    while (true) {
        const auto data = inflate.next();
        if (!data) return {};
        if (data->empty()) break;
        out.insert(out.end(), data->begin(), data->end());
        if (out.size() > most) break;
    }
    if (rest) {
        in.to_byte_border();
        for (int b; rest->size() < 4 && (b = in.byte()) >= 0;) rest->push_back(static_cast<u8>(b));
    }
    return out;
}

void test_inflate(usize n, bool large) {
    BitSink out;
    Bytes want;
    const usize window = large ? 65536 : 32768;
    const u32 letters = 1 + static_cast<u32>(below(256));
    for (bool last = false; !last;) {
        const usize until = below(4) ? n : std::min(n, want.size() + below(70'000));
        last = until == n && below(3);
        if (below(5) == 0) {  // stored
            const usize size = std::min<usize>(std::max(until, want.size()) - want.size(), 65535);
            last = last && want.size() + size >= n;
            out.put(last, 1);
            out.put(0, 2);
            out.put(0, 0);
            out.border();
            out.put(size | (size ^ 0xffff) << 16, 32);
            for (usize i = 0; i < size; ++i) {
                want.push_back(static_cast<u8>(g_rng()));
                out.bytes.push_back(want.back());
            }
            continue;
        }
        std::vector<Token> tokens;
        const usize matches = below(4);
        while (want.size() < until) {
            if (want.empty() || below(4) >= matches) {
                want.push_back(static_cast<u8>(below(letters)));
                tokens.push_back({want.back(), 0});
                continue;
            }
            const usize far = std::min(want.size(), below(3) ? window : 1 + below(40));
            const u32 distance = below(20) ? 1 + static_cast<u32>(below(far)) : static_cast<u32>(far);
            u32 length = 3 + static_cast<u32>(below(3) ? below(12) : below(256));
            if (large && below(200) == 0) length = 3 + static_cast<u32>(below(65536));
            for (u32 i = 0; i < length; ++i) want.push_back(want[want.size() - distance]);
            tokens.push_back({length, distance});
        }
        put_block(out, tokens, last, below(3) == 0, large);
    }
    const Bytes stream = out.bytes;
    Bytes more = stream, rest;
    for (const u32 b : {1u, 2u, 3u, 4u}) more.push_back(static_cast<u8>(b));
    const auto got = inflated(more, large, want.size(), &rest);
    check(got && *got == want && rest == Bytes{1, 2, 3, 4}, large ? "DEFLATE64" : "DEFLATE", want.size());
    // an end that is missing is always noticed
    if (!stream.empty()) {
        const Bytes cut(stream.begin(), stream.begin() + static_cast<std::ptrdiff_t>(below(stream.size())));
        check(!inflated(cut, large, want.size()), "DEFLATE: end is missing", want.size());
    }
    for (int i = 0; i < 2; ++i) (void)inflated(damaged(stream), large, 20'000'000);
}

}  // namespace

int main(int argc, char** argv) {
    bool quick = false;
    u64 seed = 1;
    std::vector<Bytes> real;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--quick") {
            quick = true;
        } else if (a == "--seed" && i + 1 < argc) {
            seed = std::stoull(argv[++i]);
        } else {
            std::ifstream f(a, std::ios::binary);
            real.emplace_back(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        }
    }
    g_rng.seed(seed);
    Pool pool(4);
    const auto start = std::chrono::steady_clock::now();
    const int rounds = quick ? 1500 : 30'000;
    for (int i = 0; i < rounds; ++i) {
        const usize n = i < 200 ? static_cast<usize>(i)
                                : below(i % 50 == 0  ? 3'000'000
                                        : i % 7 == 0 ? 200'000
                                                     : 6000);
        Bytes in;
        if (!real.empty() && below(2)) {
            const Bytes& r = real[below(real.size())];
            const usize at = below(r.size());
            in.assign(r.begin() + static_cast<std::ptrdiff_t>(at),
                      r.begin() + static_cast<std::ptrdiff_t>(std::min(at + n, r.size())));
        } else {
            in = make(n);
        }
        test_runs(in);
        test_repeats(in);
        test_words(in, pool);
        test_samples(in);
        test_wide(in);
        test_inflate(std::min<usize>(n, 400'000), false);
        if (i % 3 == 0) test_inflate(std::min<usize>(n, 400'000), true);
    }
    std::printf("%lld checks, %d failed, %.1f s\n", g_checks, g_failures,
                std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
    return g_failures != 0;
}
