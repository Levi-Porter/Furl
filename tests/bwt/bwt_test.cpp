// Correctness tests for the Burrows-Wheeler transform.
//   bwt_test [--quick] [--seed N] [--cases N] [--threads 8] [--only GROUP] [folders with real blocks...]
// Files up to 16 MB in the folders are tested whole; pieces of them, cut, doubled, edited and spliced at
// random, make up most of the randomised cases (--cases). Larger files are tested in blocks.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <numeric>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "codec/bwt/bwt.hpp"
#include "suffix_array.hpp"

namespace {

namespace bwt = furl::bwt;
using Bytes = std::vector<std::uint8_t>;
using Starts = std::vector<std::uint32_t>;

std::atomic<int> failures{0};
std::atomic<long long> checks{0};
std::mutex fail_mutex;

void fail(const std::string& what) {
    std::lock_guard lock(fail_mutex);
    std::printf("FAILED: %s\n", what.c_str());
    std::fflush(stdout);
    if (++failures >= 20) std::_Exit(1);
}

// A buffer with exactly the promised slack, surrounded by guard bytes that must not change.
class Guarded {
  public:
    explicit Guarded(std::size_t n) : n_(n), data_(kGuard + n + bwt::kSlack + kGuard, kFill) {}
    explicit Guarded(const Bytes& b) : Guarded(b.size()) { std::copy(b.begin(), b.end(), get()); }
    std::uint8_t* get() { return data_.data() + kGuard; }
    bool intact() const {
        const auto same = [](std::uint8_t b) { return b == kFill; };
        return std::all_of(data_.begin(), data_.begin() + kGuard, same) &&
               std::all_of(data_.end() - kGuard, data_.end(), same);
    }
    bool slack_intact() const {
        return std::all_of(data_.begin() + kGuard + n_, data_.end(),
                           [](std::uint8_t b) { return b == kFill; });
    }

  private:
    static constexpr std::size_t kGuard = 256;
    static constexpr std::uint8_t kFill = 0xA7;
    std::size_t n_;
    Bytes data_;
};

struct Result {
    Bytes bwt;
    Starts starts;
    bool operator==(const Result&) const = default;
};

// By definition: sort all suffixes, the shorter one first when one is a prefix of the other.
Result reference(const Bytes& text, unsigned lanes) {
    const std::size_t n = text.size();
    std::vector<std::uint32_t> sa(n);
    std::iota(sa.begin(), sa.end(), 0u);
    std::sort(sa.begin(), sa.end(), [&](std::uint32_t a, std::uint32_t b) {
        return std::lexicographical_compare(text.begin() + a, text.end(), text.begin() + b, text.end());
    });
    Result r{{}, Starts(lanes, 0)};
    if (n == 0) return r;
    const std::size_t piece = bwt::piece_size(n, lanes);
    r.bwt.push_back(text[n - 1]);
    for (std::size_t i = 0; i < n; ++i) {
        if (sa[i] % piece == 0) r.starts[sa[i] / piece] = static_cast<std::uint32_t>(i + 1);
        if (sa[i]) r.bwt.push_back(text[sa[i] - 1]);
    }
    return r;
}

// The same by a plain suffix sort, for larger texts.
Result by_suffix_sort(const Bytes& text, unsigned lanes) {
    const auto n = static_cast<std::int32_t>(text.size());
    std::vector<std::int32_t> sa(text.size()), extra(bwt::detail::suffix_array_extra(text.size()));
    bwt::detail::suffix_array(text.data(), sa.data(), n, extra.data());
    Result r{{}, Starts(lanes, 0)};
    const std::size_t piece = bwt::piece_size(text.size(), lanes);
    r.bwt.reserve(text.size());
    r.bwt.push_back(text.back());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto p = static_cast<std::size_t>(sa[i]);
        if (p % piece == 0) r.starts[p / piece] = static_cast<std::uint32_t>(i + 1);
        if (p) r.bwt.push_back(text[p - 1]);
    }
    return r;
}

