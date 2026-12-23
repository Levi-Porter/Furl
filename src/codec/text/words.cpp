#include "codec/text/words.hpp"

#include <algorithm>
#include <numeric>

namespace furl::text {
namespace {

inline constexpr usize kStretch = WordCounter::kMost;

[[nodiscard]] constexpr bool is_letter(u8 c) noexcept {
    return c >= 0x80 || static_cast<u8>((c | 0x20) - 'a') < 26;
}

FURL_INLINE __m128i load128(const void* p) noexcept {
    return _mm_loadu_si128(static_cast<const __m128i*>(p));
}
FURL_INLINE bool same(__m128i a, __m128i b) noexcept {
    return _mm_movemask_epi8(_mm_cmpeq_epi8(a, b)) == 0xffff;
}

FURL_INLINE u32 hash_word(__m128i w) noexcept {
    const u64 a = static_cast<u64>(_mm_cvtsi128_si64(w)), b = static_cast<u64>(_mm_extract_epi64(w, 1));
    return static_cast<u32>(_mm_crc32_u64(_mm_crc32_u64(0x9E3779B9u, a), b)) * 0x9E3779B1u;
}

struct alignas(16) MaskTable {
    u8 t[32];
    constexpr MaskTable() : t{} {
        for (int i = 0; i < 16; ++i) t[i] = 0xff;
    }
};
inline constexpr MaskTable kMask{};  // load at 16 - len for a mask of len leading bytes

FURL_INLINE bool has_zero(__m128i w, u32 len) noexcept {
    return static_cast<u32>(_mm_movemask_epi8(_mm_cmpeq_epi8(w, _mm_setzero_si128()))) & ((1u << len) - 1);
}

// A word cut out of the text with its case folded.
struct Folded {
    __m128i word;  // lower case, zero padded
    u32 flag;      // 0 as is, 1 capitalised, 2 all capitals
};

FURL_INLINE __m128i cut_out(const u8* p, u32 len) noexcept {
    return _mm_and_si128(load128(p), load128(kMask.t + 16 - len));
}
FURL_INLINE Folded fold(const u8* p, u32 len) noexcept {
    const __m128i raw = cut_out(p, len);
    const __m128i upper = _mm_cmpgt_epi8(_mm_set1_epi8(static_cast<char>(-128 + 26)),
                                         _mm_add_epi8(raw, _mm_set1_epi8(static_cast<char>(128 - 'A'))));
    const u32 up = static_cast<u32>(_mm_movemask_epi8(upper));
    if FURL_LIKELY (up == 0) return {raw, 0};
    const __m128i lower = _mm_or_si128(raw, _mm_and_si128(upper, _mm_set1_epi8(0x20)));
    if (up == 1) return {lower, 1};
    if (up == (1u << len) - 1) return {lower, 2};
    return {raw, 0};
}

// Bit i set when byte i of the 64 at p is a letter.
FURL_INLINE u64 letter_mask(const u8* p) noexcept {
    auto half = [](const u8* q) FURL_INLINE_LAMBDA {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(q));
        const __m256i x = _mm256_add_epi8(_mm256_or_si256(v, _mm256_set1_epi8(0x20)),
                                          _mm256_set1_epi8(static_cast<char>(128 - 'a')));
        const __m256i ascii = _mm256_cmpgt_epi8(_mm256_set1_epi8(static_cast<char>(-128 + 26)), x);
        return static_cast<u32>(_mm256_movemask_epi8(_mm256_or_si256(ascii, v)));
    };
    return half(p) | static_cast<u64>(half(p + 32)) << 32;
}

// Finds where letter runs begin and end inside one stretch of text.
class Scanner {
  public:
    // Fills edges() for text[begin, end); a run touching a stretch border continues in the next stretch.
    // Positions alternate between "a word begins" and "a word ends", carried over from the previous stretch.
    FURL_INLINE usize scan(const u8* text, usize begin, usize end) noexcept {
        u32* e = edges_;
        for (usize i = begin; i < end; i += 64) {
            u64 m = letter_mask(text + i);
            if (end - i < 64) {
                const u64 inside = (1ull << (end - i)) - 1;
                m &= inside;
                u64 x = (m ^ (m << 1 | carry_)) & inside;
                carry_ = m >> (end - i - 1) & 1;
                while (x) {
                    *e++ = static_cast<u32>(i + static_cast<usize>(std::countr_zero(x)));
                    x &= x - 1;
                }
                break;
            }
            u64 x = m ^ (m << 1 | carry_);
            carry_ = m >> 63;
            const u32 n = static_cast<u32>(std::popcount(x));
            // typical text has about 20 edges in 64 bytes: write in groups without testing each one
            for (u32 k = 0; k < n; k += 8) {
                for (u32 j = 0; j < 8; ++j) {
                    e[k + j] = static_cast<u32>(i + static_cast<usize>(_tzcnt_u64(x)));
                    x = _blsr_u64(x);
                }
            }
            e += n;
        }
        return static_cast<usize>(e - edges_);
    }
    [[nodiscard]] bool in_word() const noexcept { return carry_ != 0; }
    [[nodiscard]] const u32* edges() const noexcept { return edges_; }
    void reset() noexcept { carry_ = 0; }

