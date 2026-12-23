#include <algorithm>
#include <functional>
#include <numeric>
#include <optional>
#include <thread>

#include "archive/pieces.hpp"
#include "codec/bwt/bwt.hpp"
#include "codec/lz/far.hpp"
#include "codec/runs/run_coder.hpp"
#include "codec/samples/samples.hpp"
#include "codec/text/lzp.hpp"
#include "codec/text/wide.hpp"
#include "core/trace.hpp"

namespace furl::archive {
namespace {

// How text is divided between sorting and LZ. A sample does not show what a block of several megabytes does
// for sorting, nor what LZ finds farther away. In prose the first counts more, elsewhere the second.
inline constexpr float kLzHandicap = 0.93f, kLzHandicapInProse = 1.04f;
// Pieces have words and phrases in common, which is only saved when they go the same way. So changing the way
// costs something, in bytes.
inline constexpr float kChangeOfWay = 25'000;

inline constexpr usize M = usize{1} << 20;
struct Tuning {
    usize text_block, table_block;   // symbols that are sorted together
    usize text_piece;                // text is transformed in pieces of this size
    usize code_piece;                // programs are filtered in pieces of this size
    usize least_lz_block, lz_block;  // and coded in blocks of about this size, the smaller the less there is
    usize sorted_part;               // symbols coded in one go, at least; twice as many at most
    u32 text_repeat, table_repeat;   // shortest repeats taken out before sorting
    lz::Effort effort;
    usize text_trial;  // how much of a piece of text is tried in different ways
};
inline constexpr Tuning kMaximum{16 * M, 4 * M, 2 * M, M, 4 * M, 4 * M, M, 192, 64, lz::Effort::thorough,
                                 2 * M};
// for the standard level, when time is not what counts most
inline constexpr Tuning kStandard{8 * M,     2 * M, M, M, M, 2 * M, M / 2, 192, 64, lz::Effort::normal,
                                  128 * 1024};

struct FilterSpace {
    exe::Encoder filter;
    std::vector<u8> main;
};

struct Coder : Pieces {
    const Tuning t;
    const bool scratch;                       // whether raw may be overwritten
    const std::function<void(Work&)> read{};  // brings the bytes of a piece if they do not lie in raw

    // working memory, shared by all lanes
    mutable Stock<bwt::Workspace> sort_space{};
    mutable Stock<runs::Workspace> run_space{};
    mutable Stock<text::LzpWorkspace> repeat_space{};
    mutable Stock<lz::Workspace> lz_space{};
    mutable Stock<TrialSpace> trial_space{};
    mutable Stock<samples::Workspace> samples_space{};
    mutable Stock<Buffer<u8>> buffers{};
    mutable Stock<FilterSpace> filter_space{};

    void open(Work& w) const {
        if (read) return read(w);
        w.data = live.view(raw.data(), w.piece.offset, w.piece.size, w.own);
        if (w.own.size()) w.owner.reset();
    }
    // Memory for a new version of a piece, no longer than the current one: right there if possible.
    [[nodiscard]] u8* room(Work& w, usize size) const {
        if (scratch || w.own.size()) return const_cast<u8*>(w.data.data());
        w.own.resize(size + kSlack);
        return w.own.data();
    }
    void replace(Work& w, const u8* with, usize size) const {
        u8* const to = room(w, size);
        std::memcpy(to, with, size);
        w.data = {to, size};
        if (w.own.size()) w.owner.reset();
    }

    // Text in UTF-16 becomes UTF-8.
    void make_narrow(Work& w) const {
        if (!w.wide) return;
        FURL_SPAN("narrow");
        thread_local std::vector<u32> runs;
        auto letters = buffers.take();
        letters->resize(text::narrow_bound(w.data.size()) + kSlack);
        const usize size = text::narrow(w.data, letters->data(), runs);
        if (!size) return;
        replace(w, letters->data(), size);
        w.piece.transform |= kNarrow;
        w.piece.narrow = static_cast<u32>(size);
    }

    // ---- sorted blocks
    // ---------------------------------------------------------------------------------------

    struct SortJob {
        std::vector<usize> works;
        usize symbols = 0;
        usize part = 0;  // symbols coded in one go
    };

