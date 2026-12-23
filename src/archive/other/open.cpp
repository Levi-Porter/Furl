// Reading archives of other kinds.
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <unordered_map>
#include <unordered_set>

#include "archive/container.hpp"
#include "archive/contents.hpp"
#include "archive/other/open.hpp"
#include "archive/other/other.hpp"
#include "archive/other/reader.hpp"
#include "archive/other/seven_zip.hpp"
#include "archive/other/zip.hpp"
#include "core/trace.hpp"

namespace furl::archive::other {
namespace {

// ---- what is in them

// Anything can stand in such an archive: names that lead elsewhere, the same one twice, or a file where
// others need a folder. Items must have names that work, each of them only once whatever the case.
class Listing {
  public:
    std::vector<Item> items;
    Originals originals;
    // By the number of the entry in the archive. Folders can come several times. -1: a folder without a name.
    // Below that: a file that a later one of the same name replaces, see replaced_by().
    std::vector<i32> item_of;
    std::vector<u64> packed;  // by item

    [[nodiscard]] static constexpr i32 replaced_by(i32 item) noexcept { return -2 - item; }  // and back

    // Entries have to be added in their order.
    void add(std::wstring_view name, bool backslash_separates, Item item, u64 packed_size) {
        std::wstring tidy = tidy_name(name, backslash_separates);
        item.path = plain_path(tidy);
        if (item.path.empty() && item.folder) {  // "./" and the like
            item_of.push_back(-1);
            return;
        }
        if (item.path.empty()) item.path = L"unnamed";
        if (tidy.empty())
            tidy = kNoName;
        else if (item.path == tidy)
            tidy.clear();
        originals.names.push_back(std::move(tidy));
        originals.attributes.push_back(item.attributes);
        item.attributes &= FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM;
        item_of.push_back(static_cast<i32>(items.size()));
        items.push_back(std::move(item));
        packed.push_back(packed_size);
    }

    void finish() {
        // Of files with the very same name the last one counts: that is how archives on tapes are kept up to
        // date. Names that only become the same because of what Windows does not take are not meant.
        std::vector<std::wstring>& names = originals.names;
        std::unordered_map<std::wstring_view, usize> last;
        std::vector<usize> later(items.size());  // what replaces it, or 0
        for (usize i = 0; i < items.size(); ++i) {
            if (items[i].folder) continue;
            const auto [it, fresh] = last.try_emplace(names[i].empty() ? items[i].path : names[i], i);
            if (!fresh) later[std::exchange(it->second, i)] = i;
        }
        // All folders there are, as numbers made from their paths: a small archive can hold names with
        // thousands of levels, and paths for all of them would fill the memory.
        std::unordered_set<u64> folders;
        const auto number = [&](std::wstring_view path, bool add_parents) {
            u64 n = 0xcbf29ce484222325;
            for (const wchar_t c : path) {
                if (c == L'/' && add_parents) folders.insert(n);
                n = (n ^ c) * 0x100000001b3;
            }
            return n;
        };
        for (usize i = 0; i < items.size(); ++i) {
            if (later[i]) continue;
            const u64 n = number(io::lower(items[i].path), true);
            if (items[i].folder) folders.insert(n);
        }
        std::unordered_map<std::wstring, i32> listed;  // folders
        std::unordered_map<std::wstring, u32> files;   // with the number that the next one like it may get
        std::vector<i32> moved(items.size());
        usize k = 0;
        for (usize i = 0; i < items.size(); ++i) {
            if (later[i]) continue;
            Item& item = items[i];
            const std::wstring key = io::lower(item.path);
            if (item.folder) {
                const auto [it, fresh] = listed.try_emplace(key, static_cast<i32>(k));
                moved[i] = it->second;
                if (!fresh) continue;
            } else if (!files.try_emplace(key, 2).second || folders.contains(number(key, false))) {
                u32& next = files.at(key);
                std::wstring other, other_key;
                do {
                    other = io::numbered(item.path, next++);
                    other_key = io::lower(other);
                } while (folders.contains(number(other_key, false)) ||
                         !files.try_emplace(other_key, 2).second);
                if (names[i].empty()) names[i] = std::move(item.path);
                item.path = std::move(other);
            }
            if (names[i] == kNoName) names[i].clear();
            moved[i] = static_cast<i32>(k);
            if (k != i) {
                items[k] = std::move(items[i]);
                names[k] = std::move(names[i]);
                originals.attributes[k] = originals.attributes[i];
                packed[k] = packed[i];
            }
            ++k;
        }
        for (usize i = moved.size(); i-- > 0;)
            if (later[i]) moved[i] = later[later[i]] ? moved[later[i]] : replaced_by(moved[later[i]]);
        items.resize(k);
        names.resize(k);
        originals.attributes.resize(k);
        packed.resize(k);
        for (i32& i : item_of)
            if (i >= 0) i = moved[static_cast<usize>(i)];
    }

  private:
    static constexpr std::wstring_view kNoName = L"/";  // stands for one that is missing
};

// Reports what went wrong with single items, or keeps the first one if nobody else keeps a list.
class Outcome {
  public:
    Outcome(Target& target, std::span<const Item> items, Reporter& reporter)
        : target_(target), items_(items), reporter_(reporter) {}
    void good(u32 item) {
        target_.close(item, true);
        ++reporter_.files_done;
    }
    void bad(u32 item) {
        target_.close(item, false);
        keep({Errc::corrupt, L"A checksum does not agree.", items_[item].path});
    }
    void refuse(u32 item, Error why) {
        target_.refuse(item, why);
        why.path = items_[item].path;
        keep(std::move(why));
    }
    // Nothing is wrong with a link: it just cannot be extracted.
    void link(u32 item, const Error& why) {
        target_.refuse(item, why);
        ++reporter_.files_done;
    }
    [[nodiscard]] Result<> result() {
        if (first_ && !target_.keeps_a_list()) return std::unexpected(*first_);
        return {};
    }