  private:
    u64 carry_ = 0;
    alignas(64) u32 edges_[kStretch + 80];
};

// Does the text contain one of these bytes? `text` must be readable 31 bytes past its end.
[[nodiscard]] bool contains_any(ByteSpan text, std::span<const u8> set) noexcept {
    // bit h of row[l] says whether byte h << 4 | l is in the set, separately for the lower and the upper half
    alignas(16) std::array<u8, 16> low{}, high{};
    for (u8 c : set) (c < 0x80 ? low : high)[c & 15] |= static_cast<u8>(1u << (c >> 4 & 7));
    const __m256i rows_low = _mm256_broadcastsi128_si256(load128(low.data())),
                  rows_high = _mm256_broadcastsi128_si256(load128(high.data()));
    const __m256i bit = _mm256_setr_epi8(1, 2, 4, 8, 16, 32, 64, -128, 1, 2, 4, 8, 16, 32, 64, -128, 1, 2, 4,
                                         8, 16, 32, 64, -128, 1, 2, 4, 8, 16, 32, 64, -128);
    const __m256i nibble = _mm256_set1_epi8(15);
    const usize n = text.size();
    for (usize i = 0; i < n; i += 32) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(text.data() + i));
        const __m256i l = _mm256_and_si256(v, nibble), h = _mm256_and_si256(_mm256_srli_epi16(v, 4), nibble);
        const __m256i row =
            _mm256_blendv_epi8(_mm256_shuffle_epi8(rows_low, l), _mm256_shuffle_epi8(rows_high, l), v);
        const __m256i hit =
            _mm256_cmpeq_epi8(_mm256_and_si256(row, _mm256_shuffle_epi8(bit, h)), _mm256_setzero_si256());
        u32 m = ~static_cast<u32>(_mm256_movemask_epi8(hit));
        if (n - i < 32) m &= (1u << (n - i)) - 1;
        if (m) return true;
    }
    return false;
}

FURL_INLINE void copy_short(u8* to, const u8* from, usize len) noexcept {
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(to),
                        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(from)));
    if FURL_UNLIKELY (len > 32) std::memcpy(to + 32, from + 32, len - 32);
}

}  // namespace

void WordCounter::add(ByteSpan text, bool separators) {
    if (keys_.empty()) {
        keys_.resize(usize{1} << kBits);
        counts_.resize(usize{1} << kBits);
        std::memset(static_cast<void*>(keys_.data()), 0, keys_.size() * sizeof(__m128i));
        std::memset(counts_.data(), 0, counts_.size() * sizeof(u32));
    }
    const u8* const t = text.data();
    std::array<std::array<u32, 256>, 4> h{};  // several histograms avoid stalls on repeated bytes
    usize i = 0;
    for (; i + 8 <= text.size(); i += 8) {
        const u64 v = load<u64>(t + i);
        ++h[0][v & 255];
        ++h[1][v >> 8 & 255];
        ++h[2][v >> 16 & 255];
        ++h[3][v >> 24 & 255];
        ++h[0][v >> 32 & 255];
        ++h[1][v >> 40 & 255];
        ++h[2][v >> 48 & 255];
        ++h[3][v >> 56];
    }
    for (; i < text.size(); ++i) ++h[0][t[i]];
    for (u32 c = 0; c < 256; ++c) bytes_[c] += h[0][c] + h[1][c] + h[2][c] + h[3][c];

    __m128i* const keys = keys_.data();
    u32* const counts = counts_.data();
    const auto note = [&](__m128i word) FURL_INLINE_LAMBDA {
        const u32 a = hash_word(word) >> (32 - kBits), b = a ^ 1;
        if FURL_LIKELY (same(keys[a], word)) {
            ++counts[a];
        } else if (same(keys[b], word)) {
            ++counts[b];
        } else {
            // take the weaker place once it has been worn down
            const u32 w = counts[a] <= counts[b] ? a : b;
            if (counts[w] > 1) {
                --counts[w];
            } else {
                keys[w] = word;
                counts[w] = 1;
            }
        }
    };
    Scanner scanner;
    const usize n = scanner.scan(t, 0, text.size());
    const u32* const e = scanner.edges();
    // edges alternate: a word begins at the even ones and a separator at the odd ones
    for (usize k = 0; k + 2 <= n; k += 2) {
        const u32 len = e[k + 1] - e[k];
        if (len - 2 <= kMaxWord - 2) note(fold(t + e[k], len).word);
    }
    if (!separators) return;
    for (usize k = 1; k + 2 <= n; k += 2) {
        const u32 len = e[k + 1] - e[k];
        if (len - 2 > kMaxWord - 2) continue;
        const __m128i w = cut_out(t + e[k], len);
        if (!has_zero(w, len)) note(w);  // padding with zeros would make those ambiguous
    }
}