    // Makes pieces ready to be sorted: tables are turned around, long repeats are taken out.
    void prepare_to_sort(std::vector<Work>& works, Lane lane) const {
        repeat_space.expect(works.size());
        buffers.expect(works.size());
        job.pool.each(works.size(), Priority::urgent, [&](usize i) {
            job.check();
            FURL_SPAN("repeats");
            Work& w = works[i];
            const usize size = w.data.size();
            if (lane == Lane::table) {
                // what precedes a value says more about it than what follows
                u8* const to = room(w, size);
                if (to == w.data.data()) {
                    std::reverse(to, to + size);
                } else {
                    std::ranges::reverse_copy(w.data, to);
                }
                w.data = {to, size};
                w.piece.transform |= kReversed;
            }
            auto rest = buffers.take();
            rest->resize(text::lzp_bound(size) + kSlack);
            const usize coded =
                text::lzp_encode(w.data.data(), size, lane == Lane::table ? t.table_repeat : t.text_repeat,
                                 rest->data(), *repeat_space.take());
            if (coded + coded / 256 < size) {
                replace(w, rest->data(), coded);
                w.piece.transform |= kRepeats;
            }
            w.piece.coded = static_cast<u32>(w.data.size());
        });
    }

    // Fills blocks with neighbouring pieces so that all come out about equally big.
    static std::vector<SortJob> pack(std::span<const Work> works, usize block, usize least_part) {
        u64 total = 0;
        for (const Work& w : works) total += w.data.size();
        const usize count = static_cast<usize>(
            std::max<u64>((total + block * 3 / 4) / block, (total + bwt::kMaxBlock - 1) / bwt::kMaxBlock));
        std::vector<SortJob> jobs;
        u64 done = 0;
        for (usize i = 0; i < works.size(); ++i) {
            const usize n = works[i].data.size();
            const usize target = static_cast<usize>((done + n / 2) * count / std::max<u64>(total, 1));
            if (jobs.empty() || (jobs.size() <= target && jobs.size() < count) ||
                jobs.back().symbols + n > bwt::kMaxBlock)
                jobs.emplace_back();
            jobs.back().works.push_back(i);
            jobs.back().symbols += n;
            // small amounts are cut finer, or a single thread would have to do all of it, in both directions
            jobs.back().part = static_cast<usize>(std::clamp<u64>(total / 32, least_part, 2 * least_part));
            done += n;
        }
        return jobs;
    }

    // Payload: symbols, lanes, starts, number of parts, their sizes, parts.
    std::pair<Block, Buffer<u8>> sort_and_code(const SortJob& s, std::vector<Work>& works, Lane lane,
                                               unsigned helpers) const {
        job.check();
        auto text = buffers.take(), sorted = buffers.take();
        text->resize(s.symbols + kSlack);
        std::vector<Piece> pieces;
        u64 bytes = 0;
        usize n = 0;
        {
            FURL_SPAN("join");
            for (const usize i : s.works) {
                Work& w = works[i];
                std::memcpy(text->data() + n, w.data.data(), w.data.size());
                n += w.data.size();
                bytes += w.piece.size;
                pieces.push_back(w.piece);
                w.release();
            }
        }
        std::memset(text->data() + n, 0, kSlack);
        sorted->resize(n + kSlack);
        const u32 lanes = lanes_for(n);
        std::array<u32, bwt::kMaxLanes> starts{};
        job.check();
        {
            auto space = sort_space.take();
            if (helpers < 2 || n < (usize{256} << 10)) {
                FURL_SPAN("sort");
                bwt::forward(text->data(), n, sorted->data(), starts.data(), lanes, *space);
            } else {
                bwt::ForwardJob sort(text->data(), n, sorted->data(), starts.data(), lanes, *space, helpers);
                job.pool.each(helpers, Priority::urgent, [&](usize) {
                    FURL_SPAN("sort");
                    sort.work();
                });
                sort.finish();
            }
        }
        const u8* const symbols = sorted->data();
        const usize parts = std::max<usize>(1, (n + s.part / 2) / s.part);
        std::vector<Buffer<u8>> coded(parts);
        run_space.expect(parts);
        job.pool.each(parts, Priority::urgent, [&](usize k) {
            job.check();
            const usize a = part_begin(n, k, parts), b = part_begin(n, k + 1, parts);
            FURL_SPAN("runs");
            auto space = run_space.take();
            coded[k].resize(runs::bound(b - a));
            // each part may read a little past its end, which is the next part or slack
            const usize size = runs::encode(symbols + a, b - a, coded[k].data(), *space);
            coded[k].resize(size && size < b - a ? size : 0);  // empty: goes out as it is
        });
        std::vector<ByteSpan> spans(parts);
        for (usize k = 0; k < parts; ++k) spans[k] = {coded[k].data(), coded[k].size()};
        Buffer<u8> payload = sorted_payload({symbols, n}, {starts.data(), lanes}, spans);
        Block block = finish(Codec::sorted, lane, std::move(pieces), payload);
        job.bytes_done += bytes;
        return {std::move(block), std::move(payload)};
    }

