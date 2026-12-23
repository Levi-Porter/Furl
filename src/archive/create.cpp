// furl::create and furl::update.
#include <windows.h>

#include <algorithm>
#include <cwctype>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>

#include "archive/container.hpp"
#include "archive/contents.hpp"
#include "archive/group.hpp"
#include "archive/other/open.hpp"
#include "archive/other/other.hpp"
#include "archive/progress.hpp"
#include "archive/repeats.hpp"
#include "core/aside.hpp"
#include "core/hash.hpp"
#include "core/trace.hpp"

namespace furl {
namespace {

using namespace archive;

inline constexpr u64 kGroupSize = u64{256} << 20;
// The thorough way needs a multiple of a group in memory. If there have to be several, smaller ones take a
// third less of it, are done sooner and get 0.1 % larger.
inline constexpr u64 kThoroughGroup = u64{192} << 20;
inline constexpr usize kSlice = usize{4} << 20;  // big files are read in slices, a multiple of kHashLeaf
inline constexpr usize kWorthMapping = usize{8} << 20;

[[nodiscard]] u64 now_filetime() noexcept {
    FILETIME t;
    GetSystemTimePreciseAsFileTime(&t);
    return static_cast<u64>(t.dwHighDateTime) << 32 | t.dwLowDateTime;
}

// Files of one type next to each other, and similar names together, so that alike data shares blocks and
// windows.
[[nodiscard]] std::wstring sort_key(const io::Found& f) {
    const std::wstring_view name = std::wstring_view(f.name).substr(f.name.find_last_of(L'/') + 1);
    const usize dot = name.find_last_of(L'.');
    std::wstring key(dot == name.npos || dot == 0 ? L"" : name.substr(dot + 1));
    key += L'\1';
    key += f.name;
    return io::lower(std::move(key));
}

struct Source {
    io::Found found;
    u64 start = 0;            // in the stream
    std::vector<u64> leaves;  // content hashes
    u64 read = 0;             // bytes actually there
    bool failed = false;
    u64 larger = 0;  // true size, when it is more than the folder listing said
};

struct PartRef {
    usize source;
    u64 offset;  // in the group
    u64 size;
    u64 file_offset;
};

class Writer {
  public:
    Writer(const fs::path& target, const CreateOptions& options, Reporter& reporter, Pool& pool,
           std::stop_token stop)
        : target_(target), options_(options), reporter_(reporter), stop_(std::move(stop)), pool_(pool) {}

    ~Writer() {
        windows_.clear();  // before the file goes
    }

    [[nodiscard]] Result<> begin(const Header* old) {
        new_.emplace(target_);
        if (old) {
            header_ = *old;
            updates_ = true;
        } else if (!options_.password.empty()) {
            header_.encrypted = true;
            if (!Cipher::random(header_.salt)) return std::unexpected(io::last_error(target_));
        }
        if (header_.encrypted)
            cipher_ = std::make_unique<Cipher>(options_.password, header_.salt, header_.rounds);
        return {};
    }

    Index index;

    // Takes a group over from another archive as it is. It must be encrypted with the same key.
    [[nodiscard]] Result<> keep(const Container& from, const Group& g) {
        // nobody comes near this by honest means, and what is added behind it could not be read any more
        if (g.start + g.raw_size > kMostRaw / 2) return std::unexpected(corrupt(from.file.path()));
        const u64 size = stored_size(g, header_.encrypted);
        Buffer<u8> buffer;
        for (u64 at = 0; at < size;) {
            if (stop_.stop_requested()) return std::unexpected(Error{Errc::cancelled});
            const usize n = static_cast<usize>(std::min<u64>(size - at, u64{16} << 20));
            buffer.resize(n);
            const auto got = from.file.read_steps(g.at + at, buffer.data(), n, false);
            if (!got) return std::unexpected(got.error());
            if (*got != n) return std::unexpected(corrupt(from.file.path()));
            put_early(position_ + at, {buffer.data(), n});
            at += n;
        }
        index.groups.push_back(g);
        index.groups.back().at = position_;
        position_ += size;
        stream_ = std::max(stream_, g.start + g.raw_size);
        reporter_.bytes_packed = position_;
        return {};
    }

