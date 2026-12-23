#include "codec/samples/samples.hpp"

#include <array>

namespace furl::samples {
namespace {

// Two stretches of the block are coded in turns, one sample each, which gives the processor two independent
// chains of work. Each has a rANS state for what is modelled and one for the noise below it. The models are
// shared.
inline constexpr int kLanes = 2, kStates = 4;
inline constexpr u32 kSoundChunk =
    4096;  // sound is coded channel after channel in chunks of this many samples
inline constexpr usize kSegment = 32 * 1024;  // samples between two starts of the coder
inline constexpr usize kReach = 16;           // how far the filter looks back in the current row
inline constexpr float kStep = 0.04f;         // how eagerly it learns

inline constexpr u32 kLevels = 96;
struct Models {
    Cdf16 by_level[kLevels];    // error size expected from all neighbours
    Cdf16 by_pair[256];         // sizes of the errors to the left and above
    Cdf16 by_average[kLevels];  // average over a longer time
    Cdf16 escape[2];            // how many more bits an error needs that does not fit its symbol
};

// 4 * log2(x), roughly: bit width and the two bits below the highest one
FURL_INLINE u32 level(u32 x) noexcept {
    const u32 v = x | 4;
    const u32 top = log2_floor(v);
    return (top - 2) * 4 + (v >> (top - 2) & 3);
}
// Bits of an error that are noise and go out as they are, by level.
constexpr std::array<u8, kLevels> noise_bits() {
    std::array<u8, kLevels> t{};
    for (u32 l = 0; l < kLevels; ++l) {
        // the smallest x with this level, in 1/256 of an error
        const double x = static_cast<double>((4 + l % 4) * (1ull << (l / 4))) / 256.0;
        u32 k = 0;
        while (k < 14 && static_cast<double>(2u << k) < x * 0.7) ++k;
        t[l] = static_cast<u8>(k);
    }
    return t;
}
inline constexpr std::array<u8, kLevels> kNoiseBits = noise_bits();

enum Layout : int { kPictureFirst, kPictureNext, kSoundFirst, kSoundNext };

FURL_INLINE float sum(__m256 a) noexcept {
    const __m128 x = _mm_add_ps(_mm256_castps256_ps128(a), _mm256_extractf128_ps(a, 1));
    const __m128 y = _mm_add_ps(x, _mm_movehl_ps(x, x));
    return _mm_cvtss_f32(_mm_add_ss(y, _mm_shuffle_ps(y, y, 1)));
}

// The filter of one channel in one lane.
struct alignas(32) Filter {
    __m256 weight[2];
    __m256 recent[2];  // the latest samples, newest first; only sound looks at more than the first four
    u32 before[2];     // sizes of the last two errors
    u32 average;       // running average of error sizes, times 16
};

// Everything a lane needs while it works on one row of one channel.
struct Row {
    float* value;  // where the next sample goes
    u16* error;
    const float* other;  // the previous channel at the same place
    const u16* other_error;
};

template <Layout L>
struct Kernel {
    // Inputs of the filter relative to the last sample, or for another channel relative to its own last one.
    struct Seen {
        __m256 a, b;
        float last;
    };
    FURL_INLINE static Seen look(const Filter& f, const Row& r, usize i, usize row) noexcept {
        Seen s;
        const __m256 near = f.recent[0];
        s.last = _mm256_cvtss_f32(near);
        const __m256 base = _mm256_broadcastss_ps(_mm256_castps256_ps128(near));
        if constexpr (L == kPictureFirst || L == kPictureNext) {
            s.a = _mm256_sub_ps(_mm256_loadu_ps(r.value + i - row - 3),
                                base);  // above, from three to the left to four to the right
            const __m128 left = _mm_sub_ps(_mm256_castps256_ps128(near), _mm256_castps256_ps128(base));
            if constexpr (L == kPictureFirst) {
                s.b = _mm256_insertf128_ps(
                    _mm256_castps128_ps256(left),
                    _mm_sub_ps(_mm_loadu_ps(r.value + i - 2 * row - 1), _mm256_castps256_ps128(base)), 1);
            } else {
                s.b = _mm256_insertf128_ps(_mm256_castps128_ps256(left),
                                           _mm_sub_ps(_mm_loadu_ps(r.other + i), _mm_set1_ps(r.other[i - 1])),
                                           1);
            }
        } else {
            s.a = _mm256_sub_ps(near, base);
            if constexpr (L == kSoundFirst) {
                s.b = _mm256_sub_ps(f.recent[1], base);
            } else {
                s.b = _mm256_sub_ps(_mm256_loadu_ps(r.other + i - 2), _mm256_set1_ps(r.other[i - 1]));
            }
        }
        return s;
    }
    // Error sizes nearby: weighted sum of five neighbours, 9 parts in all, and the one that counts most
    // besides the last.
    FURL_INLINE static u32 nearby(const Filter& f, const Row& r, usize i, usize row, u32& second) noexcept {
        if constexpr (L == kPictureFirst || L == kPictureNext) {
            const u16* const up = r.error + i - row;
            second = up[0];
            return 3 * f.before[0] + f.before[1] + 3 * up[0] + up[-1] + up[1];
        } else if constexpr (L == kSoundNext) {
            const u16* const p = r.other_error + i;
            second = p[0];
            return 3 * f.before[0] + 2 * f.before[1] + 2 * p[0] + p[-1] + p[1];
        } else {
            second = f.before[1];
            return 5 * f.before[0] + 4 * f.before[1];
        }
    }