    void sort_all(std::vector<Work>& works, Lane lane) const {
        const Sequence::Slot slot = lane == Lane::table ? Sequence::table : Sequence::text;
        if (works.empty()) return sequence.expect(slot, 0);
        prepare_to_sort(works, lane);
        const std::vector<SortJob> jobs =
            pack(works, lane == Lane::table ? t.table_block : t.text_block, t.sorted_part);
        std::vector<usize> order(jobs.size());
        std::iota(order.begin(), order.end(), usize{0});
        std::ranges::sort(order, [&](usize a, usize b) { return jobs[a].symbols > jobs[b].symbols; });
        // A few threads for every block and fewer blocks at a time: less memory, which costs as much as the
        // sorting.
        const usize threads = job.pool.size(), teams = std::clamp<usize>(threads / 4, 1, jobs.size());
        const unsigned helpers = static_cast<unsigned>(std::clamp<usize>(threads / teams, 1, 8));
        sort_space.expect(jobs.size());
        buffers.expect(2 * jobs.size());
        sequence.expect(slot, jobs.size());
        std::atomic<usize> next{0};
        job.pool.each(teams, Priority::high, [&](usize) {
            for (usize i; (i = next.fetch_add(1)) < jobs.size();) {
                auto [block, payload] = sort_and_code(jobs[order[i]], works, lane, helpers);
                sequence.put(slot, order[i], std::move(block), std::move(payload));
            }
        });
    }

    // ---- text
    // ------------------------------------------------------------------------------------------------

    // What a piece of text takes, sorted or with LZ.
    struct Price {
        float sorted, matched;
    };
    // Which pieces go to LZ: the cheapest way through all of them.
    [[nodiscard]] static std::vector<char> choose_ways(std::span<const Price> prices) {
        // the lowest total up to here for both ways, and which way the piece before went then
        float sorted = 0, matched = 0;
        std::vector<std::array<char, 2>> before(prices.size());
        for (usize i = 0; i < prices.size(); ++i) {
            before[i] = {matched + kChangeOfWay < sorted, matched <= sorted + kChangeOfWay};
            const float s = std::min(sorted, matched + kChangeOfWay),
                        m = std::min(matched, sorted + kChangeOfWay);
            sorted = s + prices[i].sorted;
            matched = m + prices[i].matched;
        }
        std::vector<char> ways(prices.size());
        char way = matched < sorted;
        for (usize i = prices.size(); i-- > 0; way = before[i][static_cast<usize>(way)]) ways[i] = way;
        return ways;
    }

    // Judges by a sample from the middle of the piece. Both ways make more of more data, but not to the same
    // degree. Where that leads to shows when a quarter of the sample is tried as well: for some data a small
    // sample makes both look alike, and yet sorting is ahead by a third in the end.
    [[nodiscard]] Price guess(const Work& w) const {
        const auto per_byte = [&](usize most) -> Price {
            const Trial x = try_middle(w.data, most, nullptr, t.effort, *trial_space.take());
            const float raw = static_cast<float>(std::max<u64>(x.raw, 1));
            return {static_cast<float>(x.sorted) / raw, static_cast<float>(x.matched) / raw};
        };
        Price price = per_byte(t.text_trial);
        if (t.text_trial * 2 < w.data.size()) {
            const Price before = per_byte(t.text_trial / 4);
            price.sorted *= price.sorted / before.sorted;
            price.matched *= price.matched / before.matched;
        }
        const float size = static_cast<float>(w.data.size());
        return {price.sorted * size,
                price.matched * size * (w.look == Look::prose ? kLzHandicapInProse : kLzHandicap)};
    }