    // Reads, encodes and writes files; adds their items to the index.
    [[nodiscard]] Result<> add(std::vector<io::Found> found, std::vector<Skipped>& skipped,
                               bool second_try = false) {
        std::vector<Source> sources;
        for (io::Found& f : found) {
            if (f.folder) {
                Item item;
                item.path = f.name;
                item.folder = true;
                item.modified = f.modified;
                item.attributes = f.attributes;
                index.items.push_back(std::move(item));
            } else {
                Source s;
                s.found = std::move(f);
                sources.push_back(std::move(s));
            }
        }
        FURL_SPAN("(plan and go)");
        // Folder listings can be behind, for example when a file was written through another of its names.
        // Nothing would read a file that seems to be empty, so ask again.
        std::vector<usize> empty;
        for (usize i = 0; i < sources.size(); ++i)
            if (sources[i].found.size == 0) empty.push_back(i);
        pool_.each(empty.size(), Priority::normal,
                   [&](usize k) { io::refresh_size(sources[empty[k]].found); });

        u64 bytes = 0;
        for (const Source& s : sources) bytes += s.found.size;
        thorough_ = options_.level == Level::maximum ||
                    (options_.level == Level::balanced && bytes <= sources.size() * patience.file);

        std::vector<std::pair<std::wstring, usize>> order;
        for (usize i = 0; i < sources.size(); ++i) order.emplace_back(sort_key(sources[i].found), i);
        std::ranges::sort(order);

        // cut the stream into groups; a file may continue in the next one, at a hash leaf border
        std::vector<std::vector<PartRef>> plan;
        std::vector<u64> sizes;
        const u64 first = stream_;
        const u64 most = thorough_ && bytes > kGroupSize ? kThoroughGroup : kGroupSize;
        u64 fill = most;
        for (const auto& [key, i] : order) {
            Source& s = sources[i];
            s.start = stream_;
            s.leaves.resize(static_cast<usize>((s.found.size + kHashLeaf - 1) / kHashLeaf));
            for (u64 at = 0; at < s.found.size;) {
                if (fill >= most || (at == 0 && fill + s.found.size > most && s.found.size <= most / 4)) {
                    plan.emplace_back();
                    sizes.push_back(0);
                    fill = 0;
                }
                const u64 room = std::max<u64>((most - fill) & ~(kHashLeaf - 1), kHashLeaf);
                const u64 n = std::min(s.found.size - at, room);
                plan.back().push_back({i, fill, n, at});
                at += n;
                fill += n;
                sizes.back() = fill;
                stream_ += n;
            }
        }

        // Everything about the files is known once the last of them has been read.
        std::vector<io::Found> again;
        const auto collect = [&] {
            for (const auto& [key, i] : order) {
                Source& s = sources[i];
                if (s.larger) {
                    again.push_back(std::move(s.found));
                    again.back().size = s.larger;
                    continue;
                }
                if (s.failed) {
                    skipped.push_back({s.found.source, errors_[i]});
                    continue;
                }
                Item item;
                item.path = std::move(s.found.name);
                item.size = s.read;
                item.modified = s.found.modified;
                item.attributes = s.found.attributes;
                s.leaves.resize(static_cast<usize>((s.read + kHashLeaf - 1) / kHashLeaf));
                item.checksum = s.read ? hash_combine(s.leaves, s.read) : 0;
                item.start = s.start;
                index.items.push_back(std::move(item));
            }
            if (!again.empty()) return;  // more to come
            // items must come in stream order for the index to be compact
            std::ranges::stable_sort(index.items, [](const Item& a, const Item& b) {
                return a.folder != b.folder ? a.folder : !a.folder && a.start < b.start;
            });
            items_ = Aside<std::vector<u8>>([this] {
                FURL_SPAN("pack items");
                ByteWriter plain;
                index.serialize_items(plain);
                return pack_small(plain.data());
            });
        };

        const auto load_group = [&](usize g) {
            // the next group only fills the gaps that the current ones leave
            // If it takes just a look, all the better when it is ready early.
            const bool look = !thorough_ && plan[g].size() == 1 && sizes[g] >= kWorthMapping;
            return read_group(plan[g], static_cast<usize>(sizes[g]), sources, !second_try,
                              g == 0 ? Priority::urgent
                              : look ? Priority::high
                                     : Priority::background);
        };
        Aside<Loaded> reading;
        std::deque<std::unique_ptr<Flight>> flights;
        const auto land = [&] {
            Group group = flights.front()->group.get();
            group.start = flights.front()->start;
            group.at = position_;
            position_ += stored_size(group, header_.encrypted);
            reporter_.bytes_packed = position_;
            index.groups.push_back(std::move(group));
            flights.pop_front();
            if (!flights.empty()) place(*flights.front(), position_);
        };
        u64 start = first;
        bool late = false;
        for (usize g = 0; g < plan.size(); ++g) {
            const auto loaded = std::make_shared<Loaded>(reading.valid() ? reading.get() : load_group(g));
            const bool last = g + 1 == plan.size();
            // some checksums are only made while the group is packed
            late |= !loaded->leaves.empty();
            if (last && !late) {
                collect();
            } else if (!last) {
                reading = Aside<Loaded>([&load_group, g] { return load_group(g + 1); });
            }
            // In its last phase a group has not enough to do for all threads: time for the next one.
            if (!flights.empty()) flights.back()->nearly_done.wait(false);
            while (flights.size() > 1) land();
            Flight& f = *flights.emplace_back(std::make_unique<Flight>());
            f.start = start;
            f.alone = plan.size() == 1;
            start += sizes[g];
            if (flights.size() == 1) f.at = position_;
            f.group = Aside<Group>([this, &f, &sources, loaded, size = static_cast<usize>(sizes[g]), last] {
                return encode(f, loaded, sources, size, last);
            });
        }
        while (!flights.empty()) land();
        if (plan.empty() || late) collect();
        return again.empty() ? Result<>{} : add(std::move(again), skipped, true);
    }

    [[nodiscard]] Result<u64> finish() {
        FURL_SPAN("finish");
        reporter_.phase = Phase::finishing;
        std::vector<u8> packed(4);
        {
            FURL_SPAN("(pack index)");
            ByteWriter plain;
            index.serialize_groups(plain);
            const std::vector<u8> groups = pack_small(plain.data()), items = items_.get();
            store<u32>(packed.data(), static_cast<u32>(groups.size()));
            packed.insert(packed.end(), groups.begin(), groups.end());
            packed.insert(packed.end(), items.begin(), items.end());
        }
        if (cipher_) {
            std::vector<u8> sealed(packed.size() + Cipher::kOverhead);
            if (!cipher_->seal(packed, kIndexContext, sealed.data()))
                return std::unexpected(io::last_error(target_));
            packed = std::move(sealed);
        }
        header_.index_at = position_;
        header_.index_size = packed.size();
        header_.index_check = hash_leaf(packed);
        put_early(position_, packed);
        put_early(0, header_.pack());
        windows_.clear();
        if (in_order_ && !in_order_->settle())
            return std::unexpected(Error{Errc::io, {}, target_, ERROR_WRITE_FAULT});
        if (auto r = new_->file.set_size(position_ + packed.size()); !r) return std::unexpected(r.error());
        if (stop_.stop_requested()) return std::unexpected(Error{Errc::cancelled});
        FURL_SPAN("(close and rename)");
        // the old content comes from where it came from
        new_->replace_target(updates_ ? io::web_mark(target_) : std::string());
        const u64 total = position_ + packed.size();
        reporter_.bytes_packed = total;
        trim_memory(pool_);
        return total;
    }

