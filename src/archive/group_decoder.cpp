#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <ranges>
#include <thread>

#include "archive/group.hpp"
#include "codec/bwt/bwt.hpp"
#include "codec/exe/exe.hpp"
#include "codec/lz/lz.hpp"
#include "codec/quick/quick.hpp"
#include "codec/runs/run_coder.hpp"
#include "codec/samples/samples.hpp"
#include "codec/text/lzp.hpp"
#include "codec/text/wide.hpp"
#include "codec/text/words.hpp"
#include "core/agenda.hpp"
#include "core/hash.hpp"
#include "core/per_thread.hpp"
#include "core/topology.hpp"
#include "core/trace.hpp"

namespace furl::archive {
namespace {

// Disjoint stretches of the group. There can be as many as there are copies, each of which adds one.
class Ranges {
  public:
    void add(u64 offset, u64 size) {
        if (size == 0) return;
        u64 end = offset + size;
        auto it = r_.upper_bound(offset);
        if (it != r_.begin() && std::prev(it)->second >= offset) --it;
        for (; it != r_.end() && it->first <= end; it = r_.erase(it)) {
            offset = std::min(offset, it->first);
            end = std::max(end, it->second);
        }
        r_.emplace_hint(it, offset, end);
    }
    [[nodiscard]] bool touches(u64 offset, u64 size) const {
        const auto it = r_.lower_bound(offset + size);  // the last one that begins before the end
        return size && it != r_.begin() && std::prev(it)->second > offset;
    }

    // Calls f(offset, size) for everything in [offset, offset + size) that belongs to a stretch.
    template <class F>
    void each(u64 offset, u64 size, F&& f) const {
        auto it = r_.upper_bound(offset);
        if (it != r_.begin() && std::prev(it)->second > offset) --it;
        for (; it != r_.end() && it->first < offset + size; ++it) {
            const u64 a = std::max(offset, it->first), b = std::min(offset + size, it->second);
            if (a < b) f(a, b - a);
        }
    }

  private:
    std::map<u64, u64> r_;  // beginnings and ends
};

// What a thread needs for the different kinds of blocks.
struct Space {
    lz::Workspace lz;
    std::vector<lz::Sequence> copies;
    quick::Workspace quick;
    runs::Workspace runs;
    text::LzpWorkspace repeats;
    exe::Decoder filter;
    Buffer<u8> tokens, narrow, plain, code, aside;
};
[[nodiscard]] Space& own_space() {
    thread_local PerThread<Space> space;
    return *space;
}

struct Decoder {
    const Group& group;
    const std::function<u8*()>& raw;
    const std::function<Buffer<u8>(usize)>& payload;
    const std::function<void(u64, u64)>& ready;
    const Job& job;
    LiveMap live{group.copies, group.raw_size};
    Ranges wanted{};
    bool everything = false;
    mutable text::Dictionary words{};
    mutable std::once_flag words_read{};
    mutable Stock<samples::Workspace> samples_space{};
    mutable Stock<bwt::Workspace> sort_space{};

    // Whether so many threads work at the same time that the caches they share are too small for all.
    [[nodiscard]] bool crowded() const noexcept { return job.pool.size() > 4; }

