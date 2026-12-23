// Makes the evidence table for recognising code (src/codec/exe/detect.inc).
//   exe_detect_train out.inc files...
// Give it programs with 32-bit and 64-bit code, and files without any code. What is code comes from the
// headers and is checked: linkers put data into code sections, and jumps in it lead nowhere.
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <random>
#include <string>

#include "codec/exe/detect.cpp"  // for its internals

using namespace furl::exe;

int main(int argc, char** argv) {
    if (argc < 3) {
        std::puts("exe_detect_train out.inc files...");
        return 1;
    }
    constexpr std::size_t kStep = 3 * kWindow;
    // Share of every opcode in code of a kind, and in everything else, read as that kind. Every window of
    // other data counts the same, however many instructions there seem to be.
    std::array<std::array<double, 512>, 2> code{}, other{};
    std::size_t windows[2][3] = {};
    std::array<double, 256> code_bytes{}, other_bytes{};
    for (int f = 1; f < argc; ++f) {
        std::vector<u8> data;
        if (f == 1) {  // compressed and encrypted data has no pattern at all
            std::mt19937_64 rng(1);
            data.resize(2000 * kStep);
            for (u8& b : data) b = static_cast<u8>(rng());
        } else {
            std::ifstream in(argv[f], std::ios::binary);
            data.assign(std::istreambuf_iterator<char>(in), {});
        }
        const std::size_t size = data.size();
        data.resize(size + kSlack);
        const auto ranges = code_ranges({data.data(), size});
        for (std::size_t at = 0; at + kWindow <= size; at += kStep) {
            int inside = -1;
            bool touches = false;
            for (const CodeRange& r : ranges) {
                if (at >= r.offset && at + kWindow <= r.offset + r.size)
                    inside = static_cast<int>(r.kind);
                else
                    touches |= at + kWindow > r.offset && at < r.offset + r.size;
            }
            if (touches) continue;
            const Reading readings[2] = {read_as<false>(data.data() + at, kWindow),
                                         read_as<true>(data.data() + at, kWindow)};
            const bool any_code = inside >= 0 && readings[inside].jumps >= 10 &&
                                  readings[inside].good * 10 >= readings[inside].jumps * 9;
            if (inside < 0 || any_code) {
                for (std::size_t i = 0; i < kWindow; ++i)
                    ++(any_code ? code_bytes : other_bytes)[data[at + i]];
            }
            for (int k = 0; k < 2; ++k) {
                const Reading& r = readings[k];
                const unsigned most = std::max(r.count, 8u) / 8;
                const bool sound = r.jumps >= 10 && r.good * 10 >= r.jumps * 9;
                if (inside == k && !sound) continue;       // data, or cannot tell
                if (inside >= 0 && inside != k) continue;  // prefixes tell the two kinds apart
                double sum = 0;
                for (const u16 n : r.seen) sum += std::min<unsigned>(n, most);
                auto& to = inside == k ? code[k] : other[k];
                for (unsigned i = 0; i < 512; ++i) to[i] += std::min<unsigned>(r.seen[i], most) / sum;
                ++windows[k][inside == k];
            }
        }
    }
    std::ofstream out(argv[1]);
    out << "// Made by bench/exe/exe_detect_train.cpp. Do not edit.\nconstexpr i8 kEvidence[2][512] = {\n";
    for (int k = 0; k < 2; ++k) {
        std::printf("%s: %zu windows of code, %zu of other data\n", k ? "64-bit" : "32-bit", windows[k][1],
                    windows[k][0]);
        out << "{\n";
        for (unsigned i = 0; i < 512; ++i) {
            const double p = code[k][i] / static_cast<double>(windows[k][1]) + 1e-5,
                         q = other[k][i] / static_cast<double>(windows[k][0]) + 1e-5;
            out << std::clamp(static_cast<int>(std::lround(4 * std::log2(p / q))), -24, 24)
                << (i % 32 == 31 ? ",\n" : ", ");
        }
        out << "},\n";
    }
    out << "};\nconstexpr i8 kByteEvidence[256] = {\n";
    double all_code = 0, all_other = 0;
    for (unsigned i = 0; i < 256; ++i) all_code += code_bytes[i], all_other += other_bytes[i];
    for (unsigned i = 0; i < 256; ++i) {
        const double p = code_bytes[i] / all_code + 1e-5, q = other_bytes[i] / all_other + 1e-5;
        out << std::clamp(static_cast<int>(std::lround(16 * std::log2(p / q))), -120, 120)
            << (i % 32 == 31 ? ",\n" : ", ");
    }
    out << "};\n";
    return 0;
}