  private:
    struct Loaded {
        Buffer<u8> raw;
        io::File file;  // together they replace `raw` for a group from the inside of one big file
        io::View view;
        // If only samples of it have been seen so far: the words in them, and whose checksums are still to be
        // made.
        std::vector<text::WordCounter> words;
        usize source = 0;
        std::span<u64> leaves;
        std::vector<FilePart> parts;
        std::optional<Survey> survey;
        std::optional<RepeatFinder> repeats;
    };

    // Uses a stretch of a big file where it is instead of copying it. Nobody may change the file until that
    // is done, so files that others are writing to have to be copied. False if it does not work for whatever
    // reason.
    [[nodiscard]] bool map_group(const PartRef& part, Source& source, bool check_sizes, Priority priority,
                                 Loaded& out) {
        const bool quick = !thorough_;
        if (source.failed || source.read != part.file_offset) return false;
        auto file = io::File::open(source.found.source, true);
        if (!file) return false;
        const auto now = file->size();
        if (!now || (check_sizes && *now != source.found.size)) return false;
        io::View view = io::View::of(*file, part.file_offset, part.size);
        if (!view.valid()) return false;
        const u8* const raw = view.data();
        const usize size = static_cast<usize>(part.size);
        const FilePart whole{0, part.size, part.file_offset};
        out.survey.emplace(std::span(&whole, 1), size, quick);
        out.repeats.emplace(size);
        static_assert(kHashLeaf == Survey::kStretch && kHashLeaf == RepeatFinder::kStretch);
        reporter_.current(source.found.name);
        try {
            // Quick levels only look at samples for now. Whoever needs all of a piece reads it then: to look
            // at everything here would give the system much work with the pages of the view.
            if (quick) {
                see_samples(raw, priority, out);
            } else {
                see_everything(raw, size, priority, source, part, out);
            }
        } catch (const DiskFailed&) {
            out.survey.reset();
            out.repeats.reset();
            out.words.clear();
            return false;
        }
        if (quick) {
            out.source = part.source;
            out.leaves = std::span(source.leaves)
                             .subspan(static_cast<usize>(part.file_offset / kHashLeaf),
                                      (size + kHashLeaf - 1) / kHashLeaf);
        }
        source.read += part.size;
        out.parts.push_back(whole);
        out.view = std::move(view);
        out.file = std::move(*file);
        reporter_.files_done += part.file_offset + part.size == source.found.size;
        return true;
    }

    void see_everything(const u8* raw, usize size, Priority priority, Source& source, const PartRef& part,
                        Loaded& out) {
        pool_.each((size + kSlice - 1) / kSlice, priority, [&](usize s) {
            if (stop_.stop_requested()) throw Cancelled{};
            FURL_SPAN("read");
            const usize end = std::min(size, (s + 1) * kSlice);
            io::load_soon(raw + s * kSlice, end - s * kSlice);
            for (usize at = s * kSlice; at < end; at += kHashLeaf) {
                source.leaves[static_cast<usize>((part.file_offset + at) / kHashLeaf)] =
                    hash_leaf({raw + at, std::min(kHashLeaf, end - at)});
                out.survey->look(raw, at / kHashLeaf);
                out.repeats->sample(raw, at / kHashLeaf);
            }
        });
    }
    // Looks at samples, counts their words and prepares the search for repeats.
    void see_samples(const u8* raw, Priority priority, Loaded& out) {
        constexpr usize kBatch = 4;  // stretches whose words are counted together
        const usize stretches = out.repeats->stretch_count();
        out.words.resize((stretches + kBatch - 1) / kBatch);
        pool_.each(out.words.size(), priority, [&](usize b) {
            if (stop_.stop_requested()) throw Cancelled{};
            FURL_SPAN("look");
            for (usize s = b * kBatch; s < std::min(stretches, (b + 1) * kBatch); ++s) {
                out.survey->look(raw, s);
                std::vector<RepeatFinder::Window> windows;
                const auto [first, last] = out.survey->cells_of(s);
                for (u32 c = first; c < last; ++c) {
                    const Survey::Cell& cell = out.survey->cells()[c];
                    out.survey->each_sample(c, [&](u64 at, usize n) {
                        windows.push_back({raw + at, at, n});
                        if (is_text(cell.look))
                            count_words({raw + at, n}, cell.look, cell.wide, out.words[b]);
                    });
                }
                out.repeats->sample(s, windows, true);
            }
        });
    }

