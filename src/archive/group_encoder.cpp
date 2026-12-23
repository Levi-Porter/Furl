#include <algorithm>
#include <functional>
#include <map>
#include <numeric>
#include <optional>
#include <thread>

#include "archive/classify.hpp"
#include "archive/group.hpp"
#include "codec/bwt/bwt.hpp"
#include "codec/exe/exe.hpp"
#include "codec/lz/far.hpp"
#include "codec/quick/quick.hpp"
#include "codec/runs/run_coder.hpp"
#include "codec/samples/samples.hpp"
#include "codec/text/lzp.hpp"
#include "codec/text/wide.hpp"
#include "codec/text/words.hpp"
#include "core/hash.hpp"
#include "core/trace.hpp"

namespace furl::archive {
namespace {

// How text is divided between sorting and LZ. A sample does not show what a block of several megabytes does
// for sorting, nor what LZ finds farther away. In prose the first counts more, elsewhere the second.
inline constexpr float kLzHandicap = 0.98f, kLzHandicapInProse = 1.02f;
// Pieces have words and phrases in common, which is only saved when they go the same way. So changing the way
// costs something, in bytes.
inline constexpr float kChangeOfWay = 25'000;

// Errors of the lanes' own threads travel as exception pointers.
template <class F>
void guard(std::exception_ptr& e, F&& f) noexcept {
    try {
        f();
    } catch (...) {
        e = std::current_exception();
    }
}

// Two pieces of this size fill a block of the quick codec, and it can take one of up to one and a half times
// the size.
inline constexpr usize kQuickPiece = quick::kMaxBlock * 125 / 256;

struct Tuning {
    usize text_block;   // symbols per sorted block of text
    usize table_block;  // and of tables
    usize text_piece;   // text is transformed in pieces of this size
    usize code_piece;   // programs are filtered in pieces of this size
    usize lz_block;     // and coded in blocks of about this size
    usize
        sorted_part;   // sorted blocks are coded in parts of this size at least, and of twice as much at most
    u32 text_repeat;   // shortest repeat taken out of text
    u32 table_repeat;  // and of tables
    lz::Effort effort;
    usize sample;        // how much of a piece of text is tried in different ways
    bool quick = false;  // the quick codec for everything but pictures and sound
};

[[nodiscard]] Tuning tuning(Level level) noexcept {
    constexpr usize M = usize{1} << 20;
    switch (level) {
        case Level::fast:
            return {0, 0, kQuickPiece, kQuickPiece, 0, 0, 0, 0, lz::Effort::fast, 0, true};
        case Level::maximum:
            return {16 * M, 4 * M, 2 * M, M, 4 * M, M, 192, 64, lz::Effort::thorough, 2 * M};
        default:
            return {8 * M, 2 * M, 2 * M, M, M, M / 2, 192, 64, lz::Effort::normal, 128 * 1024};
    }
}

struct Extent {
    u64 offset;
    u64 size;
    Look look;
    u64 prose = 0;  // how much of the text is prose
};

// A piece on its way through the transforms.
struct Work {
    Piece piece;
    Look look = Look::binary;
    bool wide = false;        // text, some of it in UTF-16
    bool separators = false;  // to be replaced like words
    ByteSpan data;  // its bytes: in the group's own memory if they lie there in one piece, else in `own`
    Buffer<u8> own;
    std::shared_ptr<const void> owner;  // of the group's memory, as long as `data` lies there
    std::vector<u8> side;               // operands taken out of code
    std::vector<exe::Region> regions;
    std::optional<samples::Shape> shape;  // when it could be a picture or sound

    void release() noexcept {
        own.release();
        owner.reset();
        data = {};
    }
};

struct FilterSpace {
    exe::Encoder filter;
    std::vector<u8> main;
};

// Puts finished blocks into the order they have in the group, whenever they are done, and passes them on as
// soon as everything before them is there.
class Sequence {
  public:
    enum Slot : u8 { dictionary, text, matched_text, table, samples, code, dense, stored, kSlots };

    Sequence(Group& group, const BlockSink& sink) : group_(group), sink_(sink) {}