    // Codes sample i of a row. `Io` knows the sample when encoding and finds it out when decoding.
    template <int Lane, class Io>
    FURL_INLINE static void code(Io& io, Models& m, Weights<3>* mixing, Filter& f, const Row& r, usize i,
                                 usize row, i32 highest) noexcept {
        const Seen s = look(f, r, i, row);
        const float guess =
            s.last + sum(_mm256_add_ps(_mm256_mul_ps(s.a, f.weight[0]), _mm256_mul_ps(s.b, f.weight[1])));
        const float step =
            kStep / (4.0f + sum(_mm256_add_ps(_mm256_mul_ps(s.a, s.a), _mm256_mul_ps(s.b, s.b))));
        const i32 predicted =
            std::clamp(_mm_cvtss_si32(_mm_min_ss(_mm_max_ss(_mm_set_ss(guess), _mm_set_ss(-1.0f)),
                                                 _mm_set_ss(65536.0f))),
                       0, highest);

        u32 second;
        const u32 near = nearby(f, r, i, row, second);
        const u32 expected = (near * 16 + f.average * 6) * 17 / 16;  // in 1/256
        const u32 l1 = std::min(level(expected), kLevels - 1), l3 = std::min(level(f.average), kLevels - 1);
        const u32 k = kNoiseBits[l1];
        Cdf16& c1 = m.by_level[l1];
        Cdf16& c2 =
            m.by_pair[std::min(std::bit_width(f.before[0]), 15) << 4 | std::min(std::bit_width(second), 15)];
        Cdf16& c3 = m.by_average[l3];
        const Cdf16* const models[3] = {&c1, &c2, &c3};
        Weights<3>& w = mixing[l1 >> 2];
        const __m256i dist = mix(models, w);

        const i32 x = io.template sample<Lane>(dist, m, predicted, k, highest, i);
        const i32 off = x - predicted;
        const u32 size = static_cast<u32>(std::abs(off));
        const u32 symbol = io.symbol;
        if (i % 8 == 0) w.template learn<5>(models, symbol);
        adapt_warm<7>(c1, symbol);
        adapt_warm<6>(c2, symbol);
        adapt_warm<7>(c3, symbol);

        const float now = static_cast<float>(x);
        const __m256 gain = _mm256_set1_ps((now - guess) * step);
        f.weight[0] = _mm256_add_ps(f.weight[0], _mm256_mul_ps(gain, s.a));
        f.weight[1] = _mm256_add_ps(f.weight[1], _mm256_mul_ps(gain, s.b));
        // make room for the new sample at the front
        const __m256i back = _mm256_setr_epi32(7, 0, 1, 2, 3, 4, 5, 6);
        const __m256 moved = _mm256_permutevar8x32_ps(f.recent[0], back);
        if constexpr (L == kSoundFirst)
            f.recent[1] = _mm256_blend_ps(_mm256_permutevar8x32_ps(f.recent[1], back), moved, 1);
        f.recent[0] = _mm256_blend_ps(moved, _mm256_castps128_ps256(_mm_set_ss(now)), 1);
        r.value[i] = now;
        r.error[i] = static_cast<u16>(size);
        f.average += size - (f.average >> 4);
        f.before[1] = f.before[0];
        f.before[0] = size;
    }
};

// ---- the two directions
// --------------------------------------------------------------------------------------

// What both know about where samples lie in memory.
struct Place {
    usize stride;  // bytes between samples of a channel
    bool wide, big;
    u32 flip;  // turns two's complement into numbers from zero up