    // `check_sizes`: files that turn out larger than expected are left out and marked as such.
    [[nodiscard]] Loaded read_group(const std::vector<PartRef>& parts, usize size,
                                    std::vector<Source>& sources, bool check_sizes, Priority priority) {
        Loaded out;
        const bool alone = parts.size() == 1 && size >= kWorthMapping && options_.level != Level::store;
        if (alone && map_group(parts[0], sources[parts[0].source], check_sizes, priority, out)) return out;
        out.raw.resize(size + kSlack);
        u8* const raw = out.raw.data();
        std::memset(raw + size, 0, kSlack);
        {
            std::vector<FilePart> planned;
            for (const PartRef& p : parts) planned.push_back({p.offset, p.size, p.file_offset});
            out.survey.emplace(planned, size, !thorough_);
        }
        if (options_.level != Level::store) out.repeats.emplace(size);
        // Whether the disk allows mappings must not make a difference for the archive, so this group gets the
        // same look as if it was mapped.
        const bool samples = alone && !thorough_;
        // A stretch can be looked at and searched for repeats once all of its bytes are there; whoever brings
        // the last ones does it while they are still in the cache.
        static_assert(Survey::kStretch == RepeatFinder::kStretch);
        std::vector<std::atomic<u64>> missing(out.repeats && !samples ? out.repeats->stretch_count() : 0);
        for (usize i = 0; i < missing.size(); ++i)
            missing[i] = std::min<u64>(size - i * RepeatFinder::kStretch, RepeatFinder::kStretch);
        // `bytes`: where the stretch [offset, offset + n) can be read right now
        const auto arrived = [&](const u8* bytes, u64 offset, u64 n) {
            if (missing.empty()) return;
            while (n) {
                const usize i = static_cast<usize>(offset / RepeatFinder::kStretch);
                const u64 here = std::min<u64>(n, (i + 1) * RepeatFinder::kStretch - offset);
                if (missing[i].fetch_sub(here) == here) {
                    // all of it at once, or the last bit of something put together
                    const u8* const base =
                        here == std::min<u64>(size - i * RepeatFinder::kStretch, RepeatFinder::kStretch)
                            ? bytes - offset
                            : raw;
                    {
                        FURL_SPAN("look");
                        out.survey->look(base, i);
                    }
                    out.repeats->sample(base, i);
                }
                bytes += here;
                offset += here;
                n -= here;
            }
        };

        // tasks: slices of big files, handfuls of small ones
        struct Task {
            usize first, last;  // parts
            u64 at, size;       // within the part when it is a single one
        };
        std::vector<Task> tasks;
        std::vector<io::File> big(parts.size());
        for (usize i = 0; i < parts.size();) {
            if (parts[i].size > kSlice) {
                for (u64 at = 0; at < parts[i].size; at += kSlice)
                    tasks.push_back({i, i + 1, at, std::min<u64>(kSlice, parts[i].size - at)});
                ++i;
                continue;
            }
            const usize first = i;
            u64 bytes = 0;
            while (i < parts.size() && parts[i].size <= kSlice && i - first < 32 && bytes < kSlice / 2)
                bytes += parts[i++].size;
            tasks.push_back({first, i, 0, 0});
        }
        const auto fail = [&](usize source, const Error& e) { this->fail(sources[source], source, e); };
        const auto grown = [&](const io::File& f, const PartRef& p) {
            Source& s = sources[p.source];
            if (!check_sizes || p.file_offset) return false;
            const auto now = f.size();
            if (!now || *now <= s.found.size) return false;
            s.larger = *now;
            s.failed = true;
            return true;
        };
        for (usize i = 0; i < parts.size(); ++i) {
            if (parts[i].size <= kSlice) continue;
            auto f = io::File::open(sources[parts[i].source].found.source);
            if (!f) {
                fail(parts[i].source, f.error());
            } else if (!grown(*f, parts[i])) {
                big[i] = std::move(*f);
            }
        }
        std::vector<std::atomic<u64>> ends(
            parts.size());  // where reading a part first came to the end of the file
        for (usize i = 0; i < parts.size(); ++i) ends[i] = parts[i].size;
        const auto read = [&](const io::File& f, usize i, u64 at, usize n, bool together) {
            const PartRef& p = parts[i];
            Source& s = sources[p.source];
            u8* const to = raw + p.offset + at;
            // hash and search leaf by leaf, while it is in the cache
            const auto r = f.read_steps(
                p.file_offset + at, to, n, together, kHashLeaf, [&](const u8* bytes, usize k, usize leaf) {
                    s.leaves[static_cast<usize>((p.file_offset + at + k) / kHashLeaf)] =
                        hash_leaf({bytes, leaf});
                    arrived(bytes, p.offset + at + k, leaf);
                });
            const usize have = r ? *r : 0;
            if (!r) fail(p.source, r.error());
            if (have == n) return;
            for (u64 end = ends[i]; at + have < end && !ends[i].compare_exchange_weak(end, at + have);) {
            }
            std::memset(to + have, 0, n - have);
            arrived(to + have, p.offset + at + have, n - have);
        };
        pool_.each(tasks.size(), priority, [&](usize t) {
            if (stop_.stop_requested()) throw Cancelled{};
            FURL_SPAN("read");
            const Task& task = tasks[t];
            if (task.size) {
                if (big[task.first]) {
                    read(big[task.first], task.first, task.at, static_cast<usize>(task.size), true);
                } else {
                    std::memset(raw + parts[task.first].offset + task.at, 0, static_cast<usize>(task.size));
                    arrived(raw + parts[task.first].offset + task.at, parts[task.first].offset + task.at,
                            task.size);
                }
                return;
            }
            for (usize i = task.first; i < task.last; ++i) {
                if (t % 8 == 0 && i == task.first) reporter_.current(sources[parts[i].source].found.name);
                const auto f = io::File::open(sources[parts[i].source].found.source);
                if (!f) fail(parts[i].source, f.error());
                if (!f || grown(*f, parts[i])) {
                    std::memset(raw + parts[i].offset, 0, static_cast<usize>(parts[i].size));
                    arrived(raw + parts[i].offset, parts[i].offset, parts[i].size);
                    continue;
                }
                read(*f, i, 0, static_cast<usize>(parts[i].size), false);
            }
        });
        // Nothing counts behind the first end of a file, even if it grew again meanwhile, and nothing at all
        // of one that failed. What was read there makes way for zeros, which is what others get who find a
        // repeat in there.
        for (usize i = 0; i < parts.size(); ++i) {
            const PartRef& p = parts[i];
            Source& s = sources[p.source];
            const u64 good = s.failed || s.read != p.file_offset ? 0 : ends[i].load();
            if (good < p.size) std::memset(raw + p.offset + good, 0, static_cast<usize>(p.size - good));
            if (s.failed) continue;
            s.read += good;
            out.parts.push_back({p.offset, good, p.file_offset});
        }
        for (usize i = 0; i < parts.size(); ++i)
            if (!sources[parts[i].source].failed)
                reporter_.files_done +=
                    parts[i].file_offset + parts[i].size == sources[parts[i].source].found.size;
        if (samples) see_samples(raw, priority, out);
        return out;
    }

