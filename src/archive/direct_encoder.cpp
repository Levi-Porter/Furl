// The direct way to pack a group, for the levels where time counts.
//
// A short look at samples tells everything that one block has to know of the others. Then every block is a
// single task, from the file or the group's memory to the finished payload. What a task works on stays in its
// cache, no thread waits for another one, and the longest tasks come first, so that all threads run out of
// work at about the same time.
#include <algorithm>
#include <numeric>
#include <stdexcept>
#include <thread>

#include "archive/pieces.hpp"
#include "codec/bwt/bwt.hpp"
#include "codec/lz/lz.hpp"
#include "codec/quick/quick.hpp"
#include "codec/runs/run_coder.hpp"
#include "codec/text/lzp.hpp"
#include "codec/text/wide.hpp"
#include "core/hash.hpp"
#include "core/trace.hpp"

namespace furl::archive {
namespace {

constexpr usize M = usize{1} << 20;

struct Manner {
    // Bytes of text and of tables that are sorted together. 0: that is left to the quick codec.
    usize text, table;
    bool strong;  // programs get the LZ codec, with the search of the quick one
};
[[nodiscard]] Manner manner_of(Level level) noexcept {
    return level == Level::fast ? Manner{0, 0, false} : Manner{2 * M, 2 * M, true};
}

inline constexpr u32 kShortestRepeat = text::kLzpShortest;  // taken out before sorting
inline constexpr usize kSortedPart = M * 3 / 4;             // symbols coded in one go

enum class Way : u8 { sorted, strong, quick, samples, stored };

// A block to be made of neighbouring pieces.
struct Task {
    Way way;
    Lane lane;
    usize first, last;
    u64 size = 0;
    u64 left = 0;  // so much is probably going to be left of it
    u64 code = 0;  // and so much of it is machine code
    // About how many nanoseconds it takes. What does not shrink takes longer, and so does code, because of
    // the filter.
    [[nodiscard]] u64 cost() const noexcept {
        constexpr u64 kRead[] = {20, 5, 8, 12, 1}, kWritten[] = {40, 28, 0, 35, 0}, kFilter = 10;
        return size * kRead[static_cast<usize>(way)] + left * kWritten[static_cast<usize>(way)] +
               code * kFilter;
    }
};

// Blocks to be made, and the pieces they consist of.
struct Plan {
    std::vector<Work> works{};
    std::vector<Task> tasks{};
    std::vector<usize> places{};  // of the blocks in the archive

    // Puts neighbouring pieces into blocks of at most `most` bytes.
    void add_blocks(Way way, Lane lane, usize first, usize last, u64 most) {
        const usize begin = tasks.size();
        for (usize i = first; i < last; ++i) {
            const u64 size = works[i].piece.size;
            if (tasks.size() == begin || tasks.back().size + size > most) tasks.push_back({way, lane, i, i});
            tasks.back().last = i + 1;
            tasks.back().size += size;
            tasks.back().left += size * works[i].percent / 100;
            u64 code = 0;
            for (const exe::Region& r : works[i].regions) code += r.size;
            tasks.back().code += size * code / std::max<u64>(1, std::min<u64>(size, kTrial));
        }
    }

    // The longest tasks come first. In the archive the blocks lie as they will probably be ready, so that few
    // of them have to wait for others in memory. That is worked out for a certain number of threads, whatever
    // there are: the archive must not depend on it.
    void put_in_order() {
        std::ranges::stable_sort(tasks, std::greater{}, &Task::cost);
        constexpr usize kThreads = 32;
        std::array<u64, kThreads> busy{};
        std::vector<u64> ends;
        for (const Task& t : tasks) ends.push_back(*std::ranges::min_element(busy) += t.cost());
        std::vector<usize> order(tasks.size());
        std::iota(order.begin(), order.end(), usize{0});
        std::ranges::stable_sort(order, {}, [&](usize i) { return ends[i]; });
        places.resize(tasks.size());
        for (usize i = 0; i < order.size(); ++i) places[order[i]] = i;
    }
};

struct Direct {
    const Pieces& p;
    const RawGroup& from;
    const Manner manner;
    Stock<memory::Arena>& arenas;
    text::Dictionary words{};
    struct Filter {
        exe::Encoder encoder;
        std::vector<u8> main, side;
    };
    mutable Stock<Filter> filters{};
    // Blocks and checksums that nobody has begun yet. How many there are is only known after a while.
    static constexpr i64 kUnknown = i64{1} << 40;
    std::atomic<i64> to_begin{kUnknown};
    std::atomic<bool> told{false};

