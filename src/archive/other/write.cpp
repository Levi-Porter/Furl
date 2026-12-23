// Creating and changing archives of other kinds.
#include <windows.h>

#include <algorithm>
#include <atomic>

#include "archive/container.hpp"
#include "archive/other/library.hpp"
#include "archive/other/open.hpp"
#include "archive/other/other.hpp"
#include "archive/other/reader.hpp"
#include "archive/other/writer.hpp"
#include "archive/other/zip.hpp"
#include "core/trace.hpp"

namespace furl::archive::other {
namespace {

void must(const Result<>& r) {
    if (!r) throw r.error();
}

// Writes to a file from front to back.
struct FileSink {
    const io::File& file;
    Reporter& reporter;
    u64 at = 0;
    void operator()(ByteSpan data) {
        must(file.write_at(at, data.data(), data.size()));
        at += data.size();
        reporter.bytes_packed += data.size();  // there can be several at a time
    }
};

// ZIP archives with a password and TAR archives, written by the library. What makes TAR archives smaller is
// done here where the library has only one thread for it.
class LibraryWriter final : public Writer {
  public:
    LibraryWriter(const io::File& file, Format format, const CreateOptions& options, Pool& pool,
                  Reporter& reporter, const std::stop_token& stop)
        : lib_(Library::get()), reporter_(reporter), sink_{file, reporter} {
        try {
            open(format, options, pool, stop);
        } catch (...) {
            free();
            throw;
        }
    }
    ~LibraryWriter() override {
        if (a_) lib_.archive_write_fail(a_);  // or it would try to complete it
        free();
    }
    LibraryWriter(const LibraryWriter&) = delete;
    LibraryWriter& operator=(const LibraryWriter&) = delete;

    void begin(const std::wstring& name, bool folder, u64 size, u64 modified, u32 attributes) override {
        lib_.archive_entry_free(e_);
        if (e_ = lib_.archive_entry_new(); !e_) throw std::bad_alloc();
        lib_.archive_entry_copy_pathname_w(e_, folder ? (name + L"/").c_str() : name.c_str());
        lib_.archive_entry_set_filetype(e_, folder ? kFolder : kFile);
        const bool read_only = attributes & FILE_ATTRIBUTE_READONLY;
        lib_.archive_entry_set_perm(e_, static_cast<u16>(folder ? 0755 : read_only ? 0444 : 0644));
        lib_.archive_entry_set_size(e_, folder ? 0 : static_cast<i64>(size));
        constexpr i64 kUntil1970 = 11'644'473'600;  // seconds since 1601
        if (modified)
            lib_.archive_entry_set_mtime(e_, static_cast<i64>(modified / 10'000'000) - kUntil1970,
                                         static_cast<long>(modified % 10'000'000 * 100));
        lib_.archive_entry_set_fflags(
            e_, attributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM), 0);
        check(lib_.archive_write_header(a_, e_));
    }
    // A piece of a TAR archive as it is, before anything else.
    void copy(ByteSpan data) {
        content_ += data.size();
        if (!packer_) reporter_.bytes_done += data.size();
        arrived(data);
    }
    void put(ByteSpan data) override {
        content_ += data.size();
        if (!packer_) reporter_.bytes_done += data.size();
        while (!data.empty()) {
            const i64 n = lib_.archive_write_data(a_, data.data(), data.size());
            if (n <= 0) check(kFatal);
            data = data.subspan(static_cast<usize>(n));
        }
    }
    void end() override { check(lib_.archive_write_finish_entry(a_)); }
    [[nodiscard]] u64 finish() override {
        check(lib_.archive_write_close(a_));
        if (zstd_) zstd_->finish();
        if (packer_) packer_->finish();
        if (gzip_) {
            std::array<u8, 8> tail;
            store(tail.data(), crc_);
            store(tail.data() + 4, size_);
            sink_(tail);
        }
        return sink_.at;
    }