Dictionary Dictionary::build(std::span<const WordCounter> counts, u32 scale, u32 least, Pool& pool) {
    struct Candidate {
        alignas(16) u8 word[16];
        u64 count;
        u32 len;
    };
    const auto by_text = [](const Candidate& a, const Candidate& b) {
        return std::memcmp(a.word, b.word, 16) < 0;
    };
    Dictionary d;
    std::array<u64, 256> bytes{};
    u64 total = 0;
    for (const WordCounter& c : counts) {
        for (u32 b = 0; b < 256; ++b) {
            bytes[b] += u64{c.bytes_[b]} * scale;
            total += u64{c.bytes_[b]} * scale;
        }
    }
    if (total == 0) return d;
    // The place of a word in a counter depends on its hash alone, so ranges of places can be merged
    // independently.
    constexpr usize kRanges = 64, kPlaces = (usize{1} << WordCounter::kBits) / kRanges;
    std::vector<std::vector<Candidate>> merged(kRanges);
    pool.each(kRanges, Priority::urgent, [&](usize r) {
        std::vector<Candidate> found;
        for (const WordCounter& c : counts)
            for (usize i = r * kPlaces; i < std::min((r + 1) * kPlaces, c.keys_.size()); ++i) {
                if (c.counts_[i] < 2) continue;
                Candidate x{};
                _mm_store_si128(reinterpret_cast<__m128i*>(x.word), c.keys_[i]);
                x.count = u64{c.counts_[i]} * scale;
                found.push_back(x);
            }
        std::ranges::sort(found, by_text);
        for (usize i = 0; i < found.size();) {
            Candidate x = found[i];
            for (++i; i < found.size() && !std::memcmp(found[i].word, x.word, 16); ++i)
                x.count += found[i].count;
            while (x.len < 16 && x.word[x.len]) ++x.len;
            if (x.count >= least && x.count * (x.len - 1) >= 6 * least) merged[r].push_back(x);
        }
    });
    std::vector<Candidate> all;
    for (const auto& m : merged) all.insert(all.end(), m.begin(), m.end());

    // code bytes: the rarest values; a used one is acceptable while its escapes cost next to nothing
    std::vector<u32> order(256);
    std::iota(order.begin(), order.end(), 0u);
    std::ranges::stable_sort(order, [&](u32 a, u32 b) { return bytes[a] < bytes[b]; });
    u64 escaped = 0;
    std::vector<u8> free;
    for (u32 b : order) {
        escaped += bytes[b];
        if (escaped > total / 4096 || free.size() == 128) break;
        free.push_back(static_cast<u8>(b));
    }
    if (free.size() < kSpecial + 5) return d;

    std::ranges::sort(all, [&](const Candidate& a, const Candidate& b) {
        return a.count != b.count ? a.count > b.count : by_text(a, b);
    });
    const usize avail = free.size() - kSpecial;
    // leads: as many as the words need, but always keep single codes for the most frequent ones
    usize leads = 0;
    while (leads < std::min<usize>(avail * 5 / 8, 64) && (avail - leads) + leads * 256 < all.size()) ++leads;
    d.single_ = static_cast<u32>(std::min(avail - leads, all.size()));
    all.resize(std::min<usize>(all.size(), d.single_ + leads * 256));
    if (all.size() < 32) return Dictionary{};
    // does it shrink the text enough to be worth the disturbance?
    u64 saved = 0;
    for (usize i = 0; i < all.size(); ++i) saved += all[i].count * (all[i].len - (i < d.single_ ? 1 : 2));
    if (saved < total / 8) return Dictionary{};
    // alphabetical order within the two-byte range keeps related words under one lead and the dictionary
    // small
    std::sort(all.begin() + d.single_, all.end(), by_text);
    leads = (all.size() - d.single_ + 255) / 256;
    d.codes_.assign(free.begin(), free.begin() + static_cast<std::ptrdiff_t>(kSpecial + d.single_ + leads));
    d.text_.resize(all.size());
    d.len_.resize(all.size());
    for (usize i = 0; i < all.size(); ++i) {
        d.text_[i] = load128(all[i].word);
        d.len_[i] = static_cast<u8>(all[i].len);
    }
    d.assign_codes();
    d.index_words();
    return d;
}

