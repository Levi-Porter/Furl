// furl::Archive: listing, extracting, testing and previewing.
#include <windows.h>

#include <algorithm>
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

Result<> ArchiveImpl::decode(std::vector<u32> list, Target& target, Pool& pool, Reporter& reporter,
                             std::stop_token stop, u64 limit) {
    const auto& items = c_.index.items;
    std::erase_if(list, [&](u32 i) { return items[i].folder || items[i].size == 0; });
    std::ranges::sort(list, [&](u32 a, u32 b) { return items[a].start < items[b].start; });
    struct State {
        std::atomic<u64> left;
        std::vector<u64> leaves;
        std::atomic<bool> good{true};
    };
    std::vector<State> states(list.size());
    for (usize k = 0; k < list.size(); ++k) states[k].left = std::min(items[list[k]].size, limit);
    try {
        const Payloads mapped(c_);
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
            // room for as many checksums as there is content, not for as many as a file claims to need
            for (const Part& p : parts)
                states[p.state].leaves.resize(
                    static_cast<usize>((p.item_offset + p.size + kHashLeaf - 1) / kHashLeaf));
            // Where the group goes: a group that is all one file is decoded straight into that file. To make
            // room for a big file, or to get rid of the one that is in its place, takes a moment, in which
            // the decoding can already begin.
            struct Room {
                std::once_flag once;
                u8* at = nullptr;
                bool direct = false;
                Buffer<u8> memory;
            } room;
            const std::function<u8*()> raw = [&] {
                std::call_once(room.once, [&] {
                    if (check && parts.size() == 1 && parts[0].size == g.raw_size)
                        room.at = target.direct(parts[0].item, parts[0].item_offset);
                    room.direct = room.at != nullptr;
                    if (room.direct) return;
                    room.memory.resize(static_cast<usize>(g.raw_size) + kSlack);
                    room.at = room.memory.data();
                });
                return room.at;
            };
            std::jthread early;
            if (g.raw_size >= 1 << 20)
                early = std::jthread([&] {
                    try {
                        (void)raw();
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
                        if (leaf_left[first_leaf[i] + k].fetch_sub(bytes) == bytes)
                            s.leaves[static_cast<usize>(p.item_offset / kHashLeaf + k)] =
                                hash_leaf({data + k * kHashLeaf,
                                           static_cast<usize>(std::min(kHashLeaf, p.size - k * kHashLeaf))});
                        x = end;
                    }
                }
                if (left[i].fetch_sub(n) != n) return;
                if (first_leaf[i + 1] == first_leaf[i]) {
                    if (check)
                        s.leaves[static_cast<usize>(p.item_offset / kHashLeaf)] =
                            hash_leaf({data, static_cast<usize>(p.size)});
                    if (!room.direct) target.write(p.item, p.item_offset, {data, static_cast<usize>(p.size)});
                }
                if (s.left.fetch_sub(p.size) == p.size) {
                    FURL_SPAN("finish file");
                    const Item& item = items[p.item];
                    const bool good = !check || hash_combine(s.leaves, item.size) == item.checksum;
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
            // compressed blocks are read when they are needed, by the thread that needs them
            std::vector<Buffer<u8>> payloads(g.blocks.size());
            std::mutex mutex;
            std::optional<Error> read_error;
            const auto payload = [&](usize b) -> ByteSpan {
                FURL_SPAN("read");
                reporter.bytes_packed += g.blocks[b].size;
                if (const ByteSpan there = mapped.of(g, b); !there.empty()) return there;
                auto r = c_.read(g, b);
                if (!r) {
                    std::scoped_lock lock(mutex);
                    if (!read_error) read_error = r.error();
                    throw Damaged{};
                }
                payloads[b] = std::move(*r);
                return {payloads[b].data(), g.blocks[b].size};
            };
            const Job job{pool, stop, reporter.bytes_done};
            try {
                decode_group(g, wanted, raw, payload, ready, job);
            } catch (const Damaged&) {
                if (read_error) return std::unexpected(*read_error);
                throw;
            }
        }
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