  private:
    void open(Format format, const CreateOptions& options, Pool& pool, const std::stop_token& stop) {
        a_ = lib_.archive_write_new();
        e_ = lib_.archive_entry_new();
        if (!a_ || !e_) throw std::bad_alloc();
        const auto level = [&](int fast, int balanced, int maximum) {
            return std::to_string(options.level == Level::balanced  ? balanced
                                  : options.level == Level::maximum ? maximum
                                                                    : fast);
        };
        // Older versions do not know all options, and can do without them.
        const auto set = [&](const std::string& option) {
            lib_.archive_write_set_options(a_, option.c_str());
        };
        if (format == Format::zip) {
            lib_.archive_write_set_format_zip(a_);
            set("zip:hdrcharset=UTF-8");
            set("zip:compression-level=" + level(1, 6, 9));
            if (options.level == Level::store) set("zip:compression=store");
            if (lib_.archive_write_set_options(a_, "zip:encryption=aes256") != kOk ||
                lib_.archive_write_set_passphrase(a_, password_bytes(options.password).front().c_str()) !=
                    kOk) {
                throw Error{Errc::unsupported, L"This version of Windows cannot encrypt ZIP archives."};
            }
        } else {
            lib_.archive_write_set_format_pax_restricted(a_);
            set("hdrcharset=UTF-8");
            if (format == Format::tar_zst) {
                zstd_.emplace(lib_.archive_write_add_filter_zstd,
                              "zstd:compression-level=" + level(3, 9, 17) +
                                  ",zstd:threads=" + std::to_string(pool.size()),
                              std::ref(sink_));
            } else if (format != Format::tar) {
                const Method method = format == Format::tar_gz    ? Method::deflate
                                      : format == Format::tar_bz2 ? Method::bzip2
                                                                  : Method::xz;
                packer_.emplace(method, options.level, pool, reporter_, stop, std::ref(sink_));
                gzip_ = format == Format::tar_gz;
                // no time in it: the same files give the same archive
                if (gzip_) sink_(std::array<u8, 10>{0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 11});
            }
        }
        lib_.archive_write_set_bytes_per_block(a_, 1 << 20);
        lib_.archive_write_set_bytes_in_last_block(a_, 1);
        const auto write = [](archive*, void* self, const void* data, usize n) noexcept -> i64 {
            LibraryWriter& w = *static_cast<LibraryWriter*>(self);
            try {
                w.arrived({static_cast<const u8*>(data), n});
                return static_cast<i64>(n);
            } catch (...) {
                w.error_ = std::current_exception();
                return kFatal;
            }
        };
        if (lib_.archive_write_open(a_, this, nullptr, write, nullptr) < kWarn) {
            throw Error{Errc::io, {}, sink_.file.path()};
        }
    }
    void arrived(ByteSpan data) {
        if (zstd_) return zstd_->put(data);
        if (!packer_) return sink_(data);
        if (gzip_) crc_ = crc32(crc_, data), size_ += static_cast<u32>(data.size());
        packer_->put(data, content_);
    }
    void check(int r) {
        if (error_) std::rethrow_exception(error_);
        if (r >= kWarn) return;
        const char* const said = lib_.archive_error_string(a_);
        throw Error{Errc::io, io::to_wide(said ? said : ""), sink_.file.path()};
    }
    void free() noexcept {
        if (e_) lib_.archive_entry_free(e_);
        if (a_) lib_.archive_write_free(a_);
        e_ = nullptr;
        a_ = nullptr;
    }