    [[nodiscard]] bool needed(const Piece& p) const {
        if (everything) return true;
        bool any = false;
        live.each(p.offset, p.size, [&](u64 at, u64 n) { any = any || wanted.touches(at, n); });
        return any;
    }
    [[nodiscard]] bool needed(const Block& b) const {
        return std::ranges::any_of(b.pieces, [&](const Piece& p) { return needed(p); });
    }
    // The payload of a block, readable kSlack bytes past its end.
    [[nodiscard]] Buffer<u8> checked(usize block) const {
        job.check();
        Buffer<u8> p = payload(block);
        if (static_cast<u32>(hash_leaf(bytes_of(p))) != group.blocks[block].check) throw Damaged{};
        return p;
    }
    [[nodiscard]] static ByteSpan bytes_of(const Buffer<u8>& b) noexcept { return {b.data(), b.size()}; }
    // The words of the group, read when somebody needs them. None if there is no dictionary.
    [[nodiscard]] const text::Dictionary& dictionary() const {
        std::call_once(words_read, [&] {
            const auto block = std::ranges::find(group.blocks, Codec::dictionary, &Block::codec);
            if (block == group.blocks.end()) return;
            FURL_SPAN("dictionary");
            // The operating system's exception for a failing disk would pass call_once by without unwinding,
            // and all others who need the words would wait for ever: so it is turned into one of ours in
            // here.
            run_with_disk([&] {
                std::vector<u8> plain;
                const Buffer<u8> packed = checked(static_cast<usize>(block - group.blocks.begin()));
                if (!unpack_small(bytes_of(packed), plain) || !words.parse(plain)) throw Damaged{};
            });
        });
        return words;
    }
    // Lets write(to) produce the bytes of a piece, in place where possible, and reports them. `write` stays
    // inside [to, to + p.size).
    template <class Write>
    void restore(const Piece& p, Write&& write) const {
        const u64 at = live.raw_at(p.offset);
        if (p.size && live.live_at(at + p.size) == p.offset + p.size &&
            live.raw_at(p.offset + p.size - 1) == at + p.size - 1) {
            write(raw() + at);
        } else {
            Buffer<u8>& aside = own_space().aside;
            aside.resize(p.size + kSlack);
            write(aside.data());
            const u8* from = aside.data();
            u8* const group_at = raw();
            live.each(p.offset, p.size, [&](u64 to, u64 n) {
                std::memcpy(group_at + to, from, static_cast<usize>(n));
                from += n;
            });
        }
        job.bytes_done += p.size;
        live.each(p.offset, p.size, [&](u64 to, u64 n) { ready(to, n); });
    }

    // ---- sorted blocks
    // ---------------------------------------------------------------------------------------

    void restore_sorted(const Piece& p, const u8* data) const {
        Buffer<u8>& tokens = own_space().tokens;
        FURL_SPAN("restore text");
        ByteSpan in{data, p.coded};
        if (p.transform & kRepeats) {
            const usize text = p.transform & kNarrow ? p.narrow : p.size;
            const usize room = p.transform & kWords ? text::Dictionary::bound(text) : text;
            tokens.resize(room + kSlack);
            const usize n = text::lzp_decode(in.data(), in.size(), tokens.data(), room, own_space().repeats);
            if (n == SIZE_MAX) throw Damaged{};
            in = {tokens.data(), n};
        }
        restore(p, [&](u8* to) {
            if (!(p.transform & kReversed)) return restore_text(p, in, to);
            if (in.size() != p.size) throw Damaged{};
            std::reverse_copy(in.begin(), in.end(), to);
        });
    }
    // The last steps for a piece of text: from words without repeats to what it was.
    void restore_text(const Piece& p, ByteSpan in, u8* to) const {
        const auto put_words = [&](u8* at, usize size) {
            if (dictionary().empty() || !words.decode(in, at, size)) throw Damaged{};
        };
        if (!(p.transform & kNarrow)) {
            if (p.transform & kWords) return put_words(to, p.size);
            if (in.size() != p.size) throw Damaged{};
            std::memcpy(to, in.data(), in.size());
            return;
        }
        Buffer<u8>& narrow = own_space().narrow;
        if (p.transform & kWords) {
            narrow.resize(p.narrow + kSlack);
            put_words(narrow.data(), p.narrow);
            in = {narrow.data(), p.narrow};
        }
        if (in.size() != p.narrow || !text::widen(in, to, p.size)) throw Damaged{};
    }

    struct SortedBlock {
        const Block* block = nullptr;
        Buffer<u8> payload;
        usize n = 0;
        u32 lanes = 0;
        std::array<u32, bwt::kMaxLanes> starts{};
        std::vector<ByteSpan> coded;  // parts; empty with `plain` set when stored as they are
        std::vector<char> plain;
        Buffer<u8> sorted, text;
        std::unique_ptr<std::atomic<usize>> parts_left, pieces_left;

        [[nodiscard]] usize border(usize part) const noexcept { return n * part / coded.size(); }
    };