    // A group on its way into the archive. The next one starts before it is complete, and where the payload
    // of that one goes is only known at the end of this one: until then its blocks wait in memory.
    struct Flight {
        struct Waiting {
            u64 at;  // from the beginning of the payload
            Buffer<u8> data;
        };
        u64 start = 0;  // in the stream
        bool alone = false;
        std::mutex mutex;
        std::optional<u64> at;  // where its payload begins
        std::vector<Waiting> waiting;
        std::atomic<bool> nearly_done{false};  // so that the next one can start
        std::jthread letting_go, unmapping;
        Aside<Group> group;  // ends before what it uses
    };

    [[nodiscard]] Group encode(Flight& f, std::shared_ptr<Loaded> loaded, std::vector<Source>& sources,
                               usize size, bool last) {
        const Job job{pool_, stop_, reporter_.bytes_done};
        RawGroup raw;
        raw.scratch = !loaded->view.valid();
        raw.bytes = {raw.scratch ? loaded->raw.data() : loaded->view.data(), size};
        // Whoever is the last to need the raw data only starts to let go of it: that can take a long time for
        // a mapped file, and work may be waiting for that thread. The group after the next one can use the
        // memory again.
        raw.owner = std::shared_ptr<const void>(loaded->raw.data(), [&f, loaded, last](const void*) {
            const auto let_go = [loaded, last] {
                FURL_SPAN("(let go)");
                std::optional<memory::Goodbye> goodbye;
                if (last) goodbye.emplace();
                loaded->raw.release();
                if (loaded->leaves.empty()) loaded->view = {};  // else it has gone already
            };
            try {
                f.letting_go = std::jthread(let_go);
            } catch (...) {  // no memory for another thread, and nothing may get out of here
                let_go();
            }
            f.nearly_done = true;
            f.nearly_done.notify_all();
        });
        raw.nearly_done = [&f] {
            f.nearly_done = true;
            f.nearly_done.notify_all();
        };
        raw.space = &space_;
        raw.last = last;
        raw.alone = f.alone;
        raw.thorough = thorough_;
        const Survey& survey = *loaded->survey;
        RepeatFinder* const repeats = loaded->repeats ? &*loaded->repeats : nullptr;
        raw.words = loaded->words;
        if (!loaded->leaves.empty()) {
            raw.view = std::shared_ptr<const void>(loaded->view.data(), [&f, loaded](const void*) {
                const auto let_go = [loaded] {
                    FURL_SPAN("(unmap)");
                    loaded->view = {};
                };
                try {
                    f.unmapping = std::jthread(let_go);
                } catch (...) {
                    let_go();
                }
            });
            raw.leaves = loaded->leaves;
            raw.read = [this, &sources, from = loaded.get()](u64 at, u8* to, usize n) {
                const auto got = from->file.read_steps(from->parts[0].file_offset + at, to, n, true);
                const usize have = got ? *got : 0;
                if (have == n) return;
                fail(sources[from->source], from->source,
                     got ? Error{Errc::io, {}, {}, ERROR_HANDLE_EOF} : got.error());
                std::memset(to + have, 0, n - have);
            };
        }
        return encode_group(
            std::move(raw), loaded->parts, survey, repeats, options_.level, job,
            [this, &f](usize block, u64 at, ByteSpan payload) { write_block(f, block, at, payload); });
    }
    void write_block(Flight& f, usize block, u64 at, ByteSpan payload) {
        FURL_SPAN("write");
        Buffer<u8> sealed;
        if (cipher_) {
            sealed.resize(payload.size() + Cipher::kOverhead);
            if (!cipher_->seal(payload, cipher_context(f.start, block), sealed.data()))
                throw io::last_error(target_);
            payload = {sealed.data(), sealed.size()};
            at += block * Cipher::kOverhead;
        }
        {
            const std::scoped_lock lock(f.mutex);
            if (!f.at) {
                if (!cipher_) {
                    sealed.resize(payload.size());
                    std::memcpy(sealed.data(), payload.data(), payload.size());
                }
                f.waiting.push_back({at, std::move(sealed)});
                return;
            }
            at += *f.at;
        }
        put_early(at, payload);
    }
    void place(Flight& f, u64 at) {
        std::vector<Flight::Waiting> waiting;
        {
            const std::scoped_lock lock(f.mutex);
            f.at = at;
            waiting.swap(f.waiting);
        }
        // These can be most blocks of the group, and the next one only starts when they are written.
        pool_.each(waiting.size(), Priority::urgent, [&](usize i) {
            FURL_SPAN("write");
            Flight::Waiting& w = waiting[i];
            put_early(at + w.at, {w.data.data(), w.data.size()});
            w.data.release();
        });
    }

    static constexpr u64 kWindow = u64{16} << 20;
    struct Window {
        io::Mapping map;
        std::atomic<u64> filled{0};
    };
    // Many threads fill the file at once, before its size is known. It grows by a window at a time and is cut
    // to size in the end.
    void put_early(u64 at, ByteSpan data) {
        while (!data.empty()) {
            const usize w = static_cast<usize>(at / kWindow);
            const usize n = static_cast<usize>(std::min<u64>(data.size(), (w + 1) * kWindow - at));
            Window* const window = open_window(w);
            if (!window) {
                if (auto r = in_order_->write(new_->file, at, data.first(n), false); !r) throw r.error();
            } else {
                if (!window->map.put(at - w * kWindow, data.data(), n))
                    throw Error{Errc::io, {}, target_, ERROR_WRITE_FAULT};
                if ((window->filled += n) == kWindow) window->map.close();
            }
            at += n;
            data = data.subspan(n);
        }
    }
    // Null when the file cannot or should not be mapped there, or when the disk has no room for a whole
    // window: it may still have enough for the archive.
    [[nodiscard]] Window* open_window(usize w) {
        const std::scoped_lock lock(windows_mutex_);
        const auto it = windows_.find(w);
        if (it != windows_.end()) return &it->second;
        if (unmapped_) return nullptr;
        auto m = io::Mapping::for_writing(new_->file, w * kWindow, kWindow);
        if (!m || !m->valid()) {
            unmapped_ = true;
            // what belongs before the last window that did work goes to the file directly
            in_order_.emplace(windows_.empty() ? kHeaderSize : (windows_.rbegin()->first + 1) * kWindow);
            return nullptr;
        }
        Window& window = windows_[w];
        window.map = std::move(*m);
        return &window;
    }