  private:
    void keep(Error e) {
        const std::scoped_lock lock(mutex_);
        if (!first_) first_ = std::move(e);
        ++reporter_.files_done;
    }
    Target& target_;
    const std::span<const Item> items_;
    Reporter& reporter_;
    std::mutex mutex_;
    std::optional<Error> first_;
};

// Archives with such a list.
class Listed : public Contents {
  public:
    using Contents::Contents;
    [[nodiscard]] const Listing& listing() const noexcept { return listing_; }
    virtual void walk(std::span<const char> /*wanted*/, Receiver& /*receiver*/,
                      const std::stop_token& /*stop*/) {}

  protected:
    [[nodiscard]] bool sizes_are_certain() const noexcept override { return false; }

    // What Listed cannot know: shares in the size of the archive, as if everything was packed equally well.
    void share_out(u64 packed) {
        info_.bytes_packed = packed;
        const double share = info_.bytes_unpacked
                                 ? static_cast<double>(packed) / static_cast<double>(info_.bytes_unpacked)
                                 : 0;
        for (Entry& e : entries_) e.packed = static_cast<u64>(static_cast<double>(e.size) * share + 0.5);
        info_.methods.push_back({info_.format_name, info_.bytes_unpacked, packed});
    }
    [[nodiscard]] u64 file_size() const { return Volumes(path_).size(); }

    // What comes out at the end. Whoever wants everything has to know if something may be missing.
    [[nodiscard]] Result<> verdict(Outcome& outcome, const Target& target, usize wanted, u64 limit) const {
        if (damage_ && limit == ~u64{0} && (target.is_a_test() || wanted >= info_.files))
            return std::unexpected(*damage_);
        return outcome.result();
    }

    Listing listing_;
    std::optional<Error> damage_;  // of the archive itself. What is listed can still be had.
};

// Whether it is the first of several files that have been cut from one. What replaces it would not fit to the
// others.
[[nodiscard]] bool is_in_parts(const fs::path& path) {
    return Volumes::name(path) != path;
}

// What is packed but no archive gets its name from the file.
[[nodiscard]] std::wstring name_without_ending(const fs::path& path) {
    const std::wstring file = Volumes::name(path).filename().wstring();
    return file.substr(0, file.size() - extension_length(file));
}

// Creating a file takes longer than filling it. So whoever unpacks hands small ones over as a whole to other
// threads.
class Handover {
  public:
    struct Parcel {
        std::vector<u32> items;
        std::vector<u8> data;
        bool good = false;
    };
    static constexpr usize kSmall = usize{1} << 20;

    // Runs `unpack` in one thread and `write` for everything it puts in here in the others.
    void run(Pool& pool, const std::function<void()>& unpack,
             const std::function<void(const Parcel&)>& write) {
        write_ = &write;
        try {
            pool.each(std::clamp<usize>(pool.size(), 2, 9), Priority::normal, [&](usize k) {
                try {
                    if (k == 0) {
                        unpack();
                        finish(nullptr);
                    } else {
                        while (const std::optional<Parcel> p = take(true)) write(*p);
                    }
                } catch (...) {
                    finish(std::current_exception());
                    throw;
                }
            });
        } catch (...) {
            if (error_) std::rethrow_exception(error_);  // the first one; the others only follow from it
            throw;
        }
    }
    // When the others do not keep up, whoever unpacks takes part in their work: there may be none.
    void put(Parcel p) {
        {
            const std::scoped_lock lock(mutex_);
            if (error_) throw Cancelled{};
            held_ += p.data.size();
            waiting_.push_back(std::move(p));
        }
        moved_.notify_one();
        while (held_ > kMost) {
            const std::optional<Parcel> mine = take(false);
            if (!mine) break;
            (*write_)(*mine);
        }
    }

  private:
    static constexpr usize kMost = usize{32} << 20;  // bytes that are waiting

    [[nodiscard]] std::optional<Parcel> take(bool wait) {
        std::unique_lock lock(mutex_);
        if (wait) moved_.wait(lock, [&] { return !waiting_.empty() || finished_; });
        if (error_ || waiting_.empty()) return {};
        Parcel p = std::move(waiting_.front());
        waiting_.pop_front();
        held_ -= p.data.size();
        return p;
    }
    void finish(std::exception_ptr error) {
        const std::scoped_lock lock(mutex_);
        if (error && !error_ && !finished_) error_ = std::move(error);
        finished_ = true;
        moved_.notify_all();
    }
    std::mutex mutex_;
    std::condition_variable moved_;
    std::deque<Parcel> waiting_;
    std::atomic<usize> held_{0};
    bool finished_ = false;
    std::exception_ptr error_;
    const std::function<void(const Parcel&)>* write_ = nullptr;
};

// ---- anything the library can read

class OtherArchive final : public Listed {
  public:
    // `no_directory`: it may be a ZIP file whose directory cannot be used.
    OtherArchive(const fs::path& path, std::wstring_view password, const std::stop_token& stop,
                 bool no_directory)
        : Listed(path), password_(password), no_directory_(no_directory) {
        if (auto f = io::File::open(path)) held_ = std::move(*f);
        while (!read_list(stop)) {
            listing_ = {};
            info_ = {};
            sizes_.clear();
            begins_.clear();
            twins_.clear();
            links_.clear();
            needs_.clear();
            damage_.reset();
        }
    }