    // Copies a stretch of live data out of the file.
    void copy(u64 offset, usize size, u8* to) const {
        p.live.each(offset, size, [&](u64 at, u64 n) {
            from.read(at, to, static_cast<usize>(n));
            to += n;
        });
    }
    // The bytes of a stretch of live data: where they lie or in `room`.
    [[nodiscard]] ByteSpan bring(u64 offset, usize size, Buffer<u8>& room) const {
        if (!from.read) return p.live.view(p.raw.data(), offset, size, room);
        room.resize(size + kSlack);
        copy(offset, size, room.data());
        std::memset(room.data() + size, 0, kSlack);
        return {room.data(), size};
    }

    // ---- decisions

    // If the group lies in one file, pieces end where the leaves of its checksum do: whoever reads one then
    // has all it takes to make the checksum as well.
    void cut(const Extent& e, usize size, std::vector<Work>& out) const {
        if (p.files.size() != 1) return Pieces::cut(e, size, out, true);
        const usize step = std::min(size, kHashLeaf);
        for (u64 at = e.offset, end = e.offset + e.size; at < end;) {
            const u64 border = p.live.live_at((p.live.raw_at(at) / step + 1) * step);
            const u64 stop = std::clamp(border, at + 1, end);
            Extent part = e;
            part.offset = at;
            part.size = stop - at;
            part.prose = e.prose * 4 > e.size * 3 ? part.size : 0;
            Pieces::cut(part, size, out, true);
            at = stop;
        }
    }

    [[nodiscard]] Plan plan_text(const std::vector<Extent>& extents, const Survey& survey) const {
        Plan plan;
        u64 total = 0;
        for (const Extent& e : extents) total += e.size;
        const bool sorted = manner.text != 0;
        // small amounts are cut finer, so that many threads have something to do
        const usize block = sorted ? static_cast<usize>(std::clamp<u64>(total / 8, 3 * M / 2, manner.text))
                                   : quick::kMaxBlock;
        for (const Extent& e : extents) cut(e, std::min(M, block / 2), plan.works);
        p.look_closer(plan.works, survey);
        plan.add_blocks(sorted ? Way::sorted : Way::quick, Lane::text, 0, plan.works.size(), block);
        return plan;
    }