    // How many blocks a slot will have. Needed once for every slot before anything behind it can go on.
    void expect(Slot slot, usize count) {
        std::unique_lock lock(mutex_);
        slots_[slot].resize(count);
        known_[slot] = true;
        pass_on(lock);
    }
    void put(Slot slot, usize index, Block block, Buffer<u8> payload) {
        std::unique_lock lock(mutex_);
        slots_[slot][index].emplace(std::move(block), std::move(payload));
        pass_on(lock);
    }

  private:
    struct Done {
        Block block;
        Buffer<u8> payload;
    };
    void pass_on(std::unique_lock<std::mutex>& lock) {
        while (slot_ < kSlots && known_[slot_]) {
            auto& list = slots_[slot_];
            if (next_ == list.size()) {
                ++slot_;
                next_ = 0;
                continue;
            }
            if (!list[next_]) return;
            Done done = std::move(*list[next_++]);
            const u64 at = group_.size;
            const usize number = group_.blocks.size();
            done.block.at = at;
            group_.size += done.block.size;
            group_.blocks.push_back(std::move(done.block));
            lock.unlock();
            sink_(number, at, {done.payload.data(), done.payload.size()});
            done.payload.release();
            lock.lock();
        }
    }

    Group& group_;
    const BlockSink& sink_;
    std::mutex mutex_;
    std::array<std::vector<std::optional<Done>>, kSlots> slots_;
    std::array<bool, kSlots> known_{};
    usize slot_ = 0, next_ = 0;
};

struct Coder {
    const ByteSpan raw;
    const bool scratch;  // whether raw may be overwritten
    const std::span<const FilePart> files;
    const LiveMap live;
    const Tuning t;
    const Job& job;
    Sequence* sequence = nullptr;  // where finished blocks go
    std::span<const Copy> left{};  // repeats that were not taken out

    // working memory, shared by all lanes
    mutable Stock<bwt::Workspace> sort_space{};
    mutable Stock<runs::Workspace> run_space{};
    mutable Stock<text::LzpWorkspace> repeat_space{};
    mutable Stock<lz::Workspace> lz_space{};
    mutable Stock<TrialSpace> trial_space{};
    mutable Stock<samples::Workspace> samples_space{};
    mutable Stock<Buffer<u8>> buffers{};
    mutable Stock<FilterSpace> filter_space{};
    mutable Stock<quick::Workspace> quick_space{};