    [[nodiscard]] SortedBlock open_sorted(usize index) const {
        SortedBlock x;
        x.block = &group.blocks[index];
        x.payload = checked(index);
        ByteReader r(bytes_of(x.payload));
        const usize total = r.left();
        x.n = static_cast<usize>(r.number(bwt::kMaxBlock));
        x.lanes = static_cast<u32>(r.number(bwt::kMaxLanes));
        if (!r.ok() || x.n == 0 || x.n != x.block->content() || x.lanes == 0) throw Damaged{};
        for (u32 k = 0; k < x.lanes; ++k)
            for (int i = 0; i < 4; ++i) x.starts[k] |= static_cast<u32>(r.byte()) << (8 * i);
        const usize parts = static_cast<usize>(r.number(std::min<u64>(1024, x.n)));
        if (!r.ok() || parts == 0) throw Damaged{};
        x.coded.resize(parts);
        x.plain.resize(parts);
        std::vector<usize> sizes(parts);
        for (usize k = 0; k < parts; ++k) {
            sizes[k] = static_cast<usize>(r.number(total));
            if (sizes[k] == 0) {
                x.plain[k] = 1;
                sizes[k] = x.border(k + 1) - x.border(k);
            }
        }
        for (usize k = 0; k < parts; ++k) x.coded[k] = r.bytes(sizes[k]);
        if (!r.ok() || !r.at_end()) throw Damaged{};
        x.parts_left = std::make_unique<std::atomic<usize>>(parts);
        x.sorted.resize(x.n + kSlack);
        std::memset(x.sorted.data() + x.n, 0, kSlack);
        return x;
    }

    // Undoes the block sort of a block, then hands its pieces on. Threads that share a cache do it together:
    // the table then stays in that cache, which is several times faster than a block for every thread.
    class Unsorting final : public Agenda::Team {
      public:
        Unsorting(const Decoder& decoder, SortedBlock& block, Agenda& agenda)
            : d_(decoder), x_(block), agenda_(agenda) {}
        [[nodiscard]] usize memory() const noexcept override {
            return bwt::InverseJob::memory(x_.n, d_.crowded());
        }
        void begin() override {
            d_.job.check();
            space_.emplace(d_.sort_space.take());
            x_.text.resize(x_.n + kSlack);  // often what another block has just given back
            std::memset(x_.text.data() + x_.n, 0, kSlack);
            unsort_ = std::make_unique<bwt::InverseJob>(x_.sorted.data(), x_.n, x_.starts.data(), x_.lanes,
                                                        x_.text.data(), **space_, d_.crowded());
        }
        void work() override {
            FURL_SPAN("unsort");
            unsort_->work();
        }
        void end() override {
            if (!unsort_->finish()) throw Damaged{};
            unsort_.reset();
            space_.reset();
            x_.sorted.release();
            const u8* from = x_.text.data();
            x_.pieces_left = std::make_unique<std::atomic<usize>>(x_.block->pieces.size());
            for (const Piece& p : x_.block->pieces) {
                agenda_.add([&d = d_, &x = x_, &p, from] {
                    if (d.needed(p)) d.restore_sorted(p, from);
                    if (x.pieces_left->fetch_sub(1, std::memory_order_acq_rel) == 1) x.text.release();
                });
                from += p.coded;
            }
        }

      private:
        const Decoder& d_;
        SortedBlock& x_;
        Agenda& agenda_;
        std::optional<Stock<bwt::Workspace>::Lease> space_;
        std::unique_ptr<bwt::InverseJob> unsort_;
    };

    // From the archive back to the sorted text. The last part is followed by the unsorting.
    void decode_part(SortedBlock& x, usize part, Agenda& agenda) const {
        job.check();
        {
            FURL_SPAN("runs");
            runs::Workspace& space = own_space().runs;
            const usize a = x.border(part), size = x.border(part + 1) - a;
            if (x.plain[part]) {
                std::memcpy(x.sorted.data() + a, x.coded[part].data(), size);
            } else if (!runs::decode(x.coded[part].data(), x.coded[part].size(), x.sorted.data() + a, size,
                                     space)) {
                throw Damaged{};
            }
        }
        if (x.parts_left->fetch_sub(1, std::memory_order_acq_rel) != 1) return;
        x.payload.release();
        agenda.add(std::make_unique<Unsorting>(*this, x, agenda));
    }
    // Large blocks have several parts, which are tasks of their own. Any others are read by the thread that
    // decodes them, so that few are in memory at a time.
    [[nodiscard]] static bool is_large(const Block& b) noexcept { return b.content() > (u64{3} << 20); }
    void decode_all_parts(SortedBlock& x, usize index, Agenda& agenda) const {
        x = open_sorted(index);
        for (usize part = 0; part < x.coded.size(); ++part) decode_part(x, part, agenda);
    }
    // ---- pictures and sound
    // ----------------------------------------------------------------------------------

