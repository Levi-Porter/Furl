// furl::Archive: listing, extracting, testing and previewing.
#include <windows.h>

#include <algorithm>
#include <deque>
#include <mutex>
#include <numeric>
#include <set>

#include "archive/container.hpp"
#include "archive/contents.hpp"
#include "archive/group.hpp"
#include "archive/other/other.hpp"
#include "archive/progress.hpp"
#include "core/hash.hpp"
#include "core/trace.hpp"

namespace furl {
namespace {

using namespace archive;

class ArchiveImpl final : public Contents {
  public:
    explicit ArchiveImpl(Container c) : Contents(c.file.path()), c_(std::move(c)) {
        const auto& items = c_.index.items;
        list(items);
        // share of every file in the packed size: by the compression of the data it lies in
        struct Span {
            u64 begin, end;
            double ratio;
        };
        std::vector<Span> spans;
        for (const Group& g : c_.index.groups) {
            const LiveMap live(g.copies, g.raw_size);
            for (const Block& b : g.blocks) {
                u64 raw = 0;
                for (const Piece& p : b.pieces) raw += p.size;
                const double share = static_cast<double>(b.size) / static_cast<double>(std::max<u64>(raw, 1));
                for (const Piece& p : b.pieces)
                    live.each(p.offset, p.size, [&](u64 at, u64 n) {
                        spans.push_back({g.start + at, g.start + at + n, share});
                    });
            }
        }
        std::ranges::sort(spans, {}, &Span::begin);
        std::vector<double> before(spans.size() + 1);
        for (usize i = 0; i < spans.size(); ++i)
            before[i + 1] = before[i] + spans[i].ratio * static_cast<double>(spans[i].end - spans[i].begin);
        const auto packed_until = [&](u64 at) {
            const auto it = std::ranges::upper_bound(spans, at, {}, &Span::begin);
            if (it == spans.begin()) return 0.0;
            const auto& s = *std::prev(it);
            return before[static_cast<usize>(std::prev(it) - spans.begin())] +
                   s.ratio * static_cast<double>(std::min(at, s.end) - s.begin);
        };
        for (usize e = 0; e < entries_.size(); ++e)
            if (const Item& f = items[order_[e]]; f.size)
                entries_[e].packed =
                    static_cast<u64>(packed_until(f.start + f.size) - packed_until(f.start) + 0.5);
        info_.bytes_packed = c_.file_size;
        info_.format_version = kFormatVersion;
        info_.level = c_.index.level;
        info_.encrypted = c_.header.encrypted;
        info_.created = c_.index.created;
        info_.comment = c_.index.comment;
        std::array<MethodShare, kLanes> shares{
            {{L"Stored"}, {L"Text"}, {L"Tables"}, {L"Programs"}, {L"Pictures and sound"}}};
        std::set<u64> starts;
        for (const Item& f : items) {
            if (f.size && !starts.insert(f.start).second) info_.bytes_deduplicated += f.size;
        }
        for (const Group& g : c_.index.groups)
            for (const Copy& x : g.copies) info_.bytes_deduplicated += x.is_hole() ? 0 : x.size;
        for (const Group& g : c_.index.groups)
            for (const Block& b : g.blocks) {
                ++info_.blocks;
                MethodShare& s = shares[static_cast<usize>(b.lane)];
                s.bytes_packed += b.size;
                for (const Piece& p : b.pieces) s.bytes_in += p.size;
            }
        for (MethodShare& s : shares)
            if (s.bytes_in) info_.methods.push_back(std::move(s));
    }

  private:
    [[nodiscard]] Result<> decode(std::vector<u32> items, Target& target, Pool& pool, Reporter& reporter,
                                  std::stop_token stop, u64 limit) override;
    // the index has been checked: there is as much content as it says
    [[nodiscard]] bool sizes_are_certain() const noexcept override { return true; }