    void copy_tar(std::span<const char> wanted, const std::function<void(ByteSpan)>& put,
                  const std::stop_token& stop) const {
        const usize count = listing_.item_of.size();
        std::vector<char> stays(count);
        for (usize e = 0; e < count; ++e) {
            const i32 i = listing_.item_of[e];
            stays[e] = i >= 0 ? wanted[static_cast<usize>(i)] : i == -1;
        }
        // Further names of a file only say which one it is. That has to come before them.
        for (usize e = count; e-- > 0;) {
            const auto it = needs_.find(static_cast<u32>(e));
            if (!stays[e] || it == needs_.end() || stays[it->second]) continue;
            const i32 i = listing_.item_of[it->second];
            const usize item = static_cast<usize>(i >= 0 ? i : Listing::replaced_by(i));
            if (!wanted[item])  // an old version would come back
                throw Error{
                    Errc::unsupported,
                    L"\"" + items_[item].path +
                        L"\" cannot be removed or replaced: the archive has other names for this file.",
                    path_};
            stays[it->second] = 1;
        }
        Reader r(path_, {}, stop, {.one_file = true});
        if (!r.next()) throw Damaged{};
        usize e = 0;
        // In front of an entry there can be a header that counts for all that follow, and stays if the entry
        // goes: `look` is where the next one may be, `until` where the last one ends.
        u64 look = 0, until = 0;
        bool after_global = false;
        std::vector<u8> header;
        r.content([&](u64 at, ByteSpan data) {
            while (!data.empty()) {
                if (e == count) {
                    if (std::ranges::all_of(data, [](u8 b) { return b == 0; })) return true;
                    throw Error{Errc::unsupported,
                                L"Something follows behind the end of this archive, so it cannot be changed.",
                                path_};
                }
                usize n = static_cast<usize>(std::min<u64>(begins_[e + 1] - at, data.size()));
                if (at < until) {
                    n = static_cast<usize>(std::min<u64>(until - at, n));
                    put(data.first(n));
                } else if (at < look + kTarBlock) {
                    n = static_cast<usize>(std::min<u64>(look + kTarBlock - at, n));
                    header.insert(header.end(), data.begin(), data.begin() + static_cast<std::ptrdiff_t>(n));
                    if (header.size() == kTarBlock) {
                        look = 0;
                        const bool global = header[156] == 'g';
                        if (global && after_global)  // not everybody takes two of them in a row
                            throw Error{Errc::unsupported, L"This archive cannot be changed in this way.",
                                        path_};
                        if (global || stays[e]) put(header), after_global = global;
                        if (global) {
                            // the size: digits, or a binary number with a mark in front
                            u64 size = 0;
                            for (usize k = 124; k < 136; ++k)
                                if (header[124] & 0x80)
                                    size = size << 8 | (k == 124 ? header[k] & 0x7f : header[k]);
                                else if (header[k] >= '0' && header[k] <= '7')
                                    size = size * 8 + header[k] - '0';
                            look = until = at + n + (size + kTarBlock - 1) / kTarBlock * kTarBlock;
                        }
                        header.clear();
                    }
                } else if (stays[e]) {
                    put(data.first(n));
                }
                at += n;
                data = data.subspan(n);
                if (at == begins_[e + 1]) ++e, look = at;
            }
            return true;
        });
        if (e != count) throw Damaged{};
    }

  private:
    static constexpr usize kTarBlock = 512;