    explicit Place(const Shape& s) noexcept
        : stride(usize{s.width} * s.channels),
          wide(s.width == 2),
          big(s.big),
          flip(!s.negative    ? 0u
               : s.width == 2 ? 0x8000u
                              : 0x80u) {}
};

struct Encoder : Place {
    const u8* data;
    u8* out;
    u8* out_end;
    Workspace& ws;
    const u8* from[kLanes]{};  // first sample of the row
    Collector<kStates> sink{};
    u32 symbol = 0;

    void go_to(int lane, usize byte) noexcept { from[lane] = data + byte; }
    [[nodiscard]] static constexpr bool overrun() noexcept { return false; }
    bool begin_segment() noexcept {
        sink.start(ws.coded.data());
        return true;
    }
    bool end_segment() noexcept {
        u8* const limit = ws.stream.end();
        const u8* const first = sink.flush(limit);
        const usize size = static_cast<usize>(limit - first);
        if (static_cast<usize>(out_end - out) < size + 3) return false;
        out[0] = static_cast<u8>(size);
        out[1] = static_cast<u8>(size >> 8);
        out[2] = static_cast<u8>(size >> 16);
        std::memcpy(out + 3, first, size);
        out += size + 3;
        return true;
    }

    template <int Lane>
    FURL_INLINE i32 sample(__m256i dist, Models& m, i32 predicted, u32 k, i32 highest, usize i) noexcept {
        const u8* const p = from[Lane] + i * stride;
        const i32 x = static_cast<i32>(
            !wide ? *p ^ flip : (big ? static_cast<u32>(p[0]) << 8 | p[1] : load<u16>(p)) ^ flip);
        // errors wrap around, which keeps them inside the range of a sample
        const i32 half = (highest + 1) / 2;
        i32 off = x - predicted;
        off = off >= half ? off - highest - 1 : off < -half ? off + highest + 1 : off;
        const i32 q = off >> k;
        symbol = static_cast<u32>(std::clamp(q + 8, 0, 15));
        sink.template put<2 * Lane>(dist, symbol);
        if FURL_UNLIKELY (symbol == 0 || symbol == 15) {
            const u32 more = static_cast<u32>(symbol ? q - 7 : -8 - q) + 1;
            const u32 bits = log2_floor(more);
            Cdf16& c = m.escape[symbol & 1];
            sink.template put<2 * Lane>(alone(c), std::min(bits, 15u));
            adapt_warm<5>(c, std::min(bits, 15u));
            sink.template bits<2 * Lane + 1>(more & ((1u << std::min(bits, 15u)) - 1), std::min(bits, 15u));
        }
        if (k) sink.template bits<2 * Lane + 1>(static_cast<u32>(off) & ((1u << k) - 1), k);
        return x;
    }
};

struct Decoder : Place {
    u8* data;
    const u8* in;
    const u8* in_end;
    u8* to[kLanes]{};
    RansReader<kStates> source{};
    u32 symbol = 0;

    void go_to(int lane, usize byte) noexcept { to[lane] = data + byte; }
    [[nodiscard]] FURL_INLINE bool overrun() const noexcept { return source.overrun(); }
    bool begin_segment() noexcept {
        if (in_end - in < 3) return false;
        const usize size = in[0] | in[1] << 8 | static_cast<usize>(in[2]) << 16;
        in += 3;
        if (static_cast<usize>(in_end - in) < size || !source.init(in, in + size)) return false;
        in += size;
        return true;
    }
    [[nodiscard]] bool end_segment() const noexcept { return source.finished_cleanly(); }

