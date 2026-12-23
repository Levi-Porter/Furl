#include "archive/contents.hpp"

#include <windows.h>

#include <algorithm>
#include <cwctype>
#include <mutex>
#include <numeric>
#include <set>
#include <unordered_map>

#include "archive/container.hpp"
#include "archive/io.hpp"
#include "core/hash.hpp"
#include "core/topology.hpp"
#include "core/trace.hpp"

namespace furl::archive {
namespace {

// Names Windows cannot handle well get an underscore.
[[nodiscard]] std::wstring safe_name(std::wstring_view part) {
    std::wstring s(part);
    while (!s.empty() && (s.back() == L'.' || s.back() == L' ')) s.back() = L'_';
    std::wstring stem = s.substr(0, s.find(L'.'));
    while (stem.ends_with(L' ')) stem.pop_back();  // "nul .txt" is a device as well
    for (wchar_t& c : stem) c = static_cast<wchar_t>(std::towupper(c));
    static const std::set<std::wstring> reserved{
        L"CON", L"PRN", L"AUX", L"NUL", L"COM1", L"COM2", L"COM3", L"COM4", L"COM5", L"COM6", L"COM7",
        L"COM8", L"COM9", L"LPT1", L"LPT2", L"LPT3", L"LPT4", L"LPT5", L"LPT6", L"LPT7", L"LPT8", L"LPT9",
        // the raised digits 1, 2 and 3 count as well
        L"COM\u00b9", L"COM\u00b2", L"COM\u00b3", L"LPT\u00b9", L"LPT\u00b2", L"LPT\u00b3", L"CONIN$",
        L"CONOUT$"};
    if (reserved.contains(stem)) s.insert(stem.size(), L"_");
    return s;
}

[[nodiscard]] fs::path local_path(const fs::path& base, std::wstring_view name) {
    fs::path p = base;
    for (usize i = 0; i <= name.size();) {
        const usize j = std::min(name.find(L'/', i), name.size());
        p /= safe_name(name.substr(i, j - i));
        i = j + 1;
    }
    return p;
}

class FileTarget final : public Target {
  public:
    struct Out {
        fs::path path;
        io::File file;
        io::Mapping mapping;                        // big files are filled through it ...
        std::unique_ptr<io::FrontToBack> in_order;  // ... or this where that is not possible
        std::once_flag once;
        std::atomic<bool> failed{false};
    };
    FileTarget(std::span<const Item> items, bool sizes_are_certain, const ExtractOptions& options,
               Reporter& reporter)
        : outs(items.size()),
          items_(items),
          certain_(sizes_are_certain),
          options_(options),
          reporter_(reporter) {}

    // What is open by now was not finished: an error or a cancellation came between. Nothing half-written
    // stays behind.
    ~FileTarget() override {
        for (Out& o : outs) {
            o.mapping.close();
            o.file.discard();
        }
    }

    std::vector<Out> outs;
    std::vector<Skipped> skipped;
    std::string web_mark;  // contents of the Zone.Identifier stream every file gets