    // If there is a `certain`, it gets the blocks for which no sample has to be tried, before that is done
    // for the others.
    [[nodiscard]] Plan plan_binary(const std::vector<Extent>& extents, const Survey& survey,
                                   const std::function<void(Plan)>& certain) {
        std::vector<Work> works;
        // The less there is, the finer it is cut: no block may take longer than all others together do with
        // many threads.
        const usize step = p.raw.size() < 64 * M ? M / 2 : M;
        static_assert(quick::kMaxBlock == M);
        for (const Extent& e : p.end_at_files(extents)) cut(e, step, works);
        p.look_closer(works, survey);
        // A sample from the middle of every piece. It begins at a multiple of 64, so that numbers begin at
        // the same places as counted from the beginning of the piece.
        const auto place = [](const Work& w) {
            return w.piece.size > kTrial ? (w.piece.size - static_cast<u32>(kTrial)) / 2 & ~63u : 0;
        };
        const Pieces::Sample sample = [&](const Work& w, Buffer<u8>& room) {
            return p.live.view(p.raw.data(), w.piece.offset + place(w), std::min<usize>(w.piece.size, kTrial),
                               room);
        };
        p.job.pool.each(works.size(), Priority::urgent, [&](usize i) {
            Work& w = works[i];
            if (w.look == Look::random) return;
            p.job.check();
            FURL_SPAN("find code");
            thread_local Buffer<u8> room;
            const ByteSpan bytes = sample(w, room);
            Pieces::find_code(bytes, p.place_in_file(w.piece) + place(w), w.regions);
            samples::Shape shape;
            if (w.regions.empty() && samples::guess(bytes, shape)) w.shape = shape;
        });
        u64 total = 0;
        for (const Work& w : works) total += w.piece.size;
        const u64 most_sorted = std::clamp<u64>(total / 64, step, std::max<u64>(manner.table, step));
        // What follows each other and is of the same kind shares blocks.
        using Party = Pieces::Party;
        const auto arrange = [&](std::span<const Party> parties, auto&& belongs) {
            using enum Pieces::Fate;
            Plan plan;
            Way way{};
            Lane lane{};
            usize first = 0;
            const auto close = [&] {
                plan.add_blocks(way, lane, first, plan.works.size(),
                                way == Way::sorted    ? most_sorted
                                : way == Way::stored  ? 4 * M
                                : way == Way::samples ? 1
                                                      : quick::kMaxBlock);
                first = plan.works.size();
            };
            for (const Party& x : parties) {
                if (!belongs(x)) continue;
                const Way now = x.fate == samples  ? Way::samples
                                : x.fate == table  ? Way::sorted
                                : x.fate == dense  ? Way::quick
                                : x.fate == stored ? Way::stored
                                : manner.strong    ? Way::strong
                                                   : Way::quick;
                const Lane into = x.fate == samples   ? Lane::samples
                                  : x.fate == table   ? Lane::table
                                  : x.fate == matched ? Lane::code
                                                      : Lane::stored;
                if (now != way || into != lane) close();
                way = now;
                lane = into;
                for (usize i = x.first; i < x.last; ++i) {
                    works[i].percent = x.percent;
                    plan.works.push_back(std::move(works[i]));
                }
            }
            close();
            return plan;
        };
        const auto early = [&](std::span<const Party> x) {
            if (certain) certain(arrange(x, [](const Party& y) { return !y.asked; }));
        };
        return arrange(p.decide(works, sample, kTrial, manner.table ? M : Pieces::kNever, lz::Effort::quick,
                                arenas, early),
                       [&](const Party& y) { return y.asked || !certain; });
    }

    // ---- work

    // The bytes of a piece, in memory of its own or not. Makes its checksum as well, if it is that kind of
    // piece.
    [[nodiscard]] ByteSpan open(const Work& w, Buffer<u8>& room) const {
        // Memory that nobody keeps may be there or not: better to notice that every time.
        if (!from.read && !w.owner.use_count()) throw std::logic_error("nobody keeps the group's memory");
        if (w.leaf == Work::kNoLeaf) return bring(w.piece.offset, w.piece.size, room);
        const u64 at = u64{w.leaf} * kHashLeaf;
        const usize size = static_cast<usize>(std::min<u64>(kHashLeaf, p.raw.size() - at));
        room.resize(size + kSlack);
        from.read(at, room.data(), size);
        std::memset(room.data() + size, 0, kSlack);
        from.leaves[w.leaf] = hash_leaf({room.data(), size});
        return {room.data() + (p.live.raw_at(w.piece.offset) - at), w.piece.size};
    }
    // Nobody needs the group's memory for these pieces any more. The next group may be waiting for it.
    static void let_go(std::span<Work> own) noexcept {
        for (Work& w : own) w.owner.reset();
    }
    // Text in UTF-16 becomes UTF-8.
    [[nodiscard]] static ByteSpan narrowed(Work& w, ByteSpan bytes, Buffer<u8>& room) {
        if (!w.wide) return bytes;
        FURL_SPAN("narrow");
        std::vector<u32> runs;
        room.resize(text::narrow_bound(bytes.size()) + kSlack);
        const usize size = text::narrow(bytes, room.data(), runs);
        if (!size) return bytes;
        w.piece.transform |= kNarrow;
        w.piece.narrow = static_cast<u32>(size);
        return {room.data(), size};
    }