// Proof in linear time: walking the last-to-first mapping from the sentinel row must spell the text
// backwards and end in row starts[0]. A column with that property is the transform of the text.
bool is_transform(const Bytes& text, const Result& r, unsigned lanes) {
    const std::size_t n = text.size();
    if (n == 0) return r.bwt.empty();
    const std::size_t piece = bwt::piece_size(n, lanes);
    const std::uint32_t primary = r.starts[0];
    if (primary < 1 || primary > n) return false;
    std::vector<std::uint32_t> lf(n + 1), next(257, 0);
    for (std::uint8_t c : r.bwt) ++next[c + 1];
    next[0] = 1;
    for (int c = 1; c < 257; ++c) next[c] += next[c - 1];
    for (std::size_t row = 0; row <= n; ++row) {
        if (row != primary) lf[row] = next[r.bwt[row - (row > primary)]]++;
    }
    std::uint32_t row = 0;
    for (std::size_t i = n; i-- > 0;) {
        if (row == primary || r.bwt[row - (row > primary)] != text[i]) return false;
        row = lf[row];
        if (i % piece == 0 && r.starts[i / piece] != row) return false;
    }
    for (std::size_t k = (n + piece - 1) / piece; k < lanes; ++k) {
        if (r.starts[k]) return false;
    }
    return row == primary;
}

bwt::Workspace shared_workspace;        // reused by every test, as an engine thread does
constexpr std::size_t kPlain = 750000;  // up to here, one thread has a table with a row in each entry
unsigned most_threads = 8;              // at a time; the tests should not take over the whole machine

enum class Against { definition, suffix_sort, proof };

bool by_job(const std::uint8_t* bwt, std::size_t n, const Starts& starts, std::uint8_t* text,
            bwt::Workspace& ws) {
    bwt::InverseJob job(bwt, n, starts.data(), static_cast<unsigned>(starts.size()), text, ws, n % 3 == 0);
    if (n % 2) job.work();
    return job.finish();
}

void check(const std::string& name, const Bytes& text, unsigned lanes, Against against,
           bwt::Workspace& workspace = shared_workspace) {
    ++checks;
    const std::string label =
        name + ", n=" + std::to_string(text.size()) + ", lanes=" + std::to_string(lanes);
    Guarded in(text), out(text.size()), back(text.size());
    Result r{Bytes(text.size()), Starts(lanes, 0xDEADBEEF)};
    bwt::forward(in.get(), text.size(), out.get(), r.starts.data(), lanes, workspace);
    std::copy_n(out.get(), text.size(), r.bwt.begin());
    if (!in.intact() || !in.slack_intact() || !std::equal(text.begin(), text.end(), in.get())) {
        return fail(label + ": forward changed its input");
    }
    if (!out.intact()) return fail(label + ": forward wrote out of bounds");
    const bool right = against == Against::definition    ? r == reference(text, lanes)
                       : against == Against::suffix_sort ? r == by_suffix_sort(text, lanes)
                                                         : is_transform(text, r, lanes);
    if (!right) return fail(label + ": wrong transform");
    if (!bwt::inverse(out.get(), text.size(), r.starts.data(), lanes, back.get(), workspace)) {
        return fail(label + ": inverse rejected valid data");
    }
    if (!back.intact()) return fail(label + ": inverse wrote out of bounds");
    if (!std::equal(text.begin(), text.end(), back.get())) return fail(label + ": round trip differs");
    // Several threads use other tables. One of them can do all of the work, too.
    Guarded again(text.size());
    if (!by_job(out.get(), text.size(), r.starts, again.get(), workspace))
        return fail(label + ": job rejected valid data");
    if (!again.intact()) return fail(label + ": job wrote out of bounds");
    if (!std::equal(text.begin(), text.end(), again.get()))
        return fail(label + ": round trip of job differs");
}

// ---------------------------------------------------------------------------------------------
// Inputs
// ---------------------------------------------------------------------------------------------

using Rng = std::mt19937_64;

Bytes random_bytes(Rng& rng, std::size_t n, unsigned alphabet, unsigned base = 0) {
    Bytes b(n);
    for (auto& c : b) c = static_cast<std::uint8_t>(base + rng() % alphabet);
    return b;
}

Bytes periodic(Rng& rng, std::size_t n, std::size_t period, unsigned alphabet) {
    Bytes b = random_bytes(rng, n, alphabet);
    for (std::size_t i = period; i < n; ++i) b[i] = b[i - period];
    return b;
}

Bytes fibonacci(std::size_t n) {
    Bytes a{'a'}, b{'b'};
    while (b.size() < n) {
        Bytes c = b;
        c.insert(c.end(), a.begin(), a.end());
        a = std::exchange(b, std::move(c));
    }
    b.resize(n);
    return b;
}

Bytes thue_morse(std::size_t n) {
    Bytes b(n);
    for (std::size_t i = 0; i < n; ++i) b[i] = static_cast<std::uint8_t>('a' + std::popcount(i) % 2);
    return b;
}

