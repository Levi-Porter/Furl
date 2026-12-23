#include "archive/other/reader.hpp"

#include <windows.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#include "archive/container.hpp"
#include "archive/index.hpp"
#include "archive/other/open.hpp"
#include "archive/other/seven_zip.hpp"
#include "archive/other/zip.hpp"
#include "codec/deflate/inflate.hpp"

namespace furl::archive::other {
namespace {

// Numbers of formats and filters.
enum : int {
    kBase = 0xff0000 | 0x100000,
    kCpio = 0x10000,
    kTar = 0x30000,
    kIso = 0x40000,
    kZip = 0x50000,
    kEmpty = 0x60000,
    kAr = 0x70000,
    kRaw = 0x90000,
    kXar = 0xA0000,
    kLha = 0xB0000,
    kCab = 0xC0000,
    kRar = 0xD0000,
    kSevenZip = 0xE0000,
    kWarc = 0xF0000,
    kRar5 = 0x100000,
};
enum : int {
    kNone,
    kGzip,
    kBzip2,
    kCompress,
    kProgram,
    kLzma,
    kXz,
    kUu,
    kRpm,
    kLzip,
    kLrzip,
    kLzop,
    kGrzip,
    kLz4,
    kZstd
};

[[nodiscard]] std::wstring_view filter_name(int filter) noexcept {
    switch (filter) {
        case kGzip:
            return L"GZIP";
        case kBzip2:
            return L"BZIP2";
        case kCompress:
            return L"COMPRESS";
        case kLzma:
            return L"LZMA";
        case kXz:
            return L"XZ";
        case kLzip:
            return L"LZIP";
        case kLz4:
            return L"LZ4";
        case kZstd:
            return L"ZSTD";
        default:
            return L"";
    }
}

[[nodiscard]] std::optional<std::wstring> decoded(std::string_view s, UINT code_page) {
    if (s.empty()) return std::wstring();
    const DWORD strict = code_page == CP_UTF8 ? MB_ERR_INVALID_CHARS : 0;
    const int n = MultiByteToWideChar(code_page, strict, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<usize>(n), L'\0');
    MultiByteToWideChar(code_page, strict, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

}  // namespace

std::vector<std::string> password_bytes(std::wstring_view password) {
    std::vector<std::string> ways;
    const int size = static_cast<int>(password.size());
    for (const UINT code_page :
         {static_cast<UINT>(CP_ACP), static_cast<UINT>(CP_UTF8), static_cast<UINT>(CP_OEMCP)}) {
        std::string s = io::to_utf8(password);
        if (code_page != CP_UTF8) {
            BOOL lossy = FALSE;
            s.assign(password.size() * 4, '\0');
            const int n = WideCharToMultiByte(code_page, WC_NO_BEST_FIT_CHARS, password.data(), size,
                                              s.data(), static_cast<int>(s.size()), nullptr, &lossy);
            if (n <= 0 || lossy) continue;
            s.resize(static_cast<usize>(n));
        }
        if (std::ranges::find(ways, s) == ways.end()) ways.push_back(std::move(s));
    }
    return ways;
}

// ---- files that have been cut

Volumes::Volumes(const fs::path& path, bool look_for_more) {
    const auto add = [&](const fs::path& p) {
        auto f = io::File::open(p);
        if (!f) return f.error();
        const auto size = f->size();
        if (!size) return size.error();
        ends_.push_back((ends_.empty() ? 0 : ends_.back()) + *size);
        files_.push_back(std::move(*f));
        return Error{};
    };
    if (const Error e = add(path); e.code != Errc::ok) throw e;
    if (!look_for_more || path.extension() != L".001") return;
    for (u32 n = 2; n < 1000; ++n) {
        const std::wstring digits = std::to_wstring(n);
        const Error e = add(fs::path(path).replace_extension(std::wstring(3 - digits.size(), L'0') + digits));
        if (e.code == Errc::not_found) break;
        if (e.code != Errc::ok) throw e;
    }
}

usize Volumes::read_at(u64 offset, void* to, usize n) const {
    usize done = 0;
    for (usize k = static_cast<usize>(std::ranges::upper_bound(ends_, offset) - ends_.begin());
         done < n && k < files_.size(); ++k) {
        const u64 begin = k ? ends_[k - 1] : 0, at = offset + done;
        const usize part = static_cast<usize>(std::min<u64>(n - done, ends_[k] - at));
        const auto r = files_[k].read_at(at - begin, static_cast<u8*>(to) + done, part);
        if (!r) throw r.error();
        done += *r;
        if (*r != part) break;
    }
    return done;
}

fs::path Volumes::name(const fs::path& path) {
    return path.extension() == L".001" ? path.parent_path() / path.stem() : path;
}

// ---- GZIP

// The library unpacks GZIP as well, but does not look at the checksums. So this is done here, and the library
// gets what is inside.
class Gunzip final : public Unpacker {
  public:
    explicit Gunzip(deflate::BitSource::Read read) : in_(std::move(read)), inflate_(in_) {}

    // The next stretch of the content, empty at the end. Throws Damaged.
    [[nodiscard]] ByteSpan next() override {
        while (!ended_) {
            if (!inside_) {
                if (!begin_member()) {
                    ended_ = true;
                    break;
                }
                inflate_ = deflate::Inflater(in_);
                inside_ = true;
                crc_ = size_ = 0;
            }
            const auto data = inflate_.next();
            if (!data) throw Damaged{};
            if (!data->empty()) {
                crc_ = crc32(crc_, *data);
                size_ += static_cast<u32>(data->size());
                return *data;
            }
            in_.to_byte_border();
            if (!in_.need(32) || in_.take(32) != crc_ || !in_.need(32) || in_.take(32) != size_)
                throw Damaged{};
            inside_ = false;
        }
        return {};
    }

  private:
    // There can be several, one behind the other. Behind the last one only zeros may follow: they fill up
    // tapes.
    [[nodiscard]] bool begin_member() {
        const bool first = std::exchange(first_, false);
        int c = in_.byte();
        while (!first && c == 0) c = in_.byte();
        if (!first && c < 0) return false;
        if (c != 0x1f || in_.byte() != 0x8b || in_.byte() != 8) throw Damaged{};
        const int flags = in_.byte();
        if (flags < 0 || flags & 0xe0) throw Damaged{};
        skip(6);  // time, strength, system
        if (flags & 4) {
            const int low = in_.byte(), high = in_.byte();
            if (high < 0) throw Damaged{};
            skip(static_cast<usize>(low | high << 8));
        }
        for (const int text : {8, 16})  // name, comment
            if (flags & text)
                for (int b = 1; b != 0;)
                    if (b = in_.byte(); b < 0) throw Damaged{};
        if (flags & 2) skip(2);
        return true;
    }
    void skip(usize n) {
        for (; n; --n)
            if (in_.byte() < 0) throw Damaged{};
    }

    deflate::BitSource in_;
    deflate::Inflater inflate_;
    bool first_ = true, inside_ = false, ended_ = false;
    u32 crc_ = 0, size_ = 0;
};

// Windows' library unpacks XZ and BZIP2 with a single thread, that of 7-Zip with many. It hands over what it
// has, while the reader wants to fetch it. So it works on a thread of its own, some way ahead.
class Fetched final : public Unpacker, private Receiver {
  public:
    Fetched(const SevenZip& library, const fs::path& path, std::stop_token stop)
        : opened_(library.open(path, {}, stop)) {
        if (opened_->items().size() != 1) throw Error{Errc::unsupported, {}, path};
        thread_ = std::jthread([this, stop = std::move(stop)] { work(stop); });
    }
    ~Fetched() override {
        {
            const std::scoped_lock lock(mutex_);
            given_up_ = true;
        }
        room_.notify_all();
    }

    [[nodiscard]] ByteSpan next() override {
        std::unique_lock lock(mutex_);
        ready_.wait(lock, [&] { return !waiting_.empty() || ended_; });
        if (waiting_.empty()) {
            if (error_) std::rethrow_exception(error_);
            return {};
        }
        now_ = std::move(waiting_.front());
        waiting_.pop_front();
        held_ -= now_.size();
        room_.notify_one();
        return now_;
    }
    [[nodiscard]] std::optional<u64> position() const noexcept override { return opened_->position(); }

  private:
    static constexpr u64 kMost = u64{64} << 20;

    void work(const std::stop_token& stop) noexcept {
        std::exception_ptr error;
        try {
            const u32 all = 0;
            opened_->extract({&all, 1}, *this, stop);
        } catch (...) {
            error = std::current_exception();
        }
        const std::scoped_lock lock(mutex_);
        error_ = std::move(error);
        ended_ = true;
        ready_.notify_all();
    }
    void begin(u32) override {}
    void data(u32, u64, ByteSpan data) override {
        std::vector<u8> copy(data.begin(), data.end());
        std::unique_lock lock(mutex_);
        room_.wait(lock, [&] { return held_ < kMost || given_up_; });
        if (given_up_) throw Cancelled{};
        held_ += copy.size();
        waiting_.push_back(std::move(copy));
        ready_.notify_one();
    }
    void end(u32, const Error* why) override {
        if (why) throw Damaged{};
    }

    const std::unique_ptr<SevenZip::Opened> opened_;
    std::mutex mutex_;
    std::condition_variable ready_, room_;
    std::deque<std::vector<u8>> waiting_;
    std::vector<u8> now_;
    u64 held_ = 0;
    bool ended_ = false, given_up_ = false;
    std::exception_ptr error_;
    std::jthread thread_;  // the last one: it uses the others
};

// ---- the archive

// What the library itself unpacks. It stops where the archive inside ends, but the checksum stands behind all
// that may follow. So one of its kind unpacks everything, and another one reads the archive.
class Reader::Whole final : public Unpacker {
  public:
    Whole(const fs::path& path, std::stop_token stop) : r(path, {}, std::move(stop), {.one_file = true}) {
        ended_ = !r.next();
    }
    [[nodiscard]] ByteSpan next() override {
        if (ended_) return {};
        const ByteSpan data = r.stretch();
        ended_ = data.empty();
        return data;
    }
    [[nodiscard]] std::optional<u64> position() const noexcept override { return r.position(); }

    Reader r;

  private:
    bool ended_;
};

ByteSpan Reader::Source::read() {
    if (stop.stop_requested()) throw Cancelled{};
    const usize n = file->read_at(at, buffer.data(), buffer.size());
    at += n;
    return {buffer.data(), n};
}

Reader::Reader(const fs::path& path, std::wstring_view password, std::stop_token stop, Manner manner)
    : lib_(Library::get()), one_file_(manner.one_file) {
    source_.path = path;
    source_.file.emplace(path);
    source_.buffer.resize(usize{256} << 10);
    source_.stop = std::move(stop);
    std::array<u8, 6> head{};
    const usize known = source_.file->read_at(0, head.data(), head.size());
    const auto begins = [&](std::string_view with) {
        return known >= with.size() && !std::memcmp(head.data(), with.data(), with.size());
    };
    if (begins("\x1f\x8b\x08")) {
        source_.unpacker = std::make_unique<Gunzip>([this] { return source_.read(); });
        source_.filter = kGzip;
    } else if (const bool xz = begins(std::string_view("\xfd"
                                                       "7zXZ\0",
                                                       6));
               xz || begins("BZh")) {
        if (const SevenZip* const library = SevenZip::get()) {
            try {
                source_.unpacker = std::make_unique<Fetched>(*library, path, source_.stop);
                source_.filter = xz ? kXz : kBzip2;
            } catch (const Error&) {  // then the library may have a try
            }
        }
    }
    const bool checked = begins("\xfd") || begins("BZh") || begins("LZIP") || begins("\x28\xb5\x2f\xfd") ||
                         begins("\x04\x22\x4d\x18");
    if (checked && !source_.unpacker && !manner.one_file) {
        auto whole = std::make_unique<Whole>(path, source_.stop);
        source_.filter = whole->r.filter();
        if (source_.filter != kNone) source_.unpacker = std::move(whole);  // else it does not know how
    }

    a_ = lib_.archive_read_new();
    if (!a_) throw std::bad_alloc();
    // Not all there are: one kind makes the library start other programs, another one makes it read files
    // that the archive only mentions.
    using Support = int (*)(archive*);
    for (const Support filter :
         {lib_.archive_read_support_filter_gzip, lib_.archive_read_support_filter_bzip2,
          lib_.archive_read_support_filter_compress, lib_.archive_read_support_filter_lzma,
          lib_.archive_read_support_filter_xz, lib_.archive_read_support_filter_lzip,
          lib_.archive_read_support_filter_zstd, lib_.archive_read_support_filter_lz4,
          lib_.archive_read_support_filter_rpm, lib_.archive_read_support_format_empty,
          lib_.archive_read_support_format_raw})
        if (filter) filter(a_);
    if (!manner.one_file)
        for (const Support format :
             {lib_.archive_read_support_format_ar, lib_.archive_read_support_format_cab,
              lib_.archive_read_support_format_cpio, lib_.archive_read_support_format_iso9660,
              lib_.archive_read_support_format_lha, lib_.archive_read_support_format_rar,
              lib_.archive_read_support_format_rar5, lib_.archive_read_support_format_tar,
              lib_.archive_read_support_format_warc, lib_.archive_read_support_format_xar,
              lib_.archive_read_support_format_zip, lib_.archive_read_support_format_7zip})
            if (format) format(a_);
    // Names that do not say what they are written in are in UTF-8 nowadays.
    const std::string charset = manner.old_names ? "CP" + std::to_string(GetOEMCP()) : "UTF-8";
    std::string options;
    for (const char* const kind : {"zip", "tar", "cpio"})
        options += (options.empty() ? "" : ",") + std::string(kind) + ":hdrcharset=" + charset;
    lib_.archive_read_set_options(a_, options.c_str());
    if (!password.empty()) {
        has_password_ = true;
        for (const std::string& p : password_bytes(password)) lib_.archive_read_add_passphrase(a_, p.c_str());
    }

    lib_.archive_read_set_callback_data(a_, &source_);
    lib_.archive_read_set_read_callback(a_, [](archive*, void* self, const void** data) noexcept -> i64 {
        Source& s = *static_cast<Source*>(self);
        try {
            const ByteSpan b = s.unpacker ? s.unpacker->next() : s.read();
            *data = b.data();
            return static_cast<i64>(b.size());
        } catch (...) {
            s.error = std::current_exception();
            return kFatal;
        }
    });
    if (!source_.unpacker) {
        lib_.archive_read_set_seek_callback(
            a_, [](archive*, void* self, i64 offset, int whence) noexcept -> i64 {
                Source& s = *static_cast<Source*>(self);
                const i64 from = whence == SEEK_SET   ? 0
                                 : whence == SEEK_CUR ? static_cast<i64>(s.at)
                                                      : static_cast<i64>(s.file->size());
                // before the beginning is an error, behind the end is not: nothing is there to be read
                if (offset < -from || offset > (i64{1} << 60)) return kFatal;
                s.at = static_cast<u64>(from + offset);
                return static_cast<i64>(s.at);
            });
        lib_.archive_read_set_skip_callback(a_, [](archive*, void* self, i64 n) noexcept -> i64 {
            Source& s = *static_cast<Source*>(self);
            const u64 left = s.file->size() - std::min(s.at, s.file->size()),
                      step = std::min(static_cast<u64>(std::max<i64>(n, 0)), left);
            s.at += step;
            return static_cast<i64>(step);
        });
    }
    if (lib_.archive_read_open1(a_) < kWarn) {
        try {
            fail();
        } catch (...) {
            lib_.archive_read_free(a_);
            throw;
        }
    }
}

Reader::~Reader() {
    if (a_) lib_.archive_read_free(a_);
}

void Reader::fail() {
    if (source_.error) {
        lost_ = true;
        try {
            std::rethrow_exception(std::exchange(source_.error, nullptr));
        } catch (const Damaged&) {
            throw Error{Errc::corrupt, {}, source_.path};
        }
    }
    const char* const message = lib_.archive_error_string(a_);
    const std::string said = message ? message : "";
    const auto about = [&](std::string_view what) { return said.contains(what); };
    const fs::path& path = source_.path;
    if (about("Unrecognized archive format")) throw Error{Errc::not_an_archive, {}, path};
    if (about("assphrase"))
        throw Error{has_password_ ? Errc::wrong_password : Errc::password_required, {}, path};
    if (about("ncrypt") || about("nsupported") || about("not supported"))
        throw Error{Errc::unsupported,
                    about("ncrypt") ? L"This archive is encrypted in a way that Furl does not support."
                                    : L"This archive uses a method that Furl does not support.",
                    path};
    if (about("allocate") || about("ut of memory")) throw Error{Errc::out_of_memory, {}, path};
    throw Error{Errc::corrupt, io::to_wide(said), path};
}

bool Reader::next() {
    const bool first = std::exchange(first_, false);
    int r = lib_.archive_read_next_header(a_, &entry_);
    // This header is damaged, but another one may follow.
    for (; r == kRetry; r = lib_.archive_read_next_header(a_, &entry_)) {
        if (source_.stop.stop_requested()) throw Cancelled{};
        damaged_ = true;
    }
    if (r == kEnd) {
        // the library takes a file without any content for an archive
        if (first && source_.file->size() == 0) throw Error{Errc::not_an_archive, {}, source_.path};
        // the checksum stands behind all of it
        if (source_.unpacker) {
            try {
                while (!source_.unpacker->next().empty()) {
                }
            } catch (const Damaged&) {
                throw Error{Errc::corrupt, {}, source_.path};
            }
        }
        return false;
    }
    if (r < kWarn) {
        lost_ = r == kFatal;
        fail();
    }
    // It also takes any file for an archive that holds just that. Only packed ones are.
    if (is_single_file() && filter() == kNone && !one_file_)
        throw Error{Errc::not_an_archive, {}, source_.path};
    return true;
}

int Reader::filter() const {
    const int inner = lib_.archive_filter_code(a_, 0);
    return inner == kNone ? source_.filter : inner;
}

Format Reader::format() const {
    switch (lib_.archive_format(a_) & kBase) {
        case kZip:
            return Format::zip;
        case kSevenZip:
            return Format::seven_zip;
        case kTar:
            switch (filter()) {
                case kNone:
                    return Format::tar;
                case kGzip:
                    return Format::tar_gz;
                case kBzip2:
                    return Format::tar_bz2;
                case kXz:
                    return Format::tar_xz;
                case kZstd:
                    return Format::tar_zst;
                default:
                    return Format::other;
            }
        default:
            return Format::other;
    }
}

std::wstring Reader::format_name() const {
    if (const Format f = format(); f != Format::other) return std::wstring(find_format(f)->name);
    const auto packed = [&](std::wstring name) {
        const std::wstring_view how = filter_name(filter());
        return how.empty() ? name : name + L", " + std::wstring(how);
    };
    switch (lib_.archive_format(a_) & kBase) {
        case kRar:
            return L"RAR";
        case kRar5:
            return L"RAR 5";
        case kIso:
            return L"ISO";
        case kCab:
            return L"CAB";
        case kLha:
            return L"LZH";
        case kXar:
            return L"XAR";
        case kTar:
            return packed(L"TAR");
        case kCpio:
            for (int i = 0; i < lib_.archive_filter_count(a_); ++i)
                if (lib_.archive_filter_code(a_, i) == kRpm) return L"RPM";
            return packed(L"CPIO");
        case kAr:
            return packed(L"AR");
        case kWarc:
            return packed(L"WARC");
        case kRaw:
        case kEmpty:  // nothing in it, but packed
            return std::wstring(filter_name(filter()));
        default:
            return L"";
    }
}

bool Reader::has_checksums() const {
    std::array<u8, 8> head{};
    if (source_.file->read_at(0, head.data(), head.size()) != head.size()) return false;
    switch (filter()) {
        case kGzip:
        case kBzip2:
        case kLzip:
            return true;
        // whoever packed it had the choice, and the header says so
        case kXz:
            return head[7] & 15;
        case kZstd:
            return head[4] & 4;
        case kLz4:
            return head[4] & (4 | 16);
        default:
            break;
    }
    switch (lib_.archive_format(a_) & kBase) {
        case kZip:
        case kSevenZip:
        case kRar:  // of its successor the library does not check files that are just stored
        case kCab:
        case kLha:
        case kXar:
            return true;
        default:
            return false;
    }
}

bool Reader::is_packed() const {
    return filter() != kNone;
}

bool Reader::is_single_file() const {
    return (lib_.archive_format(a_) & kBase) == kRaw;
}

u64 Reader::position() const {
    if (source_.unpacker)
        if (const auto at = source_.unpacker->position()) return *at;
    return std::min(source_.at, source_.file->size());
}

bool Reader::is_folder() const {
    return (lib_.archive_entry_filetype(entry_) & kKindMask) == kFolder;
}

bool Reader::is_file() const {
    return (lib_.archive_entry_filetype(entry_) & kKindMask) == kFile;
}

// The library makes Unicode of all names if it can.
std::optional<std::wstring> Reader::name() const {
    if (const wchar_t* const wide = lib_.archive_entry_pathname_w(entry_)) return wide;
    if (const char* const bytes = lib_.archive_entry_pathname(entry_)) return decoded(bytes, CP_UTF8);
    return {};
}

std::optional<std::wstring> Reader::twin() const {
    if (const wchar_t* const wide = lib_.archive_entry_hardlink_w(entry_)) return wide;
    if (const char* const bytes = lib_.archive_entry_hardlink(entry_))
        return decoded(bytes, CP_UTF8).value_or(std::wstring());
    return {};
}

std::optional<u64> Reader::size() const {
    if (!lib_.archive_entry_size_is_set(entry_)) return {};
    return static_cast<u64>(std::max<i64>(lib_.archive_entry_size(entry_), 0));
}

u64 Reader::modified() const {
    if (!lib_.archive_entry_mtime_is_set(entry_)) return 0;
    constexpr i64 kUntil1970 = 11'644'473'600;  // seconds since 1601
    const i64 seconds = lib_.archive_entry_mtime(entry_);
    if (seconds <= -kUntil1970 || seconds > i64{900'000'000'000}) return 0;
    return static_cast<u64>((seconds + kUntil1970) * 10'000'000 +
                            lib_.archive_entry_mtime_nsec(entry_) / 100);
}

u32 Reader::attributes() const {
    unsigned long set = 0, clear = 0;
    lib_.archive_entry_fflags(entry_, &set, &clear);
    return static_cast<u32>(set) & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);
}

bool Reader::is_encrypted() const {
    return lib_.archive_entry_is_data_encrypted(entry_) > 0;
}

u64 Reader::begin() const {
    return static_cast<u64>(lib_.archive_read_header_position(a_));
}

void Reader::content(const std::function<bool(u64, ByteSpan)>& take) {
    static constexpr std::array<u8, 65536> kZeros{};
    u64 at = 0;
    while (true) {
        const void* data = nullptr;
        usize size = 0;
        i64 offset = 0;
        const int r = lib_.archive_read_data_block(a_, &data, &size, &offset);
        // at the end of a file in a TAR archive the offset tells whether another part is left out there
        if (r == kEnd && (lib_.archive_format(a_) & kBase) != kTar) return;
        if (r < kOk) {  // a checksum that does not agree is only a warning for some kinds
            lost_ = r == kFatal;
            fail();
        }
        if (source_.stop.stop_requested()) throw Cancelled{};
        if (offset < static_cast<i64>(at) && size) throw Error{Errc::corrupt, {}, source_.path};
        // parts that are left out are zeros
        while (static_cast<i64>(at) < offset) {
            const usize n = static_cast<usize>(std::min<u64>(static_cast<u64>(offset) - at, kZeros.size()));
            if (source_.stop.stop_requested()) throw Cancelled{};
            if (!take(at, {kZeros.data(), n})) return;
            at += n;
        }
        if (r == kEnd) return;
        if (size && !take(at, {static_cast<const u8*>(data), size})) return;
        at += size;
    }
}

ByteSpan Reader::stretch() {
    while (true) {
        const void* data = nullptr;
        usize size = 0;
        i64 offset = 0;
        const int r = lib_.archive_read_data_block(a_, &data, &size, &offset);
        if (r == kEnd) return {};
        if (r < kOk) fail();
        if (size) return {static_cast<const u8*>(data), size};
    }
}

std::wstring tidy_name(std::wstring_view name, bool backslash_separates) {
    std::wstring tidy;
    for (usize i = 0; i <= name.size();) {
        const usize j = std::min(name.find_first_of(backslash_separates ? L"/\\" : L"/", i), name.size());
        const std::wstring_view part = name.substr(i, j - i);
        i = j + 1;
        if (part.empty() || part == L".") continue;
        if (!tidy.empty()) tidy += L'/';
        tidy += part;
    }
    return tidy;
}

std::wstring plain_path(std::wstring name) {
    for (usize i = 0; i < name.size(); ++i) {
        const usize end = std::min(name.find(L'/', i), name.size());
        if (std::wstring_view(name).substr(i, end - i) == L"..") name[i] = name[i + 1] = L'_';
        for (; i < end; ++i)
            if (name[i] < 32 || std::wstring_view(L"\\:*?\"<>|").contains(name[i])) name[i] = L'_';
    }
    return path_is_plain(name) ? name : std::wstring();
}

}  // namespace furl::archive::other
