#include "codec/text/wide.hpp"

#include "core/bytes.hpp"

namespace furl::text {
namespace {

inline constexpr usize kWindow = 16;     // letters looked at together, 32 bytes
inline constexpr u32 kMark = 0xfeff;     // what files in UTF-16 begin with
inline constexpr u32 kTwoBytes = 0x800;  // letters from here on take three bytes

// Letters that mostly stand for themselves: Latin, Greek, Cyrillic, Hebrew, Arabic, and white space. Two
// bytes of ordinary text are never one of them.
[[nodiscard]] FURL_INLINE bool is_letter(u32 u) noexcept {
    return u < kTwoBytes && (u >= 0x20 || u == '\t' || u == '\n' || u == '\r');
}
// The same for a window: two bits for each one.
[[nodiscard]] FURL_INLINE u32 letters_at(const u8* p) noexcept {
    const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
    const auto at_least = [&](i16 least) FURL_INLINE_LAMBDA {
        return _mm256_cmpeq_epi16(_mm256_max_epu16(v, _mm256_set1_epi16(least)), v);
    };
    const auto is = [&](i16 u) FURL_INLINE_LAMBDA { return _mm256_cmpeq_epi16(v, _mm256_set1_epi16(u)); };
    const __m256i white = _mm256_or_si256(is('\t'), _mm256_or_si256(is('\n'), is('\r')));
    const __m256i letters = _mm256_andnot_si256(at_least(kTwoBytes), _mm256_or_si256(at_least(0x20), white));
    return static_cast<u32>(_mm256_movemask_epi8(letters));
}

// Lists the stretches: bytes before, letters.
void find_runs(ByteSpan in, std::vector<u32>& runs) {
    runs.clear();
    const u8* const p = in.data();
    const usize n = in.size();
    usize done = 0;
    for (usize i = 0; i + 2 * kWindow <= n;) {
        u32 letters = letters_at(p + i);
        if (load<u16>(p + i) == kMark) letters |= 3;
        if (~letters) {
            ++i;
            continue;
        }
        // Another one now and then does no harm: a letter of some other script, or the mark of the next file.
        usize end = i + 2 * kWindow;
        while (end + 2 * kWindow <= n && std::popcount(letters_at(p + end)) >= 24) end += 2 * kWindow;
        while (end + 2 <= n && is_letter(load<u16>(p + end))) end += 2;
        while (!is_letter(load<u16>(p + end - 2))) end -= 2;  // the window at the beginning is full of them
        runs.push_back(static_cast<u32>(i - done));
        runs.push_back(static_cast<u32>((end - i) / 2));
        done = i = end;
    }
}

FURL_INLINE u8* put_letter(u8* to, u32 u) noexcept {
    if (u < 0x80) {
        *to++ = static_cast<u8>(u);
    } else if (u < kTwoBytes) {
        *to++ = static_cast<u8>(0xc0 | u >> 6);
        *to++ = static_cast<u8>(0x80 | (u & 0x3f));
    } else {
        *to++ = static_cast<u8>(0xe0 | u >> 12);
        *to++ = static_cast<u8>(0x80 | (u >> 6 & 0x3f));
        *to++ = static_cast<u8>(0x80 | (u & 0x3f));
    }
    return to;
}
FURL_INLINE u8* put_number(u8* to, u64 v) noexcept {
    for (; v >= 0x80; v >>= 7) *to++ = static_cast<u8>(v | 0x80);
    *to++ = static_cast<u8>(v);
    return to;
}

}  // namespace

usize narrow(ByteSpan in, u8* out, std::vector<u32>& runs) {
    find_runs(in, runs);
    if (runs.empty()) return 0;
    u8* to = put_number(out, runs.size() / 2);
    for (const u32 n : runs) to = put_number(to, n);
    const u8* p = in.data();
    for (usize k = 0; k < runs.size(); k += 2) {
        std::memcpy(to, p, runs[k]);
        to += runs[k];
        p += runs[k];
        u32 left = runs[k + 1];
        for (; left >= kWindow; left -= kWindow, p += 2 * kWindow) {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
            if FURL_LIKELY (_mm256_testz_si256(v, _mm256_set1_epi16(static_cast<i16>(0xff80)))) {
                const __m256i bytes = _mm256_permute4x64_epi64(_mm256_packus_epi16(v, v), 0b1000);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(to), _mm256_castsi256_si128(bytes));
                to += kWindow;
            } else {
                for (usize i = 0; i < kWindow; ++i) to = put_letter(to, load<u16>(p + 2 * i));
            }
        }
        for (; left; --left, p += 2) to = put_letter(to, load<u16>(p));
    }
    const usize rest = static_cast<usize>(in.data() + in.size() - p);
    std::memcpy(to, p, rest);
    to += rest;
    const usize size = static_cast<usize>(to - out);
    return size < in.size() ? size : 0;
}

bool widen(ByteSpan in, u8* out, usize out_size) noexcept {
    ByteReader lengths(in), content(in);
    const u64 runs = lengths.number(in.size());
    content.number();
    for (u64 k = 0; k < 2 * runs && content.ok(); ++k) content.number();
    if (!content.ok()) return false;
    const u8 *const end = in.data() + in.size(), *p = end - content.left();
    const u8* const out_end = out + out_size;
    const auto left = [&] { return static_cast<usize>(end - p); };
    const auto room = [&] { return static_cast<usize>(out_end - out); };
    for (u64 k = 0; k < runs; ++k) {
        const u64 plain = lengths.number(), letters = lengths.number();
        if (plain > left() || plain > room()) return false;
        std::memcpy(out, p, static_cast<usize>(plain));
        out += plain;
        p += plain;
        if (letters > room() / 2) return false;
        for (u64 n = letters; n;) {
            if (n >= kWindow && left() >= kWindow) {
                const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
                if FURL_LIKELY (!_mm_movemask_epi8(v)) {
                    _mm256_storeu_si256(reinterpret_cast<__m256i*>(out), _mm256_cvtepu8_epi16(v));
                    p += kWindow;
                    out += 2 * kWindow;
                    n -= kWindow;
                    continue;
                }
            }
            const usize size = p == end ? 1 : *p < 0x80 ? 1 : *p < 0xe0 ? 2 : 3;
            if (left() < size) return false;
            const u32 u = size == 1   ? p[0]
                          : size == 2 ? (p[0] & 0x1fu) << 6 | (p[1] & 0x3fu)
                                      : (p[0] & 0x0fu) << 12 | (p[1] & 0x3fu) << 6 | (p[2] & 0x3fu);
            store(out, static_cast<u16>(u));
            p += size;
            out += 2;
            --n;
        }
    }
    if (left() != room()) return false;
    std::memcpy(out, p, left());
    return true;
}

}  // namespace furl::text
