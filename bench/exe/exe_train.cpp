// Makes the starting tables of the executable filter (src/codec/exe/start.inc).
//   exe_train out.inc training files... [-- validation files...]
// Codes pieces of 1 MB as the archiver does, counts which symbols every adaptive table sees, and writes the
// typical distribution of each. Prints the coded size of each stream with the tables compiled in, so running
// it again after a rebuild shows what they gain, also for the validation files, which are only measured.
// Build with FURL_EXE_TRAIN defined for every file of the library.
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "codec/exe/exe.hpp"
#include "codec/exe/x86_code.hpp"

namespace {

using namespace furl::exe;
using namespace furl::exe::detail;

using Counts = std::vector<std::array<float, 16>>;  // one entry per Nibble in Tables

struct Recorder {
    const Nibble* base = nullptr;
    std::vector<std::array<u32, 16>> seen = std::vector<std::array<u32, 16>>(kNibbles);
};
thread_local Recorder recorder;

constexpr std::size_t kPiece = std::size_t{1} << 20;
constexpr std::size_t kPiecesPerFile = 6;  // so that no big file dominates

// The groups of tables that serve the same purpose. A table that was never used starts like its group.
struct Group {
    const char* name;
    std::size_t first, count;
};
std::vector<Group> groups() {
    static const auto t = std::make_unique<Tables>();
    std::vector<Group> g;
    const auto add = [&](const char* name, const auto& set) {
        g.push_back({name,
                     static_cast<std::size_t>(reinterpret_cast<const Nibble*>(&set) -
                                              reinterpret_cast<const Nibble*>(t.get())),
                     sizeof set / sizeof(Nibble)});
    };
#define ADD(member) add(#member, t->member)
    ADD(pads.rule);
    ADD(pads.size);
    ADD(disp8.by_value);
    ADD(disp8.by_kind);
    ADD(disp8.rare);
    ADD(disp8.low_by_kind);
    ADD(disp8.low_by_value);
    ADD(imm8.by_value);
    ADD(imm8.by_kind);
    ADD(imm8.rare);
    ADD(imm8.low_by_kind);
    ADD(imm8.low_by_value);
    ADD(disp32.by_kind);
    ADD(disp32.by_last);
    ADD(disp32.more);
    ADD(disp32.digits.by_like);
    ADD(disp32.digits.by_last);
    ADD(imm32.by_kind);
    ADD(imm32.by_last);
    ADD(imm32.more);
    ADD(imm32.digits.by_like);
    ADD(imm32.digits.by_last);
    ADD(jumps.kind_by_waiting);
    ADD(jumps.kind_by_past);
    ADD(jumps.ahead_by_condition);
    ADD(jumps.ahead_by_code);
    ADD(jumps.waiting);
    ADD(jumps.after);
    ADD(jumps.again);
    ADD(jumps.back_to);
    ADD(jumps.back);
    ADD(jumps.far_ahead);
    ADD(jumps.far_back);
    ADD(jumps.top);
    ADD(jumps.byte);
    ADD(calls.by_group);
    ADD(calls.by_last);
    ADD(calls.rank);
    ADD(calls.area_by_group);
    ADD(calls.area_by_last);
    ADD(calls.width_by_area);
    ADD(calls.width_by_group);
    ADD(calls.wide);
    ADD(calls.top);
    ADD(calls.low);
    ADD(calls.spelled);
    ADD(data.by_group);
    ADD(data.by_last);
    ADD(data.rank);
    ADD(data.area_by_group);
    ADD(data.area_by_last);
    ADD(data.width_by_area);
    ADD(data.width_by_group);
    ADD(data.wide);
    ADD(data.top);
    ADD(data.low);
    ADD(data.spelled);
    ADD(pe.exceptions.begin_by_last);
    ADD(pe.exceptions.begin_by_end);
    ADD(pe.exceptions.begin_step);
    ADD(pe.exceptions.gap);
    ADD(pe.exceptions.gap_top);
    ADD(pe.exceptions.info_by_last);
    ADD(pe.exceptions.info_by_trust);
    ADD(pe.exceptions.rank);
    ADD(pe.exceptions.step);
    ADD(pe.exceptions.near_by_last);
    ADD(pe.exceptions.near);
    ADD(pe.exceptions.near_top);
    ADD(pe.exceptions.size_by_info);
    ADD(pe.exceptions.size_by_last);
    ADD(pe.exceptions.size_top);
    ADD(pe.lists.low);
    ADD(pe.lists.step_by_two);
    ADD(pe.lists.step_by_one);
    ADD(pe.lists.step_top);
    ADD(pe.lists.flags);
    ADD(pe.lists.flags_high);
    ADD(pe.relocations.page);
    ADD(pe.relocations.page_top);
    ADD(pe.relocations.type);
    ADD(pe.relocations.step_by_two);
    ADD(pe.relocations.step_by_place);
    ADD(pe.relocations.rest);
#undef ADD
    return g;
}

struct Job {
    const std::vector<u8>* file;
    std::size_t begin, size, file_index;
    bool validation;
    bool tables;  // code the tables of PE files in this piece, or the code
};

struct Totals {
    std::array<double, kStreams> bytes{};
    double code = 0;
};

}  // namespace