// Runs of random lengths, up to `longest`.
Bytes runs(Rng& rng, std::size_t n, unsigned alphabet, unsigned longest) {
    Bytes b;
    while (b.size() < n) b.insert(b.end(), 1 + rng() % longest, static_cast<std::uint8_t>(rng() % alphabet));
    b.resize(n);
    return b;
}

// Pieces copied from earlier text, as an archive full of similar files would have.
Bytes copies(Rng& rng, std::size_t n, unsigned alphabet, std::size_t longest) {
    Bytes b = random_bytes(rng, std::min<std::size_t>(n, 1 + rng() % 50), alphabet);
    while (b.size() < n) {
        if (rng() % 3 == 0) {
            b.push_back(static_cast<std::uint8_t>(rng() % alphabet));
        } else {
            const std::size_t from = rng() % b.size(), length = 1 + rng() % longest;
            for (std::size_t i = 0; i < length; ++i) b.push_back(b[from + i]);
        }
    }
    b.resize(n);
    return b;
}

Bytes repeated_block(Rng& rng, std::size_t n, std::size_t block) {
    const Bytes unit = random_bytes(rng, block, 256);
    Bytes b;
    while (b.size() < n) b.insert(b.end(), unit.begin(), unit.end());
    b.resize(n);
    return b;
}

// Something like text: words from a small vocabulary.
Bytes words(Rng& rng, std::size_t n) {
    std::vector<std::string> vocabulary(200 + rng() % 2000);
    for (auto& w : vocabulary) {
        w.resize(1 + rng() % 9);
        for (auto& c : w) c = "etaoinshrdlucmfwypvbgkjqxz"[std::min(rng() % 26, rng() % 26)];
    }
    Bytes b;
    while (b.size() < n) {
        const auto& w = vocabulary[std::min(rng() % vocabulary.size(), rng() % vocabulary.size())];
        b.insert(b.end(), w.begin(), w.end());
        b.push_back(rng() % 12 ? ' ' : rng() % 4 ? '.' : '\n');
    }
    b.resize(n);
    return b;
}

Bytes any_small(Rng& rng, std::size_t n) {
    const unsigned alphabet = std::array{1u, 2u, 3u, 4u, 16u, 256u}[rng() % 6];
    switch (rng() % 8) {
        case 0:
            return random_bytes(rng, n, alphabet, alphabet < 256 ? rng() % (257 - alphabet) : 0);
        case 1:
            return periodic(rng, n, 1 + rng() % 20, alphabet);
        case 2:
            return runs(rng, n, alphabet, 1 + rng() % 300);
        case 3:
            return copies(rng, n, alphabet, 1 + rng() % 200);
        case 4:
            return words(rng, n);
        case 5: {  // ascending or descending ramps
            Bytes b(n);
            const int step = static_cast<int>(rng() % 5) - 2;
            for (std::size_t i = 0; i < n; ++i)
                b[i] = static_cast<std::uint8_t>(static_cast<int>(i) * step / 2);
            return b;
        }
        case 6: {  // constant with a few changes
            Bytes b(n, static_cast<std::uint8_t>(rng()));
            for (std::size_t i = rng() % 4; i > 0 && n; --i) b[rng() % n] = static_cast<std::uint8_t>(rng());
            return b;
        }
        default: {
            Bytes b = fibonacci(n);
            if (rng() % 2) std::reverse(b.begin(), b.end());
            return b;
        }
    }
}

unsigned any_lanes(Rng& rng) {
    return rng() % 2 ? std::array{1u, 2u, 4u, 8u, 16u, 32u, 64u, 128u, 256u}[rng() % 9] : 1 + rng() % 256;
}

// ---------------------------------------------------------------------------------------------
// Test groups
// ---------------------------------------------------------------------------------------------

void small_inputs(Rng& rng, int rounds) {
    for (std::size_t n = 0; n <= 300; ++n) {
        for (int i = 0; i < rounds; ++i)
            check("edge size", any_small(rng, n), any_lanes(rng), Against::definition);
    }
    for (int i = 0; i < 300 * rounds; ++i)
        check("small", any_small(rng, rng() % 5000), any_lanes(rng), Against::definition);
    // All strings of up to 7 characters over three letters, which covers every pattern of ties.
    for (std::size_t n = 1; n <= 7; ++n) {
        std::size_t count = 1;
        for (std::size_t i = 0; i < n; ++i) count *= 3;
        for (std::size_t code = 0; code < count; ++code) {
            Bytes b(n);
            std::size_t rest = code;
            for (auto& c : b) c = static_cast<std::uint8_t>(rest % 3 * 127), rest /= 3;
            check("exhaustive", b, 1 + static_cast<unsigned>(code % 4), Against::definition);
        }
    }
}

