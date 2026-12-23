#include "codec/runs/run_coder.hpp"

#include <array>

namespace furl::runs {
namespace {

// rANS states: one per kind of symbol, so the symbols of a run overlap in the processor.
enum : int { kHigh = 0, kLow = 1, kLen = 2, kStates = 3 };

inline constexpr int kLatelyRate = 6, kNowRate = 2, kAfterRate = 5, kLenRate = 6;
inline constexpr int kWeightRate = 4;  // weights learn on every eighth run
inline constexpr u32 kWeightEvery = 8;
inline constexpr u32 kSegmentRuns = 16 * 1024;  // the coder restarts this often so its buffer stays in L2

// Runs of 1 to 11 are coded directly; classes cover 12..15, 16..23, 24..39, 40..71 and 72 up.
inline constexpr u32 kDirect = 11;
inline constexpr u32 kBase[5] = {12, 16, 24, 40, 72};

struct Models {
    CdfByte lately;            // order 0, slow
    CdfByte just_now;          // order 0, fast
    CdfByte after[256];        // by the byte of the last run
    Cdf16 after2[256];         // high nibble by the byte of the run before that
    Cdf16 len_byte[256 * 4];   // run length by byte and its usual length
    Cdf16 len_usual[16 * 32];  // by usual length, how long ago the byte was last seen, last run short or not
    Cdf16 len_more[4];
    Cdf16 len_log[1];
};

struct Mixing {
    Weights<4> high;
    Weights<3> low;
    Weights<2> len;
};

// What both sides know before the next run.
struct History {
    std::array<u8, 256> usual{};  // smoothed length class of each byte
    std::array<u32, 256> seen{};  // run number at which each byte last occurred
    u32 last = 0, before = 0;     // bytes of the last two runs
    u32 run = 1;                  // number of the current run
    u32 was_short = 0;
};

struct Run {
    u32 byte, len;
};

FURL_INLINE usize run_length(const u8* p, const u8* end) noexcept {
    const __m256i first = _mm256_set1_epi8(static_cast<char>(*p));
    const u8* q = p;
    while (true) {
        const u32 ne = ~static_cast<u32>(_mm256_movemask_epi8(
            _mm256_cmpeq_epi8(first, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(q)))));
        if FURL_LIKELY (ne) {
            q += std::countr_zero(ne);
            break;
        }
        q += 32;
        if (q >= end) break;
    }
    return static_cast<usize>(std::min(q, end) - p);
}

// ---- the two directions
// --------------------------------------------------------------------------------------
//
// The kernel below is written once. `Io` either codes a known symbol or decodes and returns it.

struct Encoder {
    const u8* pos;
    const u8* end;
    u8* out;
    u8* out_end;
    Workspace& ws;
    Collector<kStates> sink{};

    [[nodiscard]] FURL_INLINE Run next() const noexcept {
        return {*pos, static_cast<u32>(run_length(pos, end))};
    }
    template <int Kind>
    FURL_INLINE u32 code(__m256i dist, u32 s) noexcept {
        sink.template put<Kind>(dist, s);
        return s;
    }
    FURL_INLINE u32 raw(u32 v, u32 n) noexcept {
        sink.template bits<kLen>(v, n);
        return v;
    }
    FURL_INLINE bool finish_run(u32, u32 len) noexcept {
        pos += len;
        return true;
    }
    bool begin_segment() noexcept {
        sink.start(ws.coded.data());
        return true;
    }
    bool end_segment() noexcept {
        u8* const limit = ws.stream.end();
        const u8* first = sink.flush(limit);
        const usize size = static_cast<usize>(limit - first);
        if (static_cast<usize>(out_end - out) < size + 3) return false;
        out[0] = static_cast<u8>(size);
        out[1] = static_cast<u8>(size >> 8);
        out[2] = static_cast<u8>(size >> 16);
        std::memcpy(out + 3, first, size);
        out += size + 3;
        return true;
    }
};

struct Decoder {
    u8* pos;
    u8* end;
    const u8* in;
    const u8* in_end;
    RansReader<kStates> source{};

    [[nodiscard]] FURL_INLINE Run next() const noexcept { return {0, 0}; }
    template <int Kind>
    FURL_INLINE u32 code(__m256i dist, u32) noexcept {
        return source.template decode<Kind>(dist);
    }
    FURL_INLINE u32 raw(u32, u32 n) noexcept { return source.template bits<kLen>(n); }
    FURL_INLINE bool finish_run(u32 byte, u32 len) noexcept {
        u8* const p = pos;
        const usize room = static_cast<usize>(end - p);
        if FURL_UNLIKELY (len > room || source.overrun()) return false;
        if FURL_LIKELY (room >= 32) {
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(p), _mm256_set1_epi8(static_cast<char>(byte)));
            if FURL_UNLIKELY (len > 32) std::memset(p + 32, static_cast<int>(byte), len - 32);
        } else {
            std::memset(p, static_cast<int>(byte), len);
        }
        pos = p + len;
        return true;
    }
    bool begin_segment() noexcept {
        if (in_end - in < 3) return false;
        const usize size = in[0] | in[1] << 8 | static_cast<usize>(in[2]) << 16;
        in += 3;
        if (static_cast<usize>(in_end - in) < size || !source.init(in, in + size)) return false;
        in += size;
        return true;
    }
    [[nodiscard]] bool end_segment() const noexcept { return source.finished_cleanly(); }
};

