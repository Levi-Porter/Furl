// Speed of the Burrows-Wheeler transform, one thread and all threads.
//   python tools/benchlock.py -- bwt_bench [options] files...
//     --blocks 1,2,4,8   block sizes in MB
//     --seconds 0.4      time per measurement
//     --rounds 3         best of
//     --lanes 256        pieces per block for the inverse
//     --teams 8,16       also measure the inverse with teams of so many threads (and 16 lanes per thread)
//     --jobs 2,4,8       also measure how long one forward transform takes so many threads together
//     --threads 1,32     thread counts
//     --only fwd|inv
#include <cstdlib>

#include "harness.hpp"

namespace {

std::vector<double> numbers(const char* s) {
    std::vector<double> v;
    for (char* end; *s; s = *end ? end + 1 : end) v.push_back(std::strtod(s, &end));
    return v;
}

// Median time in seconds of a ForwardJob, one after the other, by neighbouring threads.
double job_time(std::vector<bench::Block>& blocks, unsigned threads, unsigned lanes, double seconds) {
    using namespace bench;
    std::barrier sync(static_cast<std::ptrdiff_t>(threads));
    std::unique_ptr<bwt::ForwardJob> job;
    std::vector<double> times;
    bool more = true;
    std::vector<std::thread> pool;
    for (unsigned t = 0; t < threads; ++t) {
        pool.emplace_back([&, t] {
            pin(t);
            std::uint64_t first = 0;
            for (std::size_t k = 0; more; ++k) {
                Block& b = blocks[k % blocks.size()];
                sync.arrive_and_wait();
                const std::uint64_t begin = __rdtsc();
                if (t == 0) {
                    job = std::make_unique<bwt::ForwardJob>(b.text.get(), b.text.size, b.transformed.get(),
                                                            b.starts.data(), lanes, blocks[0].ws, threads);
                }
                sync.arrive_and_wait();
                job->work();
                sync.arrive_and_wait();
                if (t == 0) {
                    job->finish();
                    const std::uint64_t end = __rdtsc();
                    if (k == 0)
                        first = end;  // the first one brings in the memory
                    else
                        times.push_back(static_cast<double>(end - begin) / tsc_hz());
                    more = times.size() < 5 || static_cast<double>(end - first) < seconds * tsc_hz();
                }
                sync.arrive_and_wait();
            }
        });
    }
    for (auto& t : pool) t.join();
    std::nth_element(times.begin(), times.begin() + static_cast<std::ptrdiff_t>(times.size() / 2),
                     times.end());
    return times[times.size() / 2];
}

}  // namespace