    void text_lane(std::vector<Work> works, const text::Dictionary& words, std::exception_ptr& error) const {
        // Replace the words, then see on a sample what sorting and LZ make of the piece. Sorting is best for
        // prose and markup; LZ for data tables, generated files and code that keeps repeating its neighbours.
        std::vector<Price> prices(works.size());
        buffers.expect(works.size());
        trial_space.expect(works.size());
        job.pool.each(works.size(), Priority::urgent, [&](usize i) {
            job.check();
            Work& w = works[i];
            open(w);
            make_narrow(w);
            if (!words.empty()) {
                FURL_SPAN("words");
                auto tokens = buffers.take();
                tokens->resize(text::Dictionary::bound(w.data.size()) + kSlack);
                const usize n = words.encode(w.data, w.separators, tokens->data());
                if (n < w.data.size()) {
                    replace(w, tokens->data(), n);
                    w.piece.transform |= kWords;
                }
            }
            FURL_SPAN("trial");
            prices[i] = guess(w);
        });
        const std::vector<char> by_matches = choose_ways(prices);
        std::vector<Work> sorted, matched;
        for (usize i = 0; i < works.size(); ++i)
            (by_matches[i] ? matched : sorted).push_back(std::move(works[i]));
        std::jthread aside([&, this] { guard(error, [&] { lz_stream(matched, Lane::text); }); });
        sort_all(sorted, Lane::text);
    }

    // ---- LZ blocks
    // -------------------------------------------------------------------------------------------

    void code_lane(std::vector<Work> works) const {
        filter_space.expect(static_cast<usize>(
            std::ranges::count_if(works, [](const Work& w) { return !w.regions.empty(); })));
        job.pool.each(works.size(), Priority::urgent, [&](usize i) {
            Work& w = works[i];
            if (w.regions.empty()) return;
            job.check();
            FURL_SPAN("filter");
            auto space = filter_space.take();
            space->filter.encode(w.data, w.regions, space->main,
                                 w.side);  // `main` never gets larger than the data was
            replace(w, space->main.data(), space->main.size());
            w.piece.transform |= kCode;
        });
        lz_stream(works, Lane::code);
    }

    // Codes the transformed pieces with LZ. Together they form one stream whose blocks may refer to all of
    // it.
    void lz_stream(std::vector<Work>& works, Lane lane) const {
        const Sequence::Slot slot = lane == Lane::text ? Sequence::matched_text : Sequence::code;
        if (works.empty()) return sequence.expect(slot, 0);
        u64 total = 0;
        for (const Work& w : works) total += w.data.size();
        Buffer<u8> stream(static_cast<usize>(total) + kSlack);
        std::memset(stream.data() + total, 0, kSlack);
        std::vector<usize> starts(works.size() + 1);
        for (usize i = 0; i < works.size(); ++i) {
            works[i].piece.coded = static_cast<u32>(works[i].data.size());
            starts[i + 1] = starts[i] + works[i].data.size();
        }
        job.pool.each(works.size(), Priority::urgent, [&](usize i) {
            std::memcpy(stream.data() + starts[i], works[i].data.data(), works[i].data.size());
            works[i].release();
        });
        // What hardly shrinks takes several times as long, also to unpack. Smaller blocks cost it nothing.
        const usize block = static_cast<usize>(std::clamp<u64>(total / 32, t.least_lz_block, t.lz_block));
        const auto most = [&](usize i) { return works[i].percent > 80 ? std::min(block, M) : block; };
        std::vector<usize> borders{0}, first{0};
        for (usize i = 0; i < works.size(); ++i) {
            const usize size = starts[i + 1] - borders.back();
            const usize next = i + 1 < works.size() ? starts[i + 2] - starts[i + 1] : 0;
            if (i + 1 == works.size() || size + next / 2 > std::min(most(i), most(i + 1)) ||
                size + next > lz::kMaxBlock) {
                borders.push_back(starts[i + 1]);
                first.push_back(i + 1);
            }
        }
        const lz::FarIndex far = [&] {
            FURL_SPAN("(far, wall)");
            return lz::FarIndex({stream.data(), static_cast<usize>(total)}, borders, t.effort, job.pool,
                                Priority::urgent);
        }();
        const usize n = borders.size() - 1;
        sequence.expect(slot, n);
        lz_space.expect(n);
        buffers.expect(n);
        // Nothing takes longer than such a block, so everything else can wait.
        job.pool.each(n, Priority::high, [&](usize b) {
            job.check();
            FURL_SPAN("lz");
            auto space = lz_space.take();
            auto coded = buffers.take();
            const usize size = borders[b + 1] - borders[b];
            coded->resize(lz::bound(size) + kSlack);
            const usize packed = lz::encode(stream.data(), borders[b], borders[b + 1],
                                            far.matches(b, space->hints), t.effort, coded->data(), *space);
            ByteWriter sides;
            std::vector<Piece> pieces;
            u64 bytes = 0;
            for (usize i = first[b]; i < first[b + 1]; ++i) {
                pieces.push_back(works[i].piece);
                bytes += works[i].piece.size;
                if (works[i].piece.transform & kCode) sides.sized(works[i].side);
                works[i].side = {};
            }
            Buffer<u8> payload =
                matched_payload({stream.data() + borders[b], size}, {coded->data(), packed}, sides);
            Block block = finish(Codec::lz, lane, std::move(pieces), payload);
            job.bytes_done += bytes;
            sequence.put(slot, b, std::move(block), std::move(payload));
        });
    }