    // To be called by every task, with 1. Tells whoever is waiting for it that the group is nearly done.
    void begin(i64 tasks) {
        const i64 left = to_begin.fetch_sub(tasks) - tasks;
        if (left > 2 * i64{p.job.pool.size()} || !from.nearly_done || told.exchange(true)) return;
        from.nearly_done();
    }
    void make(Plan& plan, usize number, Sequence::Slot slot) {
        begin(1);
        p.job.check();
        const Task& t = plan.tasks[number];
        const std::span<Work> own = std::span(plan.works).subspan(t.first, t.last - t.first);
        Buffer<u8> payload;
        Codec codec{};
        {
            auto arena = arenas.take();
            const memory::Arena::Use use(*arena);
            switch (t.way) {
                case Way::sorted:
                    payload = sort(t, own);
                    codec = Codec::sorted;
                    break;
                case Way::strong:
                case Way::quick:
                    payload = match(t, own);
                    codec = t.way == Way::strong ? Codec::lz : Codec::quick;
                    break;
                case Way::samples:
                    payload = predict(own.front());
                    codec = Codec::samples;
                    break;
                case Way::stored:
                    payload = store_as_it_is(t, own);
                    codec = Codec::stored;
                    break;
            }
        }
        std::vector<Piece> pieces;
        for (const Work& w : own) pieces.push_back(w.piece);
        Block block = Pieces::finish(codec, t.lane, std::move(pieces), payload);
        p.job.bytes_done += t.size;
        p.sequence.put(slot, plan.places[number], std::move(block), std::move(payload));
    }

    // Memory is taken and given back like plates from a pile, so that every step works on what the one before
    // has left in the cache.
    [[nodiscard]] Buffer<u8> sort(const Task& t, std::span<Work> own) const {
        usize room = 0;
        for (const Work& w : own) room += text::lzp_bound(w.piece.size);
        Buffer<u8> plain(room + kSlack);
        const usize n = prepare_to_sort(t, own, plain.data());
        std::memset(plain.data() + n, 0, kSlack);
        Buffer<u8> sorted(n + kSlack);
        std::array<u32, bwt::kMaxLanes> starts{};
        const u32 lanes = lanes_for(n);
        {
            FURL_SPAN("sort");
            bwt::Workspace space;
            bwt::forward(plain.data(), n, sorted.data(), starts.data(), lanes, space);
        }
        p.job.check();
        FURL_SPAN("runs");
        const usize parts = std::max<usize>(1, (n + kSortedPart / 2) / kSortedPart);
        std::vector<ByteSpan> coded(parts);
        Buffer<u8> out(runs::bound(n) + parts * 1024);
        runs::Workspace space;
        u8* to = out.data();
        for (usize k = 0; k < parts; ++k) {
            const usize a = part_begin(n, k, parts), b = part_begin(n, k + 1, parts);
            const usize size = runs::encode(sorted.data() + a, b - a, to, space);
            if (size == 0 || size >= b - a) continue;  // goes out as it is
            coded[k] = {to, size};
            to += size;
        }
        return sorted_payload({sorted.data(), n}, {starts.data(), lanes}, coded);
    }
    // Puts the pieces one behind the other, with words replaced and repeats taken out. Returns the size.
    [[nodiscard]] usize prepare_to_sort(const Task& t, std::span<Work> own, u8* to) const {
        Buffer<u8> raw, tokens;
        text::LzpWorkspace repeats;
        const u8* const begin = to;
        for (Work& w : own) {
            ByteSpan now = open(w, raw);
            if (t.lane == Lane::table) {
                // what precedes a value says more about it than what follows
                tokens.resize(now.size() + kSlack);
                std::ranges::reverse_copy(now, tokens.data());
                std::memset(tokens.data() + now.size(), 0, kSlack);
                now = {tokens.data(), now.size()};
                w.piece.transform |= kReversed;
            } else {
                Buffer<u8> narrow;
                now = narrowed(w, now, narrow);
                FURL_SPAN("words");
                tokens.resize(text::Dictionary::bound(now.size()) + kSlack);
                usize size = words.empty() ? now.size() : words.encode(now, w.separators, tokens.data());
                if (size < now.size()) {
                    w.piece.transform |= kWords;
                    now = {tokens.data(), size};
                } else if (narrow.size()) {  // which ends here
                    std::memcpy(tokens.data(), now.data(), now.size() + kSlack);
                    now = {tokens.data(), now.size()};
                }
            }
            FURL_SPAN("repeats");
            usize size = text::lzp_encode(now.data(), now.size(), kShortestRepeat, to, repeats, true);
            if (size + size / 256 < now.size()) {
                w.piece.transform |= kRepeats;
            } else {
                size = now.size();
                std::memcpy(to, now.data(), size);
            }
            w.piece.coded = static_cast<u32>(size);
            to += size;
        }
        let_go(own);
        return static_cast<usize>(to - begin);
    }

