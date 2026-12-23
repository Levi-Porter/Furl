// Entropy coding of LZ sequences and literals.
#include "codec/lz/models.hpp"
#include "codec/lz/parse.hpp"

namespace furl::lz {
namespace {

Models& models_in(Workspace& ws) {
    ws.models.resize(sizeof(Models));
    auto& m = *reinterpret_cast<Models*>(ws.models.data());
    auto* const c = reinterpret_cast<Cdf16*>(&m);
    c[0].reset();
    const __m256i v = c[0].vec();
    for (usize i = 1; i < sizeof(Models) / sizeof(Cdf16); ++i) c[i].set(v);
    return m;
}

// What both sides keep track of between sequences.
struct History {
    std::array<u32, 4> rep{1, 1, 1, 1};  // the last distances
    u32 last_kind = 0, last_run = 0;     // the latter as a size class
    u32 last_len = 0, last_step = 0;     // size class and length step

    // kind: 0 for a new distance, else which of the last ones, counted from 1
    FURL_INLINE void add(u32 kind, u32 run, u32 len, u32 distance) noexcept {
        const u32 a = rep[0], b = rep[1], c = rep[2];
        rep = {distance, kind == 1 ? b : a, kind == 0 || kind > 2 ? b : c,
               kind == 0 || kind > 3 ? c : rep[3]};
        last_kind = kind;
        last_run = size_class(run);
        last_len = size_class(len);
        last_step = length_step(len);
    }
};

// Copies exactly len bytes: what follows the copy is already in place.
FURL_INLINE void copy_exact(u8* to, usize distance, usize len) noexcept {
    const u8* from = to - distance;
    if FURL_LIKELY (distance >= 16) {
        if (len >= 16) {
            usize k = 0;
            for (; k + 16 <= len; k += 16) store(to + k, load<__m128i>(from + k));
            store(to + len - 16, load<__m128i>(from + len - 16));
            return;
        }
        if (len >= 8) {
            const u64 a = load<u64>(from), b = load<u64>(from + len - 8);
            store(to, a);
            store(to + len - 8, b);
            return;
        }
        if (len >= 4) {
            const u32 a = load<u32>(from), b = load<u32>(from + len - 4);
            store(to, a);
            store(to + len - 4, b);
            return;
        }
    }
    for (usize k = 0; k < len; ++k) to[k] = from[k];
}

// ---- encoder
// ---------------------------------------------------------------------------------------------------
//
// All symbols are known in advance, so they need not be coded in the order in which the decoder wants them.
// Tokens and literals get loops of their own, which spares the processor a wrong guess at the end of every
// literal run. What a loop produces goes to the place in the segment where it belongs.

// What the probability floor adds to the two mixed borders of a symbol. The upper one of the last symbol is
// not in the models: it is 32768.
inline constexpr auto kBorderFloor = [] {
    std::array<u32, 16> t{};
    for (u32 s = 0; s < 16; ++s) t[s] = s * kFloor | (s == 15 ? kProbOne : (s + 1) * kFloor) << 16;
    return t;
}();

template <u32 State>
[[nodiscard]] FURL_INLINE Coded interval(__m128i mixed, u32 s) noexcept {
    const u32 r = static_cast<u32>(_mm_cvtsi128_si32(mixed)) + kBorderFloor[s], start = r & 0xffff;
    return {start | ((r >> 16) - start) << 15 | State << 30};
}
template <u32 State>
[[nodiscard]] FURL_INLINE Coded raw_bits(u32 v, u32 n) noexcept {
    return {v | (Coded::kRaw + n) << 15 | State << 30};
}
[[nodiscard]] FURL_INLINE __m128i scaled(__m128i v) noexcept {
    return _mm_mulhi_epu16(v, _mm_set1_epi16(static_cast<i16>(kWeightSum)));
}

// The literals of a segment: position in the block and place in the run (up to 3, from bit 24 on), the byte
// expected there, and where their symbols go.
struct LiteralList {
    const u32* at;
    const u8* expected;
    const u16* event;
};

struct EncoderWeights {
    __m128i w;
    __m128 f;
    void assign(__m128 x) noexcept {
        f = x;
        const __m128i q = factors(x);
        w = _mm_unpacklo_epi16(q, q);
    }
};

// What a symbol costs in 1/16 bit, by the upper ten bits of its frequency.
inline constexpr auto kCost = [] {
    std::array<u8, 1024> t{};
    for (u32 i = 0; i < 1024; ++i) t[i] = static_cast<u8>(15 * kBit - log2_16(i * 32 + 16));
    return t;
}();

// Codes literals [begin, end) of the list. `count` is the number of the first one in the block. The prices of
// the parser move towards what the literals really cost, if it has any.
template <bool Priced>
FURL_NOINLINE void code_literals(LiteralModels& m, EncoderWeights (&weights)[4], const u8* const known,
                                 const LiteralList list, const u32 begin, const u32 end, u32 count,
                                 const u32 step, const std::ptrdiff_t stride, Coded* const events,
                                 u8* const prices) noexcept {
    const Mover move_expected(expected_rate(step)), move(literal_rate(step));
    for (u32 i = begin; i < end; ++i) {
        const u32 place = list.at[i] >> 24, al = list.at[i] & 3;
        const u8* const p = known + (list.at[i] & 0xffffff);
        const u32 byte = p[0], before = p[-1], above = p[-stride], expected = list.expected[i];
        const u32 hi = byte >> 4, lo = byte & 15;
        Coded* const to = events + list.event[i];
        const bool learn = (++count % kWeightEvery) == 0;
        const auto nibble = [&]<u32 State>(Cdf16& a, Cdf16& b, Cdf16& c, EncoderWeights& w, u32 s)
                                FURL_INLINE_LAMBDA -> i32 {
            const __m128i x = borders(a, b, c, s);
            __m128i y = _mm_mulhi_epu16(x, w.w);
            y = _mm_add_epi16(y, _mm_unpackhi_epi64(y, y));
            y = _mm_add_epi16(y, _mm_shuffle_epi32(y, 1));
            const Coded coded = interval<State>(y, s);
            to[State] = coded;
            if FURL_UNLIKELY (learn) w.assign(learned(w.f, x, s));
            move_expected(a, s);
            move(b, s);
            move(c, s);
            return Priced ? kCost[coded.v >> 20 & 1023] : 0;
        };
        const i32 upper = nibble.template operator()<kHigh>(
            m.expected_high[place << 4 | expected >> 4], m.before_high[before],
            m.above_high[al << 4 | above >> 4], weights[place == 0], hi);
        const bool fits = expected >> 4 == hi;
        const i32 cost = upper + nibble.template operator()<kLow>(
                                     m.expected_low[(place == 0) << 6 | (fits ? 32 | (expected & 15) : hi)],
                                     m.before_low[hi << 4 | before >> 4],
                                     m.above_low[al << 5 | (above >> 4 == hi ? 16 | (above & 15) : hi)],
                                     weights[2 + fits], lo);
        if constexpr (Priced) {
            u8& price = prices[before | byte << 8];
            price = static_cast<u8>(price + ((cost - price) >> 2));
        }
    }
}

// The distance at which bytes agree with the literals most often, whole or in their upper half.
[[nodiscard]] u32 choose_stride(const u8* known, const u32* at, u32 n) noexcept {
    alignas(32) std::array<u16, 32> sums{};
    static_assert(kMaxStride == 32);
    const u32 every = n > 8192 ? 3 : 1;
    const __m256i upper = _mm256_set1_epi8(static_cast<char>(0xf0));
    for (u32 i = 0; i < n;) {
        __m256i score = _mm256_setzero_si256();
        for (const u32 stop = std::min(n, i + 80 * every); i < stop; i += every) {
            const u8* const p = known + (at[i] & 0xffffff);
            const __m256i x = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p - 32)),
                                               _mm256_set1_epi8(static_cast<char>(*p)));
            const __m256i same = _mm256_cmpeq_epi8(x, _mm256_setzero_si256());
            const __m256i close = _mm256_cmpeq_epi8(_mm256_and_si256(x, upper), _mm256_setzero_si256());
            score = _mm256_sub_epi8(score, _mm256_add_epi8(_mm256_add_epi8(same, same), close));
        }
        alignas(32) std::array<u8, 32> s;
        _mm256_store_si256(reinterpret_cast<__m256i*>(s.data()), score);
        for (u32 k = 0; k < 32; ++k) sums[k] = static_cast<u16>(sums[k] + s[k]);
    }
    u32 best = 31;
    for (u32 k = 31; k-- > 0;)
        if (sums[k] > sums[best]) best = k;
    return 32 - best;
}