    void restore_samples(usize index) const {
        const Buffer<u8> in = checked(index);
        ByteReader r(bytes_of(in));
        samples::Shape s;
        const u32 kind = r.byte();
        s.width = static_cast<u8>(1 + (kind & 1));
        s.big = kind & 2;
        s.negative = kind & 4;
        s.channels = static_cast<u8>(1 + (kind >> 3));
        s.row = static_cast<u32>(r.number(samples::kMaxRow));
        s.skip = static_cast<u32>(r.number(63));
        const ByteSpan body = r.bytes(r.left());
        if (!r.ok() || !s.valid()) throw Damaged{};
        FURL_SPAN("samples");
        auto space = samples_space.take();
        const Piece& p = group.blocks[index].pieces.front();
        restore(p, [&](u8* to) {
            if (!samples::decode(body.data(), body.size(), to, p.size, s, *space)) throw Damaged{};
        });
    }

    void restore_stored(usize index) const {
        const Buffer<u8> in = checked(index);
        usize at = 0;
        for (const Piece& p : group.blocks[index].pieces) {
            if (needed(p)) restore(p, [&](u8* to) { std::memcpy(to, in.data() + at, p.size); });
            at += p.size;
        }
    }

    // Everything in such a block is there at once, and nothing else has to wait for it.
    void restore_quick(usize index) const {
        const Buffer<u8> in = checked(index);
        const Block& b = group.blocks[index];
        const usize content = static_cast<usize>(b.content());
        ByteReader r(bytes_of(in));
        const usize size = static_cast<usize>(r.number(in.size()));
        const ByteSpan body = r.bytes(size ? size : content);
        std::vector<ByteSpan> sides;
        for (const Piece& p : b.pieces) sides.push_back(p.transform & kCode ? r.sized() : ByteSpan{});
        if (!r.ok() || !r.at_end()) throw Damaged{};
        quick::Workspace& space = own_space().quick;
        if (size && b.pieces.size() == 1 && !b.pieces[0].transform) {
            FURL_SPAN("quick");
            return restore(b.pieces[0], [&](u8* to) {
                if (!quick::decode(body.data(), size, to, content, space)) throw Damaged{};
            });
        }
        Buffer<u8>& plain = own_space().plain;
        const u8* from = body.data();
        if (size) {
            FURL_SPAN("quick");
            plain.resize(content + kSlack);
            if (!quick::decode(body.data(), size, plain.data(), content, space)) throw Damaged{};
            std::memset(plain.data() + content, 0, kSlack);
            from = plain.data();
        }
        for (usize k = 0; k < b.pieces.size(); from += b.pieces[k++].coded)
            if (needed(b.pieces[k])) restore_matched(b.pieces[k], from, sides[k]);
    }

    // ---- LZ blocks
    // -------------------------------------------------------------------------------------------

    struct LzBlock {
        usize index = 0;  // among the group's blocks
        usize at = 0;     // in the lane
        usize size = 0;
        bool take = false;  // to be decoded
        bool decoded = false;
        bool restored = false;  // nothing left to do
        bool open = false;      // has copies from before the block
        Buffer<u8> payload;     // with the side streams
        Buffer<lz::Sequence> copies;
        std::vector<ByteSpan> sides;
    };