    // ---- pictures and sound
    // ----------------------------------------------------------------------------------

    void samples_lane(std::vector<Work>& works) const {
        const usize n = works.size();
        sequence.expect(Sequence::samples, n);
        samples_space.expect(n);
        buffers.expect(n);
        // early, because these are the last to work on the group's own memory
        job.pool.each(n, Priority::urgent, [&](usize i) {
            job.check();
            FURL_SPAN("samples");
            Work& w = works[i];
            const samples::Shape& s = *w.shape;
            auto space = samples_space.take();
            auto coded = buffers.take();
            coded->resize(samples::bound(w.data.size()));
            const usize size = samples::encode(w.data.data(), w.data.size(), s, coded->data(), *space);
            if (size == 0) throw std::runtime_error("samples");  // bound() holds for any input
            Buffer<u8> payload = samples_payload(s, {coded->data(), size});
            w.piece.coded = w.piece.size;
            Block block = finish(Codec::samples, Lane::samples, {w.piece}, payload);
            job.bytes_done += w.piece.size;
            w.release();
            sequence.put(Sequence::samples, i, std::move(block), std::move(payload));
        });
    }

    // ---- everything together
    // ---------------------------------------------------------------------------------

    struct Binaries {
        std::vector<Work> tables, codes, samples, dense, stored;
    };

    // Finds the right lane for each piece.
    void sort_out_binary(std::vector<Work> works, Binaries& out) const {
        job.pool.each(works.size(), Priority::urgent, [&](usize i) {
            Work& w = works[i];
            open(w);
            if (w.look == Look::random) return;
            job.check();
            FURL_SPAN("find code");
            find_code(w.data, place_in_file(w.piece), w.regions);
            samples::Shape shape;
            if (w.regions.empty() && samples::guess(w.data, shape)) w.shape = shape;
        });
        const auto all = [](const Work& w, Buffer<u8>&) { return w.data; };
        Stock<memory::Arena> arenas;
        arenas.expect(works.size());
        for (const Party& p : decide(works, all, ~usize{0}, 2 * kCell, t.effort, arenas)) {
            auto& to = p.fate == Fate::stored    ? out.stored
                       : p.fate == Fate::dense   ? out.dense
                       : p.fate == Fate::samples ? out.samples
                       : p.fate == Fate::table   ? out.tables
                                                 : out.codes;
            for (usize i = p.first; i < p.last; ++i) {
                works[i].percent = p.percent;
                if (p.fate != Fate::matched) works[i].regions.clear();
                to.push_back(std::move(works[i]));
            }
        }
    }

    // ---- as it is
    // --------------------------------------------------------------------------------------------

