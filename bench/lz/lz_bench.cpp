// Size and speed of the LZ lane.
//   lz_bench [-b block_MB] [-e fast|normal|thorough] [-r repeats] [-q quiet_MB] [-t threads] files...
// Every file is one stream, cut into blocks. Files called *.lane bring their own borders (a count, the
// borders as 64-bit numbers, the data): what the archiver hands to this codec. Sizes and the round trip use
// all blocks on all threads. With -r the speeds are measured too: on one quiet core with up to quiet_MB of
// evenly spread blocks, then with everything on all threads. Run those through tools/benchlock.py.
#include <winsock2.h>

#include "quiet.hpp"

#include <chrono>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "codec/lz/far.hpp"
#include "codec/lz/lz.hpp"
#include "core/pool.hpp"

namespace {

using namespace furl;

double now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct Stream {
    std::string name;
    Buffer<u8> data;  // kSlack readable past the end
    std::vector<usize> borders;
    [[nodiscard]] usize blocks() const { return borders.size() - 1; }
    [[nodiscard]] usize size(usize b) const { return borders[b + 1] - borders[b]; }
};

Stream read_stream(const std::string& path, double block_mb) {
    Stream s;
    s.name = path.substr(path.find_last_of("/\\") + 1);
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        std::printf("cannot open %s\n", path.c_str());
        std::exit(1);
    }
    _fseeki64(f, 0, SEEK_END);
    usize n = static_cast<usize>(_ftelli64(f));
    _fseeki64(f, 0, SEEK_SET);
    if (s.name.ends_with(".lane")) {
        u64 count = 0;
        std::fread(&count, 8, 1, f);
        std::vector<u64> b(count);
        std::fread(b.data(), 8, count, f);
        s.borders.assign(b.begin(), b.end());
        n = s.borders.back();
    } else {
        const usize block = static_cast<usize>(block_mb * 1048576),
                    k = std::max<usize>(1, (n + block / 2) / block);
        for (usize i = 0; i <= k; ++i) s.borders.push_back(n * i / k);
    }
    s.data.resize(n + kSlack);
    std::fread(s.data.data(), 1, n, f);
    std::memset(s.data.data() + n, 0, kSlack);
    std::fclose(f);
    return s;
}

struct Packed {
    Buffer<u8> bytes;
    usize size = 0;
    std::vector<lz::Sequence> copies;
    bool open = false;
};

struct Case {
    Stream in;
    std::unique_ptr<lz::FarIndex> index;
    std::vector<Packed> out;
    Buffer<u8> back;
};

}  // namespace