    const Library& lib_;
    Reporter& reporter_;
    FileSink sink_;
    std::optional<Filter> zstd_;
    std::optional<ParallelPacker> packer_;
    archive* a_ = nullptr;
    archive_entry* e_ = nullptr;
    std::exception_ptr error_;
    u64 content_ = 0;  // bytes of files so far
    bool gzip_ = false;
    u32 crc_ = 0, size_ = 0;
};

// Adds files one after the other. Small ones are read ahead by many threads, since most of the time it takes
// to read one is spent on opening it. What cannot be read is left out.
void add_files(Writer& out, std::span<const io::Found> found, Pool& pool, Reporter& reporter,
               const std::stop_token& stop, std::vector<Skipped>& skipped, std::mutex& skipped_mutex) {
    constexpr u64 kSmall = u64{4} << 20, kAhead = u64{64} << 20;
    constexpr usize kStep = usize{1} << 20;
    // others mean something else in archives
    constexpr u32 kKeep = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM |
                          FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_ARCHIVE;
    struct Read {
        std::vector<u8> data;
        std::optional<Error> error;
        bool small = false;
    };
    const auto leave_out = [&](const io::Found& f, const Error& why) {
        const std::scoped_lock lock(skipped_mutex);
        skipped.push_back({f.source, why});
        ++reporter.files_done;
        reporter.bytes_done += f.size;
    };
    std::vector<u8> buffer;
    for (usize first = 0; first < found.size();) {
        usize last = first;
        for (u64 bytes = 0; last < found.size() && last - first < 4096 && bytes <= kAhead; ++last)
            if (found[last].size <= kSmall) bytes += found[last].size;
        std::vector<Read> ahead(last - first);
        pool.each(ahead.size(), Priority::normal, [&](usize k) {
            const io::Found& f = found[first + k];
            if (f.folder || f.size > kSmall || stop.stop_requested()) return;
            Read& r = ahead[k];
            auto file = io::File::open(f.source);
            if (!file) {
                r.error = file.error();
                return;
            }
            r.data.resize(static_cast<usize>(f.size) + 1);
            const auto n = file->read_at(0, r.data.data(), r.data.size());
            if (!n)
                r.error = n.error();
            else if (*n <= f.size)  // else it has grown and is read below, whatever its size is now
                r.data.resize(*n), r.small = true;
        });
        for (usize i = first; i < last; ++i) {
            if (stop.stop_requested()) throw Cancelled{};
            const io::Found& f = found[i];
            Read& r = ahead[i - first];
            if (r.error) {
                leave_out(f, *r.error);
                continue;
            }
            if (!f.folder) reporter.current(f.name);
            if (f.folder || r.small) {
                out.begin(f.name, f.folder, r.data.size(), f.modified, f.attributes & kKeep);
                out.put(r.data);
                out.end();
                r.data = {};
            } else {
                // nobody else may change it while it is read: its size stands in front of its content
                auto file = io::File::open(f.source, true);
                if (!file) file = io::File::open(f.source);
                const auto size = file ? file->size() : Result<u64>(std::unexpected(file.error()));
                if (!size) {
                    leave_out(f, size.error());
                    continue;
                }
                buffer.resize(kStep);
                out.begin(f.name, false, *size, f.modified, f.attributes & kKeep);
                for (u64 at = 0; at < *size;) {
                    if (stop.stop_requested()) throw Cancelled{};
                    const usize want = static_cast<usize>(std::min<u64>(*size - at, kStep));
                    const auto n = file->read_at(at, buffer.data(), want);
                    if (!n) throw n.error();
                    if (*n != want)
                        throw Error{Errc::io, L"The file has changed while it was being packed.", f.source};
                    out.put({buffer.data(), want});
                    at += want;
                }
                out.end();
            }
            if (!f.folder) ++reporter.files_done;
        }
        first = last;
    }
}

// The library encrypts with a single thread. So several of them write archives of their own, whose entries
// are then put together.
void add_encrypted(ZipWriter& zip, const Task& task) {
    u64 bytes = 0;
    for (const io::Found& f : task.found) bytes += f.size;
    const usize parts = static_cast<usize>(
        std::clamp<u64>(bytes >> 23, 1, std::min<u64>(task.pool.size(), task.found.size())));
    std::vector<std::unique_ptr<io::NewFile>> files(parts);
    std::vector<usize> borders{0};
    u64 sum = 0;
    for (usize i = 0; i < task.found.size(); ++i) {
        sum += task.found[i].size;
        if (borders.size() < parts && sum >= bytes * borders.size() / parts) borders.push_back(i + 1);
    }
    borders.resize(parts, task.found.size());
    borders.push_back(task.found.size());
    std::mutex mutex;
    task.pool.each(parts, Priority::normal, [&](usize k) {
        files[k] = std::make_unique<io::NewFile>(task.target);
        LibraryWriter out(files[k]->file, Format::zip, task.options, task.pool, task.reporter, task.stop);
        add_files(out, std::span(task.found).subspan(borders[k], borders[k + 1] - borders[k]), task.pool,
                  task.reporter, task.stop, task.skipped, mutex);
        (void)out.finish();
    });
    const ProgressFn nobody;
    Reporter quiet(nobody);
    for (const auto& f : files) {
        const auto directory = read_zip_directory(f->file);
        if (!directory) throw Damaged{};
        for (const ZipEntry& e : directory->entries) zip.copy(f->file, e, quiet);
    }
}

}  // namespace

