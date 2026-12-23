#include <cmath>

#include "x86_code.hpp"

namespace furl::exe::detail {
namespace {

// Part of the frozen format: archives depend on every number in it.
// The typical distribution of every table in Tables, made by bench/exe/exe_train.cpp: sixteen numbers of four
// bits, first symbol lowest. Each is -1.5 * log2 of a probability, relative to the largest one of the table.
// 1 is added to all of them when little is known about a table.
constexpr u64 kStart[] = {
#if __has_include("start.inc")
#include "start.inc"
#else
    0
#endif
};
constexpr bool kTrained = std::size(kStart) == kNibbles;

}  // namespace

Nibble expand_start(u64 code) {
    // 2^(-n / 1.5) in 1/65536. Whole numbers all the way: every machine must get the same tables.
    static constexpr std::array<u32, 16> kPower = {65536, 41285, 26008, 16384, 10321, 6502, 4096, 2580,
                                                   1625,  1024,  645,   406,   256,   161,  102,  64};
    std::array<u32, 16> weight;
    u32 sum = 0;
    bool unsure = true;
    for (unsigned s = 0; s < 16; ++s) {
        const unsigned n = code >> 4 * s & 15;
        unsure &= n != 0;
        sum += weight[s] = kPower[n];
    }
    Nibble t;
    u32 below = 0;
    for (unsigned s = 0; s < 15; ++s) {
        below += weight[s];
        // Every symbol keeps at least 1 / 32768.
        t.lanes.v[s] = static_cast<u16>(s + 1 + u64{below} * (kProbOne - 16) / sum);
    }
    // As sure as after 16 symbols, or after 2: see kRate for what the gauge means.
    t.lanes.v[15] = unsure ? 0x8000 + 32768 * 4 / 5 : 0x8000 + 32768 * 32 / 33;
    return t;
}

#ifdef FURL_EXE_TRAIN
const Tables* trial_tables = nullptr;  // set by the training tool
#endif

const Tables& start_tables() {
#ifdef FURL_EXE_TRAIN
    if (trial_tables) return *trial_tables;
#endif
    static const Tables tables = [] {
        Tables t;
        std::array<Nibble, kNibbles>* const all = reinterpret_cast<std::array<Nibble, kNibbles>*>(&t);
        for (std::size_t i = 0; i < kNibbles; ++i) {
            if (kTrained)
                (*all)[i] = expand_start(kStart[i % std::size(kStart)]);
            else
                (*all)[i].reset();
        }
        return t;
    }();
    return tables;
}

}  // namespace furl::exe::detail
