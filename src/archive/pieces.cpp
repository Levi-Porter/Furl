#include "archive/pieces.hpp"

#include <algorithm>
#include <map>

#include "codec/bwt/bwt.hpp"
#include "codec/lz/lz.hpp"
#include "core/hash.hpp"
#include "core/memory.hpp"
#include "core/trace.hpp"

namespace furl::archive {

// ---- blocks in order

void Sequence::expect(Slot slot, usize count) {
    std::unique_lock lock(mutex_);
    slots_[slot].resize(count);
    known_[slot] = true;
    pass_on(std::move(lock));
}

void Sequence::put(Slot slot, usize index, Block block, Buffer<u8> payload) {
    std::unique_lock lock(mutex_);
    slots_[slot][index].emplace(std::move(block), std::move(payload));
    pass_on(std::move(lock));
}

void Sequence::pass_on(std::unique_lock<std::mutex> lock) {
    struct Ready {
        usize number;
        u64 at;
        Buffer<u8> payload;
    };
    std::vector<Ready> ready;
    u64 bytes = 0;
    while (slot_ < kSlots && known_[slot_]) {
        auto& list = slots_[slot_];
        if (next_ == list.size()) {
            ++slot_;
            next_ = 0;
            continue;
        }
        if (!list[next_]) break;
        Done done = std::move(*list[next_++]);
        done.block.at = group_.size;
        ready.push_back({group_.blocks.size(), group_.size, std::move(done.payload)});
        bytes += done.block.size;
        group_.size += done.block.size;
        group_.blocks.push_back(std::move(done.block));
    }
    lock.unlock();
    const auto write = [&](usize i) {
        Ready& x = ready[i];
        sink_(x.number, x.at, {x.payload.data(), x.payload.size()});
        x.payload.release();
    };
    // Many may have waited for a single one. That is a lot of work for one thread, at a time when others may
    // have nothing left to do.
    if (bytes > u64{4} << 20) return pool_.each(ready.size(), Priority::urgent, write);
    for (usize i = 0; i < ready.size(); ++i) write(i);
}

// ---- pieces

std::vector<Extent> Pieces::extents(const Survey& survey) const {
    std::vector<Extent> out;
    for (const Survey::Cell& c : survey.cells()) {
        const u64 offset = live.live_at(c.offset), size = live.live_at(c.offset + c.size) - offset;
        if (size == 0) continue;
        if (!out.empty() && (out.back().look == c.look || (is_text(out.back().look) && is_text(c.look)))) {
            out.back().size += size;
            if (c.look == Look::prose) out.back().prose += size;
        } else {
            out.push_back({offset, size, c.look, c.look == Look::prose ? size : 0});
        }
    }
    return out;
}

void Pieces::look_closer(std::vector<Work>& works, const Survey& survey) const {
    auto cell = survey.cells().begin();
    const auto end = survey.cells().end();
    for (Work& w : works) {
        const u64 from = w.piece.offset, to = from + w.piece.size;
        while (cell != end && live.live_at(cell->offset + cell->size) <= from) ++cell;
        u64 prose = 0, dense = 0;
        bool wide = false;
        for (auto c = cell; c != end && live.live_at(c->offset) < to; ++c) {
            const u64 a = std::max(live.live_at(c->offset), from),
                      b = std::min(live.live_at(c->offset + c->size), to);
            if (a >= b) continue;
            if (c->look == Look::prose) prose += b - a;
            if (c->dense) dense += b - a;
            wide |= c->wide;
        }
        if (is_text(w.look)) {
            w.wide = wide;
            w.look = prose * 2 > w.piece.size ? Look::prose : Look::text;
        } else {
            w.dense = dense * 4 > w.piece.size * u64{3};
        }
    }
}

void Pieces::cut(const Extent& e, usize size, std::vector<Work>& out, bool at_most) {
    const u64 parts =
        at_most ? (e.size + size - 1) / size
                : std::max<u64>((e.size + size / 2) / size, (e.size + lz::kMaxBlock - 1) / lz::kMaxBlock);
    for (u64 i = 0; i < parts; ++i) {
        const u64 a = e.size * i / parts, b = e.size * (i + 1) / parts;
        Work w;
        w.piece.offset = e.offset + a;
        w.piece.size = static_cast<u32>(b - a);
        w.look = e.look;
        w.separators = e.prose * 4 > e.size * 3;
        out.push_back(std::move(w));
    }
}

std::vector<Extent> Pieces::end_at_files(std::span<const Extent> extents) const {
    constexpr u64 kBig = u64{256} << 10;
    std::vector<u64> borders;
    for (const FilePart& f : files) {
        if (f.size < kBig) continue;
        borders.push_back(live.live_at(f.offset));
        borders.push_back(live.live_at(f.offset + f.size));
    }
    std::vector<Extent> out;
    auto next = borders.begin();
    for (const Extent& e : extents) {
        u64 at = e.offset;
        const u64 end = e.offset + e.size;
        while (at < end) {
            while (next != borders.end() && *next <= at) ++next;
            const u64 stop = next == borders.end() ? end : std::min(end, *next);
            out.push_back({at, stop - at, e.look});
            at = stop;
        }
    }
    return out;
}

bool Pieces::repeats_much(std::span<const Work> works) const {
    const u64 begin = live.raw_at(works.front().piece.offset),
              last = works.back().piece.offset + works.back().piece.size;
    const u64 end = live.raw_at(last - 1) + 1;
    u64 bytes = 0;
    for (auto it = std::ranges::upper_bound(left, begin, {}, [](const Copy& c) { return c.to + c.size; });
         it != left.end() && it->to < end; ++it)
        bytes += std::min(it->to + it->size, end) - std::max(it->to, begin);
    return bytes * 32 > end - begin;
}

u32 Pieces::place_in_file(const Piece& p) const {
    const u64 at = live.raw_at(p.offset);
    const auto f = std::ranges::upper_bound(files, at, {}, &FilePart::offset);
    return static_cast<u32>(f == files.begin() ? at : at - std::prev(f)->offset + std::prev(f)->file_offset);
}

void Pieces::find_code(ByteSpan bytes, u32 place, std::vector<exe::Region>& regions) {
    exe::find_code(bytes, place, regions);
    usize end = 0;
    for (const exe::Region& r : regions) {
        if (r.size == 0 || r.offset < end || r.offset + usize{r.size} > bytes.size()) return regions.clear();
        end = r.offset + usize{r.size};
    }
}

namespace {

// Rows of a picture are found piece by piece, which goes wrong now and then: the majority is right.
void agree_on_row(std::span<Work> works) {
    std::map<u32, usize> votes;
    for (const Work& w : works)
        if (w.shape->row) ++votes[w.shape->row];
    if (votes.empty()) return;
    const auto [row, count] = *std::ranges::max_element(votes, {}, [](const auto& v) { return v.second; });
    if (count * 2 < works.size() || count < 2) return;
    const auto same_kind = [&](const Work& w) {
        const samples::Shape &a = *w.shape, &b = *works.front().shape;
        return a.width == b.width && a.channels == b.channels && a.big == b.big;
    };
    for (Work& w : works)
        if (same_kind(w)) w.shape->row = row;
}

}  // namespace

std::vector<Pieces::Party> Pieces::decide(std::span<Work> works, const Sample& sample, usize seen, u64 least,
                                          lz::Effort effort, Stock<memory::Arena>& arenas,
                                          const Certain& certain) const {
    std::vector<Party> parties;
    std::vector<usize> asked;
    for (usize i = 0; i < works.size();) {
        const Look look = works[i].look;
        const bool shaped = works[i].shape.has_value(), dense = works[i].dense;
        const u64 most = u64{look == Look::random ? 8u : 4u} << 20;
        Party p{i, i};
        u64 size = 0, code = 0, checked = 0;
        for (; i < works.size() && works[i].look == look && works[i].shape.has_value() == shaped &&
               works[i].dense == dense && (size == 0 || size + works[i].piece.size <= most);
             ++i) {
            size += works[i].piece.size;
            checked += std::min<u64>(works[i].piece.size, seen);
            for (const auto& r : works[i].regions) code += r.size;
            p.code |= !works[i].regions.empty();
        }
        p.last = i;
        if (shaped) agree_on_row(works.subspan(p.first, p.last - p.first));
        // crumbs of what is packed already
        if (look == Look::random && size < 4 * kCell)
            p.fate = Fate::dense;
        else if (look == Look::random || shaped || (code * 8 <= checked && size >= least))
            p.asked = true;
        // Too little for a close look, but strong coding may be wasted on it: that shows quickly.
        else if (effort == lz::Effort::quick && least != kNever && code * 8 <= checked)
            p.asked = p.small = true;
        if (p.asked) asked.push_back(parties.size());
        parties.push_back(p);
    }
    if (certain) certain(parties);
    std::vector<Trial> trials(asked.size());
    // Calls f(work, sample, space, trial) for a question.
    const auto answer = [&](usize k, auto&& f) {
        job.check();
        FURL_SPAN("trial");
        const Party& p = parties[asked[k]];
        const Work& w = works[(p.first + p.last) / 2];
        auto arena = arenas.take();
        const memory::Arena::Use use(*arena);
        Buffer<u8> room;
        const ByteSpan bytes = sample(w, room);
        TrialSpace space;
        f(w, bytes, space, trials[k]);
    };
    const auto shape_of = [](const Work& w) { return w.shape ? &*w.shape : nullptr; };
    if (effort != lz::Effort::quick) {
        job.pool.each(asked.size(), Priority::urgent, [&](usize k) {
            answer(k, [&](const Work& w, ByteSpan bytes, TrialSpace& space, Trial& t) {
                t = try_middle(bytes, w.shape ? kShapeTrial : kTrial, shape_of(w), effort, space);
            });
        });
    } else {
        // Everything else may have to wait for this, so all ways are tried side by side, the slowest first.
        enum Try : u8 { sorting, numbers, matches };
        std::vector<std::pair<Try, usize>> list;
        for (const Try way : {sorting, numbers, matches})
            for (usize k = 0; k < asked.size(); ++k) {
                const Party& p = parties[asked[k]];
                const Work& middle = works[(p.first + p.last) / 2];
                if (way == matches ||
                    (way == sorting && middle.look != Look::random && !middle.dense && !p.small) ||
                    (way == numbers && middle.shape))
                    list.emplace_back(way, k);
            }
        for (Trial& t : trials) t.raw = t.sorted = t.matched = t.predicted = kTrial;
        job.pool.each(list.size(), Priority::urgent, [&](usize i) {
            const auto [way, k] = list[i];
            const bool small = parties[asked[k]].small;
            answer(k, [&](const Work& w, ByteSpan bytes, TrialSpace& space, Trial& t) {
                if (small) bytes = bytes.first(std::min(bytes.size(), kTrial / 4));
                (way == sorting   ? t.sorted
                 : way == numbers ? t.predicted
                                  : t.matched) =
                    (way == sorting ? try_sorting(bytes, space)
                     : way == numbers
                         ? try_numbers(bytes, *w.shape, space)
                         : try_matches(bytes, w.look == Look::random || w.dense || small, space)) *
                    kTrial / bytes.size();
            });
        });
        for (Trial& t : trials) t.hopeless = std::min({t.sorted, t.matched, t.predicted}) * 100 > t.raw * 98;
    }
    const auto has_code = [&](usize k) { return k < parties.size() && parties[k].code; };
    for (usize k = 0; k < asked.size(); ++k) {
        const usize i = asked[k];
        Party& p = parties[i];
        const Lane lane = trials[k].verdict(has_code(i - 1) || has_code(i) || has_code(i + 1));
        p.fate = lane == Lane::samples                    ? Fate::samples
                 : lane == Lane::table && least != kNever ? Fate::table
                                                          : Fate::matched;
        // a sample does not show what repeats at a distance
        const bool repeating = repeats_much(works.subspan(p.first, p.last - p.first));
        if (trials[k].hopeless && !repeating)
            p.fate = works[p.first].look == Look::random ? Fate::stored : Fate::dense;
        // photographs and the like: strong coding takes many times as long and gains a percent at most
        else if (effort == lz::Effort::quick && p.fate == Fate::matched &&
                 trials[k].matched * 10 > trials[k].raw * 9)
            p.fate = Fate::dense;
        p.percent = static_cast<u8>(std::min({trials[k].sorted, trials[k].matched, trials[k].predicted}) *
                                    100 / std::max<u64>(trials[k].raw, 1));
    }
    return parties;
}

// ---- payloads

Block Pieces::finish(Codec codec, Lane lane, std::vector<Piece> pieces, const Buffer<u8>& payload) {
    Block b;
    b.codec = codec;
    b.lane = lane;
    b.size = static_cast<u32>(payload.size());
    b.check = static_cast<u32>(hash_leaf({payload.data(), payload.size()}));
    b.pieces = std::move(pieces);
    return b;
}

namespace {
FURL_INLINE u8* append(u8* to, ByteSpan what) noexcept {
    if (!what.empty()) std::memcpy(to, what.data(), what.size());
    return to + what.size();
}
}  // namespace

u32 lanes_for(usize symbols) noexcept {
    return static_cast<u32>(std::clamp<usize>(symbols >> 14, 1, bwt::kMaxLanes));
}

// Symbols, lanes, starts, number of parts, their sizes, parts.
Buffer<u8> sorted_payload(ByteSpan symbols, std::span<const u32> starts, std::span<const ByteSpan> parts) {
    const auto plain = [&](usize k) {
        const usize a = part_begin(symbols.size(), k, parts.size()),
                    b = part_begin(symbols.size(), k + 1, parts.size());
        return symbols.subspan(a, b - a);
    };
    ByteWriter head;
    head.number(symbols.size());
    head.number(starts.size());
    for (const u32 start : starts)
        for (int i = 0; i < 4; ++i) head.byte(start >> (8 * i) & 0xff);
    head.number(parts.size());
    usize size = 0;
    for (usize k = 0; k < parts.size(); ++k) {
        head.number(parts[k].size());
        size += parts[k].empty() ? plain(k).size() : parts[k].size();
    }
    const memory::Arena::Outside lasting;
    Buffer<u8> payload(head.size() + size);
    u8* to = append(payload.data(), head.data());
    for (usize k = 0; k < parts.size(); ++k) to = append(to, parts[k].empty() ? plain(k) : parts[k]);
    return payload;
}

Buffer<u8> matched_payload(ByteSpan content, ByteSpan coded, const ByteWriter& sides) {
    ByteWriter head;
    head.number(coded.size());
    const ByteSpan body = coded.empty() ? content : coded;
    const memory::Arena::Outside lasting;
    Buffer<u8> payload(head.size() + body.size() + sides.size());
    append(append(append(payload.data(), head.data()), body), sides.data());
    return payload;
}

Buffer<u8> samples_payload(const samples::Shape& s, ByteSpan coded) {
    ByteWriter head;
    head.byte((s.width - 1u) | s.big << 1 | s.negative << 2 | (s.channels - 1u) << 3);
    head.number(s.row);
    head.number(s.skip);
    const memory::Arena::Outside lasting;
    Buffer<u8> payload(head.size() + coded.size());
    append(append(payload.data(), head.data()), coded);
    return payload;
}

// ---- words

text::Dictionary choose_words(ByteSpan raw, const Survey& survey, const Job& job) {
    u64 total = 0;
    for (const Survey::Cell& c : survey.cells())
        if (is_text(c.look)) total += c.size;
    const u32 every = total > (u64{64} << 20) ? 8 : total > (u64{8} << 20) ? 4 : 1;
    struct Sample {
        ByteSpan bytes;
        Look look;
        bool wide;
    };
    std::vector<Sample> samples;
    usize seen = 0;
    for (const Survey::Cell& c : survey.cells()) {
        if (!is_text(c.look)) continue;
        for (usize at = 0; at < c.size; at += Survey::kSample)
            if (seen++ % every == 0)
                samples.push_back(
                    {raw.subspan(static_cast<usize>(c.offset) + at, std::min(c.size - at, Survey::kSample)),
                     c.look, c.wide});
    }
    constexpr usize kBatch = 128;
    std::vector<text::WordCounter> counts((samples.size() + kBatch - 1) / kBatch);
    job.pool.each(counts.size(), Priority::urgent, [&](usize b) {
        job.check();
        FURL_SPAN("count");
        for (usize i = b * kBatch; i < std::min(samples.size(), (b + 1) * kBatch); ++i)
            count_words(samples[i].bytes, samples[i].look, samples[i].wide, counts[b]);
    });
    FURL_SPAN("dictionary");
    return text::Dictionary::build(counts, every, least_count(total), job.pool);
}

void put_dictionary(const text::Dictionary& words, Sequence& sequence) {
    sequence.expect(Sequence::dictionary, words.empty() ? 0 : 1);
    if (words.empty()) return;
    std::vector<u8> plain;
    words.serialize(plain);
    const std::vector<u8> packed = pack_small(plain);
    Buffer<u8> payload(packed.size());
    std::memcpy(payload.data(), packed.data(), packed.size());
    Block block = Pieces::finish(Codec::dictionary, Lane::text, {}, payload);
    sequence.put(Sequence::dictionary, 0, std::move(block), std::move(payload));
}

}  // namespace furl::archive