    [[nodiscard]] Buffer<u8> match(const Task& t, std::span<Work> own) const {
        usize room = 0, n = 0;
        // replaced words may take more than there was, until that is noticed
        for (const Work& w : own)
            room = std::max(room, n + text::Dictionary::bound(w.piece.size)), n += w.piece.size;
        Buffer<u8> plain(room + kSlack);
        ByteWriter sides;
        n = prepare_to_match(t, own, plain.data(), sides);
        std::memset(plain.data() + n, 0, kSlack);
        const bool strong = t.way == Way::strong;
        FURL_SPAN("matches");
        Buffer<u8> coded((strong ? lz::bound(n) : quick::bound(n)) + kSlack);
        usize packed;
        if (strong) {
            lz::Workspace space;
            packed = lz::encode(plain.data(), 0, n, {}, lz::Effort::quick, coded.data(), space);
        } else {
            quick::Workspace space;
            packed = quick::encode(plain.data(), n, coded.data(), space);
        }
        return matched_payload({plain.data(), n}, {coded.data(), packed}, sides);
    }
    [[nodiscard]] usize prepare_to_match(const Task& t, std::span<Work> own, u8* to,
                                         ByteWriter& sides) const {
        Buffer<u8> raw, narrow;
        const u8* const begin = to;
        for (Work& w : own) {
            const ByteSpan now = narrowed(w, open(w, raw), narrow);
            usize size = now.size();
            bool there = false;  // whether `to` has it already
            if (t.lane == Lane::text && !words.empty()) {
                FURL_SPAN("words");
                if (const usize k = words.encode(now, w.separators, to); k < size) {
                    size = k;
                    w.piece.transform |= kWords;
                    there = true;
                }
            } else if (t.lane == Lane::code) {
                {
                    FURL_SPAN("find code");
                    Pieces::find_code(now, p.place_in_file(w.piece), w.regions);
                }
                if (!w.regions.empty()) {
                    FURL_SPAN("filter");
                    auto filter = filters.take();
                    filter->encoder.encode(now, w.regions, filter->main, filter->side);
                    size = filter->main.size();  // never more than the data was
                    std::memcpy(to, filter->main.data(), size);
                    w.piece.transform = kCode;
                    there = true;
                    sides.sized(filter->side);
                }
            }
            if (!there) std::memcpy(to, now.data(), size);
            w.piece.coded = static_cast<u32>(size);
            to += size;
        }
        let_go(own);
        return static_cast<usize>(to - begin);
    }

    [[nodiscard]] Buffer<u8> predict(Work& w) const {
        Buffer<u8> raw;
        const ByteSpan bytes = open(w, raw);
        FURL_SPAN("samples");
        // The sample was taken somewhere in the middle: where the first number begins shows here. What the
        // pieces have agreed on stays.
        samples::Shape shape = *w.shape, here;
        if (samples::guess(bytes, here) && here.width == shape.width && here.channels == shape.channels &&
            here.big == shape.big) {
            shape.skip = here.skip;
            if (!shape.row) shape.row = here.row;
        }
        Buffer<u8> coded(samples::bound(bytes.size()));
        samples::Workspace space;
        const usize size = samples::encode(bytes.data(), bytes.size(), shape, coded.data(), space);
        if (size == 0) throw std::runtime_error("samples");  // bound() holds for any input
        let_go({&w, 1});
        w.piece.coded = w.piece.size;
        return samples_payload(shape, {coded.data(), size});
    }