    // False if it has to be read once more in another manner.
    [[nodiscard]] bool read_list(const std::stop_token& stop) {
        const fs::path& path = path_;
        const std::wstring& password = password_;
        Reader r(path, password, stop, manner_);
        struct Named {
            u32 entry;
            std::optional<u32> content;  // the entry that it comes with; links have none
        };
        std::unordered_map<std::wstring, Named> by_name;  // for further names of the same file
        bool checked = false;
        while (next_of_damaged(r)) {
            Item item;
            item.folder = r.is_folder();
            item.modified = r.modified();
            item.attributes = r.attributes();
            info_.encrypted |= r.is_encrypted();
            if (r.is_encrypted() && password.empty()) throw Error{Errc::password_required, {}, path};
            const u32 entry = static_cast<u32>(listing_.item_of.size());
            const auto found = r.name();
            if (!found && !manner_.old_names) return manner_.old_names = true, false;
            // what nobody can read is not the same name
            std::wstring name = found.value_or(L"unnamed " + std::to_wstring(entry + 1));
            if (r.is_single_file()) name = name_without_ending(path);
            if (const auto twin = item.folder ? std::nullopt : r.twin()) {
                const auto it = by_name.find(tidy_name(*twin, false));
                if (it != by_name.end()) needs_[entry] = it->second.entry;
                if (it == by_name.end() || !it->second.content) {
                    links_[entry] = {Errc::unsupported,
                                     it == by_name.end()
                                         ? L"This is another name of a file that is not in the archive."
                                         : L"Links and devices are not extracted."};
                    by_name[tidy_name(name, false)] = {entry, {}};
                } else {
                    const u32 content = *it->second.content;
                    twins_[content].push_back(entry);
                    item.size = sizes_[content];
                    by_name[tidy_name(name, false)] = {entry, content};
                }
            } else if (!item.folder && !r.is_file()) {
                links_[entry] = {Errc::unsupported, L"Links and devices are not extracted."};
                by_name[tidy_name(name, false)] = {entry, {}};
            } else if (!item.folder) {
                by_name[tidy_name(name, false)] = {entry, entry};
                if (const auto size = r.size()) {
                    item.size = *size;
                } else {  // nobody knows before everything has been unpacked
                    r.content([&](u64 at, ByteSpan data) {
                        item.size = at + data.size();
                        return true;
                    });
                }
                // a wrong password shows with the first file that has one
                if (r.is_encrypted() && item.size && !checked) {
                    checked = true;
                    r.content([](u64, ByteSpan) { return false; });
                }
            }
            if (item.size > kMostRaw) throw Error{Errc::corrupt, {}, path};
            sizes_.push_back(item.size);
            begins_.push_back(r.begin());
            const Format f = r.format();
            // in TAR archives a backslash is a letter like any other
            listing_.add(name, f < Format::tar || f > Format::tar_zst, std::move(item), 0);
        }
        begins_.push_back(r.begin());
        if (r.is_damaged() && !damage_) damage_ = Error{Errc::corrupt, {}, path};
        // Something packed that is empty or full of zeros looks like a TAR archive with nothing in it.
        const Format named = format_of(path).value_or(Format::other);
        if (listing_.item_of.empty() && r.is_packed() && (named < Format::tar || named > Format::tar_zst)) {
            if (!manner_.one_file) return manner_.one_file = true, false;
            listing_.add(name_without_ending(path), false, Item{}, 0);
            sizes_.push_back(0);
        }
        info_.format = r.format();
        info_.format_name = r.format_name();
        info_.has_checksums = r.has_checksums();
        // TAR archives are copied as they are. Of 7z only files and folders are. A ZIP file that comes here
        // has peculiarities, see read_zip_directory().
        const bool tar = info_.format >= Format::tar && info_.format <= Format::tar_zst;
        info_.can_change = tar || (info_.format == Format::seven_zip && links_.empty() && twins_.empty());
        if (no_directory_ && info_.format == Format::zip && !r.is_packed() && !damage_)
            damage_ = Error{Errc::corrupt, {}, path};
        info_.damaged = damage_.has_value();
        if (damage_ || is_in_parts(path)) info_.can_change = false;
        listing_.finish();
        list(listing_.items);
        links_among_.resize(items_.size());
        for (const auto& [entry, why] : links_)
            if (const i32 i = listing_.item_of[entry]; i >= 0) links_among_[static_cast<usize>(i)] = 1;
        share_out(file_size());
        return true;
    }

    [[nodiscard]] bool has_content(u32 item) const override {
        return items_[item].size || links_among_[item];
    }

    // Goes on to the next entry. If the archive is damaged there, those before it can still be had.
    [[nodiscard]] bool next_of_damaged(Reader& r) {
        try {
            return r.next();
        } catch (const Error& e) {
            if (e.code != Errc::corrupt || sizes_.empty()) throw;
            damage_ = e;
            return false;
        }
    }

    void walk(std::span<const char> wanted, Receiver& receiver, const std::stop_token& stop) override {
        Reader r(path_, password_, stop, manner_);
        std::vector<char> left(wanted.begin(), wanted.end());
        for (const i32 i : listing_.item_of) {
            if (!r.next()) throw Damaged{};
            if (i < 0 || !std::exchange(left[static_cast<usize>(i)], char{0})) continue;
            const u32 item = static_cast<u32>(i);
            receiver.begin(item);
            u64 got = 0;
            if (items_[item].size)
                r.content([&](u64 at, ByteSpan data) {
                    if (at + data.size() > items_[item].size) throw Damaged{};
                    receiver.data(item, at, data);
                    got = at + data.size();
                    return true;
                });
            if (got != items_[item].size) throw Damaged{};
            receiver.end(item, nullptr);
        }
        if (r.next()) throw Damaged{};
    }

    [[nodiscard]] Result<> decode(std::vector<u32> list, Target& target, Pool& pool, Reporter& reporter,
                                  std::stop_token stop, u64 limit) override {
        std::vector<char> wanted(items_.size());
        usize left = 0;
        for (u32 i : list)
            if (!items_[i].folder && has_content(i)) wanted[i] = 1, ++left;
        Outcome outcome(target, items_, reporter);
        if (left == 0) return verdict(outcome, target, list.size(), limit);
        Handover others;
        others.run(
            pool, [&] { unpack_all(wanted, left, target, outcome, others, reporter, stop, limit); },
            [&](const Handover::Parcel& p) {
                for (const u32 i : p.items) {
                    if (!p.data.empty()) target.write(i, 0, p.data);
                    p.good ? outcome.good(i) : outcome.bad(i);
                }
            });
        return verdict(outcome, target, list.size(), limit);
    }