template <class Io>
FURL_INLINE bool code_run(Io& io, Models& m, Mixing& w, History& st) noexcept {
    const Run r = io.next();
    const bool learn = st.run % kWeightEvery == 0;

    // the byte, as two nibbles
    CdfByte& after = m.after[st.last];
    Cdf16& after2 = m.after2[st.before];
    const Cdf16* const highs[4] = {&m.lately.high, &m.just_now.high, &after.high, &after2};
    const u32 hi = io.template code<kHigh>(mix(highs, w.high), r.byte >> 4);
    const Cdf16* const lows[3] = {&m.lately.low[hi], &m.just_now.low[hi], &after.low[hi]};
    const u32 lo = io.template code<kLow>(mix(lows, w.low), r.byte & 15);
    const u32 byte = hi << 4 | lo;
    if FURL_UNLIKELY (learn) {
        w.high.template learn<kWeightRate>(highs, hi);
        w.low.template learn<kWeightRate>(lows, lo);
    }
    adapt<kAfterRate>(after.high, hi);
    adapt<kAfterRate>(after2, hi);
    adapt<kAfterRate>(after.low[hi], lo);
    // The byte of the last run could not come next, so the order-0 models learn about it only now.
    const u32 ph = st.last >> 4, pl = st.last & 15;
    adapt<kLatelyRate>(m.lately.high, ph);
    adapt<kLatelyRate>(m.lately.low[ph], pl);
    adapt<kNowRate>(m.just_now.high, ph);
    adapt<kNowRate>(m.just_now.low[ph], pl);

    // the length
    const u32 u = st.usual[byte];
    const u32 age = std::min(log2_floor(st.run - st.seen[byte] + 1), 15u);
    Cdf16& by_byte = m.len_byte[byte * 4 + std::min(u >> 1, 3u)];
    Cdf16& by_usual = m.len_usual[u << 5 | age << 1 | st.was_short];
    const Cdf16* const lens[2] = {&by_byte, &by_usual};
    const u32 n = r.len;
    const u32 ls = io.template code<kLen>(mix(lens, w.len), n <= kDirect ? n - 1
                                                            : n < 16     ? 11
                                                            : n < 24     ? 12
                                                            : n < 40     ? 13
                                                            : n < 72     ? 14
                                                                         : 15);
    if FURL_UNLIKELY (learn) w.len.template learn<kWeightRate>(lens, ls);
    adapt_warm<kLenRate>(by_byte, ls);
    adapt_warm<kLenRate>(by_usual, ls);
    u32 len = ls + 1;
    if FURL_UNLIKELY (ls >= kDirect) {
        auto single = [&](Cdf16& c, u32 known) {
            const u32 s = io.template code<kLen>(alone(c), known);
            adapt_warm<5>(c, s);
            return s;
        };
        const u32 c = ls - kDirect;
        const u32 e = n - kBase[c];  // only meaningful when encoding, like everything derived from r
        if (c < 3) {
            len = kBase[c] + single(m.len_more[c], e);
        } else if (c == 3) {
            const u32 top = single(m.len_more[3], e >> 1);
            len = kBase[c] + (top << 1 | io.raw(e & 1, 1));
        } else {
            const u32 known = log2_floor(e + 1);
            u32 g = single(m.len_log[0], std::min(known, 15u));
            if (g == 15) g += io.raw(known - 15, 4);
            g = std::min(g, 25u);
            const u32 rest = e + 1 - (1u << known);
            u32 v = 0;
            if (g > 12) v = io.raw(rest >> 12, g - 12) << 12;
            v |= io.raw(rest & ((1u << std::min(g, 12u)) - 1), std::min(g, 12u));
            len = kBase[c] + v + (1u << g) - 1;
        }
    }

    const u32 cls = len <= 6 ? len - 1 : std::min(15u, 4 + log2_floor(len));
    st.usual[byte] = static_cast<u8>((u + cls + 1) >> 1);
    st.seen[byte] = st.run++;
    st.was_short = len < 3;
    st.before = st.last;
    st.last = byte;
    return io.finish_run(byte, len);
}

template <class Io>
bool code_all(Io& io, Workspace& ws, u32 impossible_first) {
    ws.models.resize(sizeof(Models) / sizeof(Cdf16));
    auto& m = *reinterpret_cast<Models*>(ws.models.data());
    reset_models(m);
    Mixing w;
    w.high.reset();
    w.low.reset();
    w.len.reset();
    History st;
    st.last = st.before = impossible_first;
    while (io.pos < io.end) {
        if (!io.begin_segment()) return false;
        for (const u32 stop = st.run + kSegmentRuns; st.run < stop && io.pos < io.end;)
            if FURL_UNLIKELY (!code_run(io, m, w, st)) return false;
        if (!io.end_segment()) return false;
    }
    return true;
}

}  // namespace

usize encode(const u8* data, usize n, u8* out, Workspace& ws) {
    if (n == 0) return 0;
    // a run takes at most 3 symbols, 2 more for long lengths and 3 groups of raw bits
    ws.coded.resize(std::min<usize>(n, kSegmentRuns) * 8 + 16);
    ws.stream.resize(Collector<kStates>::worst_bytes(ws.coded.size()));
    Encoder io{data, data + n, out + 1, out + bound(n), ws};
    out[0] = data[0] ^ 1u;  // the model of the first run needs a predecessor that is a different byte
    if (!code_all(io, ws, out[0])) return 0;
    return static_cast<usize>(io.out - out);
}

bool decode(const u8* in, usize in_size, u8* out, usize n, Workspace& ws) {
    if (n == 0) return in_size == 0;
    if (in_size < 1) return false;
    Decoder io{out, out + n, in + 1, in + in_size};
    return code_all(io, ws, in[0]) && io.in == io.in_end;
}

}  // namespace furl::runs
