#include "archive/classify.hpp"

#include <array>
#include <utility>

#include "archive/group.hpp"
#include "codec/text/wide.hpp"

namespace furl::archive {
namespace {

struct Histogram {
    std::array<u32, 256> n{};
    u64 total = 0;
    explicit Histogram(std::span<const ByteSpan> parts) noexcept {
        for (const ByteSpan d : parts) add(d);
    }
    void add(ByteSpan d) noexcept {
        total += d.size();
        std::array<std::array<u32, 256>, 4> h{};
        usize i = 0;
        for (; i + 8 <= d.size(); i += 8) {
            const u64 v = load<u64>(d.data() + i);
            ++h[0][v & 255];
            ++h[1][v >> 8 & 255];
            ++h[2][v >> 16 & 255];
            ++h[3][v >> 24 & 255];
            ++h[0][v >> 32 & 255];
            ++h[1][v >> 40 & 255];
            ++h[2][v >> 48 & 255];
            ++h[3][v >> 56];
        }
        for (; i < d.size(); ++i) ++h[0][d[i]];
        for (usize c = 0; c < 256; ++c) n[c] += h[0][c] + h[1][c] + h[2][c] + h[3][c];
    }
};

// Whether data with many bytes above 127 is text in UTF-8, as good as all of it. In most scripts but the
// Latin one, nearly every letter takes two or three such bytes. Nothing else follows its rules by accident.
[[nodiscard]] bool is_utf8(ByteSpan d) noexcept {
    const auto at_least = [](__m256i v, u8 least) FURL_INLINE_LAMBDA {
        return _mm256_cmpeq_epi8(_mm256_max_epu8(v, _mm256_set1_epi8(static_cast<char>(least))), v);
    };
    const auto bytes = [](const u8* p) FURL_INLINE_LAMBDA {
        return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
    };
    usize wrong = 0, i = 3;
    for (; i + 32 <= d.size(); i += 32) {
        const u8* const p = d.data() + i;
        const __m256i now = bytes(p);
        // two to four bytes make a letter: the first one says how many follow, and only they are 0x80 to 0xbf
        const __m256i follows = _mm256_andnot_si256(at_least(now, 0xc0), at_least(now, 0x80));
        const __m256i should =
            _mm256_or_si256(at_least(bytes(p - 1), 0xc0),
                            _mm256_or_si256(at_least(bytes(p - 2), 0xe0), at_least(bytes(p - 3), 0xf0)));
        wrong += static_cast<usize>(
            std::popcount(static_cast<u32>(_mm256_movemask_epi8(_mm256_xor_si256(follows, should)))));
    }
    return i > 3 && wrong * 200 <= i;
}

// `d`: some of what was counted.
[[nodiscard]] Impression judge(ByteSpan d, const Histogram& h) noexcept {
    const u64 n = h.total;
    u64 plain = 0, high = 0, control = 0, squares = 0, letters = 0;
    for (u32 c = 0; c < 256; ++c) {
        const u64 k = h.n[c];
        squares += k * k;
        if (c >= 0x80 || (c | 0x20) - 'a' < 26) letters += k;
        if (c >= 0x80) {
            high += k;
        } else if (c >= 32 ? c != 127 : c == 9 || c == 10 || c == 13) {
            plain += k;
        } else if (c != 0) {
            control += k;
        }
    }
    const u64 zeros = h.n[0];
    // Tar files put blocks of zeros between texts, hence some patience with zeros but not with control bytes.
    if (control * 200 <= n && zeros * 6 <= n && (high * 3 <= n ? plain * 10 >= n * 6 : is_utf8(d))) {
        // digits only or words: both are text here; brackets and underscores tell programs from prose
        const u64 technical = u64{h.n['_']} + h.n['('] + h.n['{'];
        return {technical * 1000 < n * 6 && letters * 100 > n * 58 ? Look::prose : Look::text};
    }
    // Uniform bytes: the sum of squares is close to its minimum n * n / 256. Compressed data stays within 2
    // %.
    if (n >= 1024 && squares * 256 < n * n + n * n / 50 + 256 * n) return {Look::random, true};
    return {Look::binary, squares * 256 < n * n + n * n * 2 / 5};
}

}  // namespace

Impression look_at(std::span<const ByteSpan> parts) {
    if (parts.empty() || parts[0].empty()) return {};
    const Histogram h(parts);
    const ByteSpan d = parts[0];
    // In UTF-16, every other byte of a letter is 0 in Latin text, and 3 to 6 in Greek, Cyrillic, Hebrew and
    // Arabic. If it is that, the text it becomes tells what kind it is.
    if (const u64 other = u64{h.n[0]} + h.n[3] + h.n[4] + h.n[5] + h.n[6]; other * 5 > h.total) {
        thread_local Buffer<u8> letters;
        thread_local std::vector<u32> runs;
        letters.resize(text::narrow_bound(d.size()) + kSlack);
        if (const usize size = text::narrow(d, letters.data(), runs)) {
            const ByteSpan text{letters.data(), size};
            if (Impression x = judge(text, Histogram({&text, 1})); is_text(x.look)) return x.wide = true, x;
        }
    }
    return judge(d, h);
}

void count_words(ByteSpan sample, Look look, bool wide, text::WordCounter& words) {
    thread_local Buffer<u8> letters;
    thread_local std::vector<u32> runs;
    if (wide) {
        letters.resize(text::narrow_bound(sample.size()) + kSlack);
        if (const usize size = text::narrow(sample, letters.data(), runs)) sample = {letters.data(), size};
    }
    words.add(sample, look == Look::prose);
}

Survey::Survey(std::span<const FilePart> files, u64 raw_size, bool quick)
    : every_(!quick || raw_size <= u64{8} << 20 ? 1
             : raw_size <= u64{64} << 20        ? 4
                                                : 8) {
    u64 open = 0, open_size = 0;
    const auto close = [&] {
        if (open_size) cells_.push_back({open, static_cast<u32>(open_size)});
        open_size = 0;
    };
    // [offset, offset + size) lies within one stretch
    const auto add = [&](u64 offset, u64 size) {
        if (size < kCell / 2) {
            if (open_size && (open / kStretch != offset / kStretch || open + open_size != offset)) close();
            if (!open_size) open = offset;
            open_size += size;
            if (open_size >= kCell) close();
            return;
        }
        close();
        while (size) {
            u64 n = std::min<u64>(size, kCell);
            if (size - n < kCell / 4) n = size;
            cells_.push_back({offset, static_cast<u32>(n)});
            offset += n;
            size -= n;
        }
    };
    for (const FilePart& f : files)
        for (u64 at = f.offset; at < f.offset + f.size;) {
            const u64 n = std::min(f.offset + f.size, (at / kStretch + 1) * kStretch) - at;
            add(at, n);
            at += n;
        }
    close();
    first_.resize(static_cast<usize>((raw_size + kStretch - 1) / kStretch) + 1);
    usize c = 0;
    for (usize i = 0; i < first_.size(); ++i) {
        while (c < cells_.size() && cells_[c].offset < i * kStretch) ++c;
        first_[i] = static_cast<u32>(c);
    }
}

void Survey::look(const u8* raw, usize stretch) {
    for (u32 i = first_[stretch]; i < first_[stretch + 1]; ++i) {
        std::array<ByteSpan, 8> parts;
        usize count = 0;
        if (every_ == 1)
            parts[count++] = {raw + cells_[i].offset, cells_[i].size};
        else
            each_sample(i, [&](u64 at, usize size) { parts[count++] = {raw + at, size}; });
        const Impression x = look_at({parts.data(), count});
        cells_[i].look = x.look;
        cells_[i].dense = x.dense;
        cells_[i].wide = x.wide;
    }
}

namespace {

void take_sample(ByteSpan d, TrialSpace& ws) {
    ws.sample.resize(d.size() + kSlack);
    std::memcpy(ws.sample.data(), d.data(), d.size());
    std::memset(ws.sample.data() + d.size(), 0, kSlack);
}

}  // namespace

u64 try_numbers(ByteSpan data, const samples::Shape& shape, TrialSpace& ws) {
    // rows of pictures need some rows to learn from
    const usize frame = usize{shape.width} * shape.channels;
    const usize most =
        std::min(data.size(), std::clamp<usize>(usize{12} * shape.row * frame, kShapeTrial, 4 * kShapeTrial));
    const usize from = (data.size() - most) / 2 / frame * frame;
    ws.out.resize(samples::bound(most) + kSlack);
    const usize coded = samples::encode(data.data() + from, most, shape, ws.out.data(), ws.samples);
    return coded ? static_cast<u64>(coded) * data.size() / most : data.size();
}

u64 try_sorting(ByteSpan data, TrialSpace& ws) {
    const usize size = data.size();
    take_sample(data, ws);
    ws.sorted.resize(size + kSlack);
    ws.out.resize(runs::bound(size) + kSlack);
    u32 start[1];
    bwt::forward(ws.sample.data(), size, ws.sorted.data(), start, 1, ws.sort);
    const usize coded = runs::encode(ws.sorted.data(), size, ws.out.data(), ws.runs);
    return coded ? std::min(coded, size) : size;
}

u64 try_matches(ByteSpan data, bool packed, TrialSpace& ws) {
    const usize size = data.size();
    take_sample(data, ws);
    ws.out.resize(std::max(lz::bound(size), quick::bound(size)) + kSlack);
    const usize coded =
        packed ? quick::encode(ws.sample.data(), size, ws.out.data(), ws.quick)
               : lz::encode(ws.sample.data(), 0, size, {}, lz::Effort::quick, ws.out.data(), ws.lz);
    return coded ? std::min(coded, size) : size;
}

Trial try_middle(ByteSpan data, usize most_bytes, const samples::Shape* shape, lz::Effort effort,
                 TrialSpace& ws) {
    const usize size = std::min(data.size(), most_bytes);
    const ByteSpan middle = data.subspan((data.size() - size) / 2, size);
    Trial t{size, try_sorting(middle, ws), size, size};
    ws.out.resize(lz::bound(size) + kSlack);
    const usize coded = lz::encode(ws.sample.data(), 0, size, {}, lz::Effort::fast, ws.out.data(), ws.lz);
    // the trial searches the fast way, which leaves some percent behind
    if (coded) t.matched = std::min(coded * (effort == lz::Effort::normal ? 90 : 88) / 100, size);
    if (shape) t.predicted = try_numbers(data, *shape, ws) * size / data.size();
    t.hopeless = std::min({t.sorted, u64{coded ? coded : size}, t.predicted}) * 100 > size * 98;
    return t;
}

}  // namespace furl::archive