void medium_inputs(Rng& rng, int rounds) {
    for (int i = 0; i < 60 * rounds; ++i) {
        const std::size_t n = 5000 + rng() % 400000;
        check("medium", any_small(rng, n), any_lanes(rng), Against::proof);
    }
    for (int i = 0; i < 10 * rounds; ++i)
        check("medium words", words(rng, 1 + rng() % 3000000), any_lanes(rng), Against::proof);
}

void hard_inputs(Rng& rng, std::size_t n) {
    const auto run = [&](const std::string& name, const Bytes& b) {
        check(name, b, any_lanes(rng), Against::proof);
    };
    run("zeros", Bytes(n, 0));
    run("all 255", Bytes(n, 255));
    for (std::size_t period : {2, 3, 4, 5, 7, 8, 13, 16, 64, 255, 1000, 4096, 65536}) {
        run("period " + std::to_string(period), periodic(rng, n, period, 256));
        run("binary period " + std::to_string(period), periodic(rng, n, period, 2));
    }
    run("fibonacci", fibonacci(n));
    run("thue-morse", thue_morse(n));
    Bytes b(n, 'a');
    b.back() = 'b';
    run("aaaa...b", b);
    b.back() = 'a';
    b.front() = 'b';
    run("baaa...", b);
    b[n / 2] = 'b';
    run("baaa...baaa...", b);
    for (std::size_t block : {100, 5000, 65536, 300000}) {
        run("repeated block " + std::to_string(block), repeated_block(rng, n, block));
    }
    run("random", random_bytes(rng, n, 256));
    run("random bits", random_bytes(rng, n, 2));
    run("random 128+", random_bytes(rng, n, 128, 128));
    run("short runs", runs(rng, n, 4, 20));
    run("long runs", runs(rng, n, 256, 20000));
    run("runs of two", runs(rng, n, 2, 3000));
    run("copies", copies(rng, n, 256, 20000));
    run("many copies", copies(rng, n, 4, 300));
    Bytes ramp(n);
    for (std::size_t i = 0; i < n; ++i) ramp[i] = static_cast<std::uint8_t>(i >> 8);
    run("slow ramp up", ramp);
    std::reverse(ramp.begin(), ramp.end());
    run("slow ramp down", ramp);
    for (std::size_t i = 0; i < n; ++i) ramp[i] = static_cast<std::uint8_t>(i);
    run("ramp", ramp);
}

// A length between 1 and `most`, every order of magnitude equally likely.
std::size_t any_length(Rng& rng, std::size_t most) {
    const double u = std::uniform_real_distribution<double>(0, 1)(rng);
    return std::min(most,
                    static_cast<std::size_t>(std::exp(u * std::log(static_cast<double>(most) + 1))) + 1);
}

// Changes the transform of n > 0 characters or its starts, or replaces it by something else.
void damage(Rng& rng, std::uint8_t* bwt, std::size_t n, Starts& starts) {
    switch (rng() % 6) {
        case 0:
            bwt[rng() % n] ^= static_cast<std::uint8_t>(1 + rng() % 255);
            break;
        case 1:
            starts[rng() % starts.size()] = static_cast<std::uint32_t>(rng() % (n + 3));
            break;
        case 2:
            starts[rng() % starts.size()] = static_cast<std::uint32_t>(rng());
            break;
        case 3:
            for (std::size_t k = 0; k < n; ++k) bwt[k] = static_cast<std::uint8_t>(rng());
            break;
        case 4: {  // stretches with few characters, some of them far apart
            std::uint8_t often = 0, now_and_then = 0;
            std::uint64_t one_in = 1;
            for (std::size_t k = 0; k < n; ++k) {
                if (rng() % 20000 == 0 || k == 0) {
                    often = static_cast<std::uint8_t>(rng());
                    now_and_then = static_cast<std::uint8_t>(rng());
                    one_in = 1 + any_length(rng, 100000);
                }
                bwt[k] = rng() % one_in ? often : now_and_then;
            }
            break;
        }
        default:
            std::reverse(bwt, bwt + n);
            for (auto& s : starts) s = static_cast<std::uint32_t>(1 + rng() % n);
    }
}