int main(int argc, char** argv) {
    using namespace bench;
    const Topology topo = topology();
    std::vector<double> block_sizes{1, 2, 4, 8}, threads{1, static_cast<double>(topo.threads)};
    double seconds = 0.4;
    int rounds = 3;
    unsigned lanes = 256;
    std::vector<double> teams, jobs;
    bool fwd = true, inv = true;
    std::vector<std::string> files;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const auto value = [&] { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--blocks")
            block_sizes = numbers(value());
        else if (a == "--seconds")
            seconds = std::atof(value());
        else if (a == "--rounds")
            rounds = std::atoi(value());
        else if (a == "--lanes")
            lanes = static_cast<unsigned>(std::atoi(value()));
        else if (a == "--threads")
            threads = numbers(value());
        else if (a == "--teams")
            teams = numbers(value());
        else if (a == "--jobs")
            jobs = numbers(value());
        else if (a == "--only")
            (std::string(value()) == "fwd" ? inv : fwd) = false;
        else
            files.push_back(a);
    }
    std::printf("%u cores, %u threads. MB/s summed over threads, and core cycles per byte.\n", topo.cores,
                topo.threads);
    std::printf("%-12s %5s |", "file", "MB");
    for (double t : threads) {
        if (fwd) std::printf("  forward x%-2.0f    |", t);
        if (inv) std::printf("  inverse x%-2.0f    |", t);
    }
    for (double t : teams) std::printf("  inverse %2.0f*%-2.0f  |", topo.threads / t, t);
    for (double t : jobs) std::printf(" job x%-2.0f  |", t);
    std::printf("\n");
    for (const auto& path : files) {
        const auto file = read_file(path);
        if (file.empty()) continue;
        for (double mb : block_sizes) {
            const auto block = static_cast<std::size_t>(mb * (1 << 20));
            std::printf("%-12s %5.4g |", path.substr(path.find_last_of("/\\") + 1).c_str(), mb);
            for (double t : threads) {
                const auto count = static_cast<unsigned>(t);
                const unsigned cores = std::min(count, topo.cores);
                auto blocks = make_blocks(file, block, count, lanes);
                Speed best_fwd, best_inv;
                for (int r = 0; r < rounds; ++r) {
                    const Speed f = measure(count, fwd ? seconds : 0, [&](unsigned i) {
                        Block& b = blocks[i];
                        bwt::forward(b.text.get(), b.text.size, b.transformed.get(), b.starts.data(), lanes,
                                     b.ws);
                        return b.text.size;
                    });
                    if (f.bytes_per_second > best_fwd.bytes_per_second) best_fwd = f;
                    if (!inv) continue;
                    const Speed s = measure(count, seconds, [&](unsigned i) {
                        Block& b = blocks[i];
                        if (!bwt::inverse(b.transformed.get(), b.text.size, b.starts.data(), lanes,
                                          b.back.get(), b.ws)) {
                            std::abort();
                        }
                        return b.text.size;
                    });
                    if (s.bytes_per_second > best_inv.bytes_per_second) best_inv = s;
                }
                for (const Block& b : blocks) {
                    if (inv && std::memcmp(b.text.get(), b.back.get(), b.text.size)) std::abort();
                }
                if (fwd) std::printf(" %7.1f %6.1f c |", best_fwd.mb(), best_fwd.cycles(cores));
                if (inv) std::printf(" %7.1f %6.1f c |", best_inv.mb(), best_inv.cycles(cores));
                std::fflush(stdout);
            }
            for (double t : teams) {
                const auto members = static_cast<unsigned>(t), count = std::max(1u, topo.threads / members);
                const unsigned team_lanes = std::min(std::max(16 * members, lanes), bwt::kMaxLanes);
                // Enough different blocks that none is still in the cache when its turn comes again.
                const unsigned variety = std::max(8u, 2 * count);
                auto blocks = make_blocks(file, block, variety, team_lanes);
                std::vector<std::thread> pool;
                for (Block& b : blocks) {
                    pool.emplace_back([&b, team_lanes] {
                        bwt::forward(b.text.get(), b.text.size, b.transformed.get(), b.starts.data(),
                                     team_lanes, b.ws);
                        b.ws.release();
                    });
                }
                for (auto& p : pool) p.join();
                std::vector<bwt::Workspace> ws(count);
                Speed best;
                for (int r = 0; r < rounds; ++r) {
                    const Speed s = measure_series<bwt::InverseJob>(
                        topo.threads, members, 1, seconds,
                        [&](unsigned group, unsigned k, unsigned, std::optional<bwt::InverseJob>& job) {
                            Block& b = blocks[(group + k * count) % variety];
                            job.emplace(b.transformed.get(), b.text.size, b.starts.data(), team_lanes,
                                        b.back.get(), ws[group], true);
                            return b.text.size;
                        });
                    if (s.bytes_per_second > best.bytes_per_second) best = s;
                }
                for (const Block& b : blocks) {
                    if (std::memcmp(b.text.get(), b.back.get(), b.text.size)) std::abort();
                }
                std::printf(" %7.1f %6.1f c |", best.mb(), best.cycles(topo.cores));
                std::fflush(stdout);
            }
            for (double t : jobs) {
                auto blocks = make_blocks(file, block, 6, lanes);
                std::printf(" %5.1f ms |", 1000 * job_time(blocks, static_cast<unsigned>(t), lanes, seconds));
                std::fflush(stdout);
            }
            std::printf("\n");
        }
    }
}