    void unpack_all(std::vector<char>& wanted, usize left, Target& target, Outcome& outcome, Handover& others,
                    Reporter& reporter, const std::stop_token& stop, u64 limit) {
        Reader r(path_, password_, stop, manner_);
        usize most = 0;
        for (u32 i = 0; i < items_.size(); ++i) most += !items_[i].folder && has_content(i);
        const bool all = left == most;
        for (u32 entry = 0; left && entry < listing_.item_of.size(); ++entry) {
            if (!r.next()) throw Damaged{};
            reporter.bytes_packed = r.position();
            std::vector<u32> to;  // what this content is for: the entry and its other names
            const auto add = [&](u32 e) {
                if (const i32 i = listing_.item_of[e]; i >= 0 && wanted[static_cast<usize>(i)])
                    to.push_back(static_cast<u32>(i));
            };
            add(entry);
            if (const auto link = links_.find(entry); link != links_.end()) {
                for (const u32 i : to) outcome.link(i, link->second), --left;
                continue;
            }
            if (r.twin()) continue;
            if (const auto twins = twins_.find(entry); twins != twins_.end())
                for (const u32 e : twins->second) add(e);
            if (to.empty()) continue;
            left -= to.size();
            reporter.current(items_[to[0]].path);
            const u64 size = std::min(sizes_[entry], limit);
            Handover::Parcel parcel;
            const bool small = size <= Handover::kSmall;
            u64 got = 0;
            try {
                r.content([&](u64 at, ByteSpan data) {
                    if (at + data.size() > size && limit == ~u64{0}) throw Error{Errc::corrupt, {}, path_};
                    const u64 end = std::min(at + data.size(), size);
                    if (end > at) {
                        const ByteSpan part = data.first(static_cast<usize>(end - at));
                        if (small)
                            parcel.data.insert(parcel.data.end(), part.begin(), part.end());
                        else
                            for (const u32 i : to) target.write(i, at, part);
                        reporter.bytes_done += part.size() * to.size();
                    }
                    got = std::max(got, end);
                    return got < size || limit == ~u64{0};
                });
            } catch (const Error& e) {
                if (e.code != Errc::corrupt && e.code != Errc::unsupported) throw;
                for (const u32 i : to) e.code == Errc::corrupt ? outcome.bad(i) : outcome.refuse(i, e);
                if (!r.is_lost()) continue;
                // nothing behind that can be reached any more
                for (usize k = entry + 1; k < listing_.item_of.size(); ++k)
                    if (const i32 i = listing_.item_of[k];
                        i >= 0 && std::exchange(wanted[static_cast<usize>(i)], char{0}) &&
                        std::ranges::find(to, static_cast<u32>(i)) == to.end())
                        outcome.refuse(static_cast<u32>(i), e);
                return;
            }
            if (small) {
                parcel.items = std::move(to);
                parcel.good = got == size;
                others.put(std::move(parcel));
            } else {
                for (const u32 i : to) got == size ? outcome.good(i) : outcome.bad(i);
            }
        }
        // whoever wants everything wants to know whether the checksum at the very end is right
        if (all && limit == ~u64{0} && !damage_)
            while (r.next()) {
            }
    }

    const std::wstring password_;
    io::File held_;  // it is read again for its contents: nobody may put another one in its place meanwhile
    Reader::Manner manner_;
    std::vector<u64> sizes_;                           // by entry
    std::vector<u64> begins_;                          // the same, and where the last one ends
    std::unordered_map<u32, std::vector<u32>> twins_;  // entries that are further names of this one
    std::vector<char> links_among_;                    // by item
    const bool no_directory_;
    std::unordered_map<u32, Error> links_;  // entries without content of their own, and why
    std::unordered_map<u32, u32> needs_;    // by further names: the entry they are another name of
};

// ---- what 7-Zip can read, if it is installed

class BorrowedArchive final : public Listed {
  public:
    BorrowedArchive(const SevenZip& library, const fs::path& path, std::wstring_view password,
                    const std::stop_token& stop)
        : Listed(path), library_(library), password_(password), opened_(library.open(path, password, stop)) {
        const auto& all = opened_->items();
        bool links = false;
        for (const SevenZip::Item& x : all) {
            if (!x.size_is_known && !x.folder && !x.link)
                throw Error{Errc::unsupported, L"This archive does not say how large its files are.", path};
            Item item;
            item.folder = x.folder;
            item.size = x.folder || x.link ? 0 : x.size;
            item.modified = x.modified;
            item.attributes = x.attributes;
            if (item.size > kMostRaw) throw Error{Errc::corrupt, {}, path};
            info_.encrypted |= x.encrypted;
            links |= x.link && !x.folder;
            listing_.add(x.name.empty() && all.size() == 1 ? name_without_ending(path) : x.name, true,
                         std::move(item), x.packed);
        }
        if (info_.encrypted) try_password(stop);
        listing_.finish();
        entry_of_.resize(listing_.items.size());
        for (usize k = 0; k < listing_.item_of.size(); ++k)
            if (listing_.item_of[k] >= 0)
                entry_of_[static_cast<usize>(listing_.item_of[k])] = static_cast<u32>(k);
        list(listing_.items);
        info_.format = opened_->format_name() == L"7z" ? Format::seven_zip : Format::other;
        info_.format_name = opened_->format_name();
        info_.has_checksums = opened_->has_checksums();
        info_.comment = opened_->comment();
        info_.can_change = info_.format == Format::seven_zip && !links && !is_in_parts(path);
        if (opened_->is_damaged()) {
            damage_ = Error{Errc::corrupt, {}, path};
            info_.damaged = true;
            info_.can_change = false;
            if (items_.empty()) throw *damage_;
        }
        share_out(file_size());
    }