// inverse() must survive anything. Address sanitizer builds make this test much sharper.
void damaged_input(Rng& rng, int rounds) {
    for (int i = 0; i < rounds; ++i) {
        ++checks;
        const std::size_t n = rng() % (i % 20 ? 3000 : i % 100 ? 300000 : 1500000);
        const unsigned lanes = any_lanes(rng);
        Bytes text = any_small(rng, n);
        Guarded in(text), out(n), back(n);
        Starts starts(lanes);
        bwt::forward(in.get(), n, out.get(), starts.data(), lanes, shared_workspace);
        if (n) damage(rng, out.get(), n, starts);
        const bool ok = bwt::inverse(out.get(), n, starts.data(), lanes, back.get(), shared_workspace);
        if (!back.intact() || !out.intact()) fail("inverse of damaged data wrote out of bounds");
        // Every table leads through the rows in the same way, whatever the data. Pairs do not: larger blocks.
        Guarded again(n);
        const bool job_ok = by_job(out.get(), n, starts, again.get(), shared_workspace);
        if (!again.intact() || !out.intact()) fail("job wrote out of bounds with damaged data");
        if (ok != job_ok) fail("job judges damaged data differently");
        if (ok && n <= kPlain && std::memcmp(back.get(), again.get(), n) != 0)
            fail("job decodes damaged data differently, n=" + std::to_string(n));
    }
    // Characters so far apart that no line of the packed table can hold them.
    for (const std::size_t n : {700001, 6000001}) {
        ++checks;
        Bytes rare(n);
        for (std::size_t k = 0; k < n; ++k)
            rare[k] = static_cast<std::uint8_t>(k % 2120 < 255 ? k % 2120 + 1 : 0);
        Guarded in(rare), back(n), again(n);
        const Starts starts = {5, static_cast<std::uint32_t>(n), 70000};
        const bool ok = bwt::inverse(in.get(), n, starts.data(), 3, back.get(), shared_workspace) &&
                        by_job(in.get(), n, starts, again.get(), shared_workspace);
        if (!ok || !back.intact() || !again.intact()) fail("rare characters");
        if (n <= kPlain && std::memcmp(back.get(), again.get(), n) != 0) fail("rare characters: job differs");
    }
    // What it can tell.
    Bytes text = words(rng, 1000);
    Guarded in(text), out(1000), back(1000);
    std::uint32_t starts[4];
    bwt::forward(in.get(), 1000, out.get(), starts, 4, shared_workspace);
    for (std::uint32_t bad : {0u, 1001u, 0xFFFFFFFFu}) {
        for (int k = 0; k < 4; ++k) {
            std::uint32_t s[4] = {starts[0], starts[1], starts[2], starts[3]};
            s[k] = bad;
            if (bwt::inverse(out.get(), 1000, s, 4, back.get(), shared_workspace))
                fail("impossible start accepted");
        }
    }
    if (bwt::inverse(out.get(), bwt::kMaxBlock + 1, starts, 4, back.get(), shared_workspace))
        fail("huge n accepted");
    if (bwt::inverse(out.get(), 1000, starts, 0, back.get(), shared_workspace)) fail("0 lanes accepted");
    if (bwt::inverse(out.get(), 1000, starts, 257, back.get(), shared_workspace)) fail("257 lanes accepted");
}

// Sizes at which positions need all their bits, with long runs at either end.
void largest(Rng& rng) {
    const Bytes base = words(rng, bwt::kMaxBlock);
    for (const std::size_t n : {bwt::kMaxBlock, bwt::kMaxBlock - 1, bwt::kMaxBlock - 200}) {
        for (const std::size_t run : {0, 1, 9, 209, 5000}) {
            Bytes text(base.begin(), base.begin() + static_cast<std::ptrdiff_t>(n));
            std::fill_n(text.end() - static_cast<std::ptrdiff_t>(run), run, std::uint8_t{0});
            std::fill_n(text.begin(), run / 2, std::uint8_t{255});
            check("largest, runs of " + std::to_string(run), text, run % 2 ? 256 : 1, Against::proof);
        }
    }
}

struct Block {
    std::string name;
    Bytes data;
};

std::vector<Block> read_blocks(const std::vector<std::filesystem::path>& folders) {
    std::vector<Block> blocks;
    for (const auto& folder : folders) {
        for (const auto& entry : std::filesystem::directory_iterator(folder)) {
            if (!entry.is_regular_file()) continue;
            std::ifstream f(entry.path(), std::ios::binary);
            const Bytes data{std::istreambuf_iterator<char>(f), {}};
            const std::string name = entry.path().filename().string();
            for (std::size_t at = 0; at < data.size(); at += bwt::kMaxBlock) {
                const auto end = std::min(data.size(), at + bwt::kMaxBlock);
                blocks.push_back({name + (at ? "+" + std::to_string(at) : ""),
                                  Bytes(data.begin() + at, data.begin() + end)});
            }
        }
    }
    return blocks;
}