    void restore_matched(const Piece& p, const u8* main, ByteSpan side) const {
        FURL_SPAN("restore code");
        restore(p, [&](u8* to) {
            if (p.transform & kCode) {
                exe::Decoder& filter = own_space().filter;
                // it may write a little past the end, which can belong to a neighbour
                Buffer<u8>& code = own_space().code;
                code.resize(p.size + kSlack);
                if (!filter.decode({main, p.coded}, side, {code.data(), p.size})) throw Damaged{};
                std::memcpy(to, code.data(), p.size);
            } else {
                restore_text(p, {main, p.coded}, to);
            }
        });
    }

    // All LZ blocks of one lane; they form a stream of their own.
    class LzLane {
      public:
        // Finds the blocks that are wanted and the ones they depend on.
        LzLane(const Decoder& decoder, Lane which, Agenda& agenda) : d_(decoder), agenda_(agenda) {
            usize total = 0;
            bool any = false;
            for (usize i = 0; i < d_.group.blocks.size(); ++i) {
                const Block& b = d_.group.blocks[i];
                if (b.codec != Codec::lz || b.lane != which) continue;
                LzBlock x;
                x.index = i;
                x.at = total;
                x.size = static_cast<usize>(b.content());
                x.take = d_.needed(b);
                any |= x.take;
                total += x.size;
                lane_.push_back(std::move(x));
            }
            if (!any) return;
            stream_.resize(total + kSlack);
            if (!d_.everything) follow_references();
            for (usize i = 0; i < lane_.size(); ++i) {
                if (!lane_[i].take) continue;
                order_.push_back(i);
            }
        }
        LzLane(const LzLane&) = delete;
        LzLane& operator=(const LzLane&) = delete;

        [[nodiscard]] usize count() const noexcept { return order_.size(); }
        [[nodiscard]] const Block& block(usize k) const noexcept {
            return d_.group.blocks[lane_[order_[k]].index];
        }
        // To be called once for every block, by any thread. Puts the pieces that can be restored by then on
        // the agenda.
        void decode(usize k) {
            LzBlock& x = lane_[order_[k]];
            if (x.decoded) return finish_ready();
            decode_one(x);
            if (x.open) {
                {
                    const std::scoped_lock lock(mutex_);
                    x.decoded = true;
                }
                return finish_ready();
            }
            // Without copies from other blocks it is complete, and this thread has it in its cache. But
            // others may be waiting for it, so its first piece comes last and the rest is for whoever has
            // time.
            x.copies.release();
            struct {
                const Piece* piece = nullptr;
                const u8* main = nullptr;
                ByteSpan side;
            } mine;
            bool alone = true;
            each_piece(x, [&](const Piece& p, const u8* main, ByteSpan side) {
                if (!mine.piece) {
                    mine = {&p, main, side};
                    return;
                }
                agenda_.add([&d = d_, &p, main, side] { d.restore_matched(p, main, side); });
                alone = false;
            });
            {
                const std::scoped_lock lock(mutex_);
                x.restored = x.decoded = true;
            }
            finish_ready();
            if (mine.piece) d_.restore_matched(*mine.piece, mine.main, mine.side);
            if (alone) x.payload.release();
        }