    void open(Work& w) const {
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

    Block finish(Codec codec, Lane lane, std::vector<Piece> pieces, const Buffer<u8>& payload) const {
        Block b;
        b.codec = codec;
        b.lane = lane;
        b.size = static_cast<u32>(payload.size());
        b.check = static_cast<u32>(hash_leaf({payload.data(), payload.size()}));
        b.pieces = std::move(pieces);
        return b;
    }

    // What is left between the copies, neighbours of the same kind joined.
    std::vector<Extent> extents(const Survey& survey) const {
        std::vector<Extent> out;
        for (const Survey::Cell& c : survey.cells()) {
            const u64 offset = live.live_at(c.offset), size = live.live_at(c.offset + c.size) - offset;
            if (size == 0) continue;
            if (!out.empty() &&
                (out.back().look == c.look || (is_text(out.back().look) && is_text(c.look)))) {
                out.back().size += size;
                if (c.look == Look::prose) out.back().prose += size;
            } else {
                out.push_back({offset, size, c.look, c.look == Look::prose ? size : 0});
            }
        }
        return out;
    }

    // Tells what kind of text every piece is: neighbours of all kinds have been joined. Separators are not
    // decided on here, because pieces only have contexts in common if they are treated alike.
    void look_closer(std::vector<Work>& works, const Survey& survey) const {
        auto cell = survey.cells().begin();
        const auto end = survey.cells().end();
        for (Work& w : works) {
            const u64 from = w.piece.offset, to = from + w.piece.size;
            while (cell != end && live.live_at(cell->offset + cell->size) <= from) ++cell;
            u64 prose = 0;
            w.wide = false;
            for (auto c = cell; c != end && live.live_at(c->offset) < to; ++c) {
                const u64 a = std::max(live.live_at(c->offset), from),
                          b = std::min(live.live_at(c->offset + c->size), to);
                if (a < b && c->look == Look::prose) prose += b - a;
                w.wide |= a < b && c->wide;
            }
            w.look = prose * 2 > w.piece.size ? Look::prose : Look::text;
        }
    }

    // Pieces of about `size` bytes, none larger than any codec takes.
    void cut(const Extent& e, usize size, std::vector<Work>& out) const {
        const u64 parts =
            std::max<u64>((e.size + size / 2) / size, (e.size + lz::kMaxBlock - 1) / lz::kMaxBlock);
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
        // enough starting points for a whole team of threads, each following many at once
        const u32 lanes = static_cast<u32>(std::clamp<usize>(n >> 14, 1, bwt::kMaxLanes));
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
            const usize a = n * k / parts, b = n * (k + 1) / parts;
            FURL_SPAN("runs");
            auto space = run_space.take();
            coded[k].resize(runs::bound(b - a));
            // each part may read a little past its end, which is the next part or slack
            const usize size = runs::encode(symbols + a, b - a, coded[k].data(), *space);
            coded[k].resize(size && size < b - a ? size : 0);  // empty: goes out as it is
        });
        ByteWriter head;
        head.number(n);
        head.number(lanes);
        for (u32 k = 0; k < lanes; ++k)
            for (int i = 0; i < 4; ++i) head.byte(starts[k] >> (8 * i) & 0xff);
        usize size = 0;
        const auto part_size = [&](usize k) { return n * (k + 1) / parts - n * k / parts; };
        head.number(parts);
        for (usize k = 0; k < parts; ++k) {
            head.number(coded[k].size());
            size += coded[k].empty() ? part_size(k) : coded[k].size();
        }
        Buffer<u8> payload(head.size() + size);
        std::memcpy(payload.data(), head.data().data(), head.size());
        usize to = head.size();
        for (usize k = 0; k < parts; ++k) {
            const bool plain = coded[k].empty();
            const usize count = plain ? part_size(k) : coded[k].size();
            std::memcpy(payload.data() + to, plain ? symbols + n * k / parts : coded[k].data(), count);
            to += count;
        }
        Block block = finish(Codec::sorted, lane, std::move(pieces), payload);
        job.bytes_done += bytes;
        return {std::move(block), std::move(payload)};
    }

    void sort_all(std::vector<Work>& works, Lane lane) const {
        const Sequence::Slot slot = lane == Lane::table ? Sequence::table : Sequence::text;
        if (works.empty()) return sequence->expect(slot, 0);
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
        sequence->expect(slot, jobs.size());
        std::atomic<usize> next{0};
        job.pool.each(teams, Priority::high, [&](usize) {
            for (usize i; (i = next.fetch_add(1)) < jobs.size();) {
                auto [block, payload] = sort_and_code(jobs[order[i]], works, lane, helpers);
                sequence->put(slot, order[i], std::move(block), std::move(payload));
            }
        });
    }

    // ---- text
    // ------------------------------------------------------------------------------------------------