// Runs work(i, rng, workspace) for i below count on so many threads.
template <class Work>
void in_parallel(std::size_t count, unsigned threads, std::uint64_t seed, Work work) {
    std::atomic<std::size_t> next{0};
    std::vector<std::thread> pool;
    for (unsigned t = 0; t < std::max(1u, threads); ++t) {
        pool.emplace_back([&] {
            bwt::Workspace workspace;
            for (std::size_t i; (i = next++) < count;) {
                Rng rng(seed * 1000003 + i);  // a failing case can be repeated alone
                work(i, rng, workspace);
            }
        });
    }
    for (auto& t : pool) t.join();
}

void whole_blocks(const std::vector<Block>& blocks, std::uint64_t seed) {
    in_parallel(blocks.size(), most_threads, seed, [&](std::size_t i, Rng& rng, bwt::Workspace& workspace) {
        check(blocks[i].name, blocks[i].data, any_lanes(rng), Against::suffix_sort, workspace);
        check(blocks[i].name, blocks[i].data, any_lanes(rng), Against::proof, workspace);
    });
}

Bytes any_cut(Rng& rng, const std::vector<Block>& blocks, std::size_t most) {
    const Bytes& from = blocks[rng() % blocks.size()].data;
    if (from.empty()) return {};
    const std::size_t n = any_length(rng, std::min(most, from.size()));
    const std::size_t at = rng() % (from.size() - n + 1);
    return Bytes(from.begin() + at, from.begin() + at + n);
}

// Real data, damaged in the ways that make suffixes agree for a long time and then differ, or not differ at
// all.
Bytes from_real(Rng& rng, const std::vector<Block>& blocks, std::size_t most, std::string& recipe,
                std::size_t least = 1) {
    Bytes b = any_cut(rng, blocks, most);
    while (b.size() < least) {
        const Bytes more = any_cut(rng, blocks, most);
        b.insert(b.end(), more.begin(), more.end());
    }
    if (b.size() > most) b.resize(most);
    for (int changes = static_cast<int>(rng() % 5); changes > 0; --changes) {
        const std::size_t n = b.size();
        if (n == 0) return b;
        switch (rng() % 9) {
            case 0: {  // followed by itself, perhaps with something in between, perhaps more than once
                recipe += " doubled";
                const Bytes unit = b;
                for (int k = 1 + static_cast<int>(rng() % 4); k > 0 && b.size() < most; --k) {
                    if (rng() % 2) b.insert(b.end(), rng() % 20, static_cast<std::uint8_t>(rng()));
                    b.insert(b.end(), unit.begin() + (rng() % 3 ? 0 : rng() % n), unit.end());
                }
                break;
            }
            case 1:
            case 2: {  // a few characters replaced, inserted or removed
                recipe += " edited";
                for (std::size_t k = any_length(rng, 60); k > 0 && !b.empty(); --k) {
                    const auto at = b.begin() + static_cast<std::ptrdiff_t>(rng() % b.size());
                    const auto c = rng() % 2 ? b[rng() % b.size()] : static_cast<std::uint8_t>(rng());
                    if (const auto kind = rng() % 4; kind < 2)
                        *at = c;
                    else if (kind == 2)
                        b.insert(at, c);
                    else
                        b.erase(at);
                }
                break;
            }
            case 3:
            case 4: {  // stretches copied to other places: repeats at many distances
                recipe += " copied";
                for (std::size_t k = any_length(rng, 200); k > 0; --k) {
                    const std::size_t length = any_length(rng, n / 2 + 1);
                    const std::size_t from = rng() % (n - length + 1), to = rng() % (n - length + 1);
                    std::memmove(b.data() + to, b.data() + from, length);
                }
                break;
            }
            case 5: {  // part of another block
                recipe += " joined";
                const Bytes other = any_cut(rng, blocks, most);
                b.insert(b.begin() + static_cast<std::ptrdiff_t>(rng() % (n + 1)), other.begin(),
                         other.end());
                break;
            }
            case 6: {  // runs and short periods
                recipe += " runs";
                for (std::size_t k = 1 + rng() % 6; k > 0; --k) {
                    const std::size_t from = rng() % b.size(), period = 1 + (rng() % 2 ? 0 : rng() % 70);
                    const std::size_t to = std::min(b.size(), from + any_length(rng, 5000));
                    for (std::size_t i = from + period; i < to; ++i) b[i] = b[i - period];
                }
                break;
            }
            case 7: {  // other byte values, so other types of suffixes
                recipe += " mapped";
                std::array<std::uint8_t, 256> map;
                std::iota(map.begin(), map.end(), std::uint8_t{0});
                if (rng() % 2)
                    std::shuffle(map.begin(), map.end(), rng);
                else
                    std::reverse(map.begin(), map.end());
                for (auto& c : b) c = map[c];
                break;
            }
            default:
                recipe += " reversed";
                std::reverse(b.begin(), b.end());
        }
        if (b.size() > most) b.resize(most);
    }
    return b;
}

