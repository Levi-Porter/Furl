#include "archive/other/zip.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <concepts>
#include <condition_variable>
#include <map>
#include <mutex>

#include "archive/classify.hpp"
#include "archive/container.hpp"
#include "archive/other/library.hpp"
#include "archive/other/pack.hpp"
#include "codec/deflate/inflate.hpp"
#include "core/bytes.hpp"
#include "core/trace.hpp"

namespace furl::archive::other {
namespace {

inline constexpr u32 kLocal = 0x04034b50, kCentral = 0x02014b50, kEnd32 = 0x06054b50, kEnd64 = 0x06064b50,
                     kLocator = 0x07064b50;
inline constexpr usize kLocalSize = 30, kCentralSize = 46, kEndSize = 22, kLocatorSize = 20, kEnd64Size = 56;
inline constexpr u16 kLarge = 0x0001, kNtfs = 0x000a, kUnixTime = 0x5455,
                     kUnicodeName = 0x7075;  // extra fields
inline constexpr u16 kUtf8Names = 1 << 11;
inline constexpr u32 kFull = 0xffffffff;  // "look into the extra field"

class Bytes {
  public:
    template <std::integral T>
    Bytes& put(T v) {
        const usize at = out.size();
        out.resize(at + sizeof(T));
        store(out.data() + at, v);
        return *this;
    }
    Bytes& put(ByteSpan b) {
        out.insert(out.end(), b.begin(), b.end());
        return *this;
    }
    Bytes& put(std::string_view s) { return put(ByteSpan{reinterpret_cast<const u8*>(s.data()), s.size()}); }
    std::vector<u8> out;
};

// Eight tables that take eight bytes at a time.
inline constexpr auto kCrc = [] {
    std::array<std::array<u32, 256>, 8> t{};
    for (u32 i = 0; i < 256; ++i) {
        u32 c = i;
        for (int k = 0; k < 8; ++k) c = c >> 1 ^ (c & 1 ? 0xEDB88320u : 0);
        t[0][i] = c;
    }
    for (u32 i = 0; i < 256; ++i)
        for (usize k = 1; k < 8; ++k) t[k][i] = t[k - 1][i] >> 8 ^ t[0][t[k - 1][i] & 255];
    return t;
}();

[[nodiscard]] u16 word(const u8* p) noexcept {
    return load<u16>(p);
}

// The value of an entry's 64-bit field, which is there only if the 32-bit one is full.
struct LargeField {
    ByteSpan data;
    [[nodiscard]] bool take(u64& v) noexcept {
        if (v != kFull) return true;
        if (data.size() < 8) return false;
        v = load<u64>(data.data());
        data = data.subspan(8);
        return true;
    }
};
[[nodiscard]] ByteSpan extra_field(ByteSpan extra, u16 id) noexcept {
    while (extra.size() >= 4) {
        const usize size = word(extra.data() + 2);
        if (size > extra.size() - 4) break;
        if (word(extra.data()) == id) return extra.subspan(4, size);
        extra = extra.subspan(4 + size);
    }
    return {};
}

}  // namespace

u32 crc32(u32 crc, ByteSpan data) noexcept {
    u32 c = ~crc;
    const u8* p = data.data();
    usize n = data.size();
    for (; n >= 8; n -= 8, p += 8) {
        const u64 v = load<u64>(p) ^ c;
        c = kCrc[7][v & 255] ^ kCrc[6][v >> 8 & 255] ^ kCrc[5][v >> 16 & 255] ^ kCrc[4][v >> 24 & 255] ^
            kCrc[3][v >> 32 & 255] ^ kCrc[2][v >> 40 & 255] ^ kCrc[1][v >> 48 & 255] ^ kCrc[0][v >> 56];
    }
    for (; n; --n) c = c >> 8 ^ kCrc[0][(c ^ *p++) & 255];
    return ~c;
}

std::optional<ZipDirectory> read_zip_directory(const io::File& file) {
    const auto whole = file.size();
    if (!whole || *whole < kEndSize) return {};
    const usize tail_size = static_cast<usize>(std::min<u64>(*whole, kEndSize + 0xffff + kLocatorSize));
    const u64 tail_at = *whole - tail_size;
    std::vector<u8> tail(tail_size);
    if (const auto n = file.read_at(tail_at, tail.data(), tail.size()); !n || *n != tail.size()) return {};
    // The end is followed by nothing but the comment it announces, or else by something that does not belong
    // here.
    std::optional<usize> found;
    for (usize k = tail_size - kEndSize + 1; k-- > 0;) {
        if (load<u32>(tail.data() + k) != kEnd32) continue;
        const usize over = k + kEndSize + word(tail.data() + k + 20);
        if (over == tail_size || (over < tail_size && !found)) found = k;
        if (over == tail_size) break;
    }
    if (!found) return {};
    const u8* const end = tail.data() + *found;
    u64 count = word(end + 10), size = load<u32>(end + 12), begin = load<u32>(end + 16);
    if (word(end + 4) || word(end + 6) || word(end + 8) != count) return {};  // one of several parts
    u64 stop = tail_at + *found;                                              // of the directory
    ZipDirectory d;
    d.comment.assign(reinterpret_cast<const char*>(end + kEndSize), word(end + 20));
    d.behind = *found + kEndSize + d.comment.size() != tail_size;
    u64 most = 0xffff;  // that the number of entries can say
    if (*found >= kLocatorSize && load<u32>(end - kLocatorSize) == kLocator) {
        std::array<u8, kEnd64Size> large;
        bool good = false;
        // where it should be, or right in front if everything has moved
        for (const u64 at : {load<u64>(end - kLocatorSize + 8), stop - kLocatorSize - kEnd64Size}) {
            if (at > stop) continue;
            const auto n = file.read_at(at, large.data(), large.size());
            if (!n || *n != large.size() || load<u32>(large.data()) != kEnd64) continue;
            stop = at;
            good = true;
            break;
        }
        if (!good || load<u32>(large.data() + 16) || load<u32>(large.data() + 20)) return {};
        count = load<u64>(large.data() + 32);
        size = load<u64>(large.data() + 40);
        begin = load<u64>(large.data() + 48);
        most = ~u64{0};
    }
    if (size > stop || begin > stop - size || size > (u64{1} << 31)) return {};
    // something was put in front, and nobody told the archive
    const u64 moved = stop - size - begin;
    begin += moved;
    d.bytes.resize(static_cast<usize>(size));
    if (const auto n = file.read_at(begin, d.bytes.data(), d.bytes.size()); !n || *n != size) return {};
    d.entries.reserve(static_cast<usize>(std::min(count, size / kCentralSize)));
    const ByteSpan bytes(d.bytes);
    usize at = 0;
    while (at < bytes.size()) {
        if (bytes.size() - at < kCentralSize) return {};
        const u8* const p = bytes.data() + at;
        const usize name = word(p + 28), extra = word(p + 30), note = word(p + 32);
        if (load<u32>(p) != kCentral || bytes.size() - at - kCentralSize < name + extra + note) return {};
        ZipEntry x;
        x.record = bytes.subspan(at, kCentralSize + name + extra + note);
        x.name.assign(reinterpret_cast<const char*>(p + kCentralSize), name);
        x.packed = load<u32>(p + 20);
        x.size = load<u32>(p + 24);
        x.at = load<u32>(p + 42);
        LargeField large{extra_field(bytes.subspan(at + kCentralSize + name, extra), kLarge)};
        if (!large.take(x.size) || !large.take(x.packed) || !large.take(x.at)) return {};
        if (word(p + 34) || x.at > stop) return {};
        x.at += moved;
        d.entries.push_back(std::move(x));
        at += d.entries.back().record.size();
    }
    if ((d.entries.size() & most) != (count & most)) return {};  // many programs just let it overflow
    std::ranges::stable_sort(d.entries, {}, &ZipEntry::at);
    for (usize i = 0; i < d.entries.size(); ++i) {
        ZipEntry& x = d.entries[i];
        x.end = i + 1 < d.entries.size() ? d.entries[i + 1].at : begin;
        if (x.at >= x.end || x.end - x.at < kLocalSize || x.packed > x.end - x.at - kLocalSize) return {};
    }
    const u64 first = d.entries.empty() ? begin : d.entries[0].at;
    d.in_front = first != 0;
    if (moved && !d.entries.empty()) {  // or is it just a wrong number?
        std::array<u8, 4> head;
        if (const auto n = file.read_at(first, head.data(), 4);
            !n || *n != 4 || load<u32>(head.data()) != kLocal)
            return {};
    }
    return d;
}

// ---- reading

ZipFacts facts_of(const ZipEntry& entry) {
    const u8* const p = entry.record.data();
    const u32 made_by = p[5], flags = word(p + 8), method = word(p + 10), outside = load<u32>(p + 38);
    const ByteSpan extra = entry.record.subspan(kCentralSize + entry.name.size(), word(p + 30));
    ZipFacts f;
    // Old programs did not say what names are written in. If they can be UTF-8, that is what they are.
    f.name = io::to_wide(entry.name);
    if (!(flags & kUtf8Names)) {
        const int size = static_cast<int>(entry.name.size());
        const auto read_as = [&](UINT code_page, DWORD strict) {
            std::wstring w(entry.name.size(), L'\0');
            const int n = MultiByteToWideChar(code_page, strict, entry.name.data(), size, w.data(), size);
            w.resize(static_cast<usize>(std::max(n, 0)));
            return w;
        };
        f.name = read_as(CP_UTF8, MB_ERR_INVALID_CHARS);
        // some kept the old name for old programs, and put the right one beside it
        const ByteSpan u = extra_field(extra, kUnicodeName);
        if (u.size() > 5 && u[0] == 1 &&
            load<u32>(u.data() + 1) == crc32(0, {p + kCentralSize, entry.name.size()}))
            f.name = io::to_wide({reinterpret_cast<const char*>(u.data() + 5), u.size() - 5});
        if (f.name.empty()) f.name = read_as(CP_OEMCP, 0);
    }
    const bool unix_like = made_by == 3 || made_by == 19;
    const u32 kind = unix_like ? outside >> 16 & kKindMask : 0;
    f.folder = f.name.ends_with(L'/') || f.name.ends_with(L'\\') || kind == kFolder ||
               (!unix_like && outside & FILE_ATTRIBUTE_DIRECTORY && entry.size == 0);
    f.link = kind == kLink;
    f.encrypted = flags & 1;
    f.plain = !f.encrypted && !(flags & 0x20) &&
              (method == 8 || method == 9 || (method == 0 && entry.packed == entry.size));
    f.crc = load<u32>(p + 16);
    if (!unix_like)
        f.attributes = outside & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);
    if (const ByteSpan t = extra_field(extra, kNtfs); t.size() >= 16 && word(t.data() + 4) == 1) {
        f.modified = load<u64>(t.data() + 8);
    } else if (const ByteSpan u = extra_field(extra, kUnixTime); u.size() >= 5 && u[0] & 1) {
        f.modified = static_cast<u64>((load<i32>(u.data() + 1) + i64{11'644'473'600}) * 10'000'000);
    } else {
        FILETIME local, utc;
        if (DosDateTimeToFileTime(word(p + 14), word(p + 12), &local) &&
            LocalFileTimeToFileTime(&local, &utc))
            f.modified = static_cast<u64>(utc.dwHighDateTime) << 32 | utc.dwLowDateTime;
    }
    return f;
}

bool unpack(const io::File& file, const ZipEntry& entry, u64 limit, const std::stop_token& stop,
            const std::function<void(u64, ByteSpan)>& take) {
    constexpr usize kStep = usize{256} << 10;
    thread_local std::vector<u8> buffer;
    buffer.resize(kStep);
    // the local header and the beginning of the data in one go
    const usize first = static_cast<usize>(std::min<u64>(entry.end - entry.at, kStep));
    const auto head = file.read_at(entry.at, buffer.data(), first);
    if (!head) throw head.error();
    if (*head != first || first < kLocalSize || load<u32>(buffer.data()) != kLocal) throw Damaged{};
    const u64 begin = kLocalSize + u64{word(buffer.data() + 26)} + word(buffer.data() + 28);
    if (begin + entry.packed > entry.end - entry.at) throw Damaged{};
    u64 at = entry.at + begin;
    const u64 end = at + entry.packed;
    ByteSpan ready;
    if (begin < first) {
        ready = ByteSpan(buffer).subspan(static_cast<usize>(begin),
                                         static_cast<usize>(std::min<u64>(first - begin, entry.packed)));
        at += ready.size();
    }
    const auto read = [&]() -> ByteSpan {
        if (!ready.empty()) return std::exchange(ready, {});
        if (at == end) return {};
        if (stop.stop_requested()) throw Cancelled{};
        const usize n = static_cast<usize>(std::min<u64>(end - at, kStep));
        const auto r = file.read_at(at, buffer.data(), n);
        if (!r) throw r.error();
        if (*r != n) throw Damaged{};
        at += n;
        return {buffer.data(), n};
    };

    u32 crc = 0;
    u64 done = 0;
    const auto arrived = [&](ByteSpan data) {  // returns whether to go on
        if (data.size() > entry.size - done) throw Damaged{};
        if (limit == ~u64{0})
            crc = crc32(crc, data);
        else
            data = data.first(static_cast<usize>(std::min<u64>(data.size(), limit - done)));
        if (!data.empty()) take(done, data);
        done += data.size();
        return done < limit;
    };
    const u32 method = word(entry.record.data() + 10);
    if (method == 0) {
        for (ByteSpan data; !(data = read()).empty();)
            if (!arrived(data)) return true;
    } else {
        deflate::BitSource in(read);
        deflate::Inflater inflate(in, method == 9);
        while (true) {
            const auto data = inflate.next();
            if (!data) throw Damaged{};
            if (data->empty()) break;
            if (!arrived(*data)) return true;
        }
    }
    return limit != ~u64{0} || (done == entry.size && crc == load<u32>(entry.record.data() + 16));
}

bool headers_agree(const io::File& file, const ZipEntry& entry) {
    const u8* const c = entry.record.data();
    const usize name = word(c + 28);
    std::vector<u8> bytes(kLocalSize + name);
    const auto n = file.read_at(entry.at, bytes.data(), bytes.size());
    if (!n) throw n.error();
    const u8* const l = bytes.data();
    if (*n != bytes.size() || load<u32>(l) != kLocal || word(l + 26) != name || word(l + 8) != word(c + 10) ||
        ((word(l + 6) ^ word(c + 8)) & 1))  // encrypted
        return false;
    for (usize i = 0; i < name; ++i) {
        const auto same = [](u8 x) { return x == '\\' ? u8{'/'} : x; };
        if (same(l[kLocalSize + i]) != same(c[kCentralSize + i])) return false;
    }
    if (word(l + 6) & 8) return true;  // checksum and sizes follow behind the data
    for (usize i = 0; i < 12; i += 4) {
        const u32 x = load<u32>(l + 14 + i), y = load<u32>(c + 16 + i);
        if (x != y && x != ~0u && y != ~0u) return false;  // all bits set: the number stands elsewhere
    }
    return true;
}

// ---- writing

// An entry on its way into the archive.
struct ZipWriter::Job {
    usize number = 0;
    Turns* turns = nullptr;
    std::vector<std::vector<u8>> waiting;  // what is packed already, until it is this one's turn
    u64 at = 0;                            // of its local header, once that is known
    u64 packed = 0, size = 0;
    u32 crc = 0;
    u16 method = 0;
    bool large = false;  // the local header has room for 64-bit sizes
    bool begun = false;  // the header has been written
    std::optional<Error> error;
};

// Entries are packed side by side but lie in the file one behind the other. The one that is next goes right
// into the file. What others have is collected in memory, and they wait if that becomes too much.
class ZipWriter::Turns {
  public:
    static constexpr u64 kMost = u64{512} << 20;

    // Counts memory. Returns whether it is this one's turn now.
    [[nodiscard]] bool hold(usize number, u64 bytes) {
        std::unique_lock lock(mutex_);
        held_ += bytes;
        moved_.wait(lock, [&] { return next_ == number || held_ <= kMost || broken_; });
        if (broken_) throw Cancelled{};
        return next_ == number;
    }
    void let_go(u64 bytes) {
        const std::scoped_lock lock(mutex_);
        held_ -= bytes;
        moved_.notify_all();
    }
    // An entry is finished. Nobody waits for its turn: whoever brings the one that is next completes it, and
    // then all behind it that are here already.
    void bring(Job job) {
        const std::scoped_lock lock(mutex_);
        if (broken_) throw Cancelled{};
        const usize number = job.number;
        finished_.emplace(number, std::move(job));
    }
    [[nodiscard]] std::optional<Job> take() {
        const std::scoped_lock lock(mutex_);
        auto node = finished_.extract(next_);
        return node ? std::optional<Job>(std::move(node.mapped())) : std::nullopt;
    }
    void next() {
        const std::scoped_lock lock(mutex_);
        ++next_;
        moved_.notify_all();
    }
    // Nobody's turn will come any more. The first reason counts: the others only give up because of it.
    void give_up(std::exception_ptr why) noexcept {
        const std::scoped_lock lock(mutex_);
        if (!broken_) why_ = std::move(why);
        broken_ = true;
        moved_.notify_all();
    }
    [[nodiscard]] std::exception_ptr why() const noexcept { return why_; }

  private:
    std::mutex mutex_;
    std::condition_variable moved_;
    std::map<usize, Job> finished_;
    usize next_ = 0;
    u64 held_ = 0;
    bool broken_ = false;
    std::exception_ptr why_;
};

namespace {

void must(const Result<>& r) {
    if (!r) throw r.error();
}

struct DosTime {
    u16 time = 0, date = 0x21;  // 1980, the first day there is
};
[[nodiscard]] DosTime dos_time(u64 filetime) noexcept {
    FILETIME utc{static_cast<DWORD>(filetime), static_cast<DWORD>(filetime >> 32)}, local;
    WORD date = 0, time = 0;
    DosTime t;
    if (FileTimeToLocalFileTime(&utc, &local) && FileTimeToDosDateTime(&local, &date, &time))
        t = {time, date};
    return t;
}
// Seconds since 1970, UTC; that is what most programs understand.
[[nodiscard]] Bytes unix_time(u64 filetime) {
    Bytes b;
    const i64 seconds = static_cast<i64>(filetime / 10'000'000) - 11'644'473'600;
    if (filetime && seconds >= 0 && seconds <= 0x7fffffff)
        b.put(kUnixTime).put(u16{5}).put(u8{1}).put(static_cast<u32>(seconds));
    return b;
}
[[nodiscard]] std::string name_in_zip(const io::Found& f) {
    std::string name = io::to_utf8(f.name);
    if (f.folder) name += '/';
    if (name.size() > 0xffff)
        throw Error{Errc::invalid_argument, L"This name is too long for a ZIP archive.", f.source};
    return name;
}

}  // namespace

void ZipWriter::copy(const io::File& from, const ZipEntry& entry, Reporter& reporter) {
    std::vector<u8> buffer(static_cast<usize>(std::min<u64>(entry.end - entry.at, u64{4} << 20)));
    const u64 to = at_;
    for (u64 at = entry.at; at < entry.end;) {
        if (stop_.stop_requested()) throw Cancelled{};
        const usize n = static_cast<usize>(std::min<u64>(entry.end - at, buffer.size()));
        const auto r = from.read_at(at, buffer.data(), n);
        if (!r) throw r.error();
        if (*r != n) throw Damaged{};
        must(file_.write_at(at_, buffer.data(), n));
        at += n;
        at_ += n;
    }
    // the same record, but for the position
    const u8* const p = entry.record.data();
    const usize name = word(p + 28), extra = word(p + 30), note = word(p + 32);
    const ByteSpan fields = entry.record.subspan(kCentralSize + name, extra);
    Bytes b;
    b.put(entry.record.first(kCentralSize + name));
    const usize begin = b.out.size();
    for (ByteSpan rest = fields; rest.size() >= 4;) {
        const usize size = std::min<usize>(word(rest.data() + 2), rest.size() - 4);
        if (word(rest.data()) != kLarge) b.put(rest.first(4 + size));
        rest = rest.subspan(4 + size);
    }
    Bytes large;
    const auto fill = [&](usize where, u64 v) {
        if (v >= kFull) large.put(v);
        store(b.out.data() + where, static_cast<u32>(std::min<u64>(v, kFull)));
    };
    fill(24, entry.size);
    fill(20, entry.packed);
    fill(42, to);
    if (!large.out.empty()) b.put(kLarge).put(static_cast<u16>(large.out.size())).put(ByteSpan(large.out));
    if (b.out.size() - begin > 0xffff) throw Damaged{};
    store(b.out.data() + 30, static_cast<u16>(b.out.size() - begin));
    b.put(entry.record.subspan(kCentralSize + name + extra, note));
    directory_.insert(directory_.end(), b.out.begin(), b.out.end());
    ++count_;
    reporter.bytes_done += entry.size;
    reporter.bytes_packed = at_;
}

// Reads a file and packs it. The result goes to the file as soon as it is this one's turn, else to
// job.waiting.
void ZipWriter::pack(const io::Found& found, Job& job, Pool& pool, Reporter& reporter) {
    constexpr usize kStep = usize{1} << 20;
    auto f = io::File::open(found.source);
    if (!f) {
        job.error = f.error();
        return;
    }
    thread_local std::vector<u8> in;
    in.resize(kStep + kSlack);
    // Whatever is there of it already gets overwritten by the next one.
    const auto leave_out = [&](Error why) {
        if (job.begun) at_ = job.at;
        job.begun = false;
        job.error = std::move(why);
    };
    const auto read = [&]() -> std::optional<usize> {
        if (stop_.stop_requested()) throw Cancelled{};
        const auto n = f->read_at(job.size, in.data(), kStep);
        if (n) return *n;
        leave_out(n.error());
        return {};
    };
    const auto put = [&](ByteSpan data) {
        if (data.empty()) return;
        job.packed += data.size();
        if (!job.begun) {
            job.waiting.emplace_back(data.begin(), data.end());
            if (!job.turns->hold(job.number, data.size())) return;
            // From here on it goes right into the file. What is not known yet follows later.
            job.at = at_;
            job.begun = true;
            at_ += kLocalSize + name_in_zip(found).size() + unix_time(found.modified).out.size() +
                   (job.large ? 20 : 0);
            for (const auto& w : job.waiting) {
                must(file_.write_at(at_, w.data(), w.size()));
                at_ += w.size();
                job.turns->let_go(w.size());
            }
            job.waiting = {};
            return;
        }
        must(file_.write_at(at_, data.data(), data.size()));
        at_ += data.size();
        reporter.bytes_packed = at_;
    };
    const auto now = f->size();  // the listing of a folder can be behind
    if (!now) {
        job.error = now.error();
        return;
    }
    job.large = *now >= 0xfff00000u;
    auto n = read();
    if (!n) return;
    // Pictures, films and other archives do not get smaller: no need to try.
    const bool all = *n < kStep;
    const usize sample = std::min<usize>(*n, 65536);
    const bool dense = level_ == Level::store || *n < 64 ||
                       (look_at({in.data(), sample}).look == Look::random &&
                        look_at({in.data() + *n - sample, sample}).look == Look::random);
    if (dense) {
        while (*n) {
            job.crc = crc32(job.crc, {in.data(), *n});
            job.size += *n;
            reporter.bytes_done += *n;
            put({in.data(), *n});
            if (*n < kStep) break;
            if (n = read(); !n) return;
        }
    } else {
        job.method = 8;
        if (all) {
            const std::vector<u8> small = pack_part(Method::deflate, level_, {in.data(), *n});
            job.size = *n;
            job.crc = crc32(0, {in.data(), *n});
            reporter.bytes_done += *n;
            const bool better = small.size() < *n;
            if (!better) job.method = 0;
            put(better ? ByteSpan(small) : ByteSpan(in.data(), *n));
        } else {
            ParallelPacker packer(Method::deflate, level_, pool, reporter, stop_, put);
            while (*n) {
                job.crc = crc32(job.crc, {in.data(), *n});
                job.size += *n;
                packer.put({in.data(), *n}, job.size);
                if (*n < kStep) break;
                if (n = read(); !n) return;
            }
            packer.finish();
        }
    }
    if (!job.large && (job.size >= kFull || job.packed >= kFull))
        leave_out({Errc::io, L"The file has become much larger while it was being packed.", found.source});
}

void ZipWriter::add(std::span<const io::Found> found, Pool& pool, Reporter& reporter,
                    std::vector<Skipped>& skipped) {
    // A large file is packed in parts, with all threads. Others next to it could only wait for its end.
    constexpr u64 kAlone = u64{32} << 20;
    for (usize first = 0, last = 0; first < found.size(); first = last) {
        last = first + 1;
        if (found[first].size < kAlone)
            while (last < found.size() && found[last].size < kAlone) ++last;
        add_together(found.subspan(first, last - first), pool, reporter, skipped);
    }
}

void ZipWriter::add_together(std::span<const io::Found> found, Pool& pool, Reporter& reporter,
                             std::vector<Skipped>& skipped) {
    Turns turns;
    std::atomic<usize> next{0};
    // For one entry at a time, in their order.
    const auto complete = [&](const io::Found& f, Job& job) {
        if (job.error) {
            for (const auto& w : job.waiting) turns.let_go(w.size());
            skipped.push_back({f.source, *job.error});
            reporter.bytes_done += f.size;
            ++reporter.files_done;
            return;
        }
        const std::string name = name_in_zip(f);
        const DosTime t = dos_time(f.modified);
        const Bytes time = unix_time(f.modified);
        if (!job.begun) job.at = at_;
        Bytes head;
        head.put(kLocal).put(static_cast<u16>(job.large ? 45 : 20)).put(kUtf8Names).put(job.method);
        head.put(t.time).put(t.date).put(job.crc);
        head.put(job.large ? kFull : static_cast<u32>(job.packed))
            .put(job.large ? kFull : static_cast<u32>(job.size));
        head.put(static_cast<u16>(name.size())).put(static_cast<u16>(time.out.size() + (job.large ? 20 : 0)));
        head.put(name).put(ByteSpan(time.out));
        if (job.large) head.put(kLarge).put(u16{16}).put(job.size).put(job.packed);
        const bool together = !job.begun && job.waiting.size() == 1 && job.packed <= (u64{1} << 20);
        if (together) head.put(ByteSpan(job.waiting[0]));
        must(file_.write_at(job.at, head.out.data(), head.out.size()));
        if (!job.begun) at_ = job.at + head.out.size();
        for (const auto& w : job.waiting) {
            if (!together) {
                must(file_.write_at(at_, w.data(), w.size()));
                at_ += w.size();
            }
            turns.let_go(w.size());
        }

        Bytes b, large;
        const auto fill = [&](u64 v) {
            if (v >= kFull) large.put(v);
            return static_cast<u32>(std::min<u64>(v, kFull));
        };
        const u32 size = fill(job.size), packed = fill(job.packed), at = fill(job.at);
        Bytes fields;
        if (!large.out.empty())
            fields.put(kLarge).put(static_cast<u16>(large.out.size())).put(ByteSpan(large.out));
        fields.put(ByteSpan(time.out));
        if (f.modified)
            fields.put(kNtfs)
                .put(u16{32})
                .put(u32{0})
                .put(u16{1})
                .put(u16{24})
                .put(f.modified)
                .put(f.modified)
                .put(f.modified);
        const u16 version = large.out.empty() && !job.large ? 20 : 45;
        b.put(kCentral).put(version).put(version).put(kUtf8Names).put(job.method).put(t.time).put(t.date);
        b.put(job.crc).put(packed).put(size).put(static_cast<u16>(name.size()));
        b.put(static_cast<u16>(fields.out.size())).put(u16{0}).put(u16{0}).put(u16{0});
        b.put((f.attributes & 0x37u) | (f.folder ? FILE_ATTRIBUTE_DIRECTORY : 0u)).put(at).put(name);
        b.put(ByteSpan(fields.out));
        directory_.insert(directory_.end(), b.out.begin(), b.out.end());
        ++count_;
        reporter.bytes_packed = at_;
        if (!f.folder) ++reporter.files_done;
    };
    const auto work = [&](usize) {
        try {
            for (usize i; (i = next.fetch_add(1)) < found.size();) {
                const io::Found& f = found[i];
                Job job;
                job.number = i;
                job.turns = &turns;
                if (!f.folder) {
                    if (i % 16 == 0) reporter.current(f.name);
                    pack(f, job, pool, reporter);
                }
                turns.bring(std::move(job));
                while (std::optional<Job> ready = turns.take()) {
                    complete(found[ready->number], *ready);
                    turns.next();
                }
            }
        } catch (...) {
            turns.give_up(std::current_exception());
            throw;
        }
    };
    try {
        pool.each(pool.size(), Priority::normal, work);
    } catch (...) {
        if (const std::exception_ptr why = turns.why()) std::rethrow_exception(why);
        throw;
    }
}

u64 ZipWriter::finish(std::string_view comment) {
    if (comment.size() > 0xffff) comment = comment.substr(0, 0xffff);
    const u64 begin = at_, size = directory_.size();
    must(file_.write_at(at_, directory_.data(), directory_.size()));
    at_ += size;
    Bytes b;
    if (count_ >= 0xffff || size >= kFull || begin >= kFull) {
        b.put(kEnd64).put(u64{kEnd64Size - 12}).put(u16{45}).put(u16{45}).put(u32{0}).put(u32{0});
        b.put(count_).put(count_).put(size).put(begin);
        b.put(kLocator).put(u32{0}).put(at_).put(u32{1});
    }
    const u16 count = static_cast<u16>(std::min<u64>(count_, 0xffff));
    b.put(kEnd32).put(u16{0}).put(u16{0}).put(count).put(count);
    b.put(static_cast<u32>(std::min<u64>(size, kFull))).put(static_cast<u32>(std::min<u64>(begin, kFull)));
    b.put(static_cast<u16>(comment.size())).put(comment);
    must(file_.write_at(at_, b.out.data(), b.out.size()));
    at_ += b.out.size();
    must(file_.set_size(at_));
    return at_;
}

}  // namespace furl::archive::other