    // Finds the words worth a code. Looks at all of the group's text, repeats included.
    [[nodiscard]] text::Dictionary choose_words(const Survey& survey) const {
        u64 total = 0;
        for (const Survey::Cell& c : survey.cells())
            if (is_text(c.look)) total += c.size;
        const u32 stride = total > (u64{64} << 20) ? 4 : total > (u64{8} << 20) ? 2 : 1;
        struct Stretch {
            const u8* at;
            usize size;
            bool prose, wide;
        };
        std::vector<Stretch> sample;
        usize seen = 0;
        for (const Survey::Cell& c : survey.cells()) {
            if (!is_text(c.look)) continue;
            for (usize at = 0; at < c.size; at += text::WordCounter::kMost)
                if (seen++ % stride == 0)
                    sample.push_back({raw.data() + c.offset + at,
                                      std::min<usize>(c.size - at, text::WordCounter::kMost),
                                      c.look == Look::prose, c.wide});
        }
        constexpr usize kBatch = 64;
        std::vector<text::WordCounter> counts((sample.size() + kBatch - 1) / kBatch);
        job.pool.each(counts.size(), Priority::urgent, [&](usize b) {
            job.check();
            FURL_SPAN("count");
            Buffer<u8> letters;
            std::vector<u32> runs;
            for (usize i = b * kBatch; i < std::min(sample.size(), (b + 1) * kBatch); ++i) {
                ByteSpan s{sample[i].at, sample[i].size};
                if (sample[i].wide) {
                    letters.resize(text::narrow_bound(s.size()) + kSlack);
                    if (const usize size = text::narrow(s, letters.data(), runs)) s = {letters.data(), size};
                }
                counts[b].add(s, sample[i].prose);
            }
        });
        FURL_SPAN("dictionary");
        // The more text there is, the more words lie in passages that repeat others. There they cost next to
        // nothing anyway, but for the quick codec, which does not profit that much from repeats.
        const u64 least = t.quick ? std::clamp<u64>(total >> 22, 8, 16) : std::clamp<u64>(total >> 19, 8, 64);
        return text::Dictionary::build(counts, stride, static_cast<u32>(least), job.pool);
    }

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
            const Trial tried = try_middle(w.data, t.sample, nullptr, t.effort, *trial_space.take());
            const float whole =
                static_cast<float>(w.data.size()) / static_cast<float>(std::max<u64>(tried.raw, 1));
            prices[i] = {static_cast<float>(tried.sorted) * whole,
                         static_cast<float>(tried.matched) * whole *
                             (w.look == Look::prose ? kLzHandicapInProse : kLzHandicap)};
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
        if (works.empty()) return sequence->expect(slot, 0);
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
        std::vector<usize> borders{0}, first{0};
        for (usize i = 0; i < works.size(); ++i) {
            const usize size = starts[i + 1] - borders.back();
            const usize next = i + 1 < works.size() ? starts[i + 2] - starts[i + 1] : 0;
            if (i + 1 == works.size() || size + next / 2 > t.lz_block || size + next > lz::kMaxBlock) {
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
        sequence->expect(slot, n);
        lz_space.expect(n);
        buffers.expect(n);
        job.pool.each(n, Priority::normal, [&](usize b) {
            job.check();
            FURL_SPAN("lz");
            auto space = lz_space.take();
            auto coded = buffers.take();
            const usize size = borders[b + 1] - borders[b];
            coded->resize(lz::bound(size) + kSlack);
            const usize packed = lz::encode(stream.data(), borders[b], borders[b + 1],
                                            far.matches(b, space->hints), t.effort, coded->data(), *space);
            // Payload: size of the LZ data (0: the content follows as it is), LZ data, then size and data of
            // every piece's operands.
            ByteWriter head, sides;
            head.number(packed);
            std::vector<Piece> pieces;
            u64 bytes = 0;
            for (usize i = first[b]; i < first[b + 1]; ++i) {
                pieces.push_back(works[i].piece);
                bytes += works[i].piece.size;
                if (works[i].piece.transform & kCode) sides.sized(works[i].side);
                works[i].side = {};
            }
            const u8* const body = packed ? coded->data() : stream.data() + borders[b];
            const usize body_size = packed ? packed : size;
            Buffer<u8> payload(head.size() + body_size + sides.size());
            std::memcpy(payload.data(), head.data().data(), head.size());
            std::memcpy(payload.data() + head.size(), body, body_size);
            std::memcpy(payload.data() + head.size() + body_size, sides.data().data(), sides.size());
            Block block = finish(Codec::lz, lane, std::move(pieces), payload);
            job.bytes_done += bytes;
            sequence->put(slot, b, std::move(block), std::move(payload));
        });
    }

    // ---- quick blocks
    // ----------------------------------------------------------------------------------------

    // Every block is a single task from the group's memory to the finished payload. The data stays in the
    // cache on its way, and no thread waits for another. What comes here as Lane::stored hardly shrinks.
    void quick_lane(std::vector<Work>& works, Lane lane, const text::Dictionary& words) const {
        struct Range {
            usize first, last;
            u64 size;
        };
        std::vector<Range> blocks;
        for (usize i = 0; i < works.size(); ++i) {
            if (blocks.empty() || blocks.back().size + works[i].piece.size > quick::kMaxBlock)
                blocks.push_back({i, i, 0});
            blocks.back().last = i + 1;
            blocks.back().size += works[i].piece.size;
        }
        const Sequence::Slot slot = lane == Lane::text     ? Sequence::text
                                    : lane == Lane::stored ? Sequence::dense
                                                           : Sequence::code;
        sequence->expect(slot, blocks.size());
        quick_space.expect(blocks.size());
        filter_space.expect(blocks.size());
        buffers.expect(2 * blocks.size());
        job.pool.each(blocks.size(), lane == Lane::code ? Priority::high : Priority::normal, [&](usize i) {
            job.check();
            FURL_SPAN("quick");
            const std::span<Work> own =
                std::span(works).subspan(blocks[i].first, blocks[i].last - blocks[i].first);
            auto plain = buffers.take(), coded = buffers.take();
            usize room = 0;
            for (const Work& w : own) room += text::Dictionary::bound(w.piece.size);
            plain->resize(room + kSlack);
            usize n = 0;
            std::vector<Piece> pieces;
            ByteWriter sides;
            u64 bytes = 0;
            for (Work& w : own) {
                if (w.data.empty()) open(w);
                make_narrow(w);
                u8* const to = plain->data() + n;
                usize size = w.data.size();
                bool there = false;  // whether `to` has it already
                if (lane == Lane::text && !words.empty()) {
                    const usize k = words.encode(w.data, w.separators, to);
                    if (k < size) {
                        size = k;
                        w.piece.transform |= kWords;
                        there = true;
                    }
                } else if (!w.regions.empty()) {
                    auto space = filter_space.take();
                    space->filter.encode(w.data, w.regions, space->main,
                                         w.side);  // `main` never gets larger than the data was
                    size = space->main.size();
                    std::memcpy(to, space->main.data(), size);
                    w.piece.transform = kCode;
                    there = true;
                    sides.sized(w.side);
                }
                if (!there) std::memcpy(to, w.data.data(), size);
                w.piece.coded = static_cast<u32>(size);
                pieces.push_back(w.piece);
                bytes += w.piece.size;
                n += size;
                w.release();
            }
            std::memset(plain->data() + n, 0, kSlack);
            coded->resize(quick::bound(n) + kSlack);
            const usize packed = quick::encode(plain->data(), n, coded->data(), *quick_space.take());
            // like an LZ block: size of the coded data (0: the content follows as it is), data, operands of
            // every piece
            ByteWriter head;
            head.number(packed);
            const usize body = packed ? packed : n;
            Buffer<u8> payload(head.size() + body + sides.size());
            std::memcpy(payload.data(), head.data().data(), head.size());
            std::memcpy(payload.data() + head.size(), packed ? coded->data() : plain->data(), body);
            std::memcpy(payload.data() + head.size() + body, sides.data().data(), sides.size());
            Block block = finish(Codec::quick, lane, std::move(pieces), payload);
            job.bytes_done += bytes;
            sequence->put(slot, i, std::move(block), std::move(payload));
        });
    }

    // ---- pictures and sound
    // ----------------------------------------------------------------------------------

    void samples_lane(std::vector<Work>& works) const {
        const usize n = works.size();
        sequence->expect(Sequence::samples, n);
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
            ByteWriter head;
            head.byte((s.width - 1u) | s.big << 1 | s.negative << 2 | (s.channels - 1u) << 3);
            head.number(s.row);
            head.number(s.skip);
            Buffer<u8> payload(head.size() + size);
            std::memcpy(payload.data(), head.data().data(), head.size());
            std::memcpy(payload.data() + head.size(), coded->data(), size);
            w.piece.coded = w.piece.size;
            Block block = finish(Codec::samples, Lane::samples, {w.piece}, payload);
            job.bytes_done += w.piece.size;
            w.release();
            sequence->put(Sequence::samples, i, std::move(block), std::move(payload));
        });
    }