      private:
        void decode_one(LzBlock& x) {
            lz::Workspace& space = own_space().lz;
            FURL_SPAN("lz");
            x.payload = d_.checked(x.index);
            ByteReader r(bytes_of(x.payload));
            const usize size = static_cast<usize>(r.number(x.payload.size()));
            const ByteSpan body = r.bytes(size ? size : x.size);
            for (const Piece& p : d_.group.blocks[x.index].pieces)
                if (p.transform & kCode) x.sides.push_back(r.sized());
            if (!r.ok() || !r.at_end()) throw Damaged{};
            if (size) {
                // One list per thread that keeps its size: growing lists for every block would mean big
                // blocks of memory coming and going, for which all other threads have to wait.
                std::vector<lz::Sequence>& copies = own_space().copies;
                copies.reserve(x.size / 8);
                if (!lz::decode(body.data(), body.size(), stream_.data() + x.at, x.size, x.at, copies, x.open,
                                space))
                    throw Damaged{};
                if (x.open) {
                    x.copies.resize(copies.size());
                    std::ranges::copy(copies, x.copies.data());
                }
            } else {
                std::memcpy(stream_.data() + x.at, body.data(), x.size);
            }
        }
        // When only some blocks are wanted, their references lead to the others they depend on. Decodes all
        // of them.
        void follow_references() {
            std::vector<usize> filled;  // blocks that can be referred to: some have nothing in the lane
            for (usize i = 0; i < lane_.size(); ++i)
                if (lane_[i].size) filled.push_back(i);
            std::vector<usize> fresh;
            for (usize i = 0; i < lane_.size(); ++i)
                if (lane_[i].take) fresh.push_back(i);
            while (!fresh.empty()) {
                d_.job.pool.each(fresh.size(), Priority::normal,
                                 [&](usize k) { decode_one(lane_[fresh[k]]); });
                std::vector<usize> next;
                for (usize i : fresh) {
                    LzBlock& x = lane_[i];
                    x.decoded = true;
                    if (!x.open) continue;
                    usize pos = x.at;
                    for (const lz::Sequence& s : std::span(x.copies.data(), x.copies.size())) {
                        pos += s.literals;
                        if (s.length && pos - s.distance < x.at) {
                            const usize from = pos - s.distance, to = std::min(from + s.length, x.at);
                            auto it = std::ranges::upper_bound(filled, from, {},
                                                               [&](usize k) { return lane_[k].at; });
                            for (--it; it != filled.end() && lane_[*it].at < to; ++it)
                                if (!lane_[*it].take) {
                                    lane_[*it].take = true;
                                    next.push_back(*it);
                                }
                        }
                        pos += s.length;
                    }
                }
                fresh = std::move(next);
            }
        }
        // Calls f(piece, its bytes, its side stream) for all pieces of a block that are wanted.
        template <class F>
        void each_piece(const LzBlock& x, F&& f) const {
            const u8* main = stream_.data() + x.at;
            usize side = 0;
            for (const Piece& p : d_.group.blocks[x.index].pieces) {
                const ByteSpan s = p.transform & kCode ? x.sides[side++] : ByteSpan{};
                if (d_.needed(p)) f(p, main, s);
                main += p.coded;
            }
        }
        // Fills in what blocks have from other blocks and hands their pieces on, strictly in lane order, as
        // far as blocks are decoded. By one thread, whichever gets there: nearly every block needs the end of
        // the one before it, so several threads would only wait for each other.
        void finish_ready() {
            std::unique_lock lock(mutex_);
            if (busy_) return;
            busy_ = true;
            while (next_ < order_.size() && lane_[order_[next_]].decoded) {
                LzBlock& x = lane_[order_[next_]];
                lock.unlock();
                if (x.open) {
                    FURL_SPAN("resolve");
                    lz::resolve(stream_.data() + x.at, x.size, {x.copies.data(), x.copies.size()});
                }
                x.copies.release();
                if (!x.restored)
                    each_piece(x, [&](const Piece& p, const u8* main, ByteSpan side) {
                        agenda_.add([&d = d_, &p, main, side] { d.restore_matched(p, main, side); });
                    });
                lock.lock();
                ++next_;
            }
            busy_ = false;
        }

        const Decoder& d_;
        Agenda& agenda_;
        std::vector<LzBlock> lane_;
        std::vector<usize> order_;  // the blocks to decode
        Buffer<u8> stream_;
        std::mutex mutex_;
        usize next_ = 0;  // the first in order_ that has not been handed on
        bool busy_ = false;
    };

    // ---- copies
    // ----------------------------------------------------------------------------------------------