void Dictionary::assign_codes() {
    for (u32 c = 0; c < 256; ++c) kind_[c] = is_letter(static_cast<u8>(c)) ? kLetter : kOther;
    kind_[codes_[0]] = kCap;
    kind_[codes_[1]] = kUpper;
    kind_[codes_[2]] = kEscape;
    code_.resize(len_.size());
    shape_.resize(len_.size());
    for (usize i = 0; i < len_.size(); ++i) {
        shape_[i] =
            static_cast<u8>(len_[i] | (is_letter(*reinterpret_cast<const u8*>(&text_[i])) ? 0x80 : 0));
        if (i < single_) {
            const u8 c = codes_[kSpecial + i];
            code_[i] = c | 1u << 16;
            kind_[c] = kToken1;
            base_[c] = static_cast<u16>(i);
        } else {
            const usize k = i - single_;
            const u8 lead = codes_[kSpecial + single_ + (k >> 8)];
            code_[i] = lead | static_cast<u32>(k & 255) << 8 | 2u << 16;
            kind_[lead] = kToken2;
            base_[lead] = static_cast<u16>(single_ + (k & ~usize{255}));
        }
    }
}

void Dictionary::index_words() {
    const u32 bits = std::max(8u, log2_floor(static_cast<u32>(len_.size())) + 2);
    table_shift_ = 32 - bits;
    table_.assign(usize{1} << bits, 0);
    for (usize i = 0; i < len_.size(); ++i) {
        u32 at = hash_word(text_[i]) >> table_shift_;
        while (table_[at]) at = (at + 1) & ((1u << bits) - 1);
        table_[at] = static_cast<u16>(i + 1);
    }
}