// Forward transforms by several threads. They may come late, or not at all, and there may be too many.
void jobs(const std::vector<Block>& blocks, std::size_t cases, bool large, std::uint64_t seed) {
    const unsigned at_a_time = large ? 1 : 2;
    in_parallel(cases, at_a_time, seed, [&](std::size_t i, Rng& rng, bwt::Workspace& workspace) {
        std::string recipe = "job " + std::to_string(i) + " of seed " + std::to_string(seed) + ":";
        const Bytes text =
            large   ? from_real(rng, blocks, bwt::kMaxBlock, recipe, bwt::kMaxBlock / (i % 3 ? 4 : 1))
            : i % 3 ? from_real(rng, blocks, i % 50 == 0 ? 5000000 : 400000, recipe)
                    : any_cut(rng, blocks, 1000000);
        const unsigned lanes = any_lanes(rng), threads = 1 + static_cast<unsigned>(rng() % (i % 10 ? 5 : 20));
        const unsigned helpers =
            std::min(static_cast<unsigned>(rng() % (threads + 2)), most_threads / at_a_time);
        recipe += " " + std::to_string(helpers) + " helpers for " + std::to_string(threads) + " threads";
        Guarded in(text), out(text.size());
        Starts starts(lanes, 77);
        {
            bwt::ForwardJob job(in.get(), text.size(), out.get(), starts.data(), lanes, workspace, threads);
            std::vector<std::thread> pool;
            for (unsigned t = 0; t < helpers; ++t) {
                pool.emplace_back([&job, delay = rng() % 3 ? 0 : rng() % 20000] {
                    if (delay) std::this_thread::sleep_for(std::chrono::microseconds(delay));
                    job.work();
                });
            }
            for (auto& t : pool) t.join();
            job.finish();
        }
        ++checks;
        Result r{Bytes(out.get(), out.get() + text.size()), starts};
        if (!in.intact() || !out.intact()) return fail(recipe + ": wrote out of bounds");
        if (text.empty() ? r != reference(text, lanes) : !is_transform(text, r, lanes))
            fail(recipe + ": wrong transform");
    });
}

// The inverse by several threads. They may come late, even after the end, or not at all, and there may be
// more of them than processors.
void inverse_jobs(const std::vector<Block>& blocks, std::size_t cases, std::uint64_t seed) {
    in_parallel(cases, 2, seed, [&](std::size_t i, Rng& rng, bwt::Workspace& workspace) {
        std::string recipe = "inverse job " + std::to_string(i) + " of seed " + std::to_string(seed) + ":";
        const std::size_t most = i % 40 == 0 ? 9000000 : i % 10 == 0 ? 2000000 : 200000;
        const Bytes text = i % 4 ? from_real(rng, blocks, most, recipe) : any_small(rng, rng() % 3000);
        const std::size_t n = text.size();
        Starts starts(any_lanes(rng));
        const auto lanes = static_cast<unsigned>(starts.size());
        Guarded in(text), out(n), back(n), alone(n);
        bwt::forward(in.get(), n, out.get(), starts.data(), lanes, workspace);
        const bool damaged = n && rng() % 4 == 0;
        if (damaged) damage(rng, out.get(), n, starts);
        const unsigned helpers = static_cast<unsigned>(rng() % (most_threads / 2 + 1));
        recipe += " n=" + std::to_string(n) + " lanes=" + std::to_string(lanes) +
                  " helpers=" + std::to_string(helpers) + (damaged ? " damaged" : "");
        bool ok = false;
        {
            bwt::InverseJob job(out.get(), n, starts.data(), lanes, back.get(), workspace, rng() % 2);
            std::vector<std::thread> pool;
            for (unsigned t = 0; t < helpers; ++t) {
                const std::uint64_t kind = rng() % 8,
                                    delay = kind < 4 ? 0 : rng() % (kind < 7 ? 2000 : 30000);
                pool.emplace_back([&job, delay] {
                    if (delay) std::this_thread::sleep_for(std::chrono::microseconds(delay));
                    job.work();
                });
            }
            for (auto& t : pool) t.join();
            ok = job.finish();
        }
        ++checks;
        if (!back.intact() || !out.intact()) return fail(recipe + ": wrote out of bounds");
        if (!damaged && (!ok || !std::equal(text.begin(), text.end(), back.get())))
            return fail(recipe + ": round trip differs");
        if (!damaged) return;
        if (bwt::inverse(out.get(), n, starts.data(), lanes, alone.get(), workspace) != ok)
            return fail(recipe + ": one thread judges differently");
        if (ok && n <= kPlain && std::memcmp(back.get(), alone.get(), n) != 0)
            fail(recipe + ": one thread decodes differently");
    });
}