class BlockEncoder final : public SequenceSink {
  public:
    // `prices` are those of the parser, to be kept up to date; nullptr if it has none.
    BlockEncoder(const u8* data, usize n, u8* known, u8* out, u8* out_end, u8* prices, Workspace& ws)
        : data_(data),
          n_(n),
          known_(known),
          ws_(ws),
          m_(models_in(ws)),
          events_(ws.coded.data()),
          next_(events_),
          move_(0),
          out_(out),
          out_end_(out_end),
          prices_(prices) {
        for (auto& w : weights_) w.assign(equal_weights());
    }

    void take(std::span<const Sequence> sequences) noexcept override {
        for (const Sequence& s : sequences) {
            usize literals_left = s.literals;
            // a run that does not fit is cut, unless it is short
            for (usize room; 2 * literals_left + kSequenceEvents >
                             (room = static_cast<usize>(events_ + kSegmentEvents - next_));) {
                const u32 tail = literals_left > kSegmentEvents / 8
                                     ? static_cast<u32>(std::min(literals_left, room / 2))
                                     : 0;
                if (tail) literals(tail);
                literals_left -= tail;
                close(tail);
            }
            sequence(static_cast<u32>(literals_left), s.length, s.distance);
        }
    }
    // Codes the literals at the end of the block. Returns the end of the output, or nullptr when it does not
    // fit.
    u8* finish(usize literals_left) noexcept {
        while (literals_left || next_ != events_) {
            const u32 tail = static_cast<u32>(
                std::min(literals_left, static_cast<usize>(events_ + kSegmentEvents - next_) / 2));
            if (tail) literals(tail);
            literals_left -= tail;
            close(tail);
        }
        return out_;
    }

