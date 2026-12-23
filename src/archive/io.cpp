#include "archive/io.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cwctype>
#include <iterator>
#include <mutex>
#include <optional>

#include "core/memory.hpp"
#include "core/pool.hpp"
#include "core/trace.hpp"

namespace furl::io {

namespace {
Errc classify(DWORD e) noexcept {
    switch (e) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_INVALID_NAME:
        case ERROR_BAD_NETPATH:
        case ERROR_BAD_NET_NAME:
            return Errc::not_found;
        case ERROR_ACCESS_DENIED:
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
        case ERROR_WRITE_PROTECT:
        case ERROR_VIRUS_INFECTED:
            return Errc::access_denied;
        case ERROR_FILE_EXISTS:
        case ERROR_ALREADY_EXISTS:
            return Errc::already_exists;
        case ERROR_DISK_FULL:
        case ERROR_HANDLE_DISK_FULL:
        case ERROR_DISK_QUOTA_EXCEEDED:
            return Errc::disk_full;
        case ERROR_NOT_ENOUGH_MEMORY:
        case ERROR_OUTOFMEMORY:
        case ERROR_COMMITMENT_LIMIT:
            return Errc::out_of_memory;
        default:
            return Errc::io;
    }
}
u64 ticks(const FILETIME& t) noexcept {
    return static_cast<u64>(t.dwHighDateTime) << 32 | t.dwLowDateTime;
}
FILETIME filetime(u64 t) noexcept {
    return {static_cast<DWORD>(t), static_cast<DWORD>(t >> 32)};
}

inline constexpr usize kMapFrom = 256 * 1024;  // below this a plain read is quicker than setting up a mapping

// Copies to a mapping. Disk errors surface as exceptions of the operating system there. A __try block around
// the memcpy would do nothing: the compiler takes that for something that cannot fail, and leaves the block
// out.
[[nodiscard]] bool guarded_copy(void* to, const void* from, usize n) noexcept {
    struct Copy {
        void* to;
        const void* from;
        usize n;
    } copy{to, from, n};
    return furl::detail::call_with_disk(
        [](void* x) {
            const Copy& c = *static_cast<const Copy*>(x);
            std::memcpy(c.to, c.from, c.n);
        },
        &copy);
}

[[nodiscard]] u64 allocation_granularity() noexcept {
    static const u64 g = [] {
        SYSTEM_INFO i;
        GetSystemInfo(&i);
        return static_cast<u64>(i.dwAllocationGranularity);
    }();
    return g;
}

std::atomic<bool> g_never_map{false};
std::atomic<u64> g_part_size{u64{16} << 20};

// Whether this driver has a part in getting at the file.
[[nodiscard]] bool run_by(HANDLE file, std::wstring_view driver) noexcept {
    struct DriverPath {  // FILE_FS_DRIVER_PATH_INFORMATION
        BOOLEAN in_path;
        ULONG name_length;
        wchar_t name[32];
    };
    using Query = LONG(NTAPI*)(HANDLE, void* status, void* info, ULONG size, ULONG what);
    static const auto query = reinterpret_cast<Query>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryVolumeInformationFile")));
    DriverPath path{};
    if (!query || driver.size() > std::size(path.name)) return false;
    path.name_length = static_cast<ULONG>(driver.size() * sizeof(wchar_t));
    std::ranges::copy(driver, path.name);
    void* status[2];
    constexpr ULONG kDriverPath = 9;  // FileFsDriverPathInformation
    return query(file, status, &path, static_cast<ULONG>(offsetof(DriverPath, name)) + path.name_length,
                 kDriverPath) >= 0 &&
           path.in_path;
}

// Whether mapping the file is a good idea. On other computers it is slow and breaks with the connection. And
// drivers that only pretend to be NTFS, which is all one learns by asking for the name of the file system,
// get it wrong: StableBit DrivePool 2.3 loses a lock when several threads create mappings of one file, and
// soon after the whole PC hangs.
[[nodiscard]] bool can_map(HANDLE file) noexcept {
    if (g_never_map.load(std::memory_order_relaxed)) return false;
    for (const std::wstring_view driver :
         {L"\\FileSystem\\Ntfs", L"\\FileSystem\\ReFS", L"\\FileSystem\\exfat", L"\\FileSystem\\fastfat"})
        if (run_by(file, driver)) return true;
    return false;
}

// Reads through a handle that was opened for overlapped operations. Nothing if it fails; fewer bytes only at
// the end of the file.
[[nodiscard]] std::optional<usize> read_overlapped(HANDLE file, u64 offset, u8* to, usize n) noexcept {
    struct Event {
        HANDLE handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        ~Event() {
            if (handle) CloseHandle(handle);
        }
    };
    thread_local const Event event;
    if (!event.handle) return std::nullopt;
    usize done = 0;
    while (done < n) {
        OVERLAPPED at{};
        at.Offset = static_cast<DWORD>(offset + done);
        at.OffsetHigh = static_cast<DWORD>((offset + done) >> 32);
        at.hEvent = event.handle;
        DWORD got = 0;
        const bool begun = ReadFile(file, to + done, static_cast<DWORD>(std::min<usize>(n - done, 1u << 30)),
                                    nullptr, &at) ||
                           GetLastError() == ERROR_IO_PENDING;
        if (!begun || !GetOverlappedResult(file, &at, &got, TRUE)) {
            if (GetLastError() == ERROR_HANDLE_EOF) break;
            return std::nullopt;
        }
        if (got == 0) break;
        done += got;
    }
    return done;
}
}  // namespace