void altered_blocks(const std::vector<Block>& blocks, std::size_t cases, std::uint64_t seed) {
    in_parallel(cases, most_threads, seed, [&](std::size_t i, Rng& rng, bwt::Workspace& workspace) {
        std::string recipe = "case " + std::to_string(i) + " of seed " + std::to_string(seed) + ":";
        // Blocks below 128 KB go to another sorter than larger ones. Both should get enough to do.
        const std::size_t most = i % 100 == 0 ? std::size_t{4} << 20 : i % 8 == 0 ? 1000000 : 120000;
        const Bytes text = from_real(rng, blocks, most, recipe, i % 8 == 0 ? 130000 : 1);
        const Against against = text.size() <= 400 ? Against::definition
                                : i % 4 == 0       ? Against::suffix_sort
                                                   : Against::proof;
        check(recipe, text, any_lanes(rng), text.empty() ? Against::definition : against, workspace);
    });
}

}  // namespace

int main(int argc, char** argv) {
    bool quick = false;
    std::uint64_t seed = 1;
    std::size_t cases = 0;
    std::string only;
    std::vector<std::filesystem::path> folders;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--quick")
            quick = true;
        else if (a == "--seed" && i + 1 < argc)
            seed = std::stoull(argv[++i]);
        else if (a == "--cases" && i + 1 < argc)
            cases = std::stoull(argv[++i]);
        else if (a == "--only" && i + 1 < argc)
            only = argv[++i];
        else if (a == "--threads" && i + 1 < argc)
            most_threads = std::max(1, std::atoi(argv[++i]));
        else
            folders.emplace_back(a);
    }
    Rng rng(seed);
    if (cases == 0) cases = quick ? 2000 : 20000;
    std::vector<Block> blocks = read_blocks(folders);
    if (blocks.empty()) {  // something to cut up at least
        for (int i = 0; i < 4; ++i) blocks.push_back({"words", words(rng, 1500000)});
        blocks.push_back({"copies", copies(rng, 1500000, 256, 2000)});
        blocks.push_back({"few letters", copies(rng, 1500000, 4, 100)});
    }
    const std::pair<const char*, std::function<void()>> groups[] = {
        {"small inputs against the definition", [&] { small_inputs(rng, quick ? 3 : 20); }},
        {"medium inputs", [&] { medium_inputs(rng, quick ? 1 : 5); }},
        {"hard inputs, 1 MB", [&] { hard_inputs(rng, 1 << 20); }},
        {"hard inputs, 3 MB and a bit",
         [&] {
             if (!quick) hard_inputs(rng, 3000001);
         }},
        {"largest block", [&] { largest(rng); }},
        {"damaged data", [&] { damaged_input(rng, quick ? 2000 : 20000); }},
        {"whole blocks", [&] { whole_blocks(blocks, seed); }},
        {"altered blocks", [&] { altered_blocks(blocks, cases, seed); }},
        {"jobs", [&] { jobs(blocks, cases / 10, false, seed); }},
        {"inverse jobs", [&] { inverse_jobs(blocks, cases / 4, seed); }},
        {"large jobs", [&] { jobs(blocks, std::max<std::size_t>(1, cases / 500), true, seed); }},
    };
    for (const auto& [name, run] : groups) {
        if (!only.empty() && std::string(name).find(only) == std::string::npos) continue;
        std::printf("%s... ", name);
        std::fflush(stdout);
        const int before = failures.load();
        run();
        std::printf("%s\n", failures == before ? "ok" : "FAILED");
        std::fflush(stdout);
    }
    std::printf("%lld checks, %d failures\n", checks.load(), failures.load());
    return failures ? 1 : 0;
}