    [[nodiscard]] Buffer<u8> store_as_it_is(const Task& t, std::span<Work> own) const {
        FURL_SPAN("stored");
        const memory::Arena::Outside lasting;
        Buffer<u8> payload(static_cast<usize>(t.size)), room;
        u8* to = payload.data();
        for (Work& w : own) {
            w.piece.coded = w.piece.size;
            if (from.read && w.leaf == Work::kNoLeaf)
                copy(w.piece.offset, w.piece.size, to);
            else
                std::memcpy(to, open(w, room).data(), w.piece.size);
            to += w.piece.size;
        }
        let_go(own);
        return payload;
    }

    // ---- checksums of what comes from a file
    // --------------------------------------------------------------------------------------

    // Finds a piece in every leaf that has none yet: whoever reads that one reads the rest of the leaf as
    // well. `least`: how much of the leaf the piece must have.
    void assign_leaves(std::vector<Work>& works, u64 least, std::vector<char>& done) const {
        struct Best {
            usize work = 0;
            u32 size = 0;
        };
        std::vector<Best> best(done.size());
        for (usize i = 0; i < works.size() && !done.empty(); ++i) {
            const Piece& x = works[i].piece;
            const u64 begin = p.live.raw_at(x.offset), last = p.live.raw_at(x.offset + x.size - 1);
            const usize leaf = static_cast<usize>(begin / kHashLeaf);
            // it has to lie there in one piece
            if (last - begin != x.size - 1u || last / kHashLeaf != leaf) continue;
            if (x.size > best[leaf].size) best[leaf] = {i, x.size};
        }
        for (usize leaf = 0; leaf < done.size(); ++leaf) {
            if (done[leaf] || best[leaf].size == 0 || best[leaf].size < least) continue;
            works[best[leaf].work].leaf = static_cast<u32>(leaf);
            done[leaf] = true;
        }
    }
    void hash(usize leaf) {
        begin(1);
        FURL_SPAN("hash");
        const u64 at = u64{leaf} * kHashLeaf;
        const usize size = static_cast<usize>(std::min<u64>(kHashLeaf, p.raw.size() - at));
        auto arena = arenas.take();
        const memory::Arena::Use use(*arena);
        Buffer<u8> raw(kHashLeaf + kSlack);
        from.read(at, raw.data(), size);
        from.leaves[leaf] = hash_leaf({raw.data(), size});
    }

    // ---- everything together
    // --------------------------------------------------------------------------------------------------

    // Makes some checksums and then the blocks of a plan, the longest first.
    void carry_out(Plan plan, Sequence::Slot slot, Priority priority, std::shared_ptr<const void> owner,
                   std::span<const usize> leaves = {}) {
        plan.put_in_order();
        const usize blocks = plan.tasks.size();
        p.sequence.expect(slot, blocks);

        // from here on only the pieces that still need the group's memory keep it
        for (Work& w : plan.works) w.owner = owner;
        owner.reset();
        p.job.pool.each_apart(blocks + leaves.size(), priority, [&](usize i) {
            i < leaves.size() ? hash(leaves[i]) : make(plan, i - leaves.size(), slot);
        });
    }