    // ---- everything together
    // ---------------------------------------------------------------------------------

    struct Binaries {
        std::vector<Work> tables, codes, samples, dense, stored;
    };

    // Cuts a piece to the size that the quick codec takes.
    static void cut_for_quick(Work w, std::vector<Work>& out) {
        const usize size = w.data.size(), parts = std::max<usize>((size + kQuickPiece / 2) / kQuickPiece, 1);
        for (usize i = 0; i < parts; ++i) {
            const usize a = size * i / parts, b = size * (i + 1) / parts;
            Work part;
            part.piece.offset = w.piece.offset + a;
            part.piece.size = static_cast<u32>(b - a);
            part.look = w.look;
            part.data = w.data.subspan(a, b - a);
            part.owner = w.owner;
            if (w.own.size()) {
                part.own.resize(b - a + kSlack);
                std::memcpy(part.own.data(), part.data.data(), b - a);
                part.data = {part.own.data(), b - a};
            }
            out.push_back(std::move(part));
        }
    }

    // Pieces of binary data. They end where big files do: neighbours rarely have the same alignment.
    std::vector<Work> cut_binary(std::span<const Extent> extents) const {
        constexpr u64 kBig = u64{256} << 10;
        std::vector<u64> borders;
        for (const FilePart& f : files) {
            if (f.size < kBig) continue;
            borders.push_back(live.live_at(f.offset));
            borders.push_back(live.live_at(f.offset + f.size));
        }
        std::vector<Work> works;
        auto next = borders.begin();
        for (const Extent& e : extents) {
            u64 at = e.offset;
            const u64 end = e.offset + e.size;
            while (at < end) {
                while (next != borders.end() && *next <= at) ++next;
                const u64 stop = next == borders.end() ? end : std::min(end, *next);
                cut({at, stop - at, e.look}, t.code_piece, works);
                at = stop;
            }
        }
        return works;
    }