namespace furl::exe::detail {
extern const Tables* trial_tables;
void note_symbol(const Nibble* table, unsigned symbol) {
    ++recorder.seen[static_cast<std::size_t>(table - recorder.base)][symbol];
}
}  // namespace furl::exe::detail

int main(int argc, char** argv) {
    if (argc < 3) {
        std::puts("exe_train out.inc training files... [-- validation files...]");
        return 1;
    }
    std::vector<std::vector<u8>> files;
    std::vector<std::string> names;
    std::vector<Job> jobs;
    files.reserve(static_cast<std::size_t>(argc));
    bool validation = false;
    for (int i = 2; i < argc; ++i) {
        if (std::string(argv[i]) == "--") {
            validation = true;
            continue;
        }
        std::ifstream f(argv[i], std::ios::binary);
        files.emplace_back(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        names.push_back(std::filesystem::path(argv[i]).filename().string());
        std::vector<u8>& data = files.back();
        const std::size_t size = data.size(), parts = std::max<std::size_t>(1, (size + kPiece / 2) / kPiece);
        data.resize(size + kSlack);
        // Evenly spread pieces with enough code in them, and others with tables.
        std::vector<Job> mine[2];
        for (std::size_t k = 0; k < parts; ++k) {
            const std::size_t a = size * k / parts, b = size * (k + 1) / parts;
            std::vector<Region> regions;
            find_code({data.data() + a, b - a}, static_cast<u32>(a), regions);
            std::size_t bytes[2] = {};
            for (const Region& r : regions) bytes[r.kind > Kind::x64] += r.size;
            if (bytes[0] && (bytes[0] >= (b - a) / 4 || parts == 1))
                mine[0].push_back({&data, a, b - a, files.size() - 1, validation, false});
            if (bytes[1]) mine[1].push_back({&data, a, b - a, files.size() - 1, validation, true});
        }
        for (const auto& list : mine) {
            const std::size_t n = list.size();
            for (std::size_t k = 0; k < std::min(n, kPiecesPerFile); ++k) {
                jobs.push_back(n <= kPiecesPerFile ? list[k] : list[(2 * k + 1) * n / (2 * kPiecesPerFile)]);
            }
        }
    }

    Counts counts(kNibbles, std::array<float, 16>{});
    std::vector<double> touched(kNibbles), symbols(kNibbles);  // over all pieces
    std::vector<Totals> totals;
    const auto run = [&] {
        totals.assign(files.size(), {});
        std::mutex mutex;
        std::atomic<std::size_t> next{0};
        std::vector<std::thread> pool;
        for (unsigned t = 0; t < std::min(std::thread::hardware_concurrency(), 24u); ++t) {
            pool.emplace_back([&] {
                const auto writer = std::make_unique<CodeWriter>();
                std::vector<u8> main;
                for (std::size_t j; (j = next++) < jobs.size();) {
                    const Job& job = jobs[j];
                    recorder.base = reinterpret_cast<const Nibble*>(&writer->tables());
                    for (auto& s : recorder.seen) s.fill(0);
                    std::vector<Region> regions;
                    find_code({job.file->data() + job.begin, job.size}, static_cast<u32>(job.begin), regions);
                    main.assign(job.size + kSlack, 0);
                    writer->begin();
                    std::size_t out = 0;
                    double code = 0;
                    for (const Region& r : regions) {
                        if ((r.kind > Kind::x64) != job.tables) continue;
                        if (job.tables) {
                            writer->write_table(r.kind, job.file->data() + job.begin + r.offset, r.size);
                            continue;
                        }
                        writer->end_image();
                        out += writer->write(job.file->data() + job.begin + r.offset, r.size, r.address,
                                             r.kind == Kind::x64, main.data(), out);
                        code += r.size;
                    }
                    writer->end_image();
                    std::array<double, kStreams> bytes{};
                    for (unsigned s = 0; s < kStreams; ++s) {
                        std::vector<u8> coded(writer->stream(s).max_size());
                        u8* const end = coded.data() + coded.size();
                        if (!writer->stream(s).empty())
                            bytes[s] = static_cast<double>(end - writer->stream(s).finish(end));
                    }
                    const std::lock_guard lock(mutex);
                    Totals& total = totals[job.file_index];
                    total.code += code;
                    for (unsigned s = 0; s < kStreams; ++s) total.bytes[s] += bytes[s];
                    for (std::size_t n = 0; n < kNibbles; ++n) {
                        double sum = 0;
                        for (const u32 c : recorder.seen[n]) sum += c;
                        touched[n] += sum > 0;
                        symbols[n] += sum;
                    }
                    if (job.validation) continue;
                    for (std::size_t n = 0; n < kNibbles; ++n) {
                        // A table that is used a lot in one piece should not count for more than a few
                        // pieces.
                        double sum = 0;
                        for (const u32 c : recorder.seen[n]) sum += c;
                        const double weight = sum > 60 ? 60 / sum : 1;
                        for (unsigned s = 0; s < 16; ++s)
                            counts[n][s] += static_cast<float>(weight * recorder.seen[n][s]);
                    }
                }
            });
        }
        for (auto& t : pool) t.join();
    };
    const auto report = [&] {
        static constexpr const char* kNames[kStreams] = {"pads",  "disp8", "imm8", "disp32", "imm32",
                                                         "jumps", "calls", "data", "tables"};
        std::printf("%-30s %9s", "bytes per MB of code", "code");
        for (const char* n : kNames) std::printf(" %7s", n);
        std::printf("   total\n");
        Totals sums[2];
        for (std::size_t f = 0; f <= files.size() + 1; ++f) {
            bool is_validation = false;
            for (const Job& j : jobs) is_validation |= j.file_index == f && j.validation;
            const Totals& t = f < files.size() ? totals[f] : sums[f - files.size()];
            if (f < files.size()) {
                sums[is_validation].code += t.code;
                for (unsigned s = 0; s < kStreams; ++s) sums[is_validation].bytes[s] += t.bytes[s];
            }
            if (t.code == 0) continue;
            std::printf("%-30s %9.0f",
                        f < files.size()    ? names[f].c_str()
                        : f == files.size() ? "TRAINING"
                                            : "VALIDATION",
                        t.code);
            double sum = 0;
            for (unsigned s = 0; s < kStreams; ++s) {
                const double v = t.bytes[s] / t.code * 1048576;
                sum += v;
                std::printf(" %7.0f", v);
            }
            std::printf(" %7.0f\n", sum);
        }
    };
    run();
    report();

    std::printf("%-26s %7s %9s %14s\n", "table group", "tables", "used", "symbols/piece");
    double all_touched = 0;
    for (const Group& g : groups()) {
        double used = 0, count = 0;
        for (std::size_t n = g.first; n < g.first + g.count; ++n) used += touched[n], count += symbols[n];
        all_touched += used;
        std::printf("%-26s %7zu %9.0f %14.0f\n", g.name, g.count, used / static_cast<double>(jobs.size()),
                    count / static_cast<double>(jobs.size()));
    }
    std::printf("tables used per piece: %.0f\n", all_touched / static_cast<double>(jobs.size()));

    // Distributions, as sixteen 4-bit numbers: -1.5 * log2 of the probability relative to the largest one.
    // Tables that were hardly used get the average of their group and 1 added to every number.
    std::vector<u64> codes;
    std::ofstream inc(argv[1]);
    inc << "// Made by bench/exe/exe_train.cpp. Do not edit.\n";
    char text[32];
    std::size_t rare = 0;
    for (const Group& g : groups()) {
        std::array<double, 16> average{};
        double all = 0;
        for (std::size_t n = g.first; n < g.first + g.count; ++n) {
            for (unsigned s = 0; s < 16; ++s) average[s] += counts[n][s], all += counts[n][s];
        }
        for (double& a : average) a = (a + 0.01) / (all + 0.16);
        inc << "// " << g.name << "\n";
        std::size_t column = 0;
        for (std::size_t n = g.first; n < g.first + g.count; ++n) {
            double sum = 0;
            for (const float c : counts[n]) sum += c;
            std::array<double, 16> p{};
            double largest = 0;
            for (unsigned s = 0; s < 16; ++s) {
                p[s] = (counts[n][s] + 4 * average[s]) / (sum + 4);
                largest = std::max(largest, p[s]);
            }
            const bool unsure = sum < 8;
            rare += unsure;
            u64 code = 0;
            for (unsigned s = 0; s < 16; ++s) {
                const double level =
                    std::min(std::round(-1.5 * std::log2(p[s] / largest)), unsure ? 14.0 : 15.0);
                code |= static_cast<u64>(level + (unsure ? 1 : 0)) << 4 * s;
            }
            codes.push_back(code);
            std::snprintf(text, sizeof text, "0x%llX,", static_cast<unsigned long long>(code));
            inc << text << (++column % 6 == 0 || n + 1 == g.first + g.count ? "\n" : "");
        }
    }
    std::printf("%zu tables, %zu hardly used\n", kNibbles, rare);

    // What the new tables are good for.
    const auto trial = std::make_unique<Tables>();
    for (std::size_t n = 0; n < kNibbles; ++n)
        reinterpret_cast<Nibble*>(trial.get())[n] = expand_start(codes[n]);
    trial_tables = trial.get();
    run();
    report();
    return 0;
}