    // Leaves a file out that could not be read.
    void fail(Source& source, usize number, const Error& e) {
        const std::scoped_lock lock(errors_mutex_);
        if (!source.failed) errors_[number] = e;
        source.failed = true;
    }

    fs::path target_;
    const CreateOptions& options_;
    Reporter& reporter_;
    std::stop_token stop_;
    Pool& pool_;
    std::optional<io::NewFile> new_;
    bool updates_ = false;
    bool thorough_ = false;  // how to pack what is added, see Patience
    Header header_;
    std::unique_ptr<Cipher> cipher_;
    std::mutex windows_mutex_;
    std::map<usize, Window> windows_;
    bool unmapped_ = false;
    std::optional<io::FrontToBack> in_order_;  // instead of further windows
    Aside<std::vector<u8>> items_;             // that part of the index, packed
    u64 position_ = kHeaderSize;
    u64 stream_ = 0;
    std::mutex errors_mutex_;
    Stock<memory::Arena> space_;  // of the tasks of all groups
    std::map<usize, Error> errors_;
};

// Names are unique without regard to case, as on disk. What has been given twice goes in once. Other files of
// the same name get a number, with which they do not replace anything either: `old` are the paths, in lower
// case, that are in use in the archive they come to.
void make_unique(std::vector<io::Found>& found, const std::unordered_set<std::wstring>& old = {}) {
    // folders keep their names, for the sake of what is in them
    std::unordered_map<std::wstring, usize> owner;
    for (const bool folders : {true, false})
        for (usize i = 0; i < found.size(); ++i)
            if (found[i].folder == folders) owner.try_emplace(io::lower(found[i].name), i);
    if (owner.size() == found.size()) return;
    const auto is_same = [&](usize a, usize b) {
        const std::wstring x = io::native(found[a].source), y = io::native(found[b].source);
        std::error_code ignored;
        return x == y || (io::lower(x) == io::lower(y) && fs::equivalent(x, y, ignored));
    };
    std::unordered_map<std::wstring, usize> seen;  // files whose name others want as well, by name and source
    std::unordered_map<std::wstring, u32> next;    // number to try for such a name
    std::vector<char> gone(found.size());
    for (usize i = 0; i < found.size(); ++i) {
        const std::wstring key = io::lower(found[i].name);
        const usize first = owner.at(key);
        if (first == i) continue;
        if (found[i].folder) {
            gone[i] = 1;
            continue;
        }
        const auto [it, fresh] = seen.try_emplace(key + L'\n' + io::lower(io::native(found[i].source)), i);
        if (is_same(first, i) || (!fresh && is_same(it->second, i))) {
            gone[i] = 1;
            continue;
        }
        u32& number = next.try_emplace(key, 2).first->second;
        std::wstring name;
        do {
            name = io::numbered(found[i].name, number++);
        } while (old.contains(io::lower(name)) || !owner.try_emplace(io::lower(name), i).second);
        found[i].name = std::move(name);
    }
    usize k = 0;
    for (usize i = 0; i < found.size(); ++i) {
        if (gone[i]) continue;
        if (k != i) found[k] = std::move(found[i]);
        ++k;
    }
    found.resize(k);
}

// The old version of a file stays if the new one cannot be read, for example because another program has it
// open: such files are left out. Returns the others that replace something.
[[nodiscard]] std::unordered_set<std::wstring> leave_out_unreadable(
    std::vector<io::Found>& found, const std::unordered_set<std::wstring>& names, Pool& pool,
    std::vector<Skipped>& skipped) {
    std::vector<usize> again;
    for (usize i = 0; i < found.size(); ++i)
        if (!found[i].folder && names.contains(io::lower(found[i].name))) again.push_back(i);
    std::vector<std::optional<Error>> problems(found.size());
    pool.each(again.size(), Priority::normal, [&](usize k) {
        if (const auto f = io::File::open(found[again[k]].source); !f) problems[again[k]] = f.error();
    });
    std::unordered_set<std::wstring> replacing;
    for (const usize i : again)
        if (!problems[i]) replacing.insert(found[i].source.native());
    std::vector<io::Found> readable;
    for (usize i = 0; i < found.size(); ++i) {
        if (problems[i])
            skipped.push_back({found[i].source, *problems[i]});
        else
            readable.push_back(std::move(found[i]));
    }
    found = std::move(readable);
    return replacing;
}

// Tells what an update takes out of an archive: what it is asked to remove, with everything below it, and
// what new files replace. `names`: all there are in an archive of another kind, where they may differ in case
// or from the paths. Then a new file replaces the one with exactly its name, or else the one whose path is
// the same for Windows.
[[nodiscard]] std::function<bool(const std::wstring& path, const std::wstring& name)> what_goes(
    const UpdateRequest& request, std::span<const io::Found> found,
    const std::unordered_set<std::wstring>& names = {}) {
    std::unordered_map<std::wstring, bool> gone;
    for (const std::wstring& p : request.remove) gone[io::lower(p)] = true;
    std::set<usize> lengths;  // of what goes with everything below it: paths can have thousands of levels
    for (const auto& [p, below] : gone) lengths.insert(p.size());
    std::unordered_set<std::wstring> same;
    for (const io::Found& f : found)  // but not what is below
        names.contains(f.name) ? (void)same.insert(f.name) : (void)gone.try_emplace(io::lower(f.name), false);
    return [gone = std::move(gone), lengths = std::move(lengths), same = std::move(same)](
               const std::wstring& path, const std::wstring& name) {
        if (same.contains(name)) return true;
        const std::wstring p = io::lower(path);
        if (gone.contains(p)) return true;
        return std::ranges::any_of(lengths, [&](usize n) {
            if (n >= p.size() || p[n] != L'/') return false;
            const auto it = gone.find(p.substr(0, n));
            return it != gone.end() && it->second;
        });
    };
}

// Leaves out what has a name that the archive cannot hold.
void leave_out_names(std::vector<io::Found>& found, std::vector<Skipped>& skipped,
                     bool (*fits)(std::wstring_view) noexcept) {
    std::erase_if(found, [&](const io::Found& f) {
        if (fits(f.name)) return false;
        skipped.push_back(
            {f.source, {Errc::invalid_argument, L"This name cannot be used in an archive.", f.source}});
        return true;
    });
}

// Whether an existing archive is one of Furl's own.
[[nodiscard]] bool is_own(const fs::path& path) {
    const auto f = io::File::open(path);
    if (!f) throw f.error();
    std::array<u8, 7> head{};
    const auto n = f->read_at(0, head.data(), head.size());
    if (!n) throw n.error();
    return std::memcmp(head.data(), "\x46\x55\x52\x4C\x1A\x0D\x0A", head.size()) == 0;
}

// What a new archive becomes; Format::other if its name promises something that nobody here can make.
[[nodiscard]] Format kind_of_new(const fs::path& target, const CreateOptions& options) {
    if (options.format) return *options.format;
    if (const auto f = format_of(target)) return *f;
    return is_archive_name(target.filename().native()) ? Format::other : Format::furl;
}

// The same for archives of other kinds.
[[nodiscard]] Stats write_other(const fs::path& target, std::vector<io::Found> found,
                                const CreateOptions& options, Reporter& reporter, Pool& pool,
                                const std::stop_token& stop, const UpdateRequest* request, Stats stats) {
    other::Task task{.target = target,
                     .format = kind_of_new(target, options),
                     .options = options,
                     .found = std::move(found),
                     .is_gone = {},
                     .replacing = {},
                     .comment = {},
                     .pool = pool,
                     .reporter = reporter,
                     .stop = stop,
                     .skipped = stats.skipped};
    std::unordered_set<std::wstring> names, used;  // of the old archive: as they stand there; in lower case
    if (request) {
        const auto old = other::open(target, options.password, stop);
        if (!old->info().can_change)
            throw Error{Errc::unsupported,
                        old->info().format_name + L" archives like this one can only be read.", target};
        task.update = true;
        task.format = old->info().format;
        task.comment = request->comment;
        const auto items = other::items_of(*old);
        for (usize i = 0; i < items.size(); ++i) {
            const std::wstring& name = other::originals_of(*old).names[i];
            names.insert(name.empty() ? items[i].path : name);
            used.insert(io::lower(items[i].path));
            used.insert(io::lower(name));
        }
        reporter.bytes_total += old->info().bytes_unpacked;
    }
    // 7z holds any name, the others write UTF-8
    if (task.format != Format::seven_zip) leave_out_names(task.found, stats.skipped, io::is_unicode);
    make_unique(task.found, used);
    if (request) {
        task.replacing = leave_out_unreadable(task.found, used, pool, stats.skipped);
        task.is_gone = what_goes(*request, task.found, names);
    }
    if (!options.skip_unreadable && !stats.skipped.empty()) throw stats.skipped.front().reason;
    // Nobody must believe that something is locked which is not.
    if (const FormatInfo& kind = *find_format(task.format); !options.password.empty() && !kind.passwords)
        throw Error{Errc::invalid_argument,
                    std::wstring(kind.name) +
                        L" archives cannot be protected with a password. Furl, ZIP and 7z archives can.",
                    target};
    const other::Written w = other::write(std::move(task));
    stats.files = w.files;
    stats.folders = w.folders;
    stats.bytes_in = w.bytes_in;
    stats.bytes_packed = w.size;
    stats.seconds = reporter.seconds();
    return stats;
}

[[nodiscard]] Result<Stats> write_archive(const fs::path& target, std::span<const Input> inputs,
                                          const CreateOptions& options, const ProgressFn& progress,
                                          std::stop_token stop, const UpdateRequest* request) {
    return guarded(target, [&]() -> Result<Stats> {
        const Format kind = request ? Format::furl : kind_of_new(target, options);
        if (!find_format(kind))
            return std::unexpected(
                Error{Errc::unsupported, L"Archives of this kind can be opened, but not made.", target});
        // whoever chooses a name is told that it does not work ...
        for (const Input& in : inputs) {
            std::wstring name = in.archive_path;
            std::ranges::replace(name, L'\\', L'/');
            while (name.ends_with(L'/')) name.pop_back();
            if (!name.empty() && !path_is_plain(name))
                return std::unexpected(
                    Error{Errc::invalid_argument, L"This name cannot be used in an archive.", in.source});
        }
        Reporter reporter(progress);
        Pool pool(thread_count(options.threads));
        Stats stats;
        std::vector<io::Found> found;
        u64 total = 0;
        const auto r = [&] {
            FURL_SPAN("(scan)");
            return io::scan(inputs, options.exclude, pool, found, stats.skipped, [&](const io::Found& f) {
                total += f.size;
                reporter.bytes_total = total;
                reporter.files_total += f.folder ? 0 : 1;
                return !stop.stop_requested();
            });
        }();
        if (!r) return std::unexpected(r.error());
        // ... and what other systems have written to the disk under names that open() would refuse is left
        // out
        leave_out_names(found, stats.skipped, path_is_plain);
        if (!options.skip_unreadable && !stats.skipped.empty())
            return std::unexpected(stats.skipped.front().reason);
        // never swallow the archive itself
        const std::wstring own_name = io::lower(target.filename().wstring());
        std::erase_if(found, [&](const io::Found& f) {
            std::error_code ignored;
            return !f.folder && io::lower(f.source.filename().wstring()) == own_name &&
                   fs::equivalent(f.source, target, ignored);
        });
        reporter.phase = Phase::compressing;
        if (request ? !is_own(target) : kind != Format::furl)
            return write_other(target, std::move(found), options, reporter, pool, stop, request,
                               std::move(stats));

        std::optional<Container> old;
        std::unordered_set<std::wstring> used, replacing;  // names; files whose old version is to go
        if (request) {
            auto c = Container::open(target, options.password);
            if (!c) return std::unexpected(c.error());
            old = std::move(*c);
            for (const Item& item : old->index.items) used.insert(io::lower(item.path));
        }
        make_unique(found, used);
        if (request) replacing = leave_out_unreadable(found, used, pool, stats.skipped);
        Writer w(target, options, reporter, pool, stop);
        if (auto b = w.begin(old ? &old->header : nullptr); !b) return std::unexpected(b.error());
        w.index.level = options.level;
        w.index.created = now_filetime();
        w.index.comment = options.comment;
        if (old) {
            w.index.created = old->index.created;
            w.index.comment = request->comment.value_or(old->index.comment);
            std::erase_if(old->index.items, [is_gone = what_goes(*request, found)](const Item& i) {
                return is_gone(i.path, i.path);
            });
            // groups and files are both in the order of the stream
            auto item = old->index.items.begin();
            const auto end = old->index.items.end();
            for (const Group& g : old->index.groups) {
                while (item != end &&
                       (item->folder || item->size == 0 || item->start + item->size <= g.start))
                    ++item;
                if (item == end || item->start >= g.start + g.raw_size) continue;  // nobody needs it any more
                if (auto k = w.keep(*old, g); !k) return std::unexpected(k.error());
            }
            w.index.items = std::move(old->index.items);
            // the old archive must be closed before it can be replaced
            old->file.close();
        }
        const usize known = stats.skipped.size();
        if (auto a = w.add(std::move(found), stats.skipped); !a) return std::unexpected(a.error());
        // Reading has failed halfway, and the old version is not in the new archive any more: so everything
        // stays as it was.
        for (usize i = known; i < stats.skipped.size(); ++i)
            if (replacing.contains(stats.skipped[i].path.native()))
                return std::unexpected(stats.skipped[i].reason);
        if (!options.skip_unreadable && !stats.skipped.empty())
            return std::unexpected(stats.skipped.front().reason);
        for (const Item& i : w.index.items) {
            stats.files += !i.folder;
            stats.folders += i.folder;
            stats.bytes_in += i.size;
        }
        const auto size = w.finish();
        if (!size) return std::unexpected(size.error());
        stats.bytes_packed = *size;
        stats.seconds = reporter.seconds();
        return stats;
    });
}

}  // namespace

Result<Stats> create(const fs::path& archive, std::span<const Input> inputs, const CreateOptions& options,
                     const ProgressFn& progress, std::stop_token stop) {
    if (inputs.empty()) return std::unexpected(Error{Errc::invalid_argument, L"There is nothing to add."});
    return write_archive(archive, inputs, options, progress, std::move(stop), nullptr);
}

Result<Stats> update(const fs::path& archive, const UpdateRequest& request, const CreateOptions& options,
                     const ProgressFn& progress, std::stop_token stop) {
    return write_archive(archive, request.add, options, progress, std::move(stop), &request);
}

std::wstring describe(const Error& e) {
    const fs::path last = e.path.has_filename() ? e.path.filename() : e.path;  // or it is a whole drive
    const std::wstring name = last.empty() ? L"" : L"\"" + last.wstring() + L"\"";
    const auto with = [&](std::wstring_view before, std::wstring_view after) {
        return std::wstring(before) + name + std::wstring(after);
    };
    std::wstring s;
    switch (e.code) {
        case Errc::ok:
            return L"";
        case Errc::cancelled:
            return L"Cancelled.";
        case Errc::not_found:
            s = name.empty() ? L"The file was not found." : with(L"", L" was not found.");
            break;
        case Errc::access_denied:
            s = e.os_code == ERROR_SHARING_VIOLATION || e.os_code == ERROR_LOCK_VIOLATION
                    ? with(L"", L" is open in another program.")
                    : with(L"Windows does not allow access to ", L".");
            break;
        case Errc::already_exists:
            s = with(L"", L" already exists.");
            break;
        case Errc::disk_full:
            s = L"There is not enough space on the disk.";
            break;
        case Errc::not_an_archive:
            s = with(L"", L" is not an archive that Furl can open.");
            break;
        case Errc::unsupported_version:
            s = with(L"", L" was made by a newer version of Furl.");
            break;
        case Errc::corrupt:
            s = with(L"", L" is damaged.");
            break;
        case Errc::password_required:
            s = with(L"", L" is protected with a password.");
            break;
        case Errc::wrong_password:
            s = L"The password is not correct.";
            break;
        case Errc::out_of_memory:
            s = L"There is not enough memory.";
            break;
        case Errc::invalid_argument:
            s = e.detail.empty() ? L"The request is not valid." : e.detail;
            break;
        case Errc::unsupported:
            s = e.detail.empty() ? with(L"", L" needs something that Furl does not support.") : e.detail;
            break;
        case Errc::io: {
            wchar_t text[512];
            const DWORD n = e.os_code
                                ? FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                                                 nullptr, e.os_code, 0, text, 512, nullptr)
                                : 0;
            s = name.empty() ? L"" : name + L": ";
            s += n ? std::wstring(text, n) : e.detail.empty() ? L"Reading or writing failed." : e.detail;
            while (!s.empty() && std::iswspace(s.back())) s.pop_back();
            break;
        }
    }
    return s;
}

}  // namespace furl