    // Whether distant repeats make up more than a few percent of neighbouring pieces.
    [[nodiscard]] bool repeats_much(std::span<const Work> works) const {
        const u64 begin = live.raw_at(works.front().piece.offset),
                  last = works.back().piece.offset + works.back().piece.size;
        const u64 end = live.raw_at(last - 1) + 1;
        u64 bytes = 0;
        for (auto it = std::ranges::upper_bound(left, begin, {}, [](const Copy& c) { return c.to + c.size; });
             it != left.end() && it->to < end; ++it)
            bytes += std::min(it->to + it->size, end) - std::max(it->to, begin);
        return bytes * 32 > end - begin;
    }

    // Finds the right lane for each piece.
    void sort_out_binary(std::vector<Work> works, Binaries& out) const {
        job.pool.each(works.size(), Priority::urgent, [&](usize i) {
            Work& w = works[i];
            open(w);
            if (w.look == Look::random) return;
            job.check();
            FURL_SPAN("find code");
            // the file this piece begins in tells its position, which keeps addresses consistent between
            // pieces
            const u64 at = live.raw_at(w.piece.offset);
            const auto f = std::ranges::upper_bound(files, at, {}, &FilePart::offset);
            const u64 position =
                f == files.begin() ? at : at - std::prev(f)->offset + std::prev(f)->file_offset;
            exe::find_code(w.data, static_cast<u32>(position), w.regions);
            // the filter relies on regions that are in order, so this must not depend on any guess about the
            // data
            usize end = 0;
            for (const exe::Region& r : w.regions) {
                if (r.size == 0 || r.offset < end || r.offset + usize{r.size} > w.data.size()) {
                    w.regions.clear();
                    break;
                }
                end = r.offset + usize{r.size};
            }
            samples::Shape shape;
            if (w.regions.empty() && samples::guess(w.data, shape)) w.shape = shape;
        });

        // Neighbours share a decision, which is made by trying different ways on a sample. Programs and small
        // things between others go to LZ without questions.
        struct Party {
            usize first, last;
            bool ask = false;
        };
        std::vector<Party> parties;
        std::vector<usize> asked;
        for (usize i = 0; i < works.size();) {
            const Look look = works[i].look;
            const u64 most = look == Look::random ? u64{8} << 20 : u64{4} << 20;
            Party p{i, i};
            u64 size = 0, code = 0;
            for (; i < works.size() && works[i].look == look &&
                   works[i].shape.has_value() == works[p.first].shape.has_value() &&
                   (size == 0 || size + works[i].piece.size <= most);
                 ++i) {
                size += works[i].piece.size;
                for (const auto& r : works[i].regions) code += r.size;
            }
            p.last = i;
            p.ask = look == Look::random || works[p.first].shape ||
                    (!t.quick && code * 8 <= size && size >= 2 * kCell);
            if (p.ask) asked.push_back(parties.size());
            parties.push_back(p);
            if (works[p.first].shape) agree_on_row({works.data() + p.first, p.last - p.first});
        }
        std::vector<Trial> trials(parties.size());
        trial_space.expect(asked.size());
        job.pool.each(asked.size(), Priority::urgent, [&](usize k) {
            job.check();
            FURL_SPAN("trial");
            const Party& p = parties[asked[k]];
            const Work& w = works[(p.first + p.last) / 2];
            trials[asked[k]] =
                try_middle(w.data, kTrial, w.shape ? &*w.shape : nullptr, t.effort, *trial_space.take());
        });
        const auto has_code = [&](usize k) {
            return k < parties.size() &&
                   std::ranges::any_of(
                       std::span(works).subspan(parties[k].first, parties[k].last - parties[k].first),
                       [](const Work& w) { return !w.regions.empty(); });
        };
        std::vector<char> code_near(parties.size());
        for (usize k = 0; k < parties.size(); ++k)
            code_near[k] = has_code(k - 1) || has_code(k) || has_code(k + 1);
        for (usize k = 0; k < parties.size(); ++k) {
            const Party& p = parties[k];
            Lane lane = p.ask ? trials[k].verdict(code_near[k]) : Lane::code;
            if (t.quick && lane == Lane::table) lane = Lane::code;
            // a sample does not show what repeats at a distance
            const bool hopeless =
                p.ask && trials[k].hopeless && !repeats_much({works.data() + p.first, p.last - p.first});
            for (usize i = p.first; i < p.last; ++i) {
                if (lane != Lane::code) works[i].regions.clear();
                // Pictures by cameras and the like: a few percent, mostly where little is to be seen. They
                // are not worth more than the quickest way, but that much they are.
                if (hopeless && works[i].look != Look::random) {
                    works[i].regions.clear();
                    cut_for_quick(std::move(works[i]), out.dense);
                    continue;
                }
                (hopeless                ? out.stored
                 : lane == Lane::samples ? out.samples
                 : lane == Lane::table   ? out.tables
                                         : out.codes)
                    .push_back(std::move(works[i]));
            }
        }
    }