    void walk(std::span<const char> wanted, Receiver& receiver, const std::stop_token& stop) override {
        struct Pass final : Receiver {
            const BorrowedArchive& a;
            Receiver& to;
            u64 got = 0;
            usize ended = 0;
            Pass(const BorrowedArchive& archive, Receiver& receiver) : a(archive), to(receiver) {}
            [[nodiscard]] u32 item(u32 entry) const { return static_cast<u32>(a.listing_.item_of[entry]); }
            void begin(u32 entry) override {
                got = 0;
                to.begin(item(entry));
            }
            void data(u32 entry, u64 offset, ByteSpan data) override {
                if (offset + data.size() > a.items_[item(entry)].size) throw Damaged{};
                got = offset + data.size();
                to.data(item(entry), offset, data);
            }
            void end(u32 entry, const Error* why) override {
                if (why) throw Error{why->code, why->detail, a.items_[item(entry)].path};
                if (got != a.items_[item(entry)].size) throw Damaged{};
                ++ended;
                to.end(item(entry), nullptr);
            }
        } pass(*this, receiver);
        std::vector<u32> entries;
        for (usize i = 0; i < wanted.size(); ++i)
            if (wanted[i]) entries.push_back(entry_of_[i]);
        std::ranges::sort(entries);
        if (!entries.empty()) unpack(entries, pass, stop);
        if (pass.ended != entries.size()) throw Damaged{};
    }

  private:
    // What is open does one thing at a time. For a second one at the same time the archive is opened again.
    void unpack(std::span<const u32> entries, Receiver& receiver, const std::stop_token& stop) {
        if (const std::unique_lock lock(mutex_, std::try_to_lock); lock)
            opened_->extract(entries, receiver, stop);
        else
            library_.open(path_, password_, stop)->extract(entries, receiver, stop);
    }

    [[nodiscard]] bool has_content(u32 item) const override {
        return items_[item].size || opened_->items()[entry_of_[item]].link;
    }

    // Some kinds only notice a wrong password when what comes out makes no sense.
    void try_password(const std::stop_token& stop) {
        const auto& all = opened_->items();
        std::optional<u32> smallest;
        usize seen = 0;
        for (u32 k = 0; k < all.size() && seen < 64; ++k) {
            if (!all[k].encrypted || all[k].folder || !all[k].size) continue;
            ++seen;
            if (!smallest || all[k].size < all[*smallest].size) smallest = k;
        }
        if (!smallest) return;
        struct Enough {};
        struct Try final : Receiver {
            std::optional<Error> why;
            void begin(u32) override {}
            void data(u32, u64 offset, ByteSpan) override {
                if (offset > (u64{4} << 20)) throw Enough{};
            }
            void end(u32, const Error* e) override {
                if (e) why = *e;
            }
        } receiver;
        try {
            unpack({&*smallest, 1}, receiver, stop);
        } catch (const Enough&) {
        } catch (const Damaged&) {
            receiver.why = Error{Errc::corrupt};
        }
        if (!receiver.why) return;
        if (receiver.why->code == Errc::unsupported) throw *receiver.why;
        throw Error{Errc::wrong_password, {}, path_};
    }

    [[nodiscard]] Result<> decode(std::vector<u32> list, Target& target, Pool& pool, Reporter& reporter,
                                  std::stop_token stop, u64 limit) override {
        Outcome outcome(target, items_, reporter);
        std::vector<u32> entries;
        for (const u32 i : list) {
            if (items_[i].folder || !has_content(i)) continue;
            if (opened_->items()[entry_of_[i]].link)
                outcome.link(i, {Errc::unsupported, L"Links are not extracted."});
            else
                entries.push_back(entry_of_[i]);
        }
        if (entries.empty()) return verdict(outcome, target, list.size(), limit);
        std::ranges::sort(entries);
        struct Enough {};
        struct Unpacking final : Receiver {
            const BorrowedArchive& a;
            Target& target;
            Outcome& outcome;
            Handover& others;
            Reporter& reporter;
            const u64 limit;
            Handover::Parcel parcel{};
            u64 got = 0;
            usize ended = 0;
            Unpacking(const BorrowedArchive& archive, Target& t, Outcome& o, Handover& h, Reporter& r,
                      u64 most)
                : a(archive), target(t), outcome(o), others(h), reporter(r), limit(most) {}
            [[nodiscard]] u32 item(u32 entry) const { return static_cast<u32>(a.listing_.item_of[entry]); }
            [[nodiscard]] u64 size(u32 entry) const { return std::min(a.items_[item(entry)].size, limit); }
            void begin(u32 entry) override {
                got = 0;
                parcel = {{item(entry)}, {}, false};
                reporter.current(a.items_[item(entry)].path);
            }
            void data(u32 entry, u64 offset, ByteSpan data) override {
                const u64 most = size(entry);
                if (offset + data.size() > most) {
                    if (limit == ~u64{0}) throw Damaged{};
                    data = data.first(static_cast<usize>(most - std::min(most, offset)));
                }
                if (most <= Handover::kSmall)
                    parcel.data.insert(parcel.data.end(), data.begin(), data.end());
                else if (!data.empty())
                    target.write(item(entry), offset, data);
                got += data.size();
                reporter.bytes_done += data.size();
                reporter.bytes_packed = a.opened_->position();
                if (limit != ~u64{0} && got == most) {
                    if (most <= Handover::kSmall && !parcel.data.empty())
                        target.write(item(entry), 0, parcel.data);
                    throw Enough{};
                }
            }
            void end(u32 entry, const Error* why) override {
                const u32 i = item(entry);
                ++ended;
                if (why && why->code == Errc::unsupported) return outcome.refuse(i, *why);
                const bool good = !why && got == size(entry);
                if (size(entry) > Handover::kSmall || !good) return good ? outcome.good(i) : outcome.bad(i);
                parcel.good = true;
                others.put(std::exchange(parcel, {}));
            }
        };
        Handover others;
        others.run(
            pool,
            [&] {
                Unpacking receiver(*this, target, outcome, others, reporter, limit);
                try {
                    unpack(entries, receiver, stop);
                } catch (const Enough&) {
                    receiver.ended = entries.size();
                } catch (const Damaged&) {
                }
                // whatever has not come by now is lost
                for (usize k = receiver.ended; k < entries.size(); ++k)
                    outcome.bad(static_cast<u32>(listing_.item_of[entries[k]]));
            },
            [&](const Handover::Parcel& p) {
                for (const u32 i : p.items) {
                    if (!p.data.empty()) target.write(i, 0, p.data);
                    outcome.good(i);
                }
            });
        return verdict(outcome, target, list.size(), limit);
    }