    Container c_;
};

// The part of an item that lies in one group.
struct Part {
    u64 offset, size;  // in the group
    u64 item_offset;
    u32 item;
    u32 state;  // index into the progress table
};

// Who still needs the parts of a big file that is being made: one for every leaf that is still to come, and
// others who look at them. A part that nobody needs can be let go of.
class Needed {
  public:
    // Makes room for the parts up to a position in a file. Nobody else may be here meanwhile.
    void grow(u64 until, u64 file_size) {
        while (parts_.size() * size_ < until) {
            const u64 left = file_size - parts_.size() * size_;
            parts_.emplace_back(static_cast<u32>((std::min(left, size_) + kHashLeaf - 1) / kHashLeaf));
        }
    }
    [[nodiscard]] bool empty() const noexcept { return parts_.empty(); }
    // False if the part has gone already.
    [[nodiscard]] bool hold(usize part) noexcept {
        u32 n = parts_[part].load(std::memory_order_relaxed);
        while (n && !parts_[part].compare_exchange_weak(n, n + 1)) {
        }
        return n != 0;
    }
    // True for the last one.
    [[nodiscard]] bool drop(usize part) noexcept { return parts_[part].fetch_sub(1) == 1; }

  private:
    const u64 size_ = io::part_size();
    std::deque<std::atomic<u32>> parts_;
};

// Touches the pages of a mapped file that is being made, before those come who have something to write. When
// many threads need new pages of a file at the same time, they spend most of it waiting for each other in the
// system.
constexpr unsigned kManyThreads = 8;
void bring_in(u8* at, u64 size, const std::stop_token& enough) {
    FURL_SPAN("bring in");
    for (u64 i = 0; i < size && !enough.stop_requested(); i += 4096)
        _InterlockedCompareExchange8(reinterpret_cast<char*>(at + i), 0,
                                     0);  // others may be writing there already
}

Result<> ArchiveImpl::decode(std::vector<u32> list, Target& target, Pool& pool, Reporter& reporter,
                             std::stop_token stop, u64 limit) {
    FURL_SPAN("(contents)");
    const auto& items = c_.index.items;
    std::erase_if(list, [&](u32 i) { return items[i].folder || items[i].size == 0; });
    std::ranges::sort(list, [&](u32 a, u32 b) { return items[a].start < items[b].start; });
    struct State {
        std::atomic<u64> left;
        std::vector<u64> leaves;
        std::atomic<bool> good{true};
        Needed parts{};  // of a file that has several
    };
    std::vector<State> states(list.size());
    const u64 part_size = io::part_size();
    for (usize k = 0; k < list.size(); ++k) states[k].left = std::min(items[list[k]].size, limit);
    try {
        usize first = 0;
        for (const Group& g : c_.index.groups) {
            if (stop.stop_requested()) throw Cancelled{};
            // which stretches of this group are wanted, and by whom
            const u64 g_end = g.start + g.raw_size;
            while (first < list.size() &&
                   items[list[first]].start + std::min(items[list[first]].size, limit) <= g.start)
                ++first;
            std::vector<Part> parts;
            for (usize k = first; k < list.size() && items[list[k]].start < g_end; ++k) {
                const u64 a = items[list[k]].start, b = a + std::min(items[list[k]].size, limit);
                if (b <= g.start) continue;
                const u64 from = std::max(a, g.start), to = std::min(b, g_end);
                parts.push_back({from - g.start, to - from, from - a, list[k], static_cast<u32>(k)});
            }
            if (parts.empty()) continue;
            std::vector<Stretch> wanted;
            u64 covered = 0;
            for (const Part& p : parts) {
                covered += p.size;
                wanted.push_back({p.offset, p.size});
            }
            if (covered >= g.raw_size) wanted.clear();

            const bool check = limit == ~u64{0};
            for (const Part& p : parts) {
                // the next group goes on where a leaf begins
                if (check && p.item_offset % kHashLeaf) throw Damaged{};
                if (check && items[p.item].size > part_size)
                    states[p.state].parts.grow(p.item_offset + p.size, items[p.item].size);
            }
            const auto done_with = [&](const Part& p, usize part) {
                Needed& needed = states[p.state].parts;
                if (!needed.empty() && needed.drop(part)) target.let_go(p.item, part);
            };
            // room for as many checksums as there is content, not for as many as a file claims to need
            for (const Part& p : parts)
                states[p.state].leaves.resize(
                    static_cast<usize>((p.item_offset + p.size + kHashLeaf - 1) / kHashLeaf));
            // Where the group goes: a group that is all one file is decoded straight into that file. To make
            // room for a big file, or to get rid of the one that is in its place, takes a moment, in which
            // the decoding can already begin.
            const bool one_file = check && parts.size() == 1 && parts[0].size == g.raw_size;
            struct Room {
                std::once_flag once;
                u8* at = nullptr;
                bool direct = false;
                Buffer<u8> memory;
            } room;
            const std::function<u8*()> raw = [&] {
                std::call_once(room.once, [&] {
                    if (one_file) room.at = target.direct(parts[0].item, parts[0].item_offset);
                    room.direct = room.at != nullptr;
                    if (room.direct) return;
                    room.memory.resize(static_cast<usize>(g.raw_size) + kSlack);
                    room.at = room.memory.data();
                });
                return room.at;
            };
            std::jthread early;
            if (g.raw_size >= 1 << 20)
                early = std::jthread([&](const std::stop_token& enough) {
                    try {
                        u8* const at = raw();
                        if (!room.direct || pool.size() < kManyThreads) return;
                        const Part& p = parts[0];
                        Needed& needed = states[p.state].parts;
                        for (u64 from = p.item_offset, end = from + p.size; from < end;) {
                            const usize part = static_cast<usize>(from / part_size);
                            const u64 to = std::min(end, (part + 1) * part_size);
                            if (needed.empty() || needed.hold(part)) {
                                run_with_disk(
                                    [&] { bring_in(at + (from - p.item_offset), to - from, enough); });
                                done_with(p, part);
                            }
                            from = to;
                        }
                    } catch (...) {  // whoever needs it will try again and report it
                    }
                });
            std::vector<std::atomic<u64>> left(parts.size());
            for (usize i = 0; i < parts.size(); ++i) left[i] = parts[i].size;

            // Every stretch goes out as soon as it is there, by the thread that has it in its cache.
            // Checksums need whole leaves; the thread that brings the last bytes of one computes it. Small
            // files wait until they are complete and are written at once.
            std::vector<usize> first_leaf(parts.size() + 1);
            for (usize i = 0; i < parts.size(); ++i)
                first_leaf[i + 1] =
                    first_leaf[i] + (parts[i].size > kHashLeaf
                                         ? static_cast<usize>((parts[i].size + kHashLeaf - 1) / kHashLeaf)
                                         : 0);
            std::vector<std::atomic<u32>> leaf_left(first_leaf.back());
            for (usize i = 0; i < parts.size(); ++i)
                for (usize k = first_leaf[i]; k < first_leaf[i + 1]; ++k)
                    leaf_left[k] = static_cast<u32>(
                        std::min<u64>(kHashLeaf, parts[i].size - (k - first_leaf[i]) * kHashLeaf));
            const auto arrived = [&](usize i, u64 at, u64 n) {
                const Part& p = parts[i];
                State& s = states[p.state];
                const u8* const data = room.at + p.offset;
                if (first_leaf[i + 1] != first_leaf[i]) {
                    if (!room.direct)
                        target.write(p.item, p.item_offset + at, {data + at, static_cast<usize>(n)});
                    for (u64 x = at; check && x < at + n;) {
                        const u64 k = x / kHashLeaf, end = std::min(at + n, (k + 1) * kHashLeaf);
                        const u32 bytes = static_cast<u32>(end - x);
                        if (leaf_left[first_leaf[i] + k].fetch_sub(bytes) == bytes) {
                            s.leaves[static_cast<usize>(p.item_offset / kHashLeaf + k)] =
                                hash_leaf({data + k * kHashLeaf,
                                           static_cast<usize>(std::min(kHashLeaf, p.size - k * kHashLeaf))});
                            done_with(p, static_cast<usize>((p.item_offset + k * kHashLeaf) / part_size));
                        }
                        x = end;
                    }
                }
                if (left[i].fetch_sub(n) != n) return;
                if (first_leaf[i + 1] == first_leaf[i]) {
                    if (check)
                        s.leaves[static_cast<usize>(p.item_offset / kHashLeaf)] =
                            hash_leaf({data, static_cast<usize>(p.size)});
                    if (!room.direct) target.write(p.item, p.item_offset, {data, static_cast<usize>(p.size)});
                    if (check) done_with(p, static_cast<usize>(p.item_offset / part_size));
                }
                if (s.left.fetch_sub(p.size) == p.size) {
                    FURL_SPAN("finish file");
                    const Item& item = items[p.item];
                    const bool good = !check || hash_combine(s.leaves, item.size) == item.checksum;
                    if (room.direct && early.joinable()) {
                        early.request_stop();
                        early.join();
                    }
                    target.close(p.item, good);
                    if (!good) s.good = false;
                    ++reporter.files_done;
                    s.leaves = {};
                }
            };
            const auto ready = [&](u64 offset, u64 size) {
                // parts are sorted by offset and do not overlap
                auto it = std::ranges::upper_bound(parts, offset, {},
                                                   [](const Part& p) { return p.offset + p.size; });
                for (; it != parts.end() && it->offset < offset + size; ++it) {
                    const u64 a = std::max(offset, it->offset),
                              b = std::min(offset + size, it->offset + it->size);
                    arrived(static_cast<usize>(it - parts.begin()), a - it->offset, b - a);
                }
            };
            // Compressed blocks are read when they are needed, by the thread that needs them. A mapping of
            // the archive would bring more work with it than the copying, and most of that in the end, when
            // nobody else has anything to do.
            std::mutex mutex;
            std::optional<Error> read_error;
            const auto payload = [&](usize b) -> Buffer<u8> {
                FURL_SPAN("read");
                reporter.bytes_packed += g.blocks[b].size;
                if (auto r = c_.read(g, b)) {
                    r->resize(g.blocks[b].size);
                    return std::move(*r);
                } else {
                    const std::scoped_lock lock(mutex);
                    if (!read_error) read_error = std::move(r.error());
                    throw Damaged{};
                }
            };
            const Job job{pool, stop, reporter.bytes_done};
            // what repeats are copied from is needed until all of them have been made
            std::vector<usize> sources;
            if (Needed& needed = states[parts[0].state].parts; one_file && !needed.empty()) {
                const u64 from = parts[0].item_offset;
                std::vector<char> is_source(static_cast<usize>((from + g.raw_size - 1) / part_size + 1));
                for (const Copy& c : g.copies) {
                    if (c.is_hole() || c.size == 0) continue;
                    const u64 last = (from + c.from + c.size - 1) / part_size;
                    for (u64 part = (from + c.from) / part_size; part <= last; ++part)
                        is_source[static_cast<usize>(part)] = 1;
                }
                for (usize part = 0; part < is_source.size(); ++part)
                    if (is_source[part] && needed.hold(part)) sources.push_back(part);
            }
            try {
                decode_group(g, wanted, raw, payload, ready, job, info_.level == Level::maximum);
                for (const usize part : sources) done_with(parts[0], part);
            } catch (const Damaged&) {
                if (read_error) return std::unexpected(*read_error);
                throw;
            }
        }
        trim_memory(pool);
    } catch (const Cancelled&) {
        return std::unexpected(Error{Errc::cancelled});
    } catch (const Damaged&) {
        return std::unexpected(corrupt(path()));
    } catch (const DiskFailed&) {
        return std::unexpected(Error{Errc::io, L"The disk failed.", {}});
    } catch (const Error& e) {
        return std::unexpected(e);
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error{Errc::out_of_memory, {}, path()});
    } catch (const std::exception&) {
        return std::unexpected(Error{Errc::io, {}, path()});
    }
    for (usize k = 0; k < list.size(); ++k) {
        if (!states[k].good)
            return std::unexpected(Error{Errc::corrupt, L"A checksum does not agree.", items[list[k]].path});
        // nobody writes to holes, so a file that lies over one never gets complete
        if (states[k].left)
            return std::unexpected(
                Error{Errc::corrupt, L"A part of the content is missing.", items[list[k]].path});
    }
    return {};
}

}  // namespace

Result<std::unique_ptr<Archive>> Archive::open(const fs::path& path, std::wstring_view password,
                                               std::stop_token stop) {
    const Error cancelled{Errc::cancelled};
    try {
        if (stop.stop_requested()) return std::unexpected(cancelled);
        auto c = Container::open(path, password, stop);
        if (!c && c.error().code == Errc::not_an_archive)
            return guarded(path, [&]() -> Result<std::unique_ptr<Archive>> {
                return other::open(path, password, stop);
            });
        if (!c) return std::unexpected(c.error());
        auto a = std::make_unique<ArchiveImpl>(std::move(*c));
        if (stop.stop_requested()) return std::unexpected(cancelled);
        return a;
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error{Errc::out_of_memory, {}, path});
    } catch (const std::exception&) {
        return std::unexpected(corrupt(path));
    }
}

}  // namespace furl