    // Rows of a picture are found piece by piece, which goes wrong now and then: the majority is right.
    static void agree_on_row(std::span<Work> works) {
        std::map<u32, usize> votes;
        for (const Work& w : works)
            if (w.shape->row) ++votes[w.shape->row];
        if (votes.empty()) return;
        const auto [row, count] =
            *std::ranges::max_element(votes, {}, [](const auto& v) { return v.second; });
        if (count * 2 < works.size() || count < 2) return;
        const auto same_kind = [&](const Work& w) {
            const samples::Shape &a = *w.shape, &b = *works.front().shape;
            return a.width == b.width && a.channels == b.channels && a.big == b.big;
        };
        for (Work& w : works)
            if (same_kind(w)) w.shape->row = row;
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
        sequence->expect(Sequence::stored, borders.size() - 1);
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
            sequence->put(Sequence::stored, b, std::move(block), std::move(payload));
        });
    }

    // ---- everything together
    // ---------------------------------------------------------------------------------

    void run(const Survey& survey, Level level, const text::Dictionary& words,
             std::shared_ptr<const void> owner) const {
        // from here on only the pieces that still need the group's memory keep it
        const auto hand_over = [&owner](std::vector<Work>& works) {
            for (Work& w : works) w.owner = owner;
        };
        if (level == Level::store) {
            for (int s = 0; s < Sequence::stored; ++s) sequence->expect(static_cast<Sequence::Slot>(s), 0);
            std::vector<Work> works;
            if (live.size()) cut({0, live.size(), Look::random}, usize{4} << 20, works);
            hand_over(works);
            owner.reset();
            for (Work& w : works) open(w);
            stored_lane(works);
            return;
        }
        std::vector<Extent> binary, plain;
        u64 text = 0;
        for (const Extent& e : extents(survey)) {
            (is_text(e.look) ? plain : binary).push_back(e);
            if (is_text(e.look)) text += e.size;
        }
        // small amounts are cut finer, so that many threads have something to do
        const usize piece = static_cast<usize>(
            std::clamp<u64>(text / 32, std::min(t.text_piece, usize{512} << 10), t.text_piece));
        std::vector<Work> texts;
        for (const Extent& e : plain) cut(e, piece, texts);
        look_closer(texts, survey);
        std::vector<Work> others = cut_binary(binary);
        hand_over(texts);
        hand_over(others);
        owner.reset();
        std::exception_ptr errors[9];
        {
            // each lane is a chain of parallel steps; their own threads only wait
            std::jthread a([&] {
                guard(errors[0], [&] {
                    if (!t.quick) return text_lane(std::move(texts), words, errors[1]);
                    sequence->expect(Sequence::matched_text, 0);
                    quick_lane(texts, Lane::text, words);
                });
            });
            std::jthread b([&] {
                guard(errors[2], [&] {
                    Binaries sorts;
                    sort_out_binary(std::move(others), sorts);
                    std::jthread x([&] { guard(errors[3], [&] { sort_all(sorts.tables, Lane::table); }); });
                    std::jthread y([&] { guard(errors[4], [&] { samples_lane(sorts.samples); }); });
                    std::jthread z([&] { guard(errors[5], [&] { stored_lane(sorts.stored); }); });
                    std::jthread q(
                        [&] { guard(errors[8], [&] { quick_lane(sorts.dense, Lane::stored, words); }); });
                    guard(errors[6], [&] {
                        t.quick ? quick_lane(sorts.codes, Lane::code, words)
                                : code_lane(std::move(sorts.codes));
                    });
                });
            });
            guard(errors[7], [&] {
                sequence->expect(Sequence::dictionary, words.empty() ? 0 : 1);
                if (words.empty()) return;
                std::vector<u8> plain;
                words.serialize(plain);
                const std::vector<u8> packed = pack_small(plain);
                Buffer<u8> payload(packed.size());
                std::memcpy(payload.data(), packed.data(), packed.size());
                Block block = finish(Codec::dictionary, Lane::text, {}, payload);
                sequence->put(Sequence::dictionary, 0, std::move(block), std::move(payload));
            });
        }
        for (const auto& e : errors)
            if (e) std::rethrow_exception(e);
    }
};

}  // namespace

Group encode_group(RawGroup from, std::span<const FilePart> files, const Survey& survey,
                   RepeatFinder* repeats, Level level, const Job& job, const BlockSink& sink) {
    const Tuning t = tuning(level);
    const ByteSpan raw = from.bytes;
    const bool scratch = from.scratch;
    // nothing depends on both, so they share the time
    RepeatFinder::Repeats found;
    text::Dictionary words;
    {
        std::exception_ptr error;
        {
            std::jthread aside;
            if (repeats)
                aside = std::jthread(
                    [&] { guard(error, [&] { found = repeats->find(raw, survey, job.pool); }); });
            if (level != Level::store)
                words = Coder{raw, scratch, files, LiveMap({}, raw.size()), t, job}.choose_words(survey);
        }
        if (error) std::rethrow_exception(error);
    }
    const std::vector<Copy>& copies = found.copies;
    for (const Copy& c : copies) job.bytes_done += c.size;

    // Whatever is neither a file nor a copy was left empty and becomes a hole.
    Group group;
    group.raw_size = raw.size();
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
    Sequence sequence(group, sink);
    Coder{raw, scratch, files, LiveMap(group.copies, raw.size()), t, job, &sequence, found.left}.run(
        survey, level, words, std::move(from.owner));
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