    void run(const Survey& survey, std::shared_ptr<const void> owner, std::shared_ptr<const void> view,
             Aside<text::Dictionary>& dictionary) {
        arenas.expect(1 << 20);  // so that none is given up before it is known how many it takes
        std::vector<Extent> binary, plain;
        u64 amount = 0;
        for (const Extent& e : p.extents(survey)) {
            (is_text(e.look) ? plain : binary).push_back(e);
            if (is_text(e.look)) amount += e.size;
        }
        const bool little = manner.strong && from.alone && amount && amount <= patience.text;
        // What had to be tried first goes before the rest, because it is worked on before the rest as well.
        constexpr Sequence::Slot kTried = Sequence::table, kCertain = Sequence::code;
        for (int s = 0; s < Sequence::kSlots; ++s)
            if (s != Sequence::dictionary && s != Sequence::text && s != kTried && s != kCertain &&
                (s != Sequence::matched_text || !little))
                p.sequence.expect(static_cast<Sequence::Slot>(s), 0);
        Plan text;
        if (little) {
            for (const Extent& e : plain)
                cut(e, static_cast<usize>(std::clamp<u64>(amount / 32, M / 2, M)), text.works);
            p.look_closer(text.works, survey);
        } else {
            text = plan_text(plain, survey);
        }
        std::vector<char> done(from.leaves.size());
        assign_leaves(text.works, kHashLeaf / 2, done);
        usize blocks = text.tasks.size();
        std::exception_ptr errors[3];
        {
            // Text takes longest, so it goes before everything else as soon as its words are known.
            const std::jthread aside([&, owner]() mutable {
                guard(errors[0], [&] {
                    words = dictionary.get();
                    const std::jthread other(
                        [&] { guard(errors[1], [&] { put_dictionary(words, p.sequence); }); });
                    if (!little)
                        return carry_out(std::move(text), Sequence::text, Priority::high, std::move(owner));
                    for (Work& w : text.works) w.owner = owner;
                    owner.reset();
                    encode_little_text(p, std::move(text.works), words, [this](Work& w) {
                        w.data = open(w, w.own);
                        if (w.own.size()) w.owner.reset();
                    });
                });
            });
            // Without text, most threads would have to wait while samples are tried. But programs need no
            // trial, so they can begin.
            std::jthread early;
            const auto begin_early = [&](Plan plan) {
                if (plan.tasks.empty()) return p.sequence.expect(kCertain, 0);
                assign_leaves(plan.works, 0, done);
                blocks += plan.tasks.size();
                filters.expect(plan.tasks.size());
                early = std::jthread([&, plan = std::move(plan), owner]() mutable {
                    guard(errors[2],
                          [&] { carry_out(std::move(plan), kCertain, Priority::normal, std::move(owner)); });
                });
            };
            const bool gap = text.tasks.empty();
            if (!gap) p.sequence.expect(kCertain, 0);
            Plan others = plan_binary(binary, survey, gap ? std::function<void(Plan)>(begin_early) : nullptr);
            view.reset();
            assign_leaves(others.works, 0, done);
            std::vector<usize> leaves;
            for (usize i = 0; i < done.size(); ++i)
                if (!done[i]) leaves.push_back(i);
            // Whoever finds nothing more to do gives its memory back. If that was left to the end, one thread
            // would have to do it for all of them.
            begin(kUnknown - static_cast<i64>(blocks + others.tasks.size() + leaves.size()));
            if (from.last) arenas.expect_at_most(static_cast<usize>(std::max<i64>(0, to_begin)));
            filters.expect(others.tasks.size());
            carry_out(std::move(others), kTried, gap ? Priority::high : Priority::normal, std::move(owner),
                      leaves);
        }
        for (const auto& e : errors)
            if (e) std::rethrow_exception(e);
    }
};

}  // namespace

void encode_directly(const Pieces& pieces, RawGroup from, const Survey& survey, Level level,
                     Aside<text::Dictionary>& words) {
    std::shared_ptr<const void> owner = std::move(from.owner), view = std::move(from.view);
    Direct{pieces, from, manner_of(level), *from.space}.run(survey, std::move(owner), std::move(view), words);
}

void encode_dense(const Pieces& pieces, std::vector<Work>& works, std::shared_ptr<const void> owner) {
    const RawGroup in_memory{};
    Plan plan;
    for (const Work& w : works)
        Pieces::cut({w.piece.offset, w.piece.size, w.look}, quick::kMaxBlock, plan.works, true);
    plan.add_blocks(Way::quick, Lane::stored, 0, plan.works.size(), quick::kMaxBlock);
    works.clear();
    Stock<memory::Arena> arenas;
    arenas.expect(plan.tasks.size());
    Direct{pieces, in_memory, manner_of(Level::fast), arenas}.carry_out(std::move(plan), Sequence::dense,
                                                                        Priority::normal, std::move(owner));
}

}  // namespace furl::archive
