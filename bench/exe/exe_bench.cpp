// Size and speed of the executable filter.
//   exe_bench [-b block_MB] [-r repeats] [-o prefix] files...
// Regions come from find_code() for every block, as in the archiver. -o writes <prefix><name>.main and .side
// for all blocks together, to be measured with a real compressor. Speeds are for one thread, the best of all
// repeats; run it through tools/benchlock.py.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "codec/exe/exe.hpp"

namespace {

using Bytes = std::vector<std::uint8_t>;
namespace exe = furl::exe;

double now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void save(const std::string& path, const std::vector<Bytes>& parts) {
    std::ofstream f(path, std::ios::binary);
    for (const Bytes& p : parts)
        f.write(reinterpret_cast<const char*>(p.data()), static_cast<std::streamsize>(p.size()));
}

}  // namespace

int main(int argc, char** argv) {
    std::size_t block = std::size_t{8} << 20;
    int repeats = 5;
    std::string prefix;
    std::vector<std::filesystem::path> files;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "-b" && i + 1 < argc)
            block = std::strtoull(argv[++i], nullptr, 10) << 20;
        else if (a == "-r" && i + 1 < argc)
            repeats = std::atoi(argv[++i]);
        else if (a == "-o" && i + 1 < argc)
            prefix = argv[++i];
        else
            files.emplace_back(a);
    }
    if (files.empty() || block == 0 || block > exe::kMaxBlock) {
        std::puts("exe_bench [-b block_MB] [-r repeats] [-o prefix] files...");
        return 1;
    }
    std::printf("%-28s %10s %10s %10s %9s | %6s %6s %6s MB/s\n", "file", "bytes", "code", "main", "side",
                "find", "encode", "decode");
    exe::Encoder encoder;
    exe::Decoder decoder;
    bool all_ok = true;
    for (const auto& path : files) {
        std::ifstream f(path, std::ios::binary);
        Bytes data((std::istreambuf_iterator<char>(f)), {});
        const std::size_t size = data.size();
        data.resize(size + exe::kSlack);
        const std::size_t blocks = (size + block - 1) / block;
        std::vector<Bytes> main(blocks), side(blocks);
        std::vector<std::vector<exe::Region>> regions(blocks);
        Bytes out(size + exe::kSlack);
        double best[3] = {1e9, 1e9, 1e9};
        bool ok = true;
        for (int r = 0; r < repeats; ++r) {
            const auto timed = [&](double& result, auto&& work) {
                const double t = now();
                for (std::size_t i = 0; i < blocks; ++i)
                    work(i, i * block, std::min(block, size - i * block));
                result = std::min(result, now() - t);
            };
            timed(best[0], [&](std::size_t i, std::size_t at, std::size_t n) {
                exe::find_code({data.data() + at, n}, static_cast<std::uint32_t>(at), regions[i]);
            });
            timed(best[1], [&](std::size_t i, std::size_t at, std::size_t n) {
                encoder.encode({data.data() + at, n}, regions[i], main[i], side[i]);
            });
            timed(best[2], [&](std::size_t i, std::size_t at, std::size_t n) {
                ok &= decoder.decode(main[i], side[i], {out.data() + at, n});
            });
        }
        ok &= std::memcmp(out.data(), data.data(), size) == 0;
        all_ok &= ok;
        std::size_t code = 0, main_size = 0, side_size = 0;
        for (const auto& r : regions)
            for (const auto& x : r) code += x.size;
        for (const Bytes& m : main) main_size += m.size();
        for (const Bytes& s : side) side_size += s.size();
        const auto speed = [&](double t) { return static_cast<double>(size) / t / 1e6; };
        std::printf("%-28s %10zu %10zu %10zu %9zu | %6.0f %6.0f %6.0f %s\n", path.filename().string().c_str(),
                    size, code, main_size, side_size, speed(best[0]), speed(best[1]), speed(best[2]),
                    ok ? "" : "  MISMATCH");
        if (!prefix.empty()) {
            save(prefix + path.filename().string() + ".main", main);
            save(prefix + path.filename().string() + ".side", side);
        }
    }
    return all_ok ? 0 : 1;
}