    const SevenZip& library_;
    const std::wstring password_;
    const std::unique_ptr<SevenZip::Opened> opened_;
    std::mutex mutex_;           // for what it does
    std::vector<u32> entry_of_;  // by item
};

// ---- ZIP

class ZipArchive final : public Listed {
  public:
    ZipArchive(const fs::path& path, io::File file, ZipDirectory directory, std::wstring_view password,
               const std::stop_token& stop)
        : Listed(path), password_(password), file_(std::move(file)), directory_(std::move(directory)) {
        facts_.reserve(directory_.entries.size());
        for (const ZipEntry& e : directory_.entries) {
            ZipFacts f = facts_of(e);
            Item item;
            item.folder = f.folder;
            item.size = f.folder || f.link ? 0 : e.size;
            item.modified = f.modified;
            item.attributes = f.attributes;
            if (item.size > kMostRaw) throw Error{Errc::corrupt, {}, path};
            info_.encrypted |= f.encrypted;
            listing_.add(f.name, true, std::move(item), e.packed);
            facts_.push_back(std::move(f));
        }
        if (info_.encrypted && password.empty()) throw Error{Errc::password_required, {}, path};
        if (info_.encrypted) try_password(stop);
        listing_.finish();
        entry_of_.resize(listing_.items.size());
        for (usize k = 0; k < listing_.item_of.size(); ++k)
            if (listing_.item_of[k] >= 0)
                entry_of_[static_cast<usize>(listing_.item_of[k])] = static_cast<u32>(k);
        list(listing_.items);
        for (usize i = 0; i < entries_.size(); ++i) entries_[i].packed = listing_.packed[order_[i]];
        info_.format = Format::zip;
        info_.format_name = L"ZIP";
        info_.can_change = !directory_.in_front && !directory_.behind;  // or that would get lost
        info_.bytes_packed = file_.size().value_or(0);
        info_.comment = io::to_wide(directory_.comment);
        MethodShare stored{L"Stored"}, deflated{L"Deflate"}, others{L"Other methods"};
        for (const ZipEntry& e : directory_.entries) {
            const u32 method = load<u16>(e.record.data() + 10);
            MethodShare& m = method == 0 ? stored : method == 8 ? deflated : others;
            m.bytes_in += e.size;
            m.bytes_packed += e.packed;
        }
        for (MethodShare& m : {std::ref(deflated), std::ref(stored), std::ref(others)})
            if (m.bytes_in) info_.methods.push_back(std::move(m));
    }

  private:
    // A file with a checksum is not empty, whatever its size says.
    [[nodiscard]] bool has_content(u32 item) const override {
        const ZipFacts& f = facts_[entry_of_[item]];
        return items_[item].size || f.link || f.crc;
    }

    // The library knows all methods and ciphers. It lists the entries in the order in which they lie in the
    // file, as we do.
    void try_password(const std::stop_token& stop) const {
        Reader r(path_, password_, stop, {});
        for (const ZipFacts& f : facts_) {
            if (!r.next()) break;
            if (!f.encrypted || f.folder) continue;
            r.content([](u64, ByteSpan) { return false; });
            break;
        }
    }

    [[nodiscard]] Result<> decode(std::vector<u32> list, Target& target, Pool& pool, Reporter& reporter,
                                  std::stop_token stop, u64 limit) override {
        std::ranges::sort(list);
        Outcome outcome(target, items_, reporter);
        std::vector<u32> easy, others;  // items
        for (const u32 i : list) {
            if (items_[i].folder || !has_content(i)) continue;
            const ZipFacts& f = facts_[entry_of_[i]];
            if (f.link)
                outcome.link(i, {Errc::unsupported, L"Links are not extracted."});
            else
                (f.plain ? easy : others).push_back(i);
        }
        pool.each(easy.size(), Priority::normal, [&](usize k) {
            FURL_SPAN("unzip");
            if (stop.stop_requested()) throw Cancelled{};
            const u32 i = easy[k];
            if (k % 16 == 0) reporter.current(items_[i].path);
            bool good = false;
            try {
                good =
                    unpack(file_, directory_.entries[entry_of_[i]], limit, stop, [&](u64 at, ByteSpan data) {
                        target.write(i, at, data);
                        reporter.bytes_done += data.size();
                    });
            } catch (const Damaged&) {
            }
            reporter.bytes_packed += directory_.entries[entry_of_[i]].packed;
            good ? outcome.good(i) : outcome.bad(i);
        });
        if (!others.empty()) decode_others(others, target, pool, outcome, reporter, stop, limit);
        if (target.is_a_test()) {
            pool.each(items_.size(), Priority::normal, [&](usize i) {
                if (!headers_agree(file_, directory_.entries[entry_of_[i]])) outcome.bad(static_cast<u32>(i));
            });
            if (outcome.result() && directory_.behind)
                return std::unexpected(
                    Error{Errc::corrupt, L"Something follows behind the end of the archive.", path_});
        }
        return outcome.result();
    }