    // Copies whose sources hold results of other copies have to wait for those. `copies` are sorted by
    // target.
    void make_copies(std::span<const Copy> copies) const {
        std::vector<std::vector<usize>> rounds;
        std::vector<u32> round(copies.size());
        for (usize i = 0; i < copies.size(); ++i) {
            const Copy& c = copies[i];
            const auto made = copies.first(i);
            auto it = std::ranges::upper_bound(made, c.from, {}, [](const Copy& x) { return x.to + x.size; });
            for (; it != made.end() && it->to < c.from + c.size; ++it)
                round[i] = std::max(round[i], round[static_cast<usize>(it - made.begin())] + 1);
            if (rounds.size() <= round[i]) rounds.resize(round[i] + 1);
            rounds[round[i]].push_back(i);
        }
        for (const auto& list : rounds) {
            // tasks of about the same number of bytes
            constexpr u64 kTask = u64{32}
                                  << 10;  // small, because finishing a stretch of a file means more work
            std::vector<usize> borders{0};
            u64 bytes = 0;
            for (usize k = 0; k < list.size(); ++k) {
                bytes += copies[list[k]].size;
                if (bytes < kTask && k + 1 < list.size()) continue;
                borders.push_back(k + 1);
                bytes = 0;
            }
            job.pool.each(borders.size() - 1, Priority::normal, [&](usize t) {
                job.check();
                FURL_SPAN("copies");
                u8* const group_at = raw();
                for (usize k = borders[t]; k < borders[t + 1]; ++k) {
                    const Copy& c = copies[list[k]];
                    std::memcpy(group_at + c.to, group_at + c.from, c.size);
                    job.bytes_done += c.size;
                    ready(c.to, c.size);
                }
            });
        }
    }

    // Holes were zeros when the repeats were found, so a copy can begin or end in one. Nobody else looks at
    // them.
    void fill_holes(std::span<const Copy> copies) const {
        if (std::ranges::none_of(group.copies, &Copy::is_hole)) return;
        Ranges sources;
        for (const Copy& c : copies) sources.add(c.from, c.size);
        for (const Copy& c : group.copies)
            if (c.is_hole())
                sources.each(c.to, c.size,
                             [&](u64 at, u64 n) { std::memset(raw() + at, 0, static_cast<usize>(n)); });
    }

    // ---- everything together
    // ---------------------------------------------------------------------------------

    void restore_alone(usize index) const {
        switch (group.blocks[index].codec) {
            case Codec::samples:
                return restore_samples(index);
            case Codec::quick:
                return restore_quick(index);
            default:
                return restore_stored(index);
        }
    }