    template <int Lane>
    FURL_INLINE i32 sample(__m256i dist, Models& m, i32 predicted, u32 k, i32 highest, usize i) noexcept {
        symbol = source.template decode<2 * Lane>(dist);
        i32 q = static_cast<i32>(symbol) - 8;
        if FURL_UNLIKELY (symbol == 0 || symbol == 15) {
            Cdf16& c = m.escape[symbol & 1];
            const u32 bits = source.template decode<2 * Lane>(alone(c));
            adapt_warm<5>(c, bits);
            const i32 more = static_cast<i32>((1u << bits | source.template bits<2 * Lane + 1>(bits)) - 1);
            q = symbol ? 7 + more : -8 - more;
        }
        const i32 off = static_cast<i32>(static_cast<u32>(q) << k | source.template bits<2 * Lane + 1>(k));
        const i32 x = (predicted + off) & highest;
        u8* const p = to[Lane] + i * stride;
        const u32 v = static_cast<u32>(x) ^ flip;
        if (!wide) {
            *p = static_cast<u8>(v);
        } else if (big) {
            p[0] = static_cast<u8>(v >> 8);
            p[1] = static_cast<u8>(v);
        } else {
            store<u16>(p, static_cast<u16>(v));
        }
        return x;
    }
};

// Recent samples of all channels in one lane. Rows move through a window that slides when it is full.
struct History {
    float* value;
    u16* error;
    usize keep, size;  // samples of the past that stay, and room for all, per channel
    usize pos;         // where the current row begins

    void begin(float* v, u16* e, usize keep_, usize size_, u32 channels) noexcept {
        value = v;
        error = e;
        keep = keep_;
        size = size_;
        pos = keep;
        std::memset(v, 0, size * channels * sizeof(float));
        std::memset(e, 0, size * channels * sizeof(u16));
    }
    void next_row(usize row, u32 channels) noexcept {
        pos += row;
        if (pos + row + kReach <= size) return;
        for (u32 c = 0; c < channels; ++c) {
            std::memmove(value + c * size, value + c * size + pos - keep, keep * sizeof(float));
            std::memmove(error + c * size, error + c * size + pos - keep, keep * sizeof(u16));
        }
        pos = keep;
    }
    [[nodiscard]] Row at(u32 channel) const noexcept {
        Row r;
        r.value = value + channel * size + pos;
        r.error = error + channel * size + pos;
        r.other = r.value - size;
        r.other_error = r.error - size;
        return r;
    }
};

struct Plan {
    usize head = 0, tail = 0;  // bytes before the first and after the last sample, stored as they are
    usize frames = 0;          // samples per channel
    usize row = 0;             // samples per channel in a row
    usize half = 0;            // rows in each lane; what is left over continues the second lane

    Plan(usize n, const Shape& s) noexcept {
        const usize frame = usize{s.width} * s.channels;
        head = std::min<usize>(s.skip, n);
        frames = (n - head) / frame;
        tail = n - head - frames * frame;
        row = s.row ? s.row : kSoundChunk;
        half = frames / row / 2;
    }
    [[nodiscard]] usize keep(const Shape& s) const noexcept { return s.row ? 2 * row + kReach : kReach; }
    [[nodiscard]] usize window(const Shape& s) const noexcept {
        return keep(s) + std::max<usize>(4 * row, 16384) + kReach;
    }
};

template <class Io>
struct Coding {
    Io& io;
    const Shape& shape;
    const Plan plan;
    Models& models;
    Weights<3> mixing[kLanes][kLevels / 4];
    Filter filters[kLanes][kMaxChannels];
    History history[kLanes];
    usize since = 0;  // samples in the current segment