    void write(u32 i, u64 offset, ByteSpan data) override {
        Out& o = outs[i];
        std::call_once(o.once, [&] { open(i); });
        if (o.failed) return;
        if (o.mapping.valid()) {
            if (!o.mapping.put(offset, data.data(), data.size()))
                fail(i, {Errc::io, {}, o.path, ERROR_WRITE_FAULT});
        } else if (auto r = o.in_order ? o.in_order->write(o.file, offset, data, true)
                                       : o.file.write_at(offset, data.data(), data.size());
                   !r) {
            fail(i, r.error());
        }
    }
    [[nodiscard]] u8* direct(u32 i, u64 offset) override {
        Out& o = outs[i];
        std::call_once(o.once, [&] { open(i); });
        return !o.failed && o.mapping.valid() ? o.mapping.data() + offset : nullptr;
    }
    void let_go(u32 i, usize part) override { outs[i].mapping.let_go(part); }
    void close(u32 i, bool good) override {
        Out& o = outs[i];
        o.mapping.close();
        if (o.in_order && !o.in_order->settle()) fail(i, {Errc::io, {}, o.path, ERROR_WRITE_FAULT});
        if (!o.failed && good) {
            const Item& item = items_[i];
            if (options_.restore_times && web_mark.empty()) (void)o.file.set_modified(item.modified);
            o.file.close();
            io::set_web_mark(o.path, web_mark);
            if (options_.restore_times && !web_mark.empty())
                (void)io::set_folder_times(o.path, item.modified);  // the mark changed it
            constexpr u32 kKeep = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM;
            if (options_.restore_attributes && item.attributes & kKeep)
                SetFileAttributesW(io::native(o.path).c_str(),
                                   item.attributes & (kKeep | FILE_ATTRIBUTE_ARCHIVE));
        }
        if (!good) fail(i, {Errc::corrupt, L"A checksum does not agree.", o.path});
        if (o.failed) o.file.discard();
        o.file.close();
    }
    [[nodiscard]] bool keeps_a_list() const noexcept override { return true; }
    void refuse(u32 i, const Error& why) override {
        fail(i, why);
        outs[i].mapping.close();
        outs[i].file.discard();
        outs[i].file.close();
    }
    void open(u32 i) {
        FURL_SPAN("(create file)");
        Out& o = outs[i];
        auto f = io::File::create(o.path, true);
        if (!f) return fail(i, f.error());
        o.file = std::move(*f);
        if (i % 16 == 0) reporter_.current(items_[i].path);
        if (!certain_) return;
        auto m = io::Mapping::in_parts(o.file, items_[i].size);
        if (!m) return fail(i, m.error());
        o.mapping = std::move(*m);
        if (!o.mapping.valid() && items_[i].size > kHashLeaf)
            o.in_order = std::make_unique<io::FrontToBack>();
    }

  private:
    void fail(u32 i, const Error& e) {
        if (e.code == Errc::disk_full) throw e;
        std::scoped_lock lock(mutex_);
        if (!outs[i].failed.exchange(true)) skipped.push_back({outs[i].path, e});
    }

    const std::span<const Item> items_;
    const bool certain_;
    const ExtractOptions& options_;
    Reporter& reporter_;
    std::mutex mutex_;
};

// The files and folders that extracting makes. Names that differ in the archive can be the same on the disk,
// like "a." and "a_", and what gets another name because it is in the way must not be in the way of others.
class Names {
  public:
    void add_folder(const fs::path& p) { taken_.try_emplace(io::lower(p.native()), 2); }
    // The path if nobody has it yet, else "name (2)" and so on.
    [[nodiscard]] fs::path add_file(fs::path p) {
        return taken_.try_emplace(io::lower(p.native()), 2).second ? std::move(p) : other(p, false);
    }
    // Another name for a file that has been added, one that is not on the disk either.
    [[nodiscard]] fs::path other(const fs::path& p, bool look_at_disk = true) {
        for (u32& next = taken_.at(io::lower(p.native()));;) {
            fs::path q = io::numbered(p.native(), next++);
            if (look_at_disk && GetFileAttributesW(io::native(q).c_str()) != INVALID_FILE_ATTRIBUTES)
                continue;
            if (taken_.try_emplace(io::lower(q.native()), 2).second) return q;
        }
    }