    void run(std::span<const Stretch> want, bool chained) {
        everything = want.empty();
        for (const Stretch& s : want) wanted.add(s.offset, s.size);
        // Copies may build on each other, but always on something earlier: going backwards finds all of them.
        std::vector<Copy> copies;
        for (const Copy& c : std::views::reverse(group.copies)) {
            if (c.is_hole() || (!everything && !wanted.touches(c.to, c.size))) continue;
            copies.push_back(c);
            if (!everything) wanted.add(c.from, c.size);
        }
        std::ranges::reverse(copies);

        Agenda agenda(job.pool);
        std::vector<usize> sorted_list;
        for (usize i = 0; i < group.blocks.size(); ++i)
            if (group.blocks[i].codec == Codec::sorted && needed(group.blocks[i])) sorted_list.push_back(i);
        std::vector<SortedBlock> sorted(sorted_list.size());
        job.pool.each(sorted.size(), Priority::urgent, [&](usize i) {
            if (is_large(group.blocks[sorted_list[i]])) sorted[i] = open_sorted(sorted_list[i]);
        });
        LzLane code(*this, Lane::code, agenda), text(*this, Lane::text, agenda);

        // The longest tasks come first. How long they take depends mostly on the size they are coded in, and
        // when a sorted block has been read, half of the work on it is still to be done. LZ blocks may need
        // the ones before them. If that is likely, they come before all others and in their order: what
        // follows them has to be done one by one, and so it can go on while the rest of the list is worked
        // on.
        struct Task {
            u64 cost;
            enum : u8 { words, sorted, part, code, text, other } kind;
            u32 index, part_index;
        };
        std::vector<Task> tasks;
        if (std::ranges::any_of(group.blocks, [&](const Block& b) {
                return std::ranges::any_of(b.pieces,
                                           [&](const Piece& p) { return p.transform & kWords && needed(p); });
            }))
            tasks.push_back({~u64{0}, Task::words, 0, 0});  // others will wait for it
        for (u32 i = 0; i < sorted.size(); ++i) {
            if (sorted[i].coded.empty())
                tasks.push_back({u64{group.blocks[sorted_list[i]].size} * 2, Task::sorted, i, 0});
            for (u32 k = 0; k < sorted[i].coded.size(); ++k)
                tasks.push_back({u64{sorted[i].coded[k].size()} * 2, Task::part, i, k});
        }
        const auto cost_of = [](const Block& b) {
            return (b.codec == Codec::stored ? b.size / 32 : u64{b.size}) + b.content() / 64;
        };
        for (u32 k = 0; k < code.count(); ++k)
            tasks.push_back({chained ? ~u64{0} : cost_of(code.block(k)), Task::code, k, 0});
        for (u32 k = 0; k < text.count(); ++k)
            tasks.push_back({~u64{0}, Task::text, k, 0});  // only made in chains
        usize samples_blocks = 0;
        for (u32 i = 0; i < group.blocks.size(); ++i) {
            const Block& b = group.blocks[i];
            if ((b.codec != Codec::stored && b.codec != Codec::samples && b.codec != Codec::quick) ||
                !needed(b))
                continue;
            samples_blocks += b.codec == Codec::samples;
            tasks.push_back({cost_of(b), Task::other, i, 0});
        }
        std::ranges::stable_sort(tasks, std::greater{}, &Task::cost);
        samples_space.expect(samples_blocks);
        sort_space.expect(sorted.size());

        const auto work = [&](usize i) {
            const Task& t = tasks[i];
            switch (t.kind) {
                case Task::words:
                    return static_cast<void>(dictionary());
                case Task::sorted:
                    return decode_all_parts(sorted[t.index], sorted_list[t.index], agenda);
                case Task::part:
                    return decode_part(sorted[t.index], t.part_index, agenda);
                case Task::code:
                    return code.decode(t.index);
                case Task::text:
                    return text.decode(t.index);
                case Task::other:
                    return restore_alone(t.index);
            }
        };
        agenda.run(tasks.size(), work, static_cast<usize>(1 + group.raw_size / (16 << 10)));
        fill_holes(copies);
        make_copies(copies);
    }
};

}  // namespace

void decode_group(const Group& group, std::span<const Stretch> wanted, const std::function<u8*()>& raw,
                  const std::function<Buffer<u8>(usize)>& payload, const std::function<void(u64, u64)>& ready,
                  const Job& job, bool chained) {
    FURL_SPAN("(decode)");
    Decoder d{group, raw, payload, ready, job};
    d.run(wanted, chained);
}

bool unpack_small(ByteSpan packed, std::vector<u8>& data) {
    if (packed.empty()) return false;
    ByteReader r(packed);
    const u32 method = r.byte();
    if (method == 0) {
        data.assign(packed.begin() + 1, packed.end());
        return true;
    }
    const usize n = static_cast<usize>(r.number(method == 1 ? bwt::kMaxBlock : lz::kMaxBlock));
    if (!r.ok() || n == 0) return false;
    Buffer<u8> out(n + kSlack);
    if (method == 1) {
        const u32 start = static_cast<u32>(r.number(~0u));
        const ByteSpan rest = r.bytes(r.left());
        if (!r.ok()) return false;
        // the coder may look a little past its input
        Buffer<u8> in(rest.size() + kSlack), sorted(n + kSlack);
        std::memcpy(in.data(), rest.data(), rest.size());
        std::memset(in.data() + rest.size(), 0, kSlack);
        runs::Workspace run_space;
        bwt::Workspace space;
        if (!runs::decode(in.data(), rest.size(), sorted.data(), n, run_space)) return false;
        std::memset(sorted.data() + n, 0, kSlack);
        if (!bwt::inverse(sorted.data(), n, &start, 1, out.data(), space)) return false;
    } else if (method == 2) {
        const ByteSpan rest = r.bytes(r.left());
        Buffer<u8> in(rest.size() + kSlack);
        std::memcpy(in.data(), rest.data(), rest.size());
        std::memset(in.data() + rest.size(), 0, kSlack);
        lz::Workspace space;
        std::vector<lz::Sequence> copies;
        bool open = false;
        if (!lz::decode(in.data(), rest.size(), out.data(), n, 0, copies, open, space)) return false;
    } else {
        return false;
    }
    data.assign(out.begin(), out.begin() + n);
    return true;
}

}  // namespace furl::archive
