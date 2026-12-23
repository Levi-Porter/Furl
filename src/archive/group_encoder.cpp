// How a group is packed: what repeats itself is taken out first, then one of the two ways takes over.
#include <algorithm>
#include <thread>

#include "archive/pieces.hpp"
#include "codec/bwt/bwt.hpp"
#include "codec/lz/lz.hpp"
#include "codec/runs/run_coder.hpp"
#include "core/trace.hpp"

namespace furl::archive {

Group encode_group(RawGroup from, std::span<const FilePart> files, const Survey& survey,
                   RepeatFinder* repeats, Level level, const Job& job, const BlockSink& sink) {
    const ByteSpan raw = from.bytes;
    Group group;
    group.raw_size = raw.size();
    Sequence sequence(group, sink, job.pool);
    u64 text = 0;
    for (const Survey::Cell& c : survey.cells())
        if (is_text(c.look)) text += c.size;
    // Nothing depends on both, so they share the time. Whoever counts keeps the data: after an error
    // elsewhere nobody else might need them any more.
    Aside<text::Dictionary> words([&, owner = from.owner] {
        if (from.words.empty())
            return level == Level::store ? text::Dictionary{} : choose_words(raw, survey, job);
        FURL_SPAN("dictionary");
        return text::Dictionary::build(from.words, survey.every(), least_count(text), job.pool);
    });
    RepeatFinder::Repeats found;
    const bool one_stream =
        from.thorough || (level == Level::balanced && from.alone && text <= patience.text);
    if (repeats)
        found = repeats->find(raw, survey, one_stream ? RepeatFinder::kOneStream : RepeatFinder::kSmallBlocks,
                              job.pool);
    const std::vector<Copy>& copies = found.copies;
    for (const Copy& c : copies) job.bytes_done += c.size;

    // Whatever is neither a file nor a copy was left empty and becomes a hole.
    group.copies = copies;
    u64 at = 0;
    const auto hole = [&](u64 end) {
        if (end <= at) return;
        const LiveMap covered(copies, raw.size());
        covered.each(covered.live_at(at), covered.live_at(end) - covered.live_at(at),
                     [&](u64 to, u64 n) { group.copies.push_back({to, to, n}); });
    };
    for (const FilePart& f : files) {
        hole(f.offset);
        at = std::max(at, f.offset + f.size);
    }
    hole(raw.size());
    std::ranges::sort(group.copies, {}, &Copy::to);

    const Pieces pieces{raw, files, LiveMap(group.copies, raw.size()), job, sequence, found.left};
    if (level == Level::store)
        store_all(pieces, from.scratch, std::move(from.owner));
    else if (from.thorough)
        encode_thoroughly(pieces, from.scratch, survey, level, words.get(), std::move(from.owner));
    else
        encode_directly(pieces, std::move(from), survey, level, words);
    return group;
}

std::vector<u8> pack_small(ByteSpan data) {
    std::vector<u8> best(data.begin(), data.end());
    best.insert(best.begin(), 0);
    if (data.size() < 16 || data.size() > bwt::kMaxBlock) return best;
    const usize n = data.size();
    Buffer<u8> in(n + kSlack), sorted(n + kSlack), out(std::max(runs::bound(n), lz::bound(n)) + kSlack);
    std::memcpy(in.data(), data.data(), n);
    std::memset(in.data() + n, 0, kSlack);
    const auto offer = [&](u32 method, u32 start, usize size) {
        if (size == 0) return;
        ByteWriter w;
        w.byte(method);
        w.number(n);
        if (method == 1) w.number(start);
        w.bytes({out.data(), size});
        if (w.size() < best.size()) best = std::move(w.data());
    };
    {
        bwt::Workspace space;
        runs::Workspace run_space;
        u32 start = 0;
        bwt::forward(in.data(), n, sorted.data(), &start, 1, space);
        offer(1, start, runs::encode(sorted.data(), n, out.data(), run_space));
    }
    if (n <= lz::kMaxBlock) {
        lz::Workspace space;
        offer(2, 0, lz::encode(in.data(), 0, n, {}, lz::Effort::normal, out.data(), space));
    }
    return best;
}

}  // namespace furl::archive