    // Small stretches share a block.
    void stored_lane(std::vector<Work>& works) const {
        std::vector<usize> borders{0};
        usize size = 0;
        for (usize i = 0; i < works.size(); ++i) {
            if (size && size + works[i].piece.size > (usize{4} << 20)) {
                borders.push_back(i);
                size = 0;
            }
            size += works[i].piece.size;
        }
        if (size) borders.push_back(works.size());
        sequence.expect(Sequence::stored, borders.size() - 1);
        job.pool.each(borders.size() - 1, Priority::normal, [&](usize b) {
            job.check();
            FURL_SPAN("stored");
            std::vector<Piece> pieces;
            usize bytes = 0;
            for (usize i = borders[b]; i < borders[b + 1]; ++i) {
                Piece& p = works[i].piece;
                p.coded = p.size;
                p.transform = 0;
                pieces.push_back(p);
                bytes += p.size;
            }
            Buffer<u8> payload(bytes);
            usize to = 0;
            for (usize i = borders[b]; i < borders[b + 1]; ++i) {
                std::memcpy(payload.data() + to, works[i].data.data(), works[i].data.size());
                to += works[i].data.size();
                works[i].release();
            }
            Block block = finish(Codec::stored, Lane::stored, std::move(pieces), payload);
            job.bytes_done += bytes;
            sequence.put(Sequence::stored, b, std::move(block), std::move(payload));
        });
    }

    // ---- everything together
    // ---------------------------------------------------------------------------------

    void run(const Survey& survey, const text::Dictionary& words, std::shared_ptr<const void> owner) const {
        // from here on only the pieces that still need the group's memory keep it
        const auto hand_over = [&owner](std::vector<Work>& works) {
            for (Work& w : works) w.owner = owner;
        };
        std::vector<Extent> binary, plain;
        u64 text = 0;
        for (const Extent& e : extents(survey)) {
            (is_text(e.look) ? plain : binary).push_back(e);
            if (is_text(e.look)) text += e.size;
        }
        // small amounts are cut finer, so that many threads have something to do
        const usize piece = static_cast<usize>(std::clamp<u64>(text / 32, M / 2, t.text_piece));
        std::vector<Work> texts;
        for (const Extent& e : plain) cut(e, piece, texts);
        look_closer(texts, survey);
        std::vector<Work> others;
        for (const Extent& e : end_at_files(binary)) cut(e, t.code_piece, others);
        hand_over(texts);
        hand_over(others);
        std::exception_ptr errors[9];
        {
            // each lane is a chain of parallel steps; their own threads only wait
            std::jthread a([&] { guard(errors[0], [&] { text_lane(std::move(texts), words, errors[1]); }); });
            std::jthread b([&, owner = std::exchange(owner, {})]() mutable {
                guard(errors[2], [&] {
                    Binaries sorts;
                    sort_out_binary(std::move(others), sorts);
                    if (sorts.dense.empty()) owner.reset();
                    std::jthread x([&] { guard(errors[3], [&] { sort_all(sorts.tables, Lane::table); }); });
                    std::jthread y([&] { guard(errors[4], [&] { samples_lane(sorts.samples); }); });
                    std::jthread z([&] { guard(errors[5], [&] { stored_lane(sorts.stored); }); });
                    std::jthread q([&] {
                        guard(errors[8], [&] { encode_dense(*this, sorts.dense, std::move(owner)); });
                    });
                    guard(errors[6], [&] { code_lane(std::move(sorts.codes)); });
                });
            });
            guard(errors[7], [&] { put_dictionary(words, sequence); });
        }
        for (const auto& e : errors)
            if (e) std::rethrow_exception(e);
    }
};

}  // namespace

void store_all(const Pieces& pieces, bool scratch, std::shared_ptr<const void> owner) {
    for (int s = 0; s < Sequence::stored; ++s) pieces.sequence.expect(static_cast<Sequence::Slot>(s), 0);
    std::vector<Work> works;
    if (pieces.live.size()) Pieces::cut({0, pieces.live.size(), Look::random}, 4 * M, works);
    for (Work& w : works) w.owner = owner;
    owner.reset();
    const Coder coder{{pieces}, kMaximum, scratch};
    for (Work& w : works) coder.open(w);
    coder.stored_lane(works);
}

void encode_thoroughly(const Pieces& pieces, bool scratch, const Survey& survey, Level level,
                       const text::Dictionary& words, std::shared_ptr<const void> owner) {
    Coder{{pieces}, level == Level::maximum ? kMaximum : kStandard, scratch}.run(survey, words,
                                                                                 std::move(owner));
}

void encode_little_text(const Pieces& pieces, std::vector<Work> works, const text::Dictionary& words,
                        std::function<void(Work&)> read) {
    std::exception_ptr error;
    Coder{{pieces}, kStandard, false, std::move(read)}.text_lane(std::move(works), words, error);
    if (error) std::rethrow_exception(error);
}

}  // namespace furl::archive