int main(int argc, char** argv) {
    double block = 1, quiet_mb = 12;
    int repeats = 0;
    unsigned threads = std::thread::hardware_concurrency();
    lz::Effort effort = lz::Effort::normal;
    std::vector<Case> cases;
    bool use_far = true, brief = false;
    usize every = 1;  // code only one block in so many, for quick experiments
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "-b")
            block = std::atof(argv[++i]);
        else if (a == "-r")
            repeats = std::atoi(argv[++i]);
        else if (a == "-t")
            threads = static_cast<unsigned>(std::atoi(argv[++i]));
        else if (a == "-q")
            quiet_mb = std::atof(argv[++i]);
        else if (a == "-nofar")
            use_far = false;
        else if (a == "-every")
            every = static_cast<usize>(std::atoi(argv[++i]));
        else if (a == "-s")
            brief = true;
        else if (a == "-e") {
            const std::string_view e = argv[++i];
            effort = e == "fast"       ? lz::Effort::fast
                     : e == "thorough" ? lz::Effort::thorough
                                       : lz::Effort::normal;
        } else
            cases.emplace_back().in = read_stream(argv[i], block);
    }
    if (cases.empty()) {
        std::puts(
            "lz_bench [-b block_MB] [-e fast|normal|thorough] [-r repeats] [-q quiet_MB] [-t threads] "
            "files...");
        return 1;
    }
    Pool pool(threads);
    struct Ref {
        usize c, b;
    };
    std::vector<Ref> refs;
    usize total = 0, coded = 0;
    bool all_ok = true;
    double far_time = 1e9;
    for (int r = 0; r < std::max(repeats, 1); ++r) {
        const double t = now();
        for (Case& c : cases) {
            c.index = std::make_unique<lz::FarIndex>(ByteSpan{c.in.data.data(), c.in.borders.back()},
                                                     c.in.borders, effort, pool, Priority::normal);
        }
        far_time = std::min(far_time, now() - t);
    }
    for (usize i = 0; i < cases.size(); ++i) {
        Case& c = cases[i];
        c.out.resize(c.in.blocks());
        c.back.resize(c.in.borders.back() + kSlack);
        for (usize b = every / 2; b < c.in.blocks(); b += every) refs.push_back({i, b});
    }
    const auto encode = [&](usize k) {
        thread_local lz::Workspace space;
        Case& c = cases[refs[k].c];
        const usize b = refs[k].b;
        const auto hints = use_far ? c.index->matches(b, space.hints) : std::span<const lz::FarMatch>{};
        c.out[b].bytes.resize(lz::bound(c.in.size(b)) + kSlack);
        c.out[b].size = lz::encode(c.in.data.data(), c.in.borders[b], c.in.borders[b + 1], hints, effort,
                                   c.out[b].bytes.data(), space);
    };
    const auto decode = [&](usize k) -> bool {
        thread_local lz::Workspace space;
        Case& c = cases[refs[k].c];
        const usize b = refs[k].b, at = c.in.borders[b];
        Packed& o = c.out[b];
        if (o.size == 0) {
            std::memcpy(c.back.data() + at, c.in.data.data() + at, c.in.size(b));
            o.open = false;
            return true;
        }
        return lz::decode(o.bytes.data(), o.size, c.back.data() + at, c.in.size(b), at, o.copies, o.open,
                          space);
    };
    const auto resolve = [&](usize k) {
        Case& c = cases[refs[k].c];
        const usize b = refs[k].b;
        if (c.out[b].open) lz::resolve(c.back.data() + c.in.borders[b], c.in.size(b), c.out[b].copies);
    };
    std::atomic<bool> ok{true};
    pool.each(refs.size(), Priority::normal, [&](usize k) { encode(k); });
    pool.each(refs.size(), Priority::normal, [&](usize k) {
        if (!decode(k)) {
            ok = false;
            std::printf("decode failed: block %zu of %s, %zu bytes from %zu\n", refs[k].b,
                        cases[refs[k].c].in.name.c_str(), cases[refs[k].c].in.size(refs[k].b),
                        cases[refs[k].c].in.borders[refs[k].b]);
        }
    });
    for (usize k = 0; k < refs.size(); ++k) resolve(k);
    for (Case& c : cases) {
        usize size = 0, raw = 0;
        bool same = true;
        for (usize b = every / 2; b < c.in.blocks(); b += every) {
            size += c.out[b].size ? c.out[b].size : c.in.size(b);
            raw += c.in.size(b);
            // with gaps, what a copy from a missing block should have brought is not there
            if (every == 1)
                same &= std::memcmp(c.back.data() + c.in.borders[b], c.in.data.data() + c.in.borders[b],
                                    c.in.size(b)) == 0;
        }
        all_ok &= same;
        if (!brief)
            std::printf("%-20s %10zu -> %9zu  %s\n", c.in.name.c_str(), raw, size, same ? "" : "MISMATCH");
        total += raw;
        coded += size;
    }
    all_ok &= ok;
    std::printf("%-20s %10zu -> %9zu  %s", "total", total, coded, all_ok ? "ok" : "BAD");
    if (repeats) {
        const auto mb = [](usize n, double t) { return static_cast<double>(n) / t / 1e6; };
        // one quiet core
        double enc = 0, dec = 0, res = 0;
        usize n = 0;
        {
            usize want = static_cast<usize>(quiet_mb * 1e6);
            const usize step = std::max<usize>(1, total / std::max<usize>(want, 1));
            std::vector<usize> picks;
            for (usize k = step / 2; k < refs.size(); k += step) picks.push_back(k);
            std::vector<double> e(picks.size(), 1e9), d(picks.size(), 1e9), x(picks.size(), 1e9);
            const bench::QuietCore quiet;
            for (int r = 0; r < repeats; ++r)
                for (usize i = 0; i < picks.size(); ++i) {
                    const double t0 = now();
                    encode(picks[i]);
                    const double t1 = now();
                    decode(picks[i]);
                    const double t2 = now();
                    resolve(picks[i]);
                    const double t3 = now();
                    e[i] = std::min(e[i], t1 - t0);
                    d[i] = std::min(d[i], t2 - t1);
                    x[i] = std::min(x[i], t3 - t2);
                }
            for (usize i = 0; i < picks.size(); ++i) {
                enc += e[i];
                dec += d[i];
                res += x[i];
                n += cases[refs[picks[i]].c].in.size(refs[picks[i]].b);
            }
        }
        std::printf(" | quiet core: encode %5.1f decode %5.1f (resolve %5.0f)", mb(n, enc), mb(n, dec),
                    mb(n, res));
        // everything at once
        double we = 1e9, wd = 1e9;
        const usize rounds =
            std::max<usize>(1, (threads * 6) / refs.size());  // long enough to keep all threads busy
        for (int r = 0; r < repeats; ++r) {
            double t = now();
            pool.each(refs.size() * rounds, Priority::normal, [&](usize k) { encode(k % refs.size()); });
            we = std::min(we, now() - t);
            t = now();
            pool.each(refs.size(), Priority::normal, [&](usize k) { decode(k); });
            wd = std::min(wd, now() - t);
        }
        std::printf(" | %u threads: encode %5.0f decode %5.0f MB/s, far %5.1f ms", threads,
                    mb(total * rounds, we), mb(total, wd), far_time * 1e3);
    }
    std::puts("");
    return all_ok ? 0 : 1;
}