  private:
    // The first `end` bytes as the decoder of phase 1 sees them, apart from copies from before the block,
    // which are cleared as they come.
    FURL_INLINE void reveal(usize end) noexcept {
        while (seen_ < end) {
            const usize step = std::min<usize>(4096, n_ - seen_);
            std::memcpy(known_ + seen_, data_ + seen_, step);
            seen_ += step;
        }
    }

    // Lists the next literals.
    FURL_INLINE void literals(u32 run) noexcept {
        reveal(pos_ + run);
        u32* const at = ws_.lit_at.data() + literals_;
        u16* const event = ws_.lit_event.data() + literals_;
        u8* const expected = ws_.lit_expected.data() + literals_;
        const u32 first = static_cast<u32>(next_ - events_), pos = static_cast<u32>(pos_);
        const u8* const from = known_ + pos_ - (hist_.rep[0] <= pos_ ? hist_.rep[0] : 0);
        const bool none = hist_.rep[0] > pos_;
        __m256i places = _mm256_setr_epi32(0, 1 | 1 << 24, 2 | 2 << 24, 3 | 3 << 24, 4 | 3 << 24, 5 | 3 << 24,
                                           6 | 3 << 24, 7 | 3 << 24);
        for (u32 k = 0; k < run; k += 8) {
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(at + k),
                                _mm256_add_epi32(places, _mm256_set1_epi32(static_cast<i32>(pos + k))));
            places = _mm256_setr_epi32(3 << 24, 1 | 3 << 24, 2 | 3 << 24, 3 | 3 << 24, 4 | 3 << 24,
                                       5 | 3 << 24, 6 | 3 << 24, 7 | 3 << 24);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(event + k),
                             _mm_add_epi16(_mm_setr_epi16(0, 2, 4, 6, 8, 10, 12, 14),
                                           _mm_set1_epi16(static_cast<i16>(first + 2 * k))));
            store(expected + k, none ? 0 : load<u64>(from + k));
        }
        literals_ += run;
        next_ += 2 * run;
        pos_ += run;
    }

    // A symbol predicted by the average of two models, or by one.
    template <u32 State>
    FURL_INLINE void put(Cdf16& a, Cdf16& b, u32 s) noexcept {
        *next_++ = interval<State>(scaled(_mm_avg_epu16(_mm_cvtsi32_si128(load<i32>(&a.c[s])),
                                                        _mm_cvtsi32_si128(load<i32>(&b.c[s])))),
                                   s);
        move_(a, s);
        move_(b, s);
    }
    template <u32 State>
    FURL_INLINE void put(Cdf16& m, u32 s) noexcept {
        *next_++ = interval<State>(scaled(_mm_cvtsi32_si128(load<i32>(&m.c[s]))), s);
        move_(m, s);
    }
    // Value of at least 15 beyond a table.
    void exceed(Cdf16& model, u32 v) noexcept {
        const u32 g = log2_floor(v + 1), low = std::min(g, 12u);
        put<kTokenA>(model, std::min(g, 15u));
        if (g >= 15) *next_++ = raw_bits<kTokenB>(g - 15, 4);
        const u32 rest = v + 1 - (1u << g);
        if (g > 12) *next_++ = raw_bits<kTokenB>(rest >> 12, g - 12);
        *next_++ = raw_bits<kTokenB>(rest & ((1u << low) - 1), low);
    }

    void sequence(u32 run, u32 len, u32 distance) noexcept {
        if FURL_UNLIKELY (sequence_count_ >= Schedule::kFrom[token_step_ + 1])
            move_ = Mover(token_rate(++token_step_));
        ++sequence_count_;
        ++sequences_;
        TokenModels& t = m_.tok;
        const History& h = hist_;
        u32 kind = 0;
        for (u32 k = 4; k-- > 0;)
            if (h.rep[k] == distance) kind = k + 1;
        const u32 shown = std::min(kind, 3u), al = pos_ & 3;
        put<kTokenA>(t.head_length[h.last_step * 8 + h.last_run], t.head_kind[h.last_kind * 4 + al],
                     std::min(run, 3u) << 2 | shown);
        if (run >= 3) {
            const u32 s = std::min(run - 3, 15u);
            put<kTokenB>(t.run_length[h.last_len * 4 + shown], t.run_run[h.last_run * 4 + al], s);
            if FURL_UNLIKELY (s == 15) exceed(t.more[0], run - 18);
        }
        if (run) literals(run);
        reveal(pos_ + len);
        const u32 here = pos_ & 3;
        if (shown == 3) put<kTokenB>(t.older[0], kind - 3);
        {
            const u32 repeats = std::min(kind, 2u), s = std::min(len - kMinMatch, 15u);
            put<kTokenA>(t.len_length[(repeats * 8 + h.last_len) * 4 + here],
                         t.len_run[(repeats * 8 + size_class(run)) * 4 + here], s);
            if FURL_UNLIKELY (s == 15) exceed(t.more[1 + (kind > 0)], len - kMinMatch - 15);
        }
        if (kind == 0) code_distance(distance, len);
        if FURL_UNLIKELY (distance > pos_) {
            std::memset(known_ + pos_, 0, len);
            holes_ = true;
        } else if (holes_) {
            copy_exact(known_ + pos_, distance, len);  // may be a copy of something unknown
        }
        pos_ += len;
        hist_.add(kind, run, len, distance);
    }

    FURL_INLINE void code_distance(u32 distance, u32 len) noexcept {
        TokenModels& t = m_.tok;
        const u32 lc = length_class(len);
        const Slot x = slot_of(distance - 1);
        const u32 bits = x.extra_bits, top = x.slot >> 2;
        const u32 rest = x.slot < 4 ? 0 : distance - 1 - ((2u | (x.slot & 1)) << bits);
        put<kTokenB>(t.slot_class[lc], t.slot_length[std::min(len, 16u) + (len > 32)], top);
        // two slot bits and the first two extra bits
        const u32 early = std::min(bits, 2u);
        put<kTokenA>(t.fine_slot[top], t.fine_class[top * 8 + lc],
                     (x.slot & 3) << 2 | (rest >> (bits - early)) << (2 - early));
        const u32 left = bits - early, low = rest & ((1u << left) - 1);
        if (left >= 4) {
            u32 mid = left - 4;
            if FURL_UNLIKELY (mid > 15) {
                *next_++ = raw_bits<kTokenB>(low >> 19, mid - 15);
                mid = 15;
            }
            if (mid) *next_++ = raw_bits<kTokenB>(low >> 4 & ((1u << mid) - 1), mid);
            put<kTokenB>(t.align_class[lc], t.align_place[pos_ & 7], low & 15);
        } else if (left) {
            put<kTokenB>(t.rest[left * 4 + (pos_ & 3)], low);
        }
    }

    // rANS writes back to front: the stream ends at `end`, its first byte is returned.
    u8* write_backwards(u8* end) const noexcept {
        std::array<u32, kStates> x;
        x.fill(kRansLow);
        for (const Coded* q = next_; q != events_;) {
            const u32 v = (--q)->v, f = v >> 15 & 0x7fff, start = v & 0x7fff;
            u32& state = x[v >> 30];
            u32 y = state;
            if FURL_LIKELY (f < Coded::kRaw) {
                const bool spill = y >= static_cast<u64>(f) << 17;
                store<u16>(end - 2, static_cast<u16>(y));
                end -= 2 * static_cast<usize>(spill);
                y = spill ? y >> 16 : y;
                state = y + start + (y / f) * (kProbOne - f);
            } else {
                const u32 n = f - Coded::kRaw;
                if (n && y >= 1u << (32 - n)) {
                    end -= 2;
                    store<u16>(end, static_cast<u16>(y));
                    y >>= 16;
                }
                state = y << n | start;
            }
        }
        end -= 4 * kStates;
        for (u32 i = 0; i < kStates; ++i) store(end + 4 * i, x[i]);
        return end;
    }

    // Codes the literals of the segment, writes it and begins the next one. `tail` literals follow its last
    // sequence.
    void close(u32 tail) noexcept {
        const u32 stride = choose_stride(known_, ws_.lit_at.data(), literals_);
        const LiteralList list{ws_.lit_at.data(), ws_.lit_expected.data(), ws_.lit_event.data()};
        for (u32 i = 0; i < literals_;) {
            while (literal_count_ >= Schedule::kFrom[literal_step_ + 1]) ++literal_step_;
            const u32 stop = i + std::min(literals_ - i, Schedule::kFrom[literal_step_ + 1] - literal_count_);
            const auto code = prices_ ? code_literals<true> : code_literals<false>;
            code(m_.lit, weights_, known_, list, i, stop, literal_count_, literal_step_, stride, events_,
                 prices_);
            literal_count_ += stop - i;
            i = stop;
        }
        u8* const limit = ws_.stream.end();
        const u8* const first = write_backwards(limit);
        const usize size = static_cast<usize>(limit - first);
        if (out_ && static_cast<usize>(out_end_ - out_) >= size + kSegmentHead) {
            out_[0] = static_cast<u8>(size);
            out_[1] = static_cast<u8>(size >> 8);
            out_[2] = static_cast<u8>(size >> 16);
            store(out_ + 3, static_cast<u16>(sequences_));
            store(out_ + 5, static_cast<u16>(tail));
            out_[7] = static_cast<u8>(stride);
            std::memcpy(out_ + kSegmentHead, first, size);
            out_ += kSegmentHead + size;
        } else {
            out_ = nullptr;
        }
        next_ = events_;
        literals_ = sequences_ = 0;
    }
    const u8* const data_;
    const usize n_;
    u8* const known_;
    Workspace& ws_;
    Models& m_;
    EncoderWeights
        weights_[4];  // high nibble: later in the run or first; low: expected byte does not fit or does
    Coded* const events_;
    Coded* next_;
    Mover move_;
    u8* out_;  // nullptr once something did not fit
    const u8* const out_end_;
    u8* const prices_;
    u32 literals_ = 0, sequences_ = 0;  // in this segment
    usize pos_ = 0, seen_ = 0;
    bool holes_ = false;  // something was copied from before the block
    History hist_;
    u32 literal_count_ = 0, literal_step_ = 0, sequence_count_ = 0, token_step_ = 0;
};