  private:
    std::unordered_map<std::wstring, u32> taken_;  // in lower case, with the number to try next
};

}  // namespace

unsigned thread_count(unsigned wanted) noexcept {
    const unsigned all = processor_count();
    return wanted ? std::min(wanted, 4 * all) : all;
}

void Contents::list(std::span<const Item> items) {
    items_ = items;
    order_.resize(items.size());
    std::iota(order_.begin(), order_.end(), 0u);
    std::ranges::sort(order_, [&](u32 a, u32 b) { return items[a].path < items[b].path; });
    entries_.reserve(items.size());
    for (u32 i : order_) {
        const Item& f = items[i];
        Entry e;
        e.path = f.path;
        e.kind = f.folder ? EntryKind::folder : EntryKind::file;
        e.size = f.size;
        e.modified = f.modified;
        e.attributes = f.attributes;
        e.checksum = f.checksum;
        entries_.push_back(std::move(e));
        info_.files += !f.folder;
        info_.folders += f.folder;
        info_.bytes_unpacked += f.size;
    }
}

Result<Stats> Contents::extract(std::span<const u32> which, const fs::path& destination,
                                const ExtractOptions& options, const ProgressFn& progress,
                                std::stop_token stop) {
    return guarded(path_, [&] { return extract_files(which, destination, options, progress, stop); });
}
Result<Stats> Contents::test(const ProgressFn& progress, std::stop_token stop) {
    return guarded(path_, [&] { return test_files(progress, stop); });
}
Result<std::vector<std::byte>> Contents::read(u32 entry, u64 limit) {
    return guarded(path_, [&] { return read_file(entry, limit); });
}

Result<Stats> Contents::extract_files(std::span<const u32> which, const fs::path& destination,
                                      const ExtractOptions& options, const ProgressFn& progress,
                                      const std::stop_token& stop) {
    Reporter reporter(progress);
    reporter.phase = Phase::extracting;
    // a folder brings everything below it; entries are sorted by path, but "a b" sorts between "a" and "a/c"
    std::vector<u32> chosen;
    if (which.empty()) {
        chosen.resize(entries_.size());
        std::iota(chosen.begin(), chosen.end(), 0u);
    } else {
        std::vector<char> on(entries_.size());
        for (u32 e : which) {
            if (e >= entries_.size()) return std::unexpected(Error{Errc::invalid_argument});
            on[e] = 1;
            if (entries_[e].kind != EntryKind::folder) continue;
            const std::wstring below = entries_[e].path + L"/";
            for (usize k = static_cast<usize>(std::ranges::lower_bound(entries_, below, {}, &Entry::path) -
                                              entries_.begin());
                 k < entries_.size() && entries_[k].path.starts_with(below); ++k)
                on[k] = 1;
        }
        for (u32 e = 0; e < entries_.size(); ++e)
            if (on[e]) chosen.push_back(e);
    }

    const auto& items = items_;
    Stats stats;
    FileTarget target(items, sizes_are_certain(), options, reporter);
    if (options.keep_web_mark) target.web_mark = io::web_mark(path());
    std::wstring prefix = options.strip_prefix;
    if (!prefix.empty() && !prefix.ends_with(L'/')) prefix += L'/';
    std::set<fs::path> folders{destination};
    std::vector<std::pair<fs::path, u32>> folder_items;
    std::vector<u32> files;
    for (u32 e : chosen) {
        const u32 i = order_[e];
        std::wstring_view name = items[i].path;
        if (!prefix.empty()) {
            if (!name.starts_with(prefix)) continue;
            name.remove_prefix(prefix.size());
        }
        fs::path p = local_path(destination, name);
        if (items[i].folder) {
            folders.insert(p);
            folder_items.emplace_back(std::move(p), i);
        } else {
            folders.insert(p.parent_path());
            target.outs[i].path = std::move(p);
            files.push_back(i);
            stats.bytes_in += items[i].size;
        }
    }
    reporter.bytes_total = stats.bytes_in;
    reporter.files_total = static_cast<u32>(files.size());
    Names names;
    for (const fs::path& p : folders) names.add_folder(p);
    for (const u32 i : files) target.outs[i].path = names.add_file(std::move(target.outs[i].path));

    for (const fs::path& p : folders) {
        if (stop.stop_requested()) return std::unexpected(Error{Errc::cancelled});
        if (CreateDirectoryW(io::native(p).c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS)
            continue;
        std::error_code code;
        fs::create_directories(io::native(p), code);
        if (!code) continue;
        SetLastError(static_cast<DWORD>(code.value()));
        const Error e = io::last_error(p);
        if (p == destination || e.code == Errc::disk_full) return std::unexpected(e);
        stats.skipped.push_back(
            {p, e});  // a name that the disk does not take must not keep the others from being extracted
    }

    // files that are in the way
    std::vector<u32> todo;
    for (u32 i : files) {
        WIN32_FILE_ATTRIBUTE_DATA d{};
        fs::path& p = target.outs[i].path;
        if (options.on_conflict && GetFileAttributesExW(io::native(p).c_str(), GetFileExInfoStandard, &d)) {
            ConflictInfo info;
            info.destination = p;
            info.existing_size = static_cast<u64>(d.nFileSizeHigh) << 32 | d.nFileSizeLow;
            info.existing_modified =
                static_cast<u64>(d.ftLastWriteTime.dwHighDateTime) << 32 | d.ftLastWriteTime.dwLowDateTime;
            const auto e = std::ranges::lower_bound(entries_, items[i].path, {}, &Entry::path);
            info.incoming = &*e;
            const Conflict c = options.on_conflict(info);
            if (c == Conflict::abort) return std::unexpected(Error{Errc::cancelled});
            if (c == Conflict::skip) {
                ++reporter.files_done;
                reporter.bytes_done += items[i].size;
                continue;
            }
            if (c == Conflict::rename) p = names.other(p);
        }
        todo.push_back(i);
    }
    Pool pool(thread_count(options.threads));
    // empty files have no content that would bring them into being
    std::vector<u32> empty;
    for (u32 i : todo)
        if (!has_content(i)) empty.push_back(i);
    pool.each(empty.size(), Priority::normal, [&](usize k) {
        std::call_once(target.outs[empty[k]].once, [&] { target.open(empty[k]); });
        target.close(empty[k], true);
        ++reporter.files_done;
    });
    const auto r = decode(todo, target, pool, reporter, stop, ~u64{0});
    if (!r) return std::unexpected(r.error());
    if (options.restore_times)
        for (auto it = folder_items.rbegin(); it != folder_items.rend(); ++it)
            (void)io::set_folder_times(it->first, items[it->second].modified);
    stats.files = static_cast<u32>(todo.size());
    stats.folders = static_cast<u32>(folder_items.size());
    stats.bytes_packed = info_.bytes_packed;
    std::ranges::move(target.skipped, std::back_inserter(stats.skipped));
    stats.seconds = reporter.seconds();
    return stats;
}

Result<Stats> Contents::test_files(const ProgressFn& progress, const std::stop_token& stop) {
    struct Nowhere final : Target {
        void write(u32, u64, ByteSpan) override {}
        void close(u32, bool) override {}
        [[nodiscard]] bool is_a_test() const noexcept override { return true; }
    } nowhere;
    Reporter reporter(progress);
    reporter.phase = Phase::testing;
    reporter.bytes_total = info_.bytes_unpacked;
    reporter.files_total = info_.files;
    std::vector<u32> all(items_.size());
    std::iota(all.begin(), all.end(), 0u);
    Pool pool(thread_count(0));
    if (auto r = decode(std::move(all), nowhere, pool, reporter, stop, ~u64{0}); !r)
        return std::unexpected(r.error());
    Stats s;
    s.files = info_.files;
    s.folders = info_.folders;
    s.bytes_in = info_.bytes_unpacked;
    s.bytes_packed = info_.bytes_packed;
    s.seconds = reporter.seconds();
    return s;
}

Result<std::vector<std::byte>> Contents::read_file(u32 entry, u64 limit) {
    if (entry >= entries_.size() || entries_[entry].kind != EntryKind::file)
        return std::unexpected(Error{Errc::invalid_argument});
    struct Memory final : Target {
        std::vector<std::byte> data;
        void write(u32, u64 offset, ByteSpan d) override {
            std::memcpy(data.data() + offset, d.data(), d.size());
        }
        void close(u32, bool) override {}
    } memory;
    const u64 n = std::min(entries_[entry].size, limit);
    memory.data.resize(static_cast<usize>(n));
    const ProgressFn none;
    Reporter reporter(none);
    Pool pool(thread_count(0));
    if (auto r = decode({order_[entry]}, memory, pool, reporter, {}, n < entries_[entry].size ? n : ~u64{0});
        !r)
        return std::unexpected(r.error());
    return std::move(memory.data);
}

}  // namespace furl::archive