    // Encrypted, or packed in ways that are rare in ZIP files.
    void decode_others(std::span<const u32> list, Target& target, Pool& pool, Outcome& outcome,
                       Reporter& reporter, const std::stop_token& stop, u64 limit) {
        std::unordered_map<u32, u32> wanted;  // entry -> item
        u64 bytes = 0;
        for (const u32 i : list) wanted.emplace(entry_of_[i], i), bytes += std::min(items_[i].size, limit);
        std::vector<std::atomic<bool>> taken(facts_.size());
        // each one has to read all headers on its way
        const usize readers =
            static_cast<usize>(std::clamp<u64>(bytes >> 23, 1, std::min<u64>(8, pool.size())));
        pool.each(readers, Priority::normal, [&](usize) {
            Reader r(path_, password_, stop, {});
            for (u32 entry = 0; entry < facts_.size(); ++entry) {
                if (!r.next()) throw Damaged{};
                const auto it = wanted.find(entry);
                if (it == wanted.end() || taken[entry].exchange(true)) continue;
                const u32 i = it->second;
                reporter.current(items_[i].path);
                const u64 size = std::min(items_[i].size, limit);
                u64 got = 0;
                try {
                    r.content([&](u64 at, ByteSpan data) {
                        if (at + data.size() > size && limit == ~u64{0}) throw Error{Errc::corrupt};
                        const u64 end = std::min(at + data.size(), size);
                        if (end > at) target.write(i, at, data.first(static_cast<usize>(end - at)));
                        reporter.bytes_done += end > at ? end - at : 0;
                        got = std::max(got, end);
                        return got < size || limit == ~u64{0};
                    });
                    got == size ? outcome.good(i) : outcome.bad(i);
                } catch (const Error& e) {
                    if (e.code == Errc::unsupported)
                        outcome.refuse(i, e);
                    else if (e.code == Errc::corrupt || e.code == Errc::wrong_password)
                        outcome.bad(i);
                    else
                        throw;
                    if (r.is_lost()) return;
                }
            }
        });
        // where a reader had to give up, another one may not have come
        for (const auto& [entry, i] : wanted)
            if (!taken[entry]) outcome.bad(i);
    }

    const std::wstring password_;
    const io::File file_;
    const ZipDirectory directory_;
    std::vector<ZipFacts> facts_;  // by entry
    std::vector<u32> entry_of_;    // by item
};

}  // namespace

std::span<const Item> items_of(const Archive& archive) noexcept {
    return static_cast<const Listed&>(archive).listing().items;
}
const Originals& originals_of(const Archive& archive) noexcept {
    return static_cast<const Listed&>(archive).listing().originals;
}
void copy_tar(const Archive& archive, std::span<const char> wanted, const std::function<void(ByteSpan)>& put,
              const std::stop_token& stop) {
    static_cast<const OtherArchive&>(archive).copy_tar(wanted, put, stop);
}
void walk(Archive& archive, std::span<const char> wanted, Receiver& receiver, const std::stop_token& stop) {
    static_cast<Listed&>(archive).walk(wanted, receiver, stop);
}
std::span<const i32> items_in_zip(const Archive& archive) noexcept {
    const auto* const zip = dynamic_cast<const ZipArchive*>(&archive);
    return zip ? zip->listing().item_of : std::span<const i32>();
}

std::unique_ptr<Archive> open(const fs::path& path, std::wstring_view password, std::stop_token stop) {
    auto file = io::File::open(path);
    if (!file) throw file.error();
    const SevenZip* const seven = SevenZip::get();
    std::array<u8, 6> head{};
    if (const auto n = file->read_at(0, head.data(), head.size()); !n) throw n.error();
    bool rare = false, no_directory = Volumes::name(path) == path;  // several parts can do without
    if (auto directory = read_zip_directory(*file)) {
        no_directory = false;
        // Windows itself packs large files in a way that its own library cannot unpack
        rare = std::ranges::any_of(directory->entries, [](const ZipEntry& e) {
            const u32 method = load<u16>(e.record.data() + 10);
            return method != 0 && method != 8 && method != 9 && method != 12 && method != 14 &&
                   method != 93 && method != 95 && method != 99;
        });
        if (!rare || !seven)
            return std::make_unique<ZipArchive>(path, std::move(*file), std::move(*directory), password,
                                                stop);
    }
    file->close();
    // 7-Zip knows its own archives and RAR best, and unpacks them with several threads.
    const bool first = rare || !std::memcmp(head.data(), "7z\xBC\xAF\x27\x1C", 6) ||
                       !std::memcmp(head.data(), "Rar!\x1A\x07", 6);
    std::optional<Error> why;
    const auto borrow = [&]() -> std::unique_ptr<Archive> {
        try {
            return std::make_unique<BorrowedArchive>(*seven, path, password, stop);
        } catch (const Error& e) {
            if (e.code == Errc::password_required || e.code == Errc::wrong_password || !why) why = e;
            return nullptr;
        }
    };
    if (first && seven) {
        if (auto a = borrow()) return a;
        if (why->code != Errc::not_an_archive && why->code != Errc::unsupported) throw *why;
    }
    try {
        return std::make_unique<OtherArchive>(path, password, stop, no_directory);
    } catch (const Error& e) {
        const bool other =
            e.code == Errc::corrupt || e.code == Errc::unsupported || e.code == Errc::not_an_archive;
        // of GZIP 7-Zip only knows what the last bytes say, and when they are damaged that can be anything
        if (!seven || first || !other || (head[0] == 0x1f && head[1] == 0x8b)) throw;
        why = e;
    }
    if (auto a = borrow()) return a;
    throw *why;
}

}  // namespace furl::archive::other