    template <Layout L, int First, int Last>
    bool row(u32 channel, usize count) noexcept {
        const i32 highest = shape.width == 1 ? 0xff : 0xffff;
        const usize distance = shape.row;
        // copies, so that the compiler knows nothing else changes them
        Filter a = filters[First][channel], b = filters[Last][channel];
        const Row ra = history[First].at(channel), rb = history[Last].at(channel);
        for (usize i = 0; i < count; ++i) {
            Kernel<L>::template code<First>(io, models, mixing[First], a, ra, i, distance, highest);
            if constexpr (First != Last)
                Kernel<L>::template code<Last>(io, models, mixing[Last], b, rb, i, distance, highest);
            if FURL_UNLIKELY (io.overrun()) return false;
        }
        filters[First][channel] = a;
        if constexpr (First != Last) filters[Last][channel] = b;
        // the next channel may look a little beyond the end of the row
        for (const Row* r : {&ra, &rb})
            for (usize i = count; i < count + 8; ++i) {
                r->value[i] = r->value[count - 1];
                r->error[i] = r->error[count - 1];
            }
        since += First != Last ? 2 * count : count;
        if (since < kSegment) return true;
        since = 0;
        return io.end_segment() && io.begin_segment();
    }
    // One row of all channels in one or both lanes, beginning at the given samples.
    template <int First, int Last>
    bool rows(usize first, usize last, usize count) noexcept {
        for (u32 c = 0; c < shape.channels; ++c) {
            io.go_to(First, plan.head + first * io.stride + c * shape.width);
            io.go_to(Last, plan.head + last * io.stride + c * shape.width);
            const bool ok = shape.row ? (c == 0 ? row<kPictureFirst, First, Last>(c, count)
                                                : row<kPictureNext, First, Last>(c, count))
                                      : (c == 0 ? row<kSoundFirst, First, Last>(c, count)
                                                : row<kSoundNext, First, Last>(c, count));
            if (!ok) return false;
        }
        history[First].next_row(count, shape.channels);
        if constexpr (First != Last) history[Last].next_row(count, shape.channels);
        return true;
    }

    bool run(Workspace& ws) noexcept {
        reset_models(models);
        const usize keep = plan.keep(shape), window = plan.window(shape);
        for (int l = 0; l < kLanes; ++l) {
            for (auto& w : mixing[l]) w.reset();
            for (u32 c = 0; c < shape.channels; ++c) {
                Filter& f = filters[l][c];
                std::memset(static_cast<void*>(&f), 0, sizeof f);
                if (shape.row)
                    f.weight[0] =
                        _mm256_setr_ps(0, 0, 0, 0.5f, 0, 0, 0, 0);  // half way between left and above
            }
            history[l].begin(ws.values.data() + l * window * shape.channels,
                             ws.errors.data() + l * window * shape.channels, keep, window, shape.channels);
        }
        if (!io.begin_segment()) return false;
        const usize middle = plan.half * plan.row;
        for (usize r = 0; r < plan.half; ++r)
            if (!rows<0, 1>(r * plan.row, middle + r * plan.row, plan.row)) return false;
        for (usize at = 2 * middle; at < plan.frames;) {
            const usize count = std::min(plan.row, plan.frames - at);
            if (!rows<1, 1>(at, at, count)) return false;
            at += count;
        }
        return io.end_segment();
    }
};

void prepare(Workspace& ws, const Shape& shape, const Plan& plan, bool encoding) {
    const usize all = kLanes * plan.window(shape) * shape.channels;
    ws.values.resize(all);
    ws.errors.resize(all);
    ws.models.resize(sizeof(Models) / sizeof(Cdf16));
    if (!encoding) return;
    // a sample takes at most a symbol, an escape and two groups of plain bits
    ws.coded.resize((kSegment + 2 * plan.row) * 4 + 16);
    ws.stream.resize(Collector<kStates>::worst_bytes(ws.coded.size()));
}

}  // namespace

usize encode(const u8* data, usize n, const Shape& shape, u8* out, Workspace& ws) {
    if (n == 0 || n > kMaxBlock || !shape.valid()) return 0;
    const Plan plan(n, shape);
    prepare(ws, shape, plan, true);
    std::memcpy(out, data, plan.head);
    std::memcpy(out + plan.head, data + n - plan.tail, plan.tail);
    Encoder io{Place(shape), data, out + plan.head + plan.tail, out + bound(n), ws};
    Coding<Encoder> coding{io, shape, plan, *reinterpret_cast<Models*>(ws.models.data())};
    if (!coding.run(ws)) return 0;
    return static_cast<usize>(io.out - out);
}

bool decode(const u8* in, usize in_size, u8* out, usize n, const Shape& shape, Workspace& ws) {
    if (n == 0 || n > kMaxBlock || !shape.valid()) return false;
    const Plan plan(n, shape);
    if (in_size < plan.head + plan.tail) return false;
    prepare(ws, shape, plan, false);
    std::memcpy(out, in, plan.head);
    std::memcpy(out + n - plan.tail, in + plan.head, plan.tail);
    Decoder io{Place(shape), out, in + plan.head + plan.tail, in + in_size};
    Coding<Decoder> coding{io, shape, plan, *reinterpret_cast<Models*>(ws.models.data())};
    return coding.run(ws) && io.in == io.in_end;
}

}  // namespace furl::samples