// ---- decoder
// ---------------------------------------------------------------------------------------------------

// Copies within the block. May write past the copy but not past `limit`.
FURL_INLINE void copy_match(u8* to, usize distance, usize len, const u8* limit) noexcept {
    const u8* from = to - distance;
    if FURL_LIKELY (distance >= 16 && static_cast<usize>(limit - to) >= len + 16) {
        for (usize k = 0; k < len; k += 16)
            _mm_storeu_si128(reinterpret_cast<__m128i*>(to + k),
                             _mm_loadu_si128(reinterpret_cast<const __m128i*>(from + k)));
        return;
    }
    for (usize k = 0; k < len; ++k) to[k] = from[k];
}

struct DecoderWeights {
    __m256i w[3];
    __m128 f;
    void assign(__m128 x) noexcept {
        f = x;
        const __m128i q = factors(x);
        w[0] = _mm256_broadcastw_epi16(q);
        w[1] = _mm256_broadcastw_epi16(_mm_srli_si128(q, 2));
        w[2] = _mm256_broadcastw_epi16(_mm_srli_si128(q, 4));
    }
};

// `known` is what the block looks like without the bytes copied from before it. It is preceded by kSlack
// zeros and followed by kSlack bytes that may be written.
bool decode_block(const u8* in, const u8* const in_end, u8* const known, usize n, u64 before, Models& m,
                  std::vector<Sequence>& copies, bool& needs_resolve) {
    LiteralModels& lit = m.lit;
    TokenModels& t = m.tok;
    History h;
    DecoderWeights weights[4];
    for (auto& w : weights) w.assign(equal_weights());
    u32 literal_count = 0, literal_step = 0, sequence_count = 0, token_step = 0, pending = 0;
    u8* p = known;
    u8* const end = known + n;
    const __m256i ramp = _mm256_load_si256(reinterpret_cast<const __m256i*>(detail::kRamp.add));
    const __m256i whole = _mm256_set1_epi16(static_cast<i16>(kWeightSum));
    Mover move_token(0), move_expected(0), move_literal(0);
    RansReader<kStates> source;

    // `run` has been checked against the room in the block
    const auto literals = [&](u32 run, const std::ptrdiff_t stride) FURL_INLINE_LAMBDA -> bool {
        static constexpr u8 kNothing = 0;
        const usize step = h.rep[0] <= static_cast<usize>(p - known);
        const u8* expect = step ? p - h.rep[0] : &kNothing;
        u32 place = 0, before = p[-1], al = static_cast<u32>(p - known) & 3;
        while (run) {
            if FURL_UNLIKELY (literal_count >= Schedule::kFrom[literal_step + 1]) {
                ++literal_step;
                move_expected = Mover(expected_rate(literal_step));
                move_literal = Mover(literal_rate(literal_step));
            }
            const u32 piece = std::min(run, Schedule::kFrom[literal_step + 1] - literal_count);
            run -= piece;
            for (u8* const stop = p + piece; p != stop; ++p) {
                const u32 expected = *expect, above = p[-stride];
                expect += step;
                const bool learn = (++literal_count % kWeightEvery) == 0;
                const auto nibble = [&]<u32 State>(Cdf16& a, Cdf16& b, Cdf16& c, DecoderWeights& w)
                                        FURL_INLINE_LAMBDA -> u32 {
                    const __m256i sum =
                        _mm256_add_epi16(_mm256_add_epi16(_mm256_mulhi_epu16(a.vec(), w.w[0]),
                                                          _mm256_mulhi_epu16(b.vec(), w.w[1])),
                                         _mm256_add_epi16(_mm256_mulhi_epu16(c.vec(), w.w[2]), ramp));
                    const u32 s = source.template decode<State>(sum);
                    if FURL_UNLIKELY (learn) w.assign(learned(w.f, borders(a, b, c, s), s));
                    move_expected(a, s);
                    move_literal(b, s);
                    move_literal(c, s);
                    return s;
                };
                const u32 hi = nibble.template operator()<kHigh>(
                    lit.expected_high[place << 4 | expected >> 4], lit.before_high[before],
                    lit.above_high[al << 4 | above >> 4], weights[place == 0]);
                const bool fits = expected >> 4 == hi;
                const u32 lo = nibble.template operator()<kLow>(
                    lit.expected_low[(place == 0) << 6 | (fits ? 32 | (expected & 15) : hi)],
                    lit.before_low[hi << 4 | before >> 4],
                    lit.above_low[al << 5 | (above >> 4 == hi ? 16 | (above & 15) : hi)], weights[2 + fits]);
                before = hi << 4 | lo;
                *p = static_cast<u8>(before);
                place = std::min(place + 1, 3u);
                al = (al + 1) & 3;
                if FURL_UNLIKELY (source.overrun()) return false;
            }
        }
        return true;
    };
    const auto pair = [&]<u32 State>(Cdf16& a, Cdf16& b) FURL_INLINE_LAMBDA -> u32 {
        const u32 s = source.template decode<State>(
            _mm256_add_epi16(_mm256_mulhi_epu16(_mm256_avg_epu16(a.vec(), b.vec()), whole), ramp));
        move_token(a, s);
        move_token(b, s);
        return s;
    };
    const auto single = [&]<u32 State>(Cdf16& a) FURL_INLINE_LAMBDA -> u32 {
        const u32 s =
            source.template decode<State>(_mm256_add_epi16(_mm256_mulhi_epu16(a.vec(), whole), ramp));
        move_token(a, s);
        return s;
    };
    const auto exceed = [&](Cdf16& model) FURL_INLINE_LAMBDA -> u32 {
        u32 g = single.template operator()<kTokenA>(model);
        if (g == 15) g += source.bits<kTokenB>(4);
        g = std::min(g, 24u);
        u32 v = 0;
        if (g > 12) v = source.bits<kTokenB>(g - 12) << 12;
        v |= source.bits<kTokenB>(std::min(g, 12u));
        return v + (1u << g) - 1;
    };

    while (p != end) {
        if (static_cast<usize>(in_end - in) < kSegmentHead) return false;
        const usize size = in[0] | in[1] << 8 | static_cast<usize>(in[2]) << 16;
        const u32 sequences = load<u16>(in + 3), tail = load<u16>(in + 5), stride = in[7];
        in += kSegmentHead;
        if (stride - 1 >= kMaxStride || static_cast<usize>(in_end - in) < size || !source.init(in, in + size))
            return false;
        in += size;
        for (u32 i = 0; i < sequences; ++i) {
            if FURL_UNLIKELY (sequence_count >= Schedule::kFrom[token_step + 1])
                move_token = Mover(token_rate(++token_step));
            ++sequence_count;
            u32 pos = static_cast<u32>(p - known);
            const u32 al = pos & 3;
            const u32 head = pair.template operator()<kTokenA>(t.head_length[h.last_step * 8 + h.last_run],
                                                               t.head_kind[h.last_kind * 4 + al]);
            u32 run = head >> 2, kind = head & 3;
            if (run == 3) {
                const u32 s = pair.template operator()<kTokenB>(t.run_length[h.last_len * 4 + kind],
                                                                t.run_run[h.last_run * 4 + al]);
                run += s;
                if FURL_UNLIKELY (s == 15) run += exceed(t.more[0]);
            }
            if FURL_UNLIKELY (run > static_cast<usize>(end - p)) return false;
            if (run && !literals(run, stride)) return false;
            pos = static_cast<u32>(p - known);
            const u32 here = pos & 3;
            if (kind == 3) {
                kind += single.template operator()<kTokenB>(t.older[0]);
                if FURL_UNLIKELY (kind > 4) return false;
            }
            const u32 repeats = std::min(kind, 2u);
            u32 len =
                pair.template operator()<kTokenA>(t.len_length[(repeats * 8 + h.last_len) * 4 + here],
                                                  t.len_run[(repeats * 8 + size_class(run)) * 4 + here]);
            if FURL_UNLIKELY (len == 15) len += exceed(t.more[1 + (kind > 0)]);
            len += kMinMatch;
            u32 distance;
            if (kind) {
                distance = h.rep[kind - 1];
            } else {
                const u32 lc = length_class(len);
                const u32 top = pair.template operator()<kTokenB>(
                    t.slot_class[lc], t.slot_length[std::min(len, 16u) + (len > 32)]);
                const u32 fine =
                    pair.template operator()<kTokenA>(t.fine_slot[top], t.fine_class[top * 8 + lc]);
                const u32 slot = top << 2 | fine >> 2;
                if (slot < 4) {
                    distance = slot + 1;
                } else {
                    const u32 bits = slot / 2 - 1, early = std::min(bits, 2u);
                    if FURL_UNLIKELY (bits > 28) return false;
                    const u32 left = bits - early;
                    u32 v = (2u | (slot & 1)) << early | (fine & 3) >> (2 - early);
                    if (left >= 4) {
                        u32 mid = left - 4;
                        if FURL_UNLIKELY (mid > 15) {
                            v = v << (mid - 15) | source.bits<kTokenB>(mid - 15);
                            mid = 15;
                        }
                        if (mid) v = v << mid | source.bits<kTokenB>(mid);
                        v = v << 4 |
                            pair.template operator()<kTokenB>(t.align_class[lc], t.align_place[pos & 7]);
                    } else if (left) {
                        v = v << left | (single.template operator()<kTokenB>(t.rest[left * 4 + here]) &
                                         ((1u << left) - 1));
                    }
                    distance = v + 1;
                }
            }
            if FURL_UNLIKELY (len > static_cast<usize>(end - p) || distance > before + pos ||
                              source.overrun())
                return false;
            if FURL_LIKELY (distance <= pos) {
                copy_match(p, distance, len, end);
            } else {
                // from before the block: unknown for now. A copy may run on into the block, but all of it
                // counts.
                std::memset(p, 0, len);
                needs_resolve = true;
            }
            copies.push_back({run + pending, len, distance});
            pending = 0;
            p += len;
            h.add(kind, run, len, distance);
        }
        if (tail) {
            if (tail > static_cast<usize>(end - p) || !literals(tail, stride)) return false;
            pending += tail;
        }
        if (!source.finished_cleanly()) return false;
    }
    if (pending) copies.push_back({pending, 0, 0});
    return in == in_end;
}