void never_map(bool never) noexcept {
    g_never_map = never;
}
u64 part_size() noexcept {
    return g_part_size;
}
void part_size(u64 bytes) noexcept {
    g_part_size = bytes;
}

File::Together::~Together() {
    if (handle) CloseHandle(handle);
}

void* File::parallel() const {
    Together& t = *together_;
    std::call_once(t.once, [&] {
        // By its name, like any other program would. Some drivers get rarer ways wrong.
        const HANDLE h = CreateFileW(
            native(path_).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (h == INVALID_HANDLE_VALUE) return;
        // somebody may have put another file in its place
        FILE_ID_INFO mine, other;
        if (GetFileInformationByHandleEx(handle_, FileIdInfo, &mine, sizeof mine) &&
            GetFileInformationByHandleEx(h, FileIdInfo, &other, sizeof other) &&
            mine.VolumeSerialNumber == other.VolumeSerialNumber &&
            !std::memcmp(&mine.FileId, &other.FileId, sizeof mine.FileId)) {
            t.handle = h;
        } else {
            CloseHandle(h);
        }
    });
    return t.handle;
}

Error last_error(const fs::path& path, std::wstring detail) {
    const DWORD e = GetLastError();
    return {classify(e), std::move(detail), path, e};
}

std::wstring native(const fs::path& path) {
    std::wstring s = path.is_absolute() ? path.wstring() : fs::absolute(path).wstring();
    for (wchar_t& c : s)
        if (c == L'/') c = L'\\';
    if (s.starts_with(L"\\\\?\\") || s.starts_with(L"\\\\.\\")) return s;
    if (s.size() < 240 && s.find(L"\\..") == s.npos && s.find(L"\\.\\") == s.npos) return s;
    s = fs::path(s).lexically_normal().wstring();
    if (s.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + s.substr(2);
    return L"\\\\?\\" + s;
}

Result<File> File::open(const fs::path& path, bool keep_still) {
    HANDLE h = CreateFileW(native(path).c_str(), GENERIC_READ,
                           FILE_SHARE_READ | (keep_still ? 0 : FILE_SHARE_WRITE) | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return std::unexpected(last_error(path));
    File f;
    f.handle_ = h;
    f.path_ = path;
    f.together_ = std::make_unique<Together>();
    return f;
}

// All that needs memory comes first: a file that has just been made must not stay behind when there is none
// left.
Result<File> File::create(const fs::path& path, bool replace) {
    const std::wstring name = native(path);
    File f;
    f.path_ = path;
    f.together_ = std::make_unique<Together>();
    const auto make = [&] {
        return CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, FILE_SHARE_READ, nullptr,
                           CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    };
    HANDLE h = make();
    if (h == INVALID_HANDLE_VALUE && replace && GetLastError() == ERROR_FILE_EXISTS) {
        // The old file goes as a whole instead of being overwritten: it may be a link, or have other names
        // elsewhere.
        const DWORD old = GetFileAttributesW(name.c_str());
        if (old != INVALID_FILE_ATTRIBUTES && old & FILE_ATTRIBUTE_READONLY &&
            !(old & FILE_ATTRIBUTE_DIRECTORY))
            SetFileAttributesW(name.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (!DeleteFileW(name.c_str())) return std::unexpected(last_error(path));
        h = make();
    }
    if (h == INVALID_HANDLE_VALUE) return std::unexpected(last_error(path));
    f.handle_ = h;
    return f;
}

void File::close() noexcept {
    together_.reset();
    if (handle_) CloseHandle(std::exchange(handle_, nullptr));
}

Result<u64> File::size() const {
    LARGE_INTEGER n;
    if (!GetFileSizeEx(handle_, &n)) return std::unexpected(last_error(path_));
    return static_cast<u64>(n.QuadPart);
}

Result<usize> File::read_at(u64 offset, void* to, usize n) const {
    usize done = 0;
    while (done < n) {
        OVERLAPPED at{};
        at.Offset = static_cast<DWORD>(offset + done);
        at.OffsetHigh = static_cast<DWORD>((offset + done) >> 32);
        DWORD got = 0;
        const DWORD want = static_cast<DWORD>(std::min<usize>(n - done, 1u << 30));
        if (!ReadFile(handle_, static_cast<u8*>(to) + done, want, &got, &at)) {
            if (GetLastError() == ERROR_HANDLE_EOF) break;
            return std::unexpected(last_error(path_));
        }
        if (got == 0) break;
        done += got;
    }
    return done;
}

Result<usize> File::read_steps(u64 offset, void* to, usize n, bool together, usize step,
                               const Seen& seen) const {
    u8* const bytes = static_cast<u8*>(to);
    void* const shared = together ? parallel() : nullptr;
    usize done = 0;
    while (done < n) {
        const usize part = std::min(step, n - done);
        std::optional<usize> got;
        if (shared) got = read_overlapped(shared, offset + done, bytes + done, part);
        if (!got) {  // the plain way also tells what went wrong
            const auto r = read_at(offset + done, bytes + done, part);
            if (!r) return r;
            got = *r;
        }
        if (seen && *got) seen(bytes + done, done, *got);
        done += *got;
        if (*got < part) break;
    }
    return done;
}

// Null without an error if the file cannot be mapped.
Result<void*> Mapping::section_of(const File& file, u64 size) {
    FURL_SPAN("(map)");
    const HANDLE section =
        CreateFileMappingW(file.handle_, nullptr, PAGE_READWRITE, static_cast<DWORD>(size >> 32),
                           static_cast<DWORD>(size), nullptr);
    if (!section) {
        const DWORD e = GetLastError();
        if (e == ERROR_DISK_FULL || e == ERROR_NOT_ENOUGH_QUOTA)
            return std::unexpected(last_error(file.path()));
    }
    return section;
}

Result<Mapping> Mapping::for_writing(const File& file, u64 offset, u64 size, bool small_too) {
    Mapping m;
    if ((size < kMapFrom && !small_too) || size == 0 || !can_map(file.handle_)) return m;
    const u64 end = offset + size;
    const auto section = section_of(file, end);
    if (!section) return std::unexpected(section.error());
    m.section_ = *section;
    if (!m.section_) return m;
    const u64 base = offset / allocation_granularity() * allocation_granularity();
    m.view_ = MapViewOfFile(m.section_, FILE_MAP_WRITE, static_cast<DWORD>(base >> 32),
                            static_cast<DWORD>(base), static_cast<SIZE_T>(end - base));
    if (m.view_) m.data_ = static_cast<u8*>(m.view_) + (offset - base);
    return m;
}

namespace {

// Views of `view` bytes side by side for the first `size` bytes of a section. Null if that does not work: the
// functions for it came with Windows 10 1803.
void* map_side_by_side(HANDLE section, u64 size, u64 view) noexcept {
    using Allocate = void*(WINAPI*)(HANDLE, void*, SIZE_T, ULONG, ULONG, void*, ULONG);
    using Map = void*(WINAPI*)(HANDLE, HANDLE, void*, ULONG64, SIZE_T, ULONG, ULONG, void*, ULONG);
    static const HMODULE library = GetModuleHandleW(L"kernelbase.dll");
    static const auto allocate =
        reinterpret_cast<Allocate>(reinterpret_cast<void*>(GetProcAddress(library, "VirtualAlloc2")));
    static const auto map =
        reinterpret_cast<Map>(reinterpret_cast<void*>(GetProcAddress(library, "MapViewOfFile3")));
    if (!allocate || !map) return nullptr;
    constexpr u64 kPage = 4096;
    const u64 room = (size + kPage - 1) & ~(kPage - 1);
    u8* const base =
        static_cast<u8*>(allocate(nullptr, nullptr, static_cast<SIZE_T>(room),
                                  MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
    if (!base) return nullptr;
    for (u64 at = 0; at < room; at += view) {
        const bool last = room - at <= view;
        const bool apart =
            last || VirtualFree(base + at, static_cast<SIZE_T>(view), MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
        if (apart && map(section, nullptr, base + at, at, static_cast<SIZE_T>(std::min(view, size - at)),
                         MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0))
            continue;
        if (apart && !last) VirtualFree(base + at + view, 0, MEM_RELEASE);
        VirtualFree(base + at, 0, MEM_RELEASE);
        while (at) UnmapViewOfFile(base + (at -= view));
        return nullptr;
    }
    return base;
}

}  // namespace

Result<Mapping> Mapping::in_parts(const File& file, u64 size) {
    const u64 part = part_size();
    if (size <= part || !can_map(file.handle_)) return for_writing(file, 0, size);
    Mapping m;
    m.part_ = part;
    const auto section = section_of(file, size);
    if (!section) return std::unexpected(section.error());
    m.section_ = *section;
    if (!m.section_) return m;
    m.gone_.resize(static_cast<usize>((size + part - 1) / part));
    m.view_ = map_side_by_side(m.section_, size, part);
    if (!m.view_) {
        m.gone_.clear();
        m.view_ = MapViewOfFile(m.section_, FILE_MAP_WRITE, 0, 0, static_cast<SIZE_T>(size));
    }
    m.data_ = static_cast<u8*>(m.view_);
    return m;
}

void Mapping::let_go(usize part) noexcept {
    if (gone_.empty()) return;
    FURL_SPAN("let go");
    UnmapViewOfFile(data_ + part * part_);
    gone_[part] = 1;
}

bool Mapping::put(u64 at, const void* from, usize n) const noexcept {
    return guarded_copy(data_ + at, from, n);
}

void Mapping::close() noexcept {
    for (usize i = 0; i < gone_.size(); ++i)
        if (!gone_[i]) UnmapViewOfFile(data_ + i * part_);
    if (view_ && gone_.empty()) UnmapViewOfFile(view_);
    gone_.clear();
    view_ = nullptr;
    if (section_) CloseHandle(std::exchange(section_, nullptr));
    data_ = nullptr;
}

View View::of(const File& file, u64 offset, u64 size) noexcept {
    View v;
    LARGE_INTEGER length;
    if (size == 0 || !GetFileSizeEx(file.handle_, &length)) return v;
    // the rest of the last page is there to be read as well
    constexpr u64 kPage = 4096;
    const u64 end = static_cast<u64>(length.QuadPart), readable = (end + kPage - 1) & ~(kPage - 1);
    if (offset + size > end || offset + size + kSlack > readable) return v;
    if (!can_map(file.handle_)) return v;
    FURL_SPAN("(map)");
    const HANDLE section = CreateFileMappingW(file.handle_, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!section) return v;
    const u64 base = offset / allocation_granularity() * allocation_granularity();
    v.view_ = MapViewOfFile(section, FILE_MAP_READ, static_cast<DWORD>(base >> 32), static_cast<DWORD>(base),
                            static_cast<SIZE_T>(std::min(offset + size + kSlack, end) - base));
    CloseHandle(section);
    if (v.view_) v.data_ = static_cast<const u8*>(v.view_) + (offset - base);
    return v;
}

View::~View() {
    if (view_) UnmapViewOfFile(view_);
}

void load_soon(const u8* data, usize size) noexcept {
    WIN32_MEMORY_RANGE_ENTRY range{const_cast<u8*>(data), size};
    PrefetchVirtualMemory(GetCurrentProcess(), 1, &range, 0);
}

Result<> File::write_at(u64 offset, const void* from, usize n) const {
    usize done = 0;
    while (done < n) {
        OVERLAPPED at{};
        at.Offset = static_cast<DWORD>(offset + done);
        at.OffsetHigh = static_cast<DWORD>((offset + done) >> 32);
        DWORD put = 0;
        const DWORD want = static_cast<DWORD>(std::min<usize>(n - done, 1u << 30));
        if (!WriteFile(handle_, static_cast<const u8*>(from) + done, want, &put, &at))
            return std::unexpected(last_error(path_));
        done += put;
    }
    return {};
}

Result<> FrontToBack::write(const File& file, u64 offset, ByteSpan data, bool stays) {
    std::unique_lock lock(mutex_);
    if (broken_ || data.empty()) return {};
    if (offset < next_) {  // a second time
        lock.unlock();
        return file.write_at(offset, data.data(), data.size());
    }
    if (busy_ || offset != next_) {
        Piece& piece = waiting_[offset];
        if (stays) {
            piece.data = data;
        } else {
            piece.copy.assign(data.begin(), data.end());
            piece.data = piece.copy;
        }
        // whoever is writing takes it along if it is its turn by then
        return {};
    }
    busy_ = true;
    std::map<u64, Piece>::node_type taken;
    for (;;) {
        lock.unlock();
        const auto r = file.write_at(offset, data.data(), data.size());
        lock.lock();
        if (!r) {
            broken_ = true;
            waiting_.clear();
        }
        next_ += data.size();
        if (!r || waiting_.empty() || waiting_.begin()->first != next_) {
            busy_ = false;
            idle_.notify_all();
            return r;
        }
        taken = waiting_.extract(waiting_.begin());
        offset = taken.key();
        data = taken.mapped().data;
    }
}

bool FrontToBack::settle() {
    std::unique_lock lock(mutex_);
    idle_.wait(lock, [&] { return !busy_; });
    return !broken_ && waiting_.empty();
}

Result<> File::set_size(u64 n) const {
    FILE_END_OF_FILE_INFO info;
    info.EndOfFile.QuadPart = static_cast<LONGLONG>(n);
    if (!SetFileInformationByHandle(handle_, FileEndOfFileInfo, &info, sizeof info))
        return std::unexpected(last_error(path_));
    return {};
}

void File::discard() noexcept {
    if (!handle_) return;
    FILE_DISPOSITION_INFO info{TRUE};
    SetFileInformationByHandle(handle_, FileDispositionInfo, &info, sizeof info);
}

Result<> File::set_modified(u64 t) const {
    const FILETIME ft = filetime(t);
    if (!SetFileTime(handle_, nullptr, nullptr, &ft)) return std::unexpected(last_error(path_));
    return {};
}

Result<> set_folder_times(const fs::path& path, u64 modified) {
    HANDLE h = CreateFileW(native(path).c_str(), FILE_WRITE_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return std::unexpected(last_error(path));
    const FILETIME ft = filetime(modified);
    const BOOL ok = SetFileTime(h, nullptr, nullptr, &ft);
    CloseHandle(h);
    if (!ok) return std::unexpected(last_error(path));
    return {};
}

NewFile::NewFile(const fs::path& target) : target_(target), to_(native(target)) {
    static std::atomic<u32> count{0};
    const std::wstring end = L"." + std::to_wstring(GetCurrentProcessId()) + L"-" +
                             std::to_wstring(GetTickCount() % 100'000) + L"-" + std::to_wstring(++count) +
                             L".tmp";
    const auto refuse = [&](u32 why) {
        throw Error{Errc::invalid_argument, L"Windows does not take this name for a file.", target_, why};
    };
    constexpr usize kLongest = 255;  // name that disks take
    const std::wstring name = target.filename().wstring();
    if (name.size() > kLongest) refuse(ERROR_FILENAME_EXCED_RANGE);  // not after all the work
    temporary_ = target.parent_path() / (name.substr(0, kLongest - end.size()) + end);
    from_ = native(temporary_);
    auto f = File::create(temporary_, true);
    if (!f) {
        const Error e = f.error();
        if (e.os_code == ERROR_INVALID_NAME) refuse(e.os_code);
        // it is not the new file that is missing
        throw Error{
            e.code, {}, e.os_code == ERROR_PATH_NOT_FOUND ? target_.parent_path() : target_, e.os_code};
    }
    file = std::move(*f);
    there_ = true;
}

NewFile::~NewFile() {
    file.close();
    if (there_) DeleteFileW(from_.c_str());
}

void NewFile::replace_target(std::string_view web_mark) {
    file.close();
    set_web_mark(temporary_, web_mark);
    // Virus scanners and backup programs look at files that have just been written, and as long as they do
    // nobody can replace them. That is over in a moment.
    const DWORD old = GetFileAttributesW(to_.c_str());
    const bool locked =
        old != INVALID_FILE_ATTRIBUTES && old & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_DIRECTORY);
    for (DWORD wait = 1; !MoveFileExW(from_.c_str(), to_.c_str(), MOVEFILE_REPLACE_EXISTING); wait *= 2) {
        const Error e = last_error(target_);
        const bool busy = e.os_code == ERROR_ACCESS_DENIED || e.os_code == ERROR_SHARING_VIOLATION;
        if (locked || !busy) throw e;
        if (wait > 1024) {
            // "access denied" is all one learns here, whatever the reason
            const HANDLE h =
                CreateFileW(to_.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE) throw last_error(target_);
            CloseHandle(h);
            throw e;
        }
        Sleep(wait);
    }
    there_ = false;
}

std::string web_mark(const fs::path& path) {
    const auto stream = File::open(path.native() + L":Zone.Identifier");
    if (!stream) return {};
    std::string text(4096, '\0');
    const auto n = stream->read_at(0, text.data(), text.size());
    text.resize(n ? *n : 0);
    // 3 is the internet, 4 are untrusted sites. The mark also holds the address the file came from, which
    // others choose: one that is very long must not make the mark disappear, so then the zone goes on alone.
    const bool whole = n && *n < 4096;
    const char* const zone = text.find("ZoneId=4") != text.npos             ? "4"
                             : text.find("ZoneId=3") != text.npos || !whole ? "3"
                                                                            : nullptr;
    if (!zone) return {};
    return whole ? text : std::string("[ZoneTransfer]\r\nZoneId=") + zone + "\r\n";
}

void set_web_mark(const fs::path& path, std::string_view mark) {
    if (mark.empty()) return;
    if (const auto stream = File::create(path.native() + L":Zone.Identifier", true))
        (void)stream->write_at(0, mark.data(), mark.size());
}

bool wildcard_match(std::wstring_view pattern, std::wstring_view name) noexcept {
    usize p = 0, n = 0, star = pattern.npos, mark = 0;
    const auto same = [](wchar_t a, wchar_t b) { return a == b || std::towlower(a) == std::towlower(b); };
    while (n < name.size()) {
        if (p < pattern.size() && (pattern[p] == L'?' || same(pattern[p], name[n]))) {
            ++p;
            ++n;
        } else if (p < pattern.size() && pattern[p] == L'*') {
            star = p++;
            mark = n;
        } else if (star != pattern.npos) {
            p = star + 1;
            n = ++mark;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == L'*') ++p;
    return p == pattern.size();
}

namespace {

// Folders are listed side by side, but everything ends up in the order one thread would have found it.
class Scanner {
  public:
    Scanner(std::span<const std::wstring> exclude, Pool& pool,
            const std::function<bool(const Found&)>& on_found)
        : exclude_(exclude), pool_(pool), on_found_(on_found) {}

    struct Folder {
        fs::path path;
        std::wstring name;  // in the archive
        std::vector<Found> entries;
        std::vector<std::unique_ptr<Folder>> folders;
        std::optional<Skipped> problem;
    };

    void list(Folder& root) {
        open_ = 1;
        start(root);
        for (usize n; (n = open_.load()) != 0;) open_.wait(n);
        if (no_memory_) throw std::bad_alloc();
    }
    void collect(Folder& f, std::vector<Found>& found, std::vector<Skipped>& skipped) const {
        if (f.problem) skipped.push_back(std::move(*f.problem));
        std::ranges::move(f.entries, std::back_inserter(found));
        for (const auto& c : f.folders) collect(*c, found, skipped);
    }
    bool note(const Found& f) {
        if (!on_found_) return true;
        const std::scoped_lock lock(mutex_);
        if (!on_found_(f)) cancelled = true;
        return !cancelled;
    }
    std::atomic<bool> cancelled{false};

  private:
    void start(Folder& f) {
        pool_.submit(Priority::urgent, [this, &f] {
            try {
                read(f);
                for (const auto& c : f.folders) {
                    ++open_;
                    try {
                        start(*c);
                    } catch (...) {
                        --open_;
                        throw;
                    }
                }
            } catch (...) {  // nobody else catches what is thrown in a task
                no_memory_ = true;
            }
            if (--open_ == 0) open_.notify_all();
        });
    }
    void read(Folder& f) {
        WIN32_FIND_DATAW d;
        HANDLE h = FindFirstFileExW((native(f.path) + L"\\*").c_str(), FindExInfoBasic, &d,
                                    FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) {
            if (GetLastError() != ERROR_FILE_NOT_FOUND) f.problem = Skipped{f.path, last_error(f.path)};
            return;
        }
        do {
            const std::wstring_view leaf = d.cFileName;
            if (leaf == L"." || leaf == L".." ||
                std::ranges::any_of(exclude_, [&](const std::wstring& p) { return wildcard_match(p, leaf); }))
                continue;
            Found x;
            x.source = f.path / leaf;
            x.name = f.name.empty() ? std::wstring(leaf) : f.name + L'/' + std::wstring(leaf);
            x.modified = ticks(d.ftLastWriteTime);
            x.attributes = d.dwFileAttributes;
            x.folder = d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
            x.size = x.folder ? 0 : static_cast<u64>(d.nFileSizeHigh) << 32 | d.nFileSizeLow;
            const bool link =
                x.folder && (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
                (d.dwReserved0 == IO_REPARSE_TAG_SYMLINK || d.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT);
            if (x.folder && !link) {
                // what the listing says about a folder can be older than the folder
                WIN32_FILE_ATTRIBUTE_DATA own;
                if (GetFileAttributesExW(native(x.source).c_str(), GetFileExInfoStandard, &own))
                    x.modified = ticks(own.ftLastWriteTime);
                f.folders.push_back(std::make_unique<Folder>(x.source, x.name));
            }
            if (!note(x)) break;
            f.entries.push_back(std::move(x));
        } while (FindNextFileW(h, &d));
        // a listing that breaks off must not pass for a complete one
        if (!cancelled && GetLastError() != ERROR_NO_MORE_FILES)
            f.problem = Skipped{f.path, last_error(f.path)};
        FindClose(h);
        if (cancelled) f.folders.clear();
    }

    std::span<const std::wstring> exclude_;
    Pool& pool_;
    const std::function<bool(const Found&)>& on_found_;
    std::mutex mutex_;
    std::atomic<usize> open_{0};
    std::atomic<bool> no_memory_{false};
};

}  // namespace

Result<> scan(std::span<const Input> inputs, std::span<const std::wstring> exclude, Pool& pool,
              std::vector<Found>& found, std::vector<Skipped>& skipped,
              const std::function<bool(const Found&)>& on_found) {
    Scanner s(exclude, pool, on_found);
    for (const Input& in : inputs) {
        WIN32_FILE_ATTRIBUTE_DATA d;
        fs::path source = in.source;
        // "folder\" and "folder" mean the same
        if (!source.has_filename() && source.has_parent_path() && source != source.root_path())
            source = source.parent_path();
        if (!GetFileAttributesExW(native(source).c_str(), GetFileExInfoStandard, &d)) {
            skipped.push_back({source, last_error(source)});
            continue;
        }
        Found f;
        f.source = source;
        f.name = in.archive_path;
        if (f.name.empty()) {
            const fs::path full = fs::absolute(source).lexically_normal();
            f.name = full.filename().wstring();
            if (f.name.empty())
                f.name = full.has_parent_path() && full != full.root_path()
                             ? full.parent_path().filename().wstring()
                             : L"";
        }
        for (wchar_t& c : f.name)
            if (c == L'\\') c = L'/';
        while (f.name.ends_with(L'/')) f.name.pop_back();
        f.modified = ticks(d.ftLastWriteTime);
        f.attributes = d.dwFileAttributes;
        f.folder = d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
        f.size = f.folder ? 0 : static_cast<u64>(d.nFileSizeHigh) << 32 | d.nFileSizeLow;
        Scanner::Folder root{source, f.name};
        const bool folder = f.folder;
        if (!f.name.empty()) {
            s.note(f);
            found.push_back(std::move(f));
        }
        if (folder && !s.cancelled) {
            s.list(root);
            s.collect(root, found, skipped);
        }
        if (s.cancelled) return std::unexpected(Error{Errc::cancelled});
    }
    return {};
}

void refresh_size(Found& file) noexcept {
    try {
        WIN32_FILE_ATTRIBUTE_DATA d;
        if (GetFileAttributesExW(native(file.source).c_str(), GetFileExInfoStandard, &d))
            file.size = static_cast<u64>(d.nFileSizeHigh) << 32 | d.nFileSizeLow;
    } catch (...) {  // then the old size stays
    }
}

std::wstring lower(std::wstring s) {
    bool plain = true;
    for (wchar_t& c : s) {
        if (c >= L'A' && c <= L'Z') c += 32;
        plain &= c < 128;
    }
    if (!plain)
        LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, s.c_str(), static_cast<int>(s.size()), s.data(),
                      static_cast<int>(s.size()), nullptr, nullptr, 0);
    return s;
}

std::wstring numbered(std::wstring_view path, u32 number) {
    const usize name = path.find_last_of(L"/\\") + 1, dot = path.rfind(L'.');
    const usize end = dot == path.npos || dot <= name ? path.size() : dot;
    return std::wstring(path.substr(0, end)) + L" (" + std::to_wstring(number) + L")" +
           std::wstring(path.substr(end));
}

bool is_unicode(std::wstring_view s) noexcept {
    for (usize i = 0; i < s.size(); ++i) {
        if (s[i] < 0xD800 || s[i] >= 0xE000) continue;
        if (s[i] >= 0xDC00 || i + 1 == s.size() || s[i + 1] < 0xDC00 || s[i + 1] >= 0xE000) return false;
        ++i;
    }
    return true;
}

std::string to_utf8(std::wstring_view s) {
    if (s.empty()) return {};
    // names on disk may contain lone surrogates; they are kept as three-byte sequences so that nothing is
    // lost
    std::string out;
    out.reserve(s.size() + 8);
    for (usize i = 0; i < s.size(); ++i) {
        u32 c = s[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000)
            c = 0x10000 + ((c - 0xD800) << 10) + (s[++i] - 0xDC00u);
        if (c < 0x80) {
            out += static_cast<char>(c);
        } else if (c < 0x800) {
            out += static_cast<char>(0xC0 | c >> 6);
            out += static_cast<char>(0x80 | (c & 63));
        } else if (c < 0x10000) {
            out += static_cast<char>(0xE0 | c >> 12);
            out += static_cast<char>(0x80 | (c >> 6 & 63));
            out += static_cast<char>(0x80 | (c & 63));
        } else {
            out += static_cast<char>(0xF0 | c >> 18);
            out += static_cast<char>(0x80 | (c >> 12 & 63));
            out += static_cast<char>(0x80 | (c >> 6 & 63));
            out += static_cast<char>(0x80 | (c & 63));
        }
    }
    return out;
}

std::wstring to_wide(std::string_view s) {
    std::wstring out;
    out.reserve(s.size());
    for (usize i = 0; i < s.size();) {
        const u8 b = static_cast<u8>(s[i]);
        const u32 n = b < 0x80 ? 1 : b < 0xE0 ? 2 : b < 0xF0 ? 3 : 4;
        if (i + n > s.size()) break;
        u32 c = n == 1 ? b : b & (0x7Fu >> n);
        for (u32 k = 1; k < n; ++k) c = c << 6 | (static_cast<u8>(s[i + k]) & 63);
        i += n;
        if (c >= 0x10000) {
            c -= 0x10000;
            out += static_cast<wchar_t>(0xD800 + (c >> 10 & 0x3FF));
            out += static_cast<wchar_t>(0xDC00 + (c & 0x3FF));
        } else {
            out += static_cast<wchar_t>(c);
        }
    }
    return out;
}

}  // namespace furl::io