template <bool Escapes, bool Separators>
usize Dictionary::encode_impl(ByteSpan text, u8* out) const {
    const u8* const t = text.data();
    u8* o = out;
    const u8 esc = codes_[2];
    const u32 mask = static_cast<u32>(table_.size()) - 1;
    const u16* const table = table_.data();
    const __m128i* const words = text_.data();
    const bool space_is_plain = kind_[' '] == kOther;
    auto literal = [&](const u8* p, usize len) FURL_INLINE_LAMBDA {
        if constexpr (Escapes) {
            for (usize k = 0; k < len; ++k) {
                if FURL_UNLIKELY (kind_[p[k]] > kLetter) *o++ = esc;
                *o++ = p[k];
            }
        } else {
            copy_short(o, p, len);
            o += len;
        }
    };
    const auto find = [&](__m128i w) FURL_INLINE_LAMBDA -> u32 {
        u32 index = 0;
        for (u32 at = hash_word(w) >> table_shift_; (index = table[at]) != 0; at = (at + 1) & mask)
            if FURL_LIKELY (same(words[index - 1], w)) break;
        return index;
    };
    const auto separator = [&](const u8* p, u32 len) FURL_INLINE_LAMBDA {
        const __m128i w = cut_out(p, len);
        const u32 index = has_zero(w, len) ? 0 : find(w);
        if (index == 0) return literal(p, len);
        const u32 code = code_[index - 1];
        store<u16>(o, static_cast<u16>(code));
        o += code >> 16;
    };
    Scanner scanner;
    usize done = 0;     // everything before is written
    u32 prev = 0;       // 0 none, 1 literal word, 2 token: what stands directly before `done`
    usize word_at = 0;  // where the word that is still open began
    bool open = false;
    for (usize begin = 0; begin < text.size(); begin += kStretch) {
        const usize end = std::min(begin + kStretch, text.size());
        const usize n = scanner.scan(t, begin, end);
        const u32* e = scanner.edges();
        const u32* const last = e + n;
        while (e != last || (open && end == text.size())) {
            if (!open) {
                word_at = *e++;
                open = true;
            }
            usize stop;
            if (e != last) {
                stop = *e++;
            } else if (end == text.size()) {
                stop = end;
            } else {
                break;  // continues in the next stretch
            }
            open = false;
            // what lies between the words
            const usize gap = word_at - done;
            const bool lone_space = (gap == 1) & (t[done] == ' ') & space_is_plain;
            if (Separators && gap - 2 <= kMaxWord - 2) {
                separator(t + done, static_cast<u32>(gap));
            } else {
                literal(t + done, gap);
            }
            prev = lone_space ? prev : 0;

            const u8* const p = t + word_at;
            const u32 len = static_cast<u32>(stop - word_at);
            u32 index = 0, flag = 0;
            if FURL_LIKELY (len - 2 <= kMaxWord - 2) {
                const Folded f = fold(p, len);
                flag = f.flag;
                index = find(f.word);
            }
            // one space between two words goes away when either is a token
            o -= (prev != 0) & ((prev == 2) | (index != 0));
            if (index) {
                const u32 code = code_[index - 1];
                *o = codes_[(flag - 1) & 1];
                o += flag != 0;
                store<u16>(o, static_cast<u16>(code));
                o += code >> 16;
                prev = 2;
            } else {
                literal(p, len);
                prev = 1;
            }
            done = stop;
            if (stop == text.size()) break;
        }
    }
    literal(t + done, text.size() - done);
    return static_cast<usize>(o - out);
}

usize Dictionary::encode(ByteSpan text, bool separators, u8* out) const {
    // Escapes are rare; look once whether this text needs any and run the loop without them if not.
    const bool any = contains_any(text, codes_);
    if (any) return separators ? encode_impl<true, true>(text, out) : encode_impl<true, false>(text, out);
    return separators ? encode_impl<false, true>(text, out) : encode_impl<false, false>(text, out);
}

bool Dictionary::decode(ByteSpan tokens, u8* out, usize out_size) const {
    const u8* p = tokens.data();
    const u8* const end = p + tokens.size();
    u8* o = out;
    u8* const limit = out + out_size;
    u32 prev = 0;  // 0 separator, 1 literal word, 2 token
    u32 flag = 0;  // pending capitalisation
    const usize count = len_.size();
    const __m128i* const words = text_.data();
    const u8* const lens = shape_.data();

    // Wide: there are at least 32 spare output bytes, so short copies may overshoot.
    auto token = [&]<bool Wide>(u32 index) FURL_INLINE_LAMBDA -> bool {
        const u32 len = lens[index] & 31u, is_word = lens[index] >> 7;
        __m128i w = words[index];
        prev = is_word ? prev : 0;
        if FURL_UNLIKELY (flag) {
            const __m128i up =
                _mm_and_si128(_mm_cmpgt_epi8(_mm_set1_epi8(static_cast<char>(-128 + 26)),
                                             _mm_add_epi8(w, _mm_set1_epi8(static_cast<char>(128 - 'a')))),
                              _mm_set1_epi8(0x20));
            w = _mm_sub_epi8(w, flag == 1 ? _mm_and_si128(up, _mm_cvtsi32_si128(0xff)) : up);
            flag = 0;
        }
        if constexpr (Wide) {
            *o = ' ';
            o += prev != 0;
            _mm_storeu_si128(reinterpret_cast<__m128i*>(o), w);
        } else {
            if (static_cast<usize>(limit - o) < len + (prev != 0)) return false;
            if (prev) *o++ = ' ';
            alignas(16) u8 b[16];
            _mm_store_si128(reinterpret_cast<__m128i*>(b), w);
            std::memcpy(o, b, len);
        }
        o += len;
        prev = 2 * is_word;
        return true;
    };
    auto run = [&]<bool Wide>() FURL_INLINE_LAMBDA -> bool {
        while (p < end) {
            if constexpr (Wide) {
                if FURL_UNLIKELY (limit - o < 32) return true;
            }
            const u8 c = *p++;
            const u32 k = kind_[c];
            if FURL_LIKELY (k == kToken1) {
                if (!token.template operator()<Wide>(base_[c])) return false;
            } else if (k == kToken2) {
                if FURL_UNLIKELY (p == end) return false;
                const u32 index = base_[c] + u32{*p++};
                if FURL_UNLIKELY (index >= count) return false;
                if (!token.template operator()<Wide>(index)) return false;
            } else if (k == kOther) {
                if constexpr (!Wide)
                    if (o == limit) return false;
                *o++ = c;
                prev = 0;
            } else if (k == kLetter) {
                if constexpr (!Wide)
                    if (static_cast<usize>(limit - o) < 1u + (prev == 2)) return false;
                *o = ' ';
                o += prev == 2;
                *o++ = c;
                prev = 1;
            } else if (k == kEscape) {
                if FURL_UNLIKELY (p == end) return false;
                const u8 raw = *p++;
                const bool letter = is_letter(raw);
                if (static_cast<usize>(limit - o) < 1u + (letter && prev == 2)) return false;
                if (letter && prev == 2) *o++ = ' ';
                *o++ = raw;
                prev = letter;
            } else {
                flag = k == kCap ? 1 : 2;
            }
        }
        return true;
    };
    if (!run.template operator()<true>() || !run.template operator()<false>()) return false;
    return o == limit && flag == 0;
}