// Room for the block as the decoder of phase 1 sees it, behind kSlack zeros.
u8* known_in(Workspace& ws, usize n) {
    ws.known.resize(n + 2 * kSlack);
    std::memset(ws.known.data(), 0, kSlack);
    return ws.known.data() + kSlack;
}

}  // namespace

usize encode(const u8* stream, usize begin, usize end, std::span<const FarMatch> far, Effort effort, u8* out,
             Workspace& ws) {
    const usize n = end - begin;
    if (n == 0) return 0;
    const u8* const block = stream + begin;
    // two symbols for every literal, and for a sequence, which may cover just two bytes, whatever it can take
    const usize events = std::min<usize>(kSegmentEvents, n * kSequenceEvents / kMinMatch) + kSequenceEvents;
    const usize listed = std::min(events / 2, n) + 8;  // literals are listed in groups of eight
    ws.coded.resize(events);
    ws.stream.resize(2 * events + 4 * kStates + 2);
    ws.lit_at.resize(listed);
    ws.lit_event.resize(listed);
    ws.lit_expected.resize(listed);
    if (effort != Effort::fast) ws.literal_prices.resize(65536);
    u8* const prices = effort != Effort::fast ? ws.literal_prices.data() : nullptr;
    const u8* stop = nullptr;
    for (u32 pass = 0; pass < passes(effort); ++pass) {
        BlockEncoder encoder(block, n, known_in(ws, n), out, out + bound(n), prices, ws);
        const u32 rest = parse(block, static_cast<u32>(n), begin, far, effort, pass, encoder, ws);
        stop = encoder.finish(rest);
    }
    return stop ? static_cast<usize>(stop - out) : 0;
}

bool decode(const u8* in, usize in_size, u8* block, usize n, u64 before, std::vector<Sequence>& copies,
            bool& needs_resolve, Workspace& ws) {
    copies.clear();
    needs_resolve = false;
    if (n == 0) return in_size == 0;
    // The block is decoded aside so that neighbouring blocks can be decoded at the same time.
    u8* const known = known_in(ws, n);
    if (!decode_block(in, in + in_size, known, n, before, models_in(ws), copies, needs_resolve)) return false;
    std::memcpy(block, known, n);
    return true;
}

void resolve(u8* block, usize n, std::span<const Sequence> copies) noexcept {
    u8* p = block;
    u8* const end = block + n;
    for (const Sequence& s : copies) {
        p += s.literals;
        if (s.length == 0 || p + s.length > end) break;
        copy_exact(p, s.distance, s.length);
        p += s.length;
    }
}

}  // namespace furl::lz
