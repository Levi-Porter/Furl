#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <vector>

#include "bwt.hpp"
#include "compact_sort.hpp"
#include "simd.hpp"
#include "two_stage.hpp"

namespace furl::bwt {
namespace {

using namespace detail;

#ifdef FURL_BWT_CHECKS
// Whether the two-stage sort is the right one. Here also for tiny blocks, so that it gets something to do.
bool is_large(std::size_t n) {
    return n >= 2 && n % 16 != 3;
}
bool is_worth_sharing(std::size_t n) {
    return n >= 2;
}

// Proves the result right in linear time: walking the last-to-first mapping from the sentinel's row must
// spell the text backwards and end in row starts[0]. Only the transform of the text has this property.
void check_transform(const u8* text, std::size_t n, const u8* bwt, const u32* starts, unsigned lanes) {
    const u32 primary = starts[0];
    const auto last_column = [&](std::size_t row) { return bwt[row - (row > primary)]; };
    bool right = primary >= 1 && primary <= n;
    if (right) {
        std::vector<u32> left(n + 1), next(257, 0);
        for (std::size_t i = 0; i < n; ++i) ++next[bwt[i] + 1u];
        next[0] = 1;
        for (u32 c = 1; c < 257; ++c) next[c] += next[c - 1];
        for (std::size_t row = 0; row <= n; ++row) {
            if (row != primary) left[row] = next[last_column(row)]++;
        }
        const PieceFinder pieces(piece_size(n, lanes));
        u32 row = 0;
        for (std::size_t i = n; right && i-- > 0;) {
            right = row != primary && last_column(row) == text[i];
            row = left[row];
            if (const int k = pieces.at(static_cast<u32>(i)); k >= 0) right &= starts[k] == row;
        }
        right &= row == primary;
    }
    if (right) return;
    std::fprintf(stderr, "BWT is wrong, n = %zu, lanes = %u\n", n, lanes);
    std::abort();
}
#else
// In small blocks the tables and queues of the two-stage sort cost more than they bring, and helpers even
// more so.
bool is_large(std::size_t n) {
    return n >= std::size_t{1} << 17;
}
bool is_worth_sharing(std::size_t n) {
    return n >= std::size_t{1} << 18;
}

void check_transform(const u8*, std::size_t, const u8*, const u32*, unsigned) {}
#endif

}  // namespace

void forward(const u8* text, std::size_t n, u8* out, u32* starts, unsigned lanes, Workspace& ws) {
    assert(n <= kMaxBlock && lanes >= 1 && lanes <= kMaxLanes);
    std::fill_n(starts, lanes, 0u);
    if (n == 0) return;
    if (is_large(n)) {
        if (two_stage(text, n, out, starts, lanes, ws.reserve(two_stage_memory(n, 1)))) {
            check_transform(text, n, out, starts, lanes);
            return;
        }
        std::fill_n(starts, lanes, 0u);
    }
    compact_sort(text, n, out, starts, lanes, ws.reserve(compact_sort_memory(n)));
    check_transform(text, n, out, starts, lanes);
}

struct ForwardJob::State {
    const u8* text;
    std::size_t n;
    u8* out;
    u32* starts;
    unsigned lanes;
    Workspace& ws;
    std::optional<SharedSort> sort;
};

ForwardJob::ForwardJob(const u8* text, std::size_t n, u8* out, u32* starts, unsigned lanes, Workspace& ws,
                       unsigned threads)
    : state_(new State{text, n, out, starts, lanes, ws, {}}) {
    assert(n <= kMaxBlock && lanes >= 1 && lanes <= kMaxLanes);
    if (threads < 2 || !is_worth_sharing(n)) return;
    std::fill_n(starts, lanes, 0u);
    state_->sort.emplace(text, n, out, starts, lanes, ws.reserve(two_stage_memory(n, threads)), threads);
}
ForwardJob::~ForwardJob() = default;

void ForwardJob::work() noexcept {
    if (state_->sort) state_->sort->work();
}

void ForwardJob::finish() {
    State& s = *state_;
    if (s.sort) {
        s.sort->work();  // in case that nobody has come
        if (s.sort->succeeded()) return check_transform(s.text, s.n, s.out, s.starts, s.lanes);
    }
    forward(s.text, s.n, s.out, s.starts, s.lanes, s.ws);
}

}  // namespace furl::bwt