Written write(Task task) {
    io::NewFile out(task.target);
    Written w;
    std::string web_mark;
    if (task.update) web_mark = io::web_mark(task.target);  // the old content comes from where it came from
    const usize known = task.skipped.size();
    // Which items of an old archive stay.
    const auto wanted_of = [&](const Archive& old) {
        const auto items = items_of(old);
        const auto& names = originals_of(old).names;
        std::vector<char> wanted(items.size());
        for (usize i = 0; i < items.size(); ++i) {
            if (task.is_gone(items[i].path, names[i].empty() ? items[i].path : names[i])) continue;
            wanted[i] = 1;
            w.bytes_in += items[i].size;
            items[i].folder ? ++w.folders : ++w.files;
        }
        return wanted;
    };

    if (task.format == Format::zip) {
        ZipWriter zip(out.file, task.options.level, task.stop);
        std::string comment = io::to_utf8(task.comment.value_or(task.options.comment));
        if (task.update) {
            const auto old = io::File::open(task.target);
            if (!old) throw old.error();
            const auto directory = read_zip_directory(*old);
            if (!directory)
                throw Error{Errc::unsupported, L"This ZIP archive cannot be changed.", task.target};
            const auto listed = open(task.target, task.options.password, task.stop);
            if (!task.comment) comment = directory->comment;
            const std::vector<char> wanted = wanted_of(*listed);
            const auto item_of = items_in_zip(*listed);
            if (item_of.size() != directory->entries.size()) throw Damaged{};
            for (usize e = 0; e < item_of.size(); ++e)
                if (const i32 i = item_of[e]; i >= 0 ? wanted[static_cast<usize>(i)] : i == -1)
                    zip.copy(*old, directory->entries[e], task.reporter);
        }
        if (task.options.password.empty())
            zip.add(task.found, task.pool, task.reporter, task.skipped);
        else if (!task.found.empty())
            add_encrypted(zip, task);
        w.size = zip.finish(comment);
    } else {
        std::unique_ptr<Writer> writer;
        LibraryWriter* tar = nullptr;
        if (task.format == Format::seven_zip) {
            // files of one kind side by side make it smaller
            std::ranges::stable_sort(task.found, {}, [](const io::Found& f) {
                return io::lower(fs::path(f.name).extension().wstring());
            });
            writer = seven_zip_writer(out.file, task.options.level, task.options.password, task.pool,
                                      task.reporter, task.stop);
        } else {
            auto library = std::make_unique<LibraryWriter>(out.file, task.format, task.options, task.pool,
                                                           task.reporter, task.stop);
            tar = library.get();
            writer = std::move(library);
        }
        if (task.update) {
            const auto listed = open(task.target, task.options.password, task.stop);
            const std::vector<char> wanted = wanted_of(*listed);
            struct Copying final : Receiver {
                std::span<const Item> items;
                const Originals& originals;
                Writer& to;
                Copying(const Archive& from, Writer& writer)
                    : items(items_of(from)), originals(originals_of(from)), to(writer) {}
                void begin(u32 i) override {
                    const Item& item = items[i];
                    const std::wstring& name = originals.names[i];
                    to.begin(name.empty() ? item.path : name, item.folder, item.size, item.modified,
                             originals.attributes[i]);
                }
                void data(u32, u64, ByteSpan data) override { to.put(data); }
                void end(u32, const Error*) override { to.end(); }
            } copying(*listed, *writer);
            if (tar)
                copy_tar(*listed, wanted, [&](ByteSpan data) { tar->copy(data); }, task.stop);
            else
                walk(*listed, wanted, copying, task.stop);
        }
        std::mutex mutex;
        add_files(*writer, task.found, task.pool, task.reporter, task.stop, task.skipped, mutex);
        w.size = writer->finish();
    }
    std::vector<fs::path> missing;
    for (usize i = known; i < task.skipped.size(); ++i) missing.push_back(task.skipped[i].path);
    std::ranges::sort(missing);
    for (const io::Found& f : task.found) {
        if (std::ranges::binary_search(missing, f.source)) continue;
        w.bytes_in += f.size;
        f.folder ? ++w.folders : ++w.files;
    }
    if (task.stop.stop_requested()) throw Cancelled{};
    task.reporter.phase = Phase::finishing;
    // When reading fails halfway, a file whose old version is not in the new archive must not get lost.
    for (usize i = known; i < task.skipped.size(); ++i)
        if (!task.options.skip_unreadable || task.replacing.contains(task.skipped[i].path.native()))
            throw task.skipped[i].reason;
    must(out.file.set_size(w.size));
    out.replace_target(web_mark);
    return w;
}

}  // namespace furl::archive::other