// Serialised form: word count, code bytes, then columns: shared prefix lengths, rest lengths, rest texts.
void Dictionary::serialize(std::vector<u8>& out) const {
    out.push_back(static_cast<u8>(len_.size()));
    out.push_back(static_cast<u8>(len_.size() >> 8));
    if (len_.empty()) return;
    out.push_back(static_cast<u8>(codes_.size()));
    out.push_back(static_cast<u8>(single_));
    out.insert(out.end(), codes_.begin(), codes_.end());
    std::vector<u8> shared, lens, text;
    for (usize i = 0; i < len_.size(); ++i) {
        const u8* w = reinterpret_cast<const u8*>(&text_[i]);
        u32 s = 0;
        if (i > single_)
            while (s < len_[i] && s < len_[i - 1] && w[s] == w[static_cast<i64>(s) - 16]) ++s;
        shared.push_back(static_cast<u8>(s));
        lens.push_back(static_cast<u8>(len_[i] - s));
        text.insert(text.end(), w + s, w + len_[i]);
    }
    out.insert(out.end(), shared.begin(), shared.end());
    out.insert(out.end(), lens.begin(), lens.end());
    out.insert(out.end(), text.begin(), text.end());
}

bool Dictionary::parse(ByteSpan in) {
    *this = Dictionary{};
    if (in.size() < 2) return false;
    const usize count = in[0] | in[1] << 8;
    if (count == 0) return in.size() == 2;
    if (in.size() < 4) return false;
    const usize codes = in[2], single = in[3];
    if (codes < kSpecial + single || in.size() < 4 + codes + 2 * count) return false;
    if (count < single || count > single + (codes - kSpecial - single) * 256) return false;
    std::array<bool, 256> used{};
    for (usize i = 0; i < codes; ++i)
        if (std::exchange(used[in[4 + i]], true)) return false;
    codes_.assign(in.begin() + 4, in.begin() + 4 + static_cast<std::ptrdiff_t>(codes));
    single_ = static_cast<u32>(single);
    const u8* shared = in.data() + 4 + codes;
    const u8* lens = shared + count;
    const u8* text = lens + count;
    const u8* end = in.data() + in.size();
    text_.resize(count);
    len_.resize(count);
    for (usize i = 0; i < count; ++i) {
        u8* w = reinterpret_cast<u8*>(&text_[i]);
        std::memset(w, 0, 16);
        const u32 s = shared[i], l = lens[i];
        if (s + l > kMaxWord || s + l == 0 || (s && (i == 0 || s > len_[i - 1])) ||
            static_cast<usize>(end - text) < l)
            return false;
        if (s) std::memcpy(w, w - 16, s);
        std::memcpy(w + s, text, l);
        text += l;
        len_[i] = static_cast<u8>(s + l);
    }
    if (text != end) return false;
    assign_codes();
    return true;  // the hash index is only needed for encoding
}

}  // namespace furl::text
