// Hostile archives: takes good ones, spoils them in ways that leave every checksum right, and watches what
// the engine makes of them. It may refuse them. It must not crash, hang, eat up the memory, write outside the
// chosen folder, throw across its border, or report success when something is missing or wrong.
//
//   fuzz_test [--quick] [--seconds N] [--seed N] [--only attacks|codecs|archives] [--case N] [--from N]
//             [--threads N] [--processors N] [--patience SECONDS] [--memory MB] [--folder PATH] [--keep]
//             [--stay]
//   (--processors: stay on so many, --patience and --memory: what a case may take, --folder: where to work,
//   --keep: in "furl-fuzz" there, which stays, --stay: wait for a debugger when something hangs)
//
//   attacks   archives made by hand, one for every trick that came to mind
//   codecs    spoiled input for each decoder on its own, between pages that nobody may touch
//   archives  random damage to the blocks, index, header and names of whole archives
//
// A failure prints the command that repeats it. When the process dies, "now.txt" in its folder says what it
// was doing.
#include <windows.h>

#include <psapi.h>
#undef far  // the sources of the codecs use these as names
#undef near

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <typeinfo>
#include <vector>

#include "archive/container.hpp"
#include "archive/group.hpp"
#include "codec/bwt/bwt.hpp"
#include "codec/exe/exe.hpp"
#include "codec/lz/lz.hpp"
#include "codec/lz/models.hpp"
#include "codec/lz/parse.hpp"
#include "codec/quick/lists.hpp"
#include "codec/quick/quick.hpp"
#include "codec/runs/run_coder.hpp"
#include "codec/samples/samples.hpp"
#include "codec/text/lzp.hpp"
#include "codec/text/wide.hpp"
#include "codec/text/words.hpp"
#include "core/hash.hpp"
#include "core/pool.hpp"
#include "furl/furl.hpp"

// A second LZ encoder that writes down whatever sequences it is told to, however senseless: spoiled bits
// alone never get past the check at the end of a segment. It takes its types from the headers, which have to
// be included before.
namespace furl::lz_hostile {
using namespace furl::lz;
thread_local const std::vector<Sequence>* t_sequences = nullptr;
// Whatever a parser is given: all it needs is where the sequences go.
template <class... Args>
u32 hostile_parse(Args&&... args) {
    SequenceSink* sink = nullptr;
    const auto look_at = [&](auto& x) {
        if constexpr (std::is_base_of_v<SequenceSink, std::remove_cvref_t<decltype(x)>>) sink = &x;
    };
    (look_at(args), ...);
    sink->take(std::span(*t_sequences).first(t_sequences->size() - 1));
    return t_sequences->back().literals;
}
}  // namespace furl::lz_hostile
#define lz lz_hostile
#define parse hostile_parse
#include "codec/lz/coder.cpp"
#undef parse
#undef lz

namespace {

using namespace furl;
using namespace furl::archive;
using Bytes = std::vector<u8>;
using Rng = std::mt19937_64;
using Clock = std::chrono::steady_clock;

// What the standard level does depends on how large the files are and how much text there is. 0: as it is, 1:
// as for large files, 2: as for large files with much text.
void choose_way(u64 number) {
    patience.file = number % 3 ? 0 : u64{48} << 10;
    patience.text = number % 3 == 2 ? 0 : u64{64} << 20;
}

struct Options {
    u64 seed = 1;
    double seconds = 60;
    bool quick = false;
    bool keep = false;  // the folder, with the last archive
    bool stay = false;  // wait for a debugger when a case does not end
    std::string only;
    std::optional<u64> one;  // a single case
    u64 from = 0;
    unsigned threads = 8;     // for packing and extracting; testing and reading use all there are ...
    unsigned processors = 0;  // ... so this is what keeps the load down: 0 = all, or the number to stay on
    double patience = 20;     // seconds that a case may take
    usize memory = 3000;      // and megabytes
    fs::path folder;
} g_options;

// ---- reporting
// --------------------------------------------------------------------------------------------------

int g_failures = 0;
long long g_checks = 0;

// What is going on right now. Lives in a mapped file, which survives the process however it ends.
class Story {
  public:
    void open(const fs::path& file) {
        HANDLE f = CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                               CREATE_ALWAYS, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) return;
        if (HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READWRITE, 0, kMost, nullptr)) {
            if (void* view = MapViewOfFile(m, FILE_MAP_WRITE, 0, 0, kMost)) text_ = static_cast<char*>(view);
            CloseHandle(m);
        }
        CloseHandle(f);
    }
    void begin(const std::string& how_to_repeat) {
        {
            const std::scoped_lock lock(mutex_);
            used_ = 0;
        }
        add(how_to_repeat);
    }
    void add(std::string_view s) {
        const std::scoped_lock lock(mutex_);
        const usize n = std::min(s.size(), kMost - 1 - used_);
        std::memcpy(text_ + used_, s.data(), n);
        used_ += n;
        text_[used_] = 0;
    }
    // Lets go of the file, so that it can be deleted.
    void close() {
        const std::scoped_lock lock(mutex_);
        if (text_ != spare_) UnmapViewOfFile(std::exchange(text_, spare_));
    }
    [[nodiscard]] std::string text() {
        const std::scoped_lock lock(mutex_);
        return {text_, used_};
    }

  private:
    static constexpr usize kMost = usize{1} << 16;
    static inline char spare_[kMost];
    char* text_ = spare_;
    usize used_ = 0;
    std::mutex mutex_;
} g_story;

void note(const std::string& s) {
    g_story.add("; " + s);
}
double seconds_since(Clock::time_point start) {
    return std::chrono::duration<double>(Clock::now() - start).count();
}
// Whether a quick run has seen enough of something that began at `start`.
bool enough(Clock::time_point start, double seconds) {
    return g_options.quick && seconds_since(start) > seconds;
}
std::string number(u64 v) {
    return v >> 32 && v != ~u64{0} ? std::format("0x{:x}", v) : std::to_string(static_cast<i64>(v));
}
std::string narrow(std::wstring_view s) {
    std::string out;
    for (wchar_t c : s.substr(0, 60))
        out += c >= 32 && c < 127 ? std::string(1, static_cast<char>(c))
                                  : std::format("\\{:x}", static_cast<unsigned>(c));
    return s.size() > 60 ? out + "..." : out;
}

void fail(const std::string& what) {
    std::printf("  FAILED: %s\n    %s\n", what.c_str(), g_story.text().c_str());
    std::fflush(stdout);
    if (++g_failures >= 25) std::_Exit(1);
}
bool check(bool ok, const std::string& what) {
    ++g_checks;
    if (!ok) fail(what);
    return ok;
}
[[noreturn]] void die(const std::string& what, int code) {
    std::printf("  %s\n    %s\n", what.c_str(), g_story.text().c_str());
    std::fflush(stdout);
    std::_Exit(code);
}
LONG WINAPI on_crash(EXCEPTION_POINTERS* e) {
    const auto at = reinterpret_cast<std::uintptr_t>(e->ExceptionRecord->ExceptionAddress);
    die(std::format("CRASHED: exception {:08x} at +{:x}", static_cast<u32>(e->ExceptionRecord->ExceptionCode),
                    at - reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr))),
        2);
}
[[noreturn]] void on_terminate() {
    std::string what = "no exception";
    if (const auto e = std::current_exception()) {
        what = "something unknown";
        try {
            std::rethrow_exception(e);
        } catch (const std::exception& x) {
            what = std::string(typeid(x).name()) + ", " + x.what();
        } catch (const Damaged&) {
            what = "Damaged";
        } catch (const Cancelled&) {
            what = "Cancelled";
        } catch (...) {
        }
    }
    die("TERMINATED by an exception that nobody caught: " + what, 2);
}

// Looks after the case that is running: nobody else can report one that never ends.
class Watch {
  public:
    void begin() {
        const auto now = usage();
        base_ = now.PrivateUsage;
        record_ = now.PeakPagefileUsage;
        peak_ = 0;
        since_ = GetTickCount64();
    }
    void end() {
        since_ = 0;
        // the thread below may have missed a short peak, but the system does not
        if (const usize record = usage().PeakPagefileUsage; record > record_)
            peak_ = std::max<usize>(peak_, record - base_);
        const usize peak = peak_;
        ++g_checks;
        if (peak >> 20 > g_options.memory) fail("took " + std::to_string(peak >> 20) + " MB of memory");
    }
    [[nodiscard]] usize peak() const { return peak_; }  // of the last case

  private:
    static PROCESS_MEMORY_COUNTERS_EX usage() {
        PROCESS_MEMORY_COUNTERS_EX m{};
        GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&m), sizeof m);
        return m;
    }
    void run(const std::stop_token& stop) {
        while (!stop.stop_requested()) {
            Sleep(5);
            const u64 since = since_;
            if (!since) continue;
            const usize now = usage().PrivateUsage, base = base_;
            if (now > base) peak_ = std::max<usize>(peak_, now - base);
            if (static_cast<double>(GetTickCount64() - since) < g_options.patience * 1000) continue;
            std::printf("  FAILED: no end after %.0f seconds\n    %s\n", g_options.patience,
                        g_story.text().c_str());
            std::fflush(stdout);
            while (g_options.stay) Sleep(1000);
            std::_Exit(3);
        }
    }
    std::atomic<u64> since_{0};
    std::atomic<usize> base_{0}, peak_{0};
    usize record_ = 0;
    std::jthread thread_{[this](std::stop_token stop) { run(stop); }};
};
Watch* g_watch = nullptr;

// Whatever goes wrong here must not drag the computer down, so the system limits the memory of this process.
void limit_memory(usize bytes) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit{};
    limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    limit.ProcessMemoryLimit = bytes;
    const HANDLE job = CreateJobObjectW(nullptr, nullptr);
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limit, sizeof limit);
    AssignProcessToJobObject(job, GetCurrentProcess());
}

// Others work on this computer as well.
void behave() {
    const HANDLE self = GetCurrentProcess();
    if (GetPriorityClass(self) != IDLE_PRIORITY_CLASS) SetPriorityClass(self, BELOW_NORMAL_PRIORITY_CLASS);
    DWORD_PTR ours = 0, all = 0, chosen = 0;
    if (!g_options.processors || !GetProcessAffinityMask(self, &ours, &all)) return;
    for (unsigned n = g_options.processors; n && ours; --n, ours &= ours - 1) chosen |= ours & (~ours + 1);
    if (chosen) SetProcessAffinityMask(self, chosen);
}

// Counts allocations and lets one of them fail.
struct Allocations {
    std::atomic<i64> count{0}, fails_at{-1};

    void* get(usize n, usize align) {
        if (count.fetch_add(1, std::memory_order_relaxed) == fails_at.load(std::memory_order_relaxed))
            throw std::bad_alloc();
        void* const p = align > 16 ? _aligned_malloc(n ? n : 1, align) : std::malloc(n ? n : 1);
        if (!p) throw std::bad_alloc();
        return p;
    }
} g_allocations;

// How the cases ended, to see that they get somewhere.
std::map<std::string, long long> g_tally;

void print_tally() {
    for (const auto& [what, n] : g_tally) std::printf("  %-34s %lld\n", what.c_str(), n);
    std::fflush(stdout);
    g_tally.clear();
}

// Calls the engine. Nothing may be thrown across its border.
template <class F>
auto call(const char* what, F&& f) -> decltype(f()) {
    note(what);
    try {
        return f();
    } catch (const std::exception& e) {
        fail(std::string(what) + " threw " + typeid(e).name() + ", " + e.what());
    } catch (...) {
        fail(std::string(what) + " threw something of its own");
    }
    return std::unexpected(Error{Errc::ok, L"thrown"});
}

// ---- files
// ------------------------------------------------------------------------------------------------------

// Paths of any length, taken literally.
std::wstring literal(const fs::path& p) {
    const std::wstring s = p.native();
    return s.starts_with(L"\\\\?\\") ? s : L"\\\\?\\" + fs::absolute(p).make_preferred().native();
}
std::optional<Bytes> load_file(const std::wstring& path) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (f == INVALID_HANDLE_VALUE) return std::nullopt;
    LARGE_INTEGER size{};
    GetFileSizeEx(f, &size);
    std::optional<Bytes> b(std::in_place, static_cast<usize>(size.QuadPart));
    for (usize done = 0; done < b->size();) {
        DWORD n = 0;
        if (!ReadFile(f, b->data() + done, static_cast<DWORD>(std::min<usize>(b->size() - done, 1u << 30)),
                      &n, nullptr) ||
            !n) {
            b.reset();
            break;
        }
        done += n;
    }
    CloseHandle(f);
    return b;
}
void save_file(const std::wstring& path, ByteSpan b) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        die("cannot write " + narrow(path) + ", error " + std::to_string(GetLastError()), 1);
    DWORD n = 0;
    if (!b.empty() && !WriteFile(f, b.data(), static_cast<DWORD>(b.size()), &n, nullptr))
        die("cannot write " + narrow(path), 1);
    // the same archives on every day
    const FILETIME time{0x12345678, 0x01d00000};
    SetFileTime(f, nullptr, nullptr, &time);
    CloseHandle(f);
}
void make_folders(const std::wstring& path) {
    if (CreateDirectoryW(path.c_str(), nullptr) || GetLastError() != ERROR_PATH_NOT_FOUND) return;
    make_folders(path.substr(0, path.find_last_of(L'\\')));
    CreateDirectoryW(path.c_str(), nullptr);
}
// Calls f(name, find data) for everything in a folder, not deeper.
template <class F>
void list(const std::wstring& folder, F&& f) {
    WIN32_FIND_DATAW d;
    HANDLE h = FindFirstFileExW((folder + L"\\*").c_str(), FindExInfoBasic, &d, FindExSearchNameMatch,
                                nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const std::wstring_view leaf = d.cFileName;
        if (leaf != L"." && leaf != L"..") f(std::wstring(leaf), d);
    } while (FindNextFileW(h, &d));
    FindClose(h);
}
// Deletes what is below a folder of ours. Links are taken away, not followed.
void clear(const std::wstring& folder) {
    list(folder, [&](const std::wstring& leaf, const WIN32_FIND_DATAW& d) {
        const std::wstring p = folder + L"\\" + leaf;
        if (d.dwFileAttributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))
            SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            DeleteFileW(p.c_str());
        } else {
            if (!(d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) clear(p);
            RemoveDirectoryW(p.c_str());
        }
    });
}
struct Found {
    bool folder;
    u64 size;
};
void look(const std::wstring& folder, const std::wstring& below, std::map<std::wstring, Found>& out) {
    list(folder, [&](const std::wstring& leaf, const WIN32_FIND_DATAW& d) {
        const bool is_folder = d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
        out[below + leaf] = {is_folder, static_cast<u64>(d.nFileSizeHigh) << 32 | d.nFileSizeLow};
        if (is_folder && !(d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
            look(folder + L"\\" + leaf, below + leaf + L"/", out);
    });
}

// ---- content
// ----------------------------------------------------------------------------------------------------

usize below(Rng& rng, usize n) {
    return n ? static_cast<usize>(rng() % n) : 0;
}
template <class T>
auto& any_of(T& list, Rng& rng) {
    return list[below(rng, list.size())];
}
// Any size up to `most`, small ones as likely as big ones.
usize some_size(Rng& rng, usize most) {
    return below(rng, std::min<usize>(most, usize{1} << (1 + rng() % 24)) + 1);
}

// Data for every lane.
class Content {
  public:
    explicit Content(Rng& rng) : rng_(&rng) {
        for (int i = 0; i < 500; ++i) {
            std::string w;
            for (usize n = 2 + rng() % 9; n; --n)
                w += static_cast<char>('a' + std::min(rng() % 26, rng() % 26));
            words_.push_back(w);
        }
        wchar_t windows[MAX_PATH], self[MAX_PATH];
        GetWindowsDirectoryW(windows, MAX_PATH);
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        for (const wchar_t* name :
             {L"System32\\version.dll", L"System32\\shlwapi.dll", L"System32\\ntdll.dll",
              L"SysWOW64\\version.dll", L"SysWOW64\\shlwapi.dll", L"SysWOW64\\msvcrt.dll"})
            if (auto b = load_file(std::wstring(windows) + L"\\" + name); b && !b->empty())
                programs_.push_back(std::move(*b));
        if (auto b = load_file(self)) programs_.push_back(std::move(*b));
    }
    enum Kind { prose, source, table, program, random, repeats, zeros, sound, picture, dense, wide, kKinds };
    void use(Rng& rng) { rng_ = &rng; }

    Bytes make(int kind, usize n) {
        Rng& rng = *rng_;
        Bytes b;
        b.reserve(n + 200);
        const auto put = [&](std::string_view s) { b.insert(b.end(), s.begin(), s.end()); };
        const auto word = [&](usize most) -> std::string& {
            return words_[below(rng, 1 + below(rng, most))];
        };
        while (b.size() < n) switch (kind) {
                case prose: {
                    std::string w = word(500);
                    if (rng() % 9 == 0) w[0] = static_cast<char>(w[0] - 32);
                    put(w);
                    put(rng() % 11 == 0 ? ". " : rng() % 14 == 0 ? "\r\n" : " ");
                    break;
                }
                case source:
                    put("    if (" + word(40) + "_" + word(9) + " == " + std::to_string(rng() % 100) +
                        ") return " + word(30) + "(" + word(99) + ");\n");
                    break;
                case table: {
                    const u32 i = static_cast<u32>(b.size() / 16),
                              row[4] = {i, 1000 + i * 7 + static_cast<u32>(rng() % 5),
                                        static_cast<u32>(rng() % 300), 0x3f800000u};
                    put({reinterpret_cast<const char*>(row), sizeof row});
                    break;
                }
                case program: {
                    const Bytes& p = any_of(programs_, rng);
                    const usize from = p.size() > n - b.size() ? below(rng, p.size() - (n - b.size())) : 0;
                    b.insert(
                        b.end(), p.begin() + static_cast<std::ptrdiff_t>(from),
                        p.begin() + static_cast<std::ptrdiff_t>(std::min(from + n - b.size(), p.size())));
                    break;
                }
                case random: {
                    const u64 x = rng();
                    put({reinterpret_cast<const char*>(&x), 8});
                    break;
                }
                case repeats: {
                    if (b.size() < 2000 || rng() % 3 == 0) {
                        for (int k = 0; k < 100; ++k) b.push_back(static_cast<u8>(rng()));
                        break;
                    }
                    const usize size = 600 + below(rng, 1400), from = below(rng, b.size() - 600);
                    for (usize k = 0; k < size; ++k) b.push_back(b[from + k]);
                    break;
                }
                case sound: {  // two channels of 16 bits
                    const double t = static_cast<double>(b.size()) / 4;
                    for (double f : {0.031, 0.043}) {
                        const i32 v = static_cast<i32>(9000 * std::sin(t * f) + 4000 * std::sin(t * 0.0021)) +
                                      static_cast<i32>(rng() % 64);
                        put({reinterpret_cast<const char*>(&v), 2});
                    }
                    break;
                }
                case picture: {  // three colours, 200 dots to a row
                    const usize dot = b.size() / 3, x = dot % 200, y = dot / 200;
                    for (usize k = 0; k < 3; ++k)
                        b.push_back(
                            static_cast<u8>(100 + 50 * std::sin(static_cast<double>(x + k * 30) * 0.03) +
                                            static_cast<double>(y % 90) + static_cast<double>(rng() % 4)));
                    break;
                }
                case dense:  // like a photograph: not random, but next to nothing can be saved
                    b.push_back(static_cast<u8>(rng() % 10 ? rng() : rng() % 16 * 16));
                    break;
                case wide: {  // UTF-16, most of it in Latin letters
                    const std::string& w = word(500);
                    const u32 shift = rng() % 12 ? 0 : 0x3d0;
                    for (const char c : w) {
                        const u32 letter = static_cast<u8>(c) + shift;
                        b.push_back(static_cast<u8>(letter));
                        b.push_back(static_cast<u8>(letter >> 8));
                    }
                    if (rng() % 60 == 0) {  // pairs, and halves of them
                        const u32 odd = 0xd800 + static_cast<u32>(rng() % 0x800);
                        b.push_back(static_cast<u8>(odd));
                        b.push_back(static_cast<u8>(odd >> 8));
                    }
                    put({" \0", 2});
                    if (rng() % 5000 == 0) b.push_back(7);  // the rest lies one byte further on
                    break;
                }
                default:
                    b.resize(n);
            }
        b.resize(n);
        return b;
    }

  private:
    Rng* rng_;
    std::vector<std::string> words_;
    std::vector<Bytes> programs_;
};

// ---- damage
// -----------------------------------------------------------------------------------------------------

// Numbers that code tends to get wrong.
u64 odd_number(u64 old, Rng& rng) {
    switch (rng() % 12) {
        case 0:
            return 0;
        case 1:
            return 1;
        case 2:
            return old + 1;
        case 3:
            return old - 1;
        case 4:
            return old * 2;
        case 5:
            return old / 2;
        case 6:
            return u64{1} << rng() % 64;
        case 7:
            return (u64{1} << rng() % 64) - 1;
        case 8:
            return rng() >> rng() % 64;
        case 9:
            return old + rng() % 64;
        case 10:
            return old - rng() % 64;
        default:
            return old ^ u64{1} << rng() % 24;
    }
}
void put_number(Bytes& b, u64 v) {
    for (; v >= 0x80; v >>= 7) b.push_back(static_cast<u8>(v | 0x80));
    b.push_back(static_cast<u8>(v));
}
// Takes the number at (or around) a place for one of variable length and replaces it.
void spoil_number(Bytes& b, usize at, Rng& rng) {
    while (at && b[at - 1] & 0x80) --at;
    u64 v = 0;
    usize end = at;
    for (u32 shift = 0; end < b.size() && shift < 64; shift += 7) {
        v |= static_cast<u64>(b[end] & 0x7f) << shift;
        if (!(b[end++] & 0x80)) break;
    }
    const u64 w = odd_number(v, rng);
    Bytes coded;
    put_number(coded, w);
    note("number at " + number(at) + ": " + number(v) + " -> " + number(w));
    b.erase(b.begin() + static_cast<std::ptrdiff_t>(at), b.begin() + static_cast<std::ptrdiff_t>(end));
    b.insert(b.begin() + static_cast<std::ptrdiff_t>(at), coded.begin(), coded.end());
}
void spoil_bytes(Bytes& b, Rng& rng) {
    if (b.empty()) {
        note("one byte instead of none");
        b.push_back(static_cast<u8>(rng()));
        return;
    }
    // sizes and counts are in front
    const usize at = below(rng, rng() % 2 ? b.size() : std::min<usize>(b.size(), 40));
    const usize n = std::min(b.size() - at, 1 + below(rng, rng() % 3 ? 4 : 300));
    const auto here = b.begin() + static_cast<std::ptrdiff_t>(at);
    switch (rng() % 10) {
        case 0:
        case 1:
        case 2:
            note("bit flipped at " + number(at));
            b[at] ^= static_cast<u8>(1u << rng() % 8);
            break;
        case 3: {
            constexpr u8 kOdd[] = {0, 1, 0x7f, 0x80, 0xfe, 0xff};
            note(number(n) + " bytes set at " + number(at));
            std::fill_n(here, n, kOdd[rng() % 6]);
            break;
        }
        case 4:
            note(number(n) + " random bytes at " + number(at));
            std::generate_n(here, n, [&] { return static_cast<u8>(rng()); });
            break;
        case 5:
            note(number(n) + " bytes gone at " + number(at));
            b.erase(here, here + static_cast<std::ptrdiff_t>(n));
            break;
        case 6: {
            note(number(n) + " bytes more at " + number(at));
            const Bytes more(n, static_cast<u8>(rng()));
            b.insert(here, more.begin(), more.end());
            break;
        }
        case 7: {
            const usize from = below(rng, b.size() - n + 1);
            note(number(n) + " bytes copied from " + number(from) + " to " + number(at));
            std::memmove(b.data() + at, b.data() + from, n);
            break;
        }
        case 8:
            if (rng() % 4 == 0) {
                note("cut off at " + number(at));
                b.resize(at);
                break;
            }
            [[fallthrough]];
        default:
            spoil_number(b, at, rng);
    }
}

Buffer<u8> with_slack(ByteSpan b) {
    Buffer<u8> x(b.size() + kSlack);
    if (!b.empty()) std::memcpy(x.data(), b.data(), b.size());
    std::memset(x.data() + b.size(), 0, kSlack);
    return x;
}

// ---- blocks from outside the engine
// -----------------------------------------------------------------------------

// Payload of a sorted block, as in group_encoder.cpp.
Bytes sort_block(ByteSpan text, u32 lanes, bool coded) {
    const usize n = text.size();
    const Buffer<u8> in = with_slack(text);
    Buffer<u8> sorted(n + kSlack);
    std::array<u32, bwt::kMaxLanes> starts{};
    bwt::Workspace space;
    bwt::forward(in.data(), n, sorted.data(), starts.data(), lanes, space);
    std::memset(sorted.data() + n, 0, kSlack);
    ByteWriter head, body;
    head.number(n);
    head.number(lanes);
    for (u32 k = 0; k < lanes; ++k)
        for (int i = 0; i < 4; ++i) head.byte(starts[k] >> (8 * i) & 0xff);
    const usize parts = std::max<usize>(1, (n + (usize{1} << 19)) >> 20);
    head.number(parts);
    for (usize k = 0; k < parts; ++k) {
        const usize a = n * k / parts, size = n * (k + 1) / parts - a;
        Buffer<u8> out(runs::bound(size));
        runs::Workspace run_space;
        const usize packed = coded ? runs::encode(sorted.data() + a, size, out.data(), run_space) : 0;
        const bool good = packed && packed < size;
        head.number(good ? packed : 0);
        body.bytes({good ? out.data() : sorted.data() + a, good ? packed : size});
    }
    head.bytes(body.data());
    return std::move(head.data());
}
Bytes unsort_block(ByteSpan payload) {
    ByteReader r(payload);
    const usize n = static_cast<usize>(r.number(bwt::kMaxBlock));
    const u32 lanes = static_cast<u32>(r.number(bwt::kMaxLanes));
    std::array<u32, bwt::kMaxLanes> starts{};
    for (u32 k = 0; k < lanes; ++k)
        for (int i = 0; i < 4; ++i) starts[k] |= static_cast<u32>(r.byte()) << (8 * i);
    const usize parts = static_cast<usize>(r.number());
    std::vector<usize> sizes(parts);
    for (usize& s : sizes) s = static_cast<usize>(r.number());
    Buffer<u8> sorted(n + kSlack), text(n + kSlack);
    std::memset(sorted.data() + n, 0, kSlack);
    for (usize k = 0; k < parts; ++k) {
        const usize a = n * k / parts, size = n * (k + 1) / parts - a;
        const Buffer<u8> in = with_slack(r.bytes(sizes[k] ? sizes[k] : size));
        runs::Workspace space;
        if (!sizes[k])
            std::memcpy(sorted.data() + a, in.data(), size);
        else if (!runs::decode(in.data(), sizes[k], sorted.data() + a, size, space))
            die("a good block cannot be read", 1);
    }
    bwt::Workspace space;
    if (!bwt::inverse(sorted.data(), n, starts.data(), lanes, text.data(), space))
        die("a good block cannot be unsorted", 1);
    return {text.begin(), text.begin() + n};
}

// Payload of an LZ block, quick or not: the size of the coded data (0 when the content follows as it is),
// that data, and the operands taken out of every piece with code.
struct LzPayload {
    usize packed = 0;
    Bytes body;
    std::vector<Bytes> sides;

    static LzPayload parse(ByteSpan payload, usize content) {
        LzPayload x;
        ByteReader r(payload);
        x.packed = static_cast<usize>(r.number());
        const ByteSpan body = r.bytes(x.packed ? x.packed : content);
        x.body.assign(body.begin(), body.end());
        while (r.ok() && !r.at_end()) {
            const ByteSpan s = r.sized();
            x.sides.emplace_back(s.begin(), s.end());
        }
        return x;
    }
    [[nodiscard]] Bytes join() const {
        ByteWriter w;
        w.number(packed);
        w.bytes(body);
        for (const Bytes& s : sides) w.sized(s);
        return std::move(w.data());
    }
};

// Sequences for a block of n bytes with `before` bytes in front of it. All of them are possible, few are
// likely. The last one has a length of zero. Unless they have to be `right`, some may reach back too far.
std::vector<lz::Sequence> odd_sequences(usize n, u64 before, Rng& rng, bool right = false) {
    std::vector<lz::Sequence> list;
    const usize long_run = 1 + below(rng, 40), long_match = 2 + some_size(rng, n);
    const bool invalid = !right && rng() % 8 == 0;
    for (usize at = 0; at < n;) {
        usize run = at == 0 && before == 0 ? 1 + below(rng, long_run) : below(rng, long_run);
        run = std::min(run, n - at);
        if (n - at - run < 2) run = n - at;  // the shortest match
        at += run;
        if (at == n) {
            list.push_back({static_cast<u32>(run), 0, 0});
            return list;
        }
        const usize len = std::min(n - at, 2 + below(rng, long_match));
        u64 distance = 1 + rng() % std::max<u64>(1, std::min<u64>(at, rng() % 4 ? 64 : at));
        if (before && rng() % 2) distance = at + 1 + rng() % before;  // from before the block
        if (before && rng() % 8 == 0)
            distance = at + 1 + rng() % std::min<u64>(before, len);                // and on into it
        if (invalid && rng() % 32 == 0) distance = at + before + 1 + rng() % 100;  // from before everything
        list.push_back({static_cast<u32>(run), static_cast<u32>(len),
                        static_cast<u32>(std::min<u64>(std::max<u64>(distance, 1), lz::kMaxDistance))});
        at += len;
    }
    list.push_back({0, 0, 0});
    return list;
}
// Codes them. Literals come from `content`, everything else from the sequences, with zeros for what is not in
// the block.
Bytes write_sequences(ByteSpan content, const std::vector<lz::Sequence>& list) {
    Buffer<u8> in = with_slack(content);
    usize at = 0;
    for (const lz::Sequence& s : list) {
        at += s.literals;
        for (u32 k = 0; k < s.length; ++k) in[at + k] = s.distance <= at ? in[at + k - s.distance] : u8{0};
        at += s.length;
    }
    Buffer<u8> out(lz::bound(content.size()) + kSlack);
    lz::Workspace space;
    lz_hostile::t_sequences = &list;
    const usize n = lz_hostile::encode(in.data(), 0, content.size(), {}, lz::Effort::fast, out.data(), space);
    return {out.begin(), out.begin() + n};
}

// A block of the quick codec from sequences that nobody would choose, coded in ways that nobody would choose.
// What it stands for follows from the sequences, without any help from the decoder.
struct QuickBlock {
    Bytes coded, content;
};
QuickBlock odd_quick_block(usize n, Rng& rng) {
    using namespace furl::quick;
    QuickBlock b;
    furl::quick::Workspace space;
    std::array<u32, 3> last{1, 4, 8};
    const u64 letters = 1 + rng() % 256;
    const usize long_run = 1 + some_size(rng, 300), long_match = 1 + some_size(rng, n);
    const auto put = [&](ByteSpan list, const std::vector<u16>& places) {
        // as it is, or with up to eight codes
        const Buffer<u8> in = with_slack(list);
        Buffer<u8> out(list_space(list.size()) + kSlack);
        const u32 contexts = static_cast<u32>(1 + rng() % kMaxContexts);
        if (rng() % 3) {
            const usize size = encode_list(in.data(), list.size(), places.empty() ? nullptr : places.data(),
                                           contexts, out.data(), space);
            b.coded.insert(b.coded.end(), out.begin(), out.begin() + size);
        } else {
            b.coded.push_back(kPlain);
            b.coded.insert(b.coded.end(), list.begin(), list.end());
        }
    };
    for (usize begin = 0; begin < n; begin += kSegment) {
        const usize end = std::min(n, begin + kSegment);
        Bytes tokens, literals, classes, more_literals, more_length, bits;
        std::vector<u16> places;
        usize bit = 0;
        const auto add_literals = [&](usize count) {
            places.resize(literals.size() + count + 1, kInside);
            places[literals.size()] = kBreak;
            for (; count; --count) {
                literals.push_back(static_cast<u8>(rng() % letters));
                b.content.push_back(literals.back());
            }
        };
        const auto add_rest = [&](Bytes& list, usize rest) {
            // short ones may also be written the long way
            if (rest < kLongRest && rng() % 16) return list.push_back(static_cast<u8>(rest));
            list.push_back(kLongRest);
            for (int k = 0; k < 3; ++k) list.push_back(static_cast<u8>(rest >> (8 * k)));
        };
        while (end - b.content.size() > 4 && rng() % 500) {
            const usize room = end - b.content.size();
            u32 source = static_cast<u32>(rng() % 4);
            const usize run = std::min(below(rng, long_run), room - 3), at = b.content.size() + run;
            if (source != kNew && last[source - 1] > at) source = kNew;
            if (at == 0) break;  // nothing to refer to
            u32 distance = source == kNew
                               ? static_cast<u32>(1 + rng() % (rng() % 2 ? at : std::min<usize>(at, 40)))
                               : last[source - 1];
            const TokenGroup& g = kGroups[source];
            const usize length = std::min(room - run, g.shortest + below(rng, long_match));
            if (length < g.shortest) break;
            const usize l = std::min<usize>(run, g.literals - 1u),
                        m = std::min<usize>(length - g.shortest, g.lengths - 1u);
            tokens.push_back(static_cast<u8>(g.first + m * g.literals + l));
            if (l == g.literals - 1u) add_rest(more_literals, run - l);
            if (m == g.lengths - 1u) add_rest(more_length, length - g.shortest - m);
            if (source == kNew) {
                const u32 c = distance_class(distance);
                classes.push_back(static_cast<u8>(c));
                for (u32 k = 0; k < kDistances[c].bits; ++k, ++bit) {
                    if (bit % 8 == 0) bits.push_back(0);
                    bits.back() |=
                        static_cast<u8>(((distance - kDistances[c].base) >> 2 >> k & 1) << bit % 8);
                }
            }
            if (source == kNew || source == kThird) last = {distance, last[0], last[1]};
            if (source == kSecond) last = {distance, last[0], last[2]};
            add_literals(run);
            for (usize k = 0; k < length; ++k) b.content.push_back(b.content[b.content.size() - distance]);
        }
        add_literals(end - b.content.size());
        places.resize(places.size() + 64);
        if (rng() % 4 == 0) bits.resize(bits.size() + rng() % 20);  // more than anybody wants
        for (const Bytes* x : {&tokens, &literals, &classes, &more_literals, &more_length, &bits})
            put_number(b.coded, x->size());
        put(tokens, {});
        put(more_literals, {});
        put(more_length, {});
        put(literals, places);
        put(classes, {});
        b.coded.insert(b.coded.end(), bits.begin(), bits.end());
    }
    return b;
}

// ---- archives in pieces
// -----------------------------------------------------------------------------------------

inline constexpr u64 kCodecs = 8;  // numbers to try: some of them do not exist yet
// Codecs whose blocks this test can take apart and put together again. Blocks of others are spoiled as they
// are.
constexpr bool is_known(Codec c) {
    return c <= Codec::quick;
}
std::map<Codec, int> g_blocks;  // in the archives to begin with

struct Model {
    std::wstring password;
    Index index;
    std::vector<std::vector<Bytes>> payloads;  // of every block of every group, not encrypted

    [[nodiscard]] u64 stream_end() const {
        return index.groups.empty() ? 0 : index.groups.back().start + index.groups.back().raw_size;
    }
};

// Makes positions, sizes and checksums of all blocks agree with their payloads.
void settle(Model& m) {
    u64 at = kHeaderSize;
    for (usize g = 0; g < m.index.groups.size(); ++g) {
        Group& group = m.index.groups[g];
        group.at = at;
        group.size = 0;
        for (usize b = 0; b < group.blocks.size(); ++b) {
            const Bytes& p = m.payloads[g][b];
            group.blocks[b].at = group.size;
            group.blocks[b].size = static_cast<u32>(p.size());
            group.blocks[b].check = static_cast<u32>(hash_leaf(p));
            group.size += p.size();
        }
        at += stored_size(group, !m.password.empty());
    }
}

// Lies that are told once everything else fits.
struct Lies {
    std::function<void(Index&)> index;
    std::function<void(Bytes& groups, Bytes& items)> plain;  // the two halves of the index as bytes
    std::function<void(Bytes&)> packed;                      // and what they are in the file: both compressed
    std::function<void(Header&)> header;
    std::function<void(Bytes&)> file;
};

// The archive file, with checksums that are right for whatever it says.
Bytes write(Model& m, const Lies& lies = {}) {
    settle(m);
    if (lies.index) lies.index(m.index);
    Header h;
    h.encrypted = !m.password.empty();
    h.rounds = 3;  // enough for us
    std::optional<Cipher> cipher;
    if (h.encrypted) cipher.emplace(m.password, h.salt, h.rounds);
    Bytes file(kHeaderSize);
    const auto put = [&](ByteSpan b, u64 context) {
        const usize at = file.size();
        file.resize(at + b.size() + (cipher ? Cipher::kOverhead : 0));
        if (cipher)
            static_cast<void>(cipher->seal(b, context, file.data() + at));
        else if (!b.empty())
            std::memcpy(file.data() + at, b.data(), b.size());
    };
    for (usize g = 0; g < m.payloads.size(); ++g)
        for (usize b = 0; b < m.payloads[g].size(); ++b)
            put(m.payloads[g][b], g < m.index.groups.size() ? cipher_context(m.index.groups[g].start, b) : 0);
    ByteWriter groups, items;
    m.index.serialize_groups(groups);
    m.index.serialize_items(items);
    if (lies.plain) lies.plain(groups.data(), items.data());
    const Bytes first = pack_small(groups.data()), second = pack_small(items.data());
    Bytes packed(4);
    store<u32>(packed.data(), static_cast<u32>(first.size()));
    packed.insert(packed.end(), first.begin(), first.end());
    packed.insert(packed.end(), second.begin(), second.end());
    if (lies.packed) lies.packed(packed);
    h.index_at = file.size();
    put(packed, kIndexContext);
    h.index_size = file.size() - h.index_at;
    h.index_check = hash_leaf(ByteSpan(file).subspan(static_cast<usize>(h.index_at)));
    if (lies.header) lies.header(h);
    std::ranges::copy(h.pack(), file.begin());
    if (lies.file) lies.file(file);
    return file;
}

struct Base {
    std::string name;
    Model model;
    std::vector<std::vector<Bytes>>
        insides;  // what the payloads unpack to: text before the sort, the LZ stream, words
};

struct NewFile {
    std::wstring name;
    Bytes data;
    bool locked = false;  // cannot be read and leaves a hole
};

Base make_base(const std::string& name, const std::vector<NewFile>& files, Level level,
               const std::wstring& password = {}) {
    g_story.begin("making the archive \"" + name + "\"");
    const std::wstring folder = literal(g_options.folder), in = folder + L"\\in",
                       archive = folder + L"\\base.furl";
    make_folders(in);
    std::vector<Input> inputs;
    std::vector<HANDLE> locks;
    for (usize i = 0; i < files.size(); ++i) {
        const std::wstring p = in + L"\\" + std::to_wstring(i) + L".in";
        if (files[i].name.ends_with(L'/'))
            make_folders(p);
        else
            save_file(p, files[i].data);
        if (files[i].locked)
            locks.push_back(CreateFileW(p.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr));
        inputs.push_back({p, files[i].name});
    }
    CreateOptions o;
    o.level = level;
    o.threads = g_options.threads;
    o.password = password;
    const auto made = create(archive, inputs, o);
    for (HANDLE h : locks) CloseHandle(h);
    clear(in);
    if (!made) die("cannot make the archive \"" + name + "\": " + narrow(describe(made.error())), 1);
    auto c = Container::open(archive, password);
    if (!c) die("cannot open the archive \"" + name + "\"", 1);

    Base x{name, {password, {}, {}}, {}};
    for (const Group& g : c->index.groups) {
        auto& payloads = x.model.payloads.emplace_back();
        auto& insides = x.insides.emplace_back(g.blocks.size());
        std::map<Lane, Bytes> streams;
        for (usize b = 0; b < g.blocks.size(); ++b) {
            const Block& k = g.blocks[b];
            const auto r = c->read(g, b);
            if (!r) die("cannot read the archive \"" + name + "\"", 1);
            const Bytes& p = payloads.emplace_back(r->data(), r->data() + k.size);
            ++g_blocks[k.codec];
            if (k.codec == Codec::stored) insides[b] = p;
            if (k.codec == Codec::sorted) insides[b] = unsort_block(p);
            if (k.codec == Codec::quick) {
                const LzPayload z = LzPayload::parse(p, static_cast<usize>(k.content()));
                insides[b] = z.body;
                if (z.packed) {
                    furl::quick::Workspace space;
                    insides[b].resize(static_cast<usize>(k.content()) + kSlack);
                    const Buffer<u8> body = with_slack(z.body);
                    if (!furl::quick::decode(body.data(), z.packed, insides[b].data(),
                                             static_cast<usize>(k.content()), space))
                        die("a good quick block cannot be read", 1);
                    insides[b].resize(static_cast<usize>(k.content()));
                }
            }
            if (k.codec == Codec::dictionary && !unpack_small(p, insides[b]))
                die("a good dictionary cannot be read", 1);
            if (k.codec != Codec::lz) continue;
            Bytes& stream = streams[k.lane];
            const usize at = stream.size(), n = static_cast<usize>(k.content());
            const LzPayload z = LzPayload::parse(p, n);
            stream.resize(at + n + kSlack);
            if (z.packed) {
                lz::Workspace space;
                std::vector<lz::Sequence> copies;
                bool open = false;
                const Buffer<u8> body = with_slack(z.body);
                if (!lz::decode(body.data(), z.packed, stream.data() + at, n, at, copies, open, space))
                    die("a good LZ block cannot be read", 1);
                lz::resolve(stream.data() + at, n, copies);
            } else {
                std::ranges::copy(z.body, stream.begin() + static_cast<std::ptrdiff_t>(at));
            }
            stream.resize(at + n);
            insides[b].assign(stream.begin() + static_cast<std::ptrdiff_t>(at), stream.end());
        }
    }
    x.model.index = std::move(c->index);
    x.model.index.created = 0x01d0000012345678;  // the same on every day
    return x;
}

Item file_item(std::wstring path, u64 start, ByteSpan content) {
    Item f;
    f.path = std::move(path);
    f.start = start;
    f.size = content.size();
    f.checksum = content.empty() ? 0 : hash_bytes(content);
    return f;
}
Block block_of(Codec codec, Lane lane, std::vector<Piece> pieces = {}) {
    Block b;
    b.codec = codec;
    b.lane = lane;
    b.pieces = std::move(pieces);
    return b;
}
// ---- unlikely archives
// ------------------------------------------------------------------------------------------

// Something that create() would never make but that is right: pieces all over the place, blocks that refer to
// each other in every way, copies of copies. It has to come out as the plainest reading of the format says,
// whole or in parts.
class Unlikely {
  public:
    Unlikely(Content& content, Rng& rng) : content_(content), rng_(rng) {}

    Model make() {
        Model m;
        u64 start = rng_() % 2 ? 0 : rng_() % 5000;
        for (u64 n = 1 + rng_() % 2; n; --n) {
            Group g;
            g.start = start;
            m.payloads.emplace_back();
            const Bytes live = add_blocks(g, m.payloads.back());
            const Bytes raw = add_copies(g, live);
            start += raw.size() + rng_() % 3;
            add_files(g, raw, m.index.items);
            m.index.groups.push_back(std::move(g));
        }
        return m;
    }

  private:
    struct Part {
        usize block, piece;
        Bytes raw;
    };

    // Fills blocks with random content. Returns the live bytes of the group.
    Bytes add_blocks(Group& g, std::vector<Bytes>& payloads) {
        std::vector<Part> parts;
        std::array<Bytes, 2> streams;  // of the LZ lanes
        for (u64 n = 1 + rng_() % 12; n; --n) {
            const Bytes data =
                content_.make(static_cast<int>(rng_() % Content::kKinds), 1 + some_size(rng_, 50'000));
            const u64 kind = rng_() % 8;
            if (kind > 5) {
                const QuickBlock x = odd_quick_block(1 + some_size(rng_, 300'000), rng_);
                LzPayload z;
                z.packed = x.coded.size();
                z.body = x.coded;
                payloads.push_back(z.join());
                cut(g, block_of(Codec::quick, static_cast<Lane>(rng_() % kLanes)), x.content, parts);
            } else if (kind == 0) {
                cut(g, block_of(Codec::stored, static_cast<Lane>(rng_() % kLanes)), data, parts);
                payloads.push_back(data);
            } else if (kind == 1) {
                Block b = block_of(Codec::sorted, static_cast<Lane>(rng_() % kLanes));
                const usize first = parts.size();
                cut(g, b, data, parts);
                payloads.push_back(sort_block(transform(g.blocks.back(), parts, first),
                                              static_cast<u32>(1 + rng_() % 20), rng_() % 2));
            } else {
                const bool code = rng_() % 2;
                Bytes& stream = streams[code];
                const usize before = stream.size();
                const auto list = odd_sequences(data.size(), before, rng_, true);
                stream.insert(stream.end(), data.begin(), data.end());
                usize at = before;
                for (const lz::Sequence& s : list) {
                    at += s.literals;
                    for (u32 k = 0; k < s.length; ++k, ++at) stream[at] = stream[at - s.distance];
                }
                const ByteSpan content = ByteSpan(stream).subspan(before);
                LzPayload z;
                if (rng_() % 5) z.body = write_sequences(data, list), z.packed = z.body.size();
                if (!z.packed) z.body.assign(content.begin(), content.end());
                payloads.push_back(z.join());
                cut(g, block_of(Codec::lz, code ? Lane::code : Lane::text), content, parts);
            }
        }
        std::ranges::shuffle(parts, rng_);
        Bytes live;
        for (const Part& p : parts) {
            g.blocks[p.block].pieces[p.piece].offset = live.size();
            live.insert(live.end(), p.raw.begin(), p.raw.end());
        }
        return live;
    }

    // Adds a block whose content is cut into a few pieces.
    void cut(Group& g, Block b, ByteSpan content, std::vector<Part>& parts) {
        for (usize at = 0; at < content.size();) {
            const usize n = rng_() % 3 ? 1 + below(rng_, content.size() - at) : content.size() - at;
            b.pieces.push_back({0, static_cast<u32>(n), static_cast<u32>(n), 0});
            const ByteSpan piece = content.subspan(at, n);
            parts.push_back({g.blocks.size(), b.pieces.size() - 1, {piece.begin(), piece.end()}});
            at += n;
        }
        g.blocks.push_back(std::move(b));
    }

    // What the pieces from `first` on are before the last steps of decoding: turned around, without their
    // repeats.
    Bytes transform(Block& b, const std::vector<Part>& parts, usize first) {
        Bytes text;
        for (usize i = 0; i < b.pieces.size(); ++i) {
            Bytes piece = parts[first + i].raw;
            if (rng_() % 2) {
                b.pieces[i].transform |= kReversed;
                std::ranges::reverse(piece);
            }
            if (rng_() % 2) {
                text::LzpWorkspace space;
                Bytes shorter(text::lzp_bound(piece.size()));
                const Buffer<u8> in = with_slack(piece);
                shorter.resize(text::lzp_encode(in.data(), piece.size(), 32, shorter.data(), space));
                if (shorter.size() < piece.size()) {
                    b.pieces[i].transform |= kRepeats;
                    piece = std::move(shorter);
                }
            }
            b.pieces[i].coded = static_cast<u32>(piece.size());
            text.insert(text.end(), piece.begin(), piece.end());
        }
        return text;
    }

    // Puts copies and holes between the live bytes. Returns all bytes of the group.
    Bytes add_copies(Group& g, const Bytes& live) {
        Bytes raw;
        const usize every = 1 + some_size(rng_, live.size());
        for (usize at = 0; at < live.size() || rng_() % 4;) {
            const usize n = std::min(live.size() - at, 1 + below(rng_, every));
            raw.insert(raw.end(), live.begin() + static_cast<std::ptrdiff_t>(at),
                       live.begin() + static_cast<std::ptrdiff_t>(at + n));
            at += n;
            if (raw.size() > 2'000'000) continue;
            Copy c{raw.size(), raw.size(), 1 + some_size(rng_, 3000)};
            if (rng_() % 10) {  // a hole otherwise
                c.size = std::min<u64>(c.size, raw.size());
                c.from = below(rng_, static_cast<usize>(raw.size() - c.size + 1));
            }
            g.copies.push_back(c);
            raw.resize(raw.size() + static_cast<usize>(c.size));
            if (!c.is_hole()) std::memcpy(raw.data() + c.to, raw.data() + c.from, static_cast<usize>(c.size));
        }
        g.raw_size = raw.size();
        return raw;
    }

    // Files anywhere but over holes. Some bytes belong to nobody.
    void add_files(const Group& g, const Bytes& raw, std::vector<Item>& items) {
        u64 at = 0;
        const auto fill = [&](u64 end) {
            while (at < end) {
                const u64 n = 1 + rng_() % (rng_() % 2 ? end - at : std::min<u64>(end - at, 2000));
                if (rng_() % 8 && items.size() < 60)
                    items.push_back(
                        file_item(L"f" + std::to_wstring(items.size()), g.start + at,
                                  ByteSpan(raw).subspan(static_cast<usize>(at), static_cast<usize>(n))));
                at += n;
            }
        };
        for (const Copy& c : g.copies) {
            if (!c.is_hole()) continue;
            fill(c.to);
            at = c.to + c.size;
        }
        fill(raw.size());
    }

    Content& content_;
    Rng& rng_;
};

// ---- random damage to whole archives
// ----------------------------------------------------------------------------

class Vandal {
  public:
    Vandal(const Base& base, Rng& rng) : base_(base), m_(base.model), rng_(rng) {}

    Bytes work() {
        enum { kLayout, kContent, kIndex, kPlain, kPacked, kHeader, kFile, kStages };
        std::array<int, kStages> times{};
        for (u64 n = 1 + std::min(rng_() % 5, rng_() % 5); n; --n) {
            const u64 x = rng_() % 100;
            constexpr std::array<u64, kStages> kUntil{22, 58, 80, 92, 96, 98, 100};
            ++times[static_cast<usize>(std::ranges::upper_bound(kUntil, x) - kUntil.begin())];
        }
        const auto repeat = [&](int stage, auto&& f) {
            for (int k = 0; k < times[stage]; ++k) f();
        };
        repeat(kLayout, [&] { rearrange(); });
        repeat(kContent, [&] { spoil_content(); });
        Lies lies;
        lies.index = [&](Index& x) { repeat(kIndex, [&] { spoil_index(x); }); };
        lies.plain = [&](Bytes& groups, Bytes& items) {
            repeat(kPlain, [&] {
                const bool first = rng_() % 2;
                note(first ? "index of groups" : "index of files");
                spoil_bytes(first ? groups : items, rng_);
            });
        };
        lies.packed = [&](Bytes& b) { repeat(kPacked, [&] { note("packed index"), spoil_bytes(b, rng_); }); };
        lies.header = [&](Header& h) { repeat(kHeader, [&] { spoil_header(h); }); };
        lies.file = [&](Bytes& b) {
            repeat(kFile, [&] {
                const usize n = rng_() % 2 ? below(rng_, b.size()) : b.size() + below(rng_, 1000);
                note("file of " + number(n) + " bytes instead of " + number(b.size()));
                b.resize(n);
            });
        };
        return write(m_, lies);
    }
    [[nodiscard]] const std::wstring& password() const { return m_.password; }

  private:
    template <class T>
    void odd(const char* what, T& v) {
        const u64 old = static_cast<u64>(v);
        v = static_cast<T>(odd_number(old, rng_));
        note(std::string(what) + " " + number(old) + " -> " + number(static_cast<u64>(v)));
    }
    [[nodiscard]] static std::string place(usize g, usize b) {
        return "block " + std::to_string(g) + "." + std::to_string(b);
    }

    // ---- changes that keep the archive in order, so that it gets further than the first look

    void rearrange() {
        Index& x = m_.index;
        if (x.groups.empty()) return;
        const usize gi = below(rng_, x.groups.size());
        Group& g = x.groups[gi];
        const u64 end = m_.stream_end();
        switch (rng_() % 12) {
            case 0: {  // a stored piece in two
                for (usize b = 0; b < g.blocks.size(); ++b) {
                    auto& pieces = g.blocks[b].pieces;
                    if (g.blocks[b].codec != Codec::stored || pieces.empty()) continue;
                    const usize i = below(rng_, pieces.size());
                    Piece rest = pieces[i];
                    const u32 cut = static_cast<u32>(below(rng_, rest.size + 1));
                    rest.offset += cut;
                    rest.size -= cut;
                    pieces[i].size = cut;
                    pieces.insert(pieces.begin() + static_cast<std::ptrdiff_t>(i) + 1, rest);
                    return note(place(gi, b) + " piece " + number(i) + " cut at " + number(cut));
                }
                break;
            }
            case 1: {  // blocks in another order
                if (g.blocks.size() < 2) break;
                const usize a = below(rng_, g.blocks.size()), b = below(rng_, g.blocks.size());
                std::swap(g.blocks[a], g.blocks[b]);
                std::swap(m_.payloads[gi][a], m_.payloads[gi][b]);
                return note(place(gi, a) + " swapped with " + number(b));
            }
            case 2: {  // pieces that restore nothing
                if (g.blocks.empty()) break;
                const usize b = below(rng_, g.blocks.size());
                auto& pieces = g.blocks[b].pieces;
                for (u64 n = 1 + rng_() % 4; n; --n) {
                    Piece p = pieces.empty() ? Piece{} : any_of(pieces, rng_);
                    if (rng_() % 2) p.offset += p.size;
                    p.size = 0;
                    if (rng_() % 2) p.transform = 0;
                    if (rng_() % 2) p.coded = 0;
                    pieces.insert(
                        pieces.begin() + static_cast<std::ptrdiff_t>(below(rng_, pieces.size() + 1)), p);
                }
                return note(place(gi, b) + " has empty pieces");
            }
            case 3: {  // a file that is a copy of one in the same group
                std::vector<Item> inside;
                for (const Item& f : x.items)
                    if (!f.folder && f.size && f.start >= g.start && f.start + f.size <= g.start + g.raw_size)
                        inside.push_back(f);
                if (inside.empty() || gi + 1 != x.groups.size()) break;
                Item f = any_of(inside, rng_);
                const Copy c{g.raw_size, f.start - g.start, f.size};
                f.path = L"copy of a file " + std::to_wstring(rng_() % 1000);
                f.start = g.start + g.raw_size;
                g.raw_size += f.size;
                g.copies.push_back(c);
                x.items.push_back(f);
                return note("a copy of " + number(c.size) + " bytes from " + number(c.from) +
                            " as a file of its own");
            }
            case 4: {  // a file where nothing is
                Item f;
                f.path = L"hole " + std::to_wstring(rng_() % 1000);
                f.size = 1 + some_size(rng_, 3'000'000);
                f.checksum = rng_();
                f.start = end;
                Group& last = x.groups.back();
                last.copies.push_back({last.raw_size, last.raw_size, f.size});
                last.raw_size += f.size;
                x.items.push_back(f);
                return note("a file over a hole of " + number(f.size) + " bytes");
            }
            case 5: {  // room between the groups, or before the first
                const u64 gap = 1 + some_size(rng_, 1 << 22), from = g.start;
                for (Group& k : x.groups)
                    if (k.start >= from) k.start += gap;
                for (Item& f : x.items)
                    if (f.start >= from && f.size) f.start += gap;
                return note("a gap of " + number(gap) + " before group " + number(gi));
            }
            case 6: {  // the same group once more, with its files
                Group twin = g;
                const u64 from = g.start, raw = g.raw_size;
                twin.start = end;
                m_.payloads.push_back(m_.payloads[gi]);
                std::vector<Item> more;
                for (const Item& f : x.items)
                    if (!f.folder && f.size && f.start >= from && f.start + f.size <= from + raw)
                        more.push_back(f);
                for (Item& f : more) {
                    f.path = L"twins/" + std::to_wstring(gi) + L"/" + f.path;
                    f.start = f.start - from + end;
                }
                x.groups.push_back(std::move(twin));
                x.items.insert(x.items.end(), more.begin(), more.end());
                return note("group " + number(gi) + " again");
            }
            case 7: {  // pieces of one size change places
                std::vector<Piece*> all;
                for (Block& b : g.blocks)
                    for (Piece& p : b.pieces) all.push_back(&p);
                if (all.size() < 2) break;
                Piece &a = *any_of(all, rng_), &b = *any_of(all, rng_);
                note("places " + number(a.offset) + " and " + number(b.offset) + " exchanged");
                if (a.size == b.size) std::swap(a.offset, b.offset);
                return;
            }
            case 8: {  // copies of copies of copies
                if (gi + 1 != x.groups.size() || g.raw_size < 16) break;
                const u64 size = 1 + some_size(rng_, static_cast<usize>(std::min<u64>(g.raw_size, 5000))),
                          n = 1 + rng_() % 300;
                const bool chain = rng_() % 2;
                for (u64 k = 0; k < n; ++k) {
                    const u64 to = g.raw_size;
                    if (size > to) break;
                    g.copies.push_back({to, chain ? to - size : rng_() % (to - size + 1), size});
                    g.raw_size += size;
                }
                Item f;
                f.path = L"many copies";
                f.start = end;
                f.size = m_.stream_end() - end;
                f.checksum = rng_();
                if (f.size) x.items.push_back(f);
                return note(number(n) + (chain ? " chained" : "") + std::string(" copies of ") +
                            number(size) + " bytes");
            }
            case 9: {  // an empty group, or one without content
                Group k;
                k.start = end + rng_() % 3;
                x.groups.push_back(k);
                m_.payloads.emplace_back();
                return note("an empty group");
            }
            case 10: {  // a block that has nothing to do
                Block k;
                k.codec = static_cast<Codec>(rng_() % kCodecs);
                k.lane = static_cast<Lane>(rng_() % kLanes);
                const usize at = below(rng_, g.blocks.size() + 1);
                g.blocks.insert(g.blocks.begin() + static_cast<std::ptrdiff_t>(at), k);
                Bytes payload;
                if (rng_() % 2) spoil_bytes(payload, rng_);
                m_.payloads[gi].insert(m_.payloads[gi].begin() + static_cast<std::ptrdiff_t>(at), payload);
                return note(place(gi, at) + " is new and useless");
            }
            default: {  // a block that claims to be of another kind
                if (g.blocks.empty()) break;
                const usize b = below(rng_, g.blocks.size());
                if (rng_() % 2)
                    g.blocks[b].lane = static_cast<Lane>(rng_() % kLanes);
                else
                    g.blocks[b].codec = static_cast<Codec>(rng_() % kCodecs);
                return note(place(gi, b) + " is called lane " + number(static_cast<u64>(g.blocks[b].lane)) +
                            ", codec " + number(static_cast<u64>(g.blocks[b].codec)));
            }
        }
    }

    // ---- content of blocks

    // The content of a block has another size now: some piece has to take the difference.
    void refit(Block& b, usize size) {
        const u64 now = b.content();
        for (Piece& p : b.pieces) {
            if (!(p.transform & ~kReversed)) continue;
            const i64 coded = static_cast<i64>(p.coded) + static_cast<i64>(size) - static_cast<i64>(now);
            if (coded < 0) continue;
            p.coded = static_cast<u32>(coded);
            return;
        }
    }
    void spoil_content() {
        if (m_.payloads.empty()) return;
        const usize g = below(rng_, m_.payloads.size());
        if (m_.payloads[g].empty()) return;
        const usize b = below(rng_, m_.payloads[g].size());
        Block& k = m_.index.groups[g].blocks[b];
        Bytes& p = m_.payloads[g][b];
        note(place(g, b));
        // Blocks that were moved or added have nothing prepared.
        const bool known = g < base_.insides.size() && b < base_.insides[g].size() &&
                           p == base_.model.payloads[g][b] &&
                           k.codec == base_.model.index.groups[g].blocks[b].codec;
        if (!known || rng_() % 4 == 0) {
            note("payload");
            return spoil_bytes(p, rng_);
        }
        Bytes inside = base_.insides[g][b];
        const auto spoil_inside = [&] {
            for (u64 n = 1 + rng_() % 4; n; --n) spoil_bytes(inside, rng_);
        };
        switch (k.codec) {
            case Codec::stored:
            case Codec::samples:
                return spoil_bytes(p, rng_);
            case Codec::dictionary:
                note("words");
                spoil_inside();
                p = pack_small(inside);
                return;
            case Codec::sorted: {
                note("text");
                if (rng_() % 3 == 0) {  // the escapes in the text and what follows them
                    usize at = 0;
                    const usize which = below(rng_, k.pieces.size());
                    for (usize i = 0; i < which; ++i) at += k.pieces[i].coded;
                    const usize size = k.pieces[which].coded;
                    // pieces that were added before may claim more than there is
                    if (k.pieces[which].transform & kRepeats && size > 8 && at + size <= inside.size())
                        for (u64 n = 1 + rng_() % 8; n; --n) {
                            const usize to = at + 2 + below(rng_, size - 6);
                            note("escape at " + number(to));
                            inside[to] = inside[at];
                            for (usize i = 1; i < 4; ++i) inside[to + i] = static_cast<u8>(rng_());
                        }
                } else {
                    spoil_inside();
                }
                if (inside.empty() || inside.size() > bwt::kMaxBlock) return;
                refit(k, inside.size());
                p = sort_block(inside, static_cast<u32>(1 + rng_() % (rng_() % 2 ? 4 : bwt::kMaxLanes)),
                               rng_() % 2);
                if (rng_() % 8 == 0) note("sorted text"), spoil_bytes(p, rng_);
                return;
            }
            case Codec::quick:
            case Codec::lz: {
                LzPayload z = LzPayload::parse(p, inside.size());
                const bool quick = k.codec == Codec::quick;
                const u64 way = rng_() % 4;
                if (way == 0) {
                    note("LZ data");
                    spoil_bytes(z.body, rng_);
                    if (z.packed) z.packed = z.body.size();
                } else if (way == 1 && !z.sides.empty()) {
                    const usize i = below(rng_, z.sides.size());
                    note("operands " + number(i));
                    for (u64 n = 1 + rng_() % 3; n; --n) spoil_bytes(z.sides[i], rng_);
                } else if (way == 2 && quick) {
                    note("other content, for the quick codec");
                    z.body = odd_quick_block(inside.size(), rng_).coded;
                    if (rng_() % 4) spoil_bytes(z.body, rng_);
                    z.packed = z.body.size();
                } else if (way == 2) {
                    note("LZ sequences");
                    const auto list = odd_sequences(inside.size(), base_before(g, b), rng_);
                    z.body = write_sequences(inside, list);
                    z.packed = z.body.size();
                } else {
                    note("LZ content");
                    spoil_inside();
                    if (inside.empty() || inside.size() > (quick ? furl::quick::kMaxBlock : lz::kMaxBlock))
                        return;
                    refit(k, inside.size());
                    z.packed = 0;
                    z.body = std::move(inside);
                }
                p = z.join();
                return;
            }
        }
        note("codec " + number(static_cast<u64>(k.codec)));
        for (u64 n = 1 + rng_() % 3; n; --n) spoil_bytes(p, rng_);
    }
    // Bytes in front of an LZ block in its lane.
    [[nodiscard]] u64 base_before(usize g, usize b) const {
        u64 n = 0;
        const auto& blocks = m_.index.groups[g].blocks;
        for (usize i = 0; i < b; ++i)
            if (blocks[i].codec == Codec::lz && blocks[i].lane == blocks[b].lane) n += blocks[i].content();
        return n;
    }

    // ---- the index

    void spoil_index(Index& x) {
        const u64 kind = rng_() % 16;
        if (kind < 9 && !x.groups.empty()) {
            const usize gi = below(rng_, x.groups.size());
            Group& g = x.groups[gi];
            note("group " + number(gi));
            if (kind < 5 && !g.blocks.empty()) {
                const usize bi = below(rng_, g.blocks.size());
                Block& b = g.blocks[bi];
                note(place(gi, bi));
                if (b.pieces.empty() || rng_() % 5 == 0) {
                    switch (rng_() % 4) {
                        case 0:
                            return odd("size", b.size);
                        case 1:
                            b.codec = static_cast<Codec>(rng_() % kCodecs);
                            return note("codec " + number(static_cast<u64>(b.codec)));
                        case 2:
                            b.lane = static_cast<Lane>(rng_() % (kLanes + 1));
                            return note("lane " + number(static_cast<u64>(b.lane)));
                        default:
                            g.blocks.erase(g.blocks.begin() + static_cast<std::ptrdiff_t>(bi));
                            return note("removed");
                    }
                }
                const usize pi = below(rng_, b.pieces.size());
                Piece& p = b.pieces[pi];
                note("piece " + number(pi));
                switch (rng_() % 9) {
                    case 8:
                        if (!(p.transform & kNarrow)) p.transform = kNarrow | (p.transform & kWords);
                        return odd("narrow", p.narrow);
                    case 0:
                        return odd("offset", p.offset);
                    case 1:
                        return odd("size", p.size);
                    case 2:
                    case 3:
                        return odd("coded", p.coded);
                    case 4:
                        p.transform ^= static_cast<u8>(1u << rng_() % 5);
                        return note("transform " + number(p.transform));
                    case 5:
                        b.pieces.push_back(p);
                        return note("twice");
                    case 6:
                        b.pieces.erase(b.pieces.begin() + static_cast<std::ptrdiff_t>(pi));
                        return note("removed");
                    default: {
                        // from one to the other, the sum stays
                        Piece& q = any_of(b.pieces, rng_);
                        const u32 n = static_cast<u32>(below(rng_, std::min(p.coded, u32{100}) + 1));
                        p.coded -= n;
                        q.coded += n;
                        return note(number(n) + " bytes go to another piece");
                    }
                }
            }
            if (kind < 7 && !g.copies.empty()) {
                const usize i = below(rng_, g.copies.size());
                Copy& c = g.copies[i];
                note("copy " + number(i));
                switch (rng_() % 6) {
                    case 0:
                        return odd("to", c.to);
                    case 1:
                        return odd("from", c.from);
                    case 2:
                        return odd("size", c.size);
                    case 3:
                        g.copies.push_back(c);
                        return note("twice");
                    case 4:
                        c.from = c.to;
                        return note("is a hole");
                    default:
                        if (c.to >= c.size) c.from = rng_() % (c.to - c.size + 1);
                        return note("from " + number(c.from));
                }
            }
            switch (rng_() % 5) {
                case 0:
                    return odd("start", g.start);
                case 1:
                    return odd("raw size", g.raw_size);
                case 2:
                    return odd("at", g.at);
                case 3:
                    return odd("size", g.size);
                default:
                    g.copies.insert(
                        g.copies.begin() + static_cast<std::ptrdiff_t>(below(rng_, g.copies.size() + 1)),
                        Copy{rng_() % (g.raw_size + 1), 0, rng_() % 3});
                    return note("a new copy");
            }
        }
        if (x.items.empty()) return;
        const usize i = below(rng_, x.items.size());
        Item& f = x.items[i];
        note("item " + number(i));
        switch (rng_() % 10) {
            case 0:
                return odd("size", f.size);
            case 1:
                return odd("start", f.start);
            case 2:
                return odd("time", f.modified);
            case 3:
                f.attributes = static_cast<u32>(rng_());
                return note("attributes " + number(f.attributes));
            case 4:
                f.folder = !f.folder;
                return note("folder or not");
            case 5:
                x.items.push_back(f);
                return note("twice");
            case 6:
                x.items.erase(x.items.begin() + static_cast<std::ptrdiff_t>(i));
                return note("removed");
            default:
                f.path = odd_name(f.path, any_of(x.items, rng_).path, rng_);
                return note("name " + narrow(f.path));
        }
    }

  public:
    static std::wstring odd_name(std::wstring s, const std::wstring& other, Rng& rng) {
        // clang-format off
        static const std::wstring kParts[] = {
            L"..", L".", L"", L"...", L"\\", L"C:", L"C:\\", L"\\\\?\\C:\\", L"con", L"NUL", L"nul.txt", L"COM1", L"lpt9.log", L"aux ", L"a.", L"b ",
            L"x:stream", L"x::$DATA", L"\x202egpj.log", L"\xd800", L"\xdc00z", L"a\x01", L"*", L"?", L"$MFT", L"PROGRA~1", L"\xff0e\xff0e", L"\x2215",
            L"COM\x00b9", std::wstring(255, L'n'), std::wstring(300, L'm'), std::wstring(1, L'\0')};
        // clang-format on
        const auto part = [&] { return kParts[below(rng, std::size(kParts))]; };
        switch (rng() % 8) {
            case 0:
                return part();
            case 1:
                return part() + L"/" + s;
            case 2:
                return s + L"/" + part();
            case 3:
                return s + part();
            case 4:
                return other;
            case 5:
                for (wchar_t& c : s = other) c = c >= 'a' && c <= 'z' ? static_cast<wchar_t>(c - 32) : c;
                return s;
            case 6:
                return other + L"/" + s;
            default: {
                std::wstring deep;
                for (u64 n = rng() % 200; n; --n) deep += L"deep folder/";
                return deep + s;
            }
        }
    }

  private:
    void spoil_header(Header& h) {
        note("header");
        switch (rng_() % 5) {
            case 0:
                return odd("index at", h.index_at);
            case 1:
                return odd("index size", h.index_size);
            case 2:
                return odd("index check", h.index_check);
            case 3:
                h.encrypted = !h.encrypted;
                return note("encrypted or not");
            default:
                h.salt[0] ^= 1;
                return note("salt");
        }
    }

    const Base& base_;
    Model m_;
    Rng& rng_;
};

// ---- a system that fails
// ----------------------------------------------------------------------------------------

// The calls of this program into the system go through a table that the loader fills in. Here they are led
// through functions that fail on demand, as with a bad disk, a lost connection or too little memory, and
// single pages of mapped files cannot be read or written.
extern "C" {
extern decltype(&ReadFile) __imp_ReadFile;
extern decltype(&WriteFile) __imp_WriteFile;
extern decltype(&CreateFileW) __imp_CreateFileW;
extern decltype(&CreateFileMappingW) __imp_CreateFileMappingW;
extern decltype(&MapViewOfFile) __imp_MapViewOfFile;
extern decltype(&GetFileSizeEx) __imp_GetFileSizeEx;
extern decltype(&SetFileInformationByHandle) __imp_SetFileInformationByHandle;
extern decltype(&MoveFileExW) __imp_MoveFileExW;
extern decltype(&CreateDirectoryW) __imp_CreateDirectoryW;
extern decltype(&GetOverlappedResult) __imp_GetOverlappedResult;
extern decltype(&CreateThread) __imp_CreateThread;
extern decltype(&FindNextFileW) __imp_FindNextFileW;
extern decltype(&GetProcAddress) __imp_GetProcAddress;
}
class Faults {
  public:
    std::atomic<i64> count{0}, fails_at{-1};  // calls
    std::atomic<const char*> what{""};        // has failed
    std::atomic<i64> pages{0}, bad_page{-1};  // of the mappings since the count began, one after the other
    std::atomic<int> page_errors{0};
    std::atomic<DWORD> access{FILE_MAP_READ};  // which mappings: for reading or for writing

    void install() {
        if (std::exchange(installed_, true)) return;
        lead<0>(__imp_ReadFile, "ReadFile", FALSE, ERROR_CRC);
        lead<1>(__imp_WriteFile, "WriteFile", FALSE, ERROR_CRC);
        lead<2>(__imp_CreateFileW, "CreateFile", INVALID_HANDLE_VALUE, ERROR_SHARING_VIOLATION);
        lead<3>(__imp_CreateFileMappingW, "CreateFileMapping", nullptr, ERROR_NOT_ENOUGH_MEMORY);
        map_ = __imp_MapViewOfFile;
        redirect(__imp_MapViewOfFile, &Faults::map);
        lead<4>(__imp_GetFileSizeEx, "GetFileSizeEx", FALSE, ERROR_NOT_READY);
        lead<5>(__imp_SetFileInformationByHandle, "SetFileInformationByHandle", FALSE, ERROR_DISK_FULL);
        lead<6>(__imp_MoveFileExW, "MoveFileEx", FALSE, ERROR_ACCESS_DENIED);
        lead<7>(__imp_CreateDirectoryW, "CreateDirectory", FALSE, ERROR_ACCESS_DENIED);
        lead<8>(__imp_GetOverlappedResult, "GetOverlappedResult", FALSE, ERROR_CRC);
        lead<9>(__imp_CreateThread, "CreateThread", nullptr, ERROR_NOT_ENOUGH_MEMORY);
        lead<10>(__imp_FindNextFileW, "FindNextFile", FALSE, ERROR_CRC);
        find_ = __imp_GetProcAddress;
        redirect(__imp_GetProcAddress, &Faults::find);
        AddVectoredExceptionHandler(1, as_page_error);
    }
    void begin(i64 call, i64 page) {
        what = "";
        count = pages = page_errors = 0;
        fails_at = call;
        bad_page = page;
        at_ = nullptr;
    }
    void end() { fails_at = bad_page = -1; }

  private:
    bool hit(const char* name) {
        if (count.fetch_add(1) != fails_at) return false;
        what = name;
        return true;
    }
    template <class F>
    static void redirect(F& slot, F to) {
        DWORD old = 0;
        VirtualProtect(&slot, sizeof slot, PAGE_READWRITE, &old);
        slot = to;
    }
    template <int Id, class R, class... A>
    static void lead(R(WINAPI*& slot)(A...), const char* name, std::type_identity_t<R> failure, DWORD error) {
        static R(WINAPI * original)(A...);
        static const char* own_name;
        static R result;
        static DWORD code;
        original = slot, own_name = name, result = failure, code = error;
        redirect(
            slot, +[](A... a) -> R {
                if (!self().hit(own_name)) return original(a...);
                SetLastError(code);
                return result;
            });
    }
    static LPVOID WINAPI map(HANDLE h, DWORD how, DWORD high, DWORD low, SIZE_T size) {
        Faults& f = self();
        if (f.hit("MapViewOfFile")) return SetLastError(ERROR_NOT_ENOUGH_MEMORY), nullptr;
        return f.spoil(map_(h, how, high, low, size), how);
    }
    // Some functions are only there on newer systems, so the program asks for them by name: the one that maps
    // files that are being made in several parts, and the one that finds a place for those.
    using Map3 = void*(WINAPI*)(HANDLE, HANDLE, void*, ULONG64, SIZE_T, ULONG, ULONG, void*, ULONG);
    using Alloc2 = void*(WINAPI*)(HANDLE, void*, SIZE_T, ULONG, ULONG, void*, ULONG);
    static FARPROC WINAPI find(HMODULE library, LPCSTR name) {
        const FARPROC there = find_(library, name);
        if (!there || reinterpret_cast<ULONG_PTR>(name) < 65536) return there;
        const std::string_view what = name;
        if (what == "MapViewOfFile3") {
            map3_ = reinterpret_cast<Map3>(reinterpret_cast<void*>(there));
            return reinterpret_cast<FARPROC>(reinterpret_cast<void*>(&Faults::map3));
        }
        if (what == "VirtualAlloc2") {
            alloc2_ = reinterpret_cast<Alloc2>(reinterpret_cast<void*>(there));
            return reinterpret_cast<FARPROC>(reinterpret_cast<void*>(&Faults::alloc2));
        }
        return there;
    }
    static void* WINAPI map3(HANDLE h, HANDLE process, void* base, ULONG64 at, SIZE_T size, ULONG type,
                             ULONG protect, void* more, ULONG count) {
        Faults& f = self();
        if (f.hit("MapViewOfFile3")) return SetLastError(ERROR_NOT_ENOUGH_MEMORY), nullptr;
        return f.spoil(map3_(h, process, base, at, size, type, protect, more, count), FILE_MAP_WRITE);
    }
    static void* WINAPI alloc2(HANDLE process, void* base, SIZE_T size, ULONG type, ULONG protect, void* more,
                               ULONG count) {
        if (self().hit("VirtualAlloc2")) return SetLastError(ERROR_NOT_ENOUGH_MEMORY), nullptr;
        return alloc2_(process, base, size, type, protect, more, count);
    }
    // Makes a page of a view unusable if it is the one that should be.
    void* spoil(void* view, DWORD how) {
        Faults& f = *this;
        u8* const p = static_cast<u8*>(view);
        if (!p || how != f.access) return p;
        MEMORY_BASIC_INFORMATION m{};
        VirtualQuery(p, &m, sizeof m);
        const i64 n = static_cast<i64>(m.RegionSize / 4096), at = f.bad_page - f.pages.fetch_add(n);
        DWORD old = 0;
        if (f.bad_page >= 0 && at >= 0 && at < n && VirtualProtect(p + at * 4096, 4096, PAGE_NOACCESS, &old))
            f.at_ = p + at * 4096;
        return p;
    }
    // What the system says when a page of a mapped file cannot be read or written.
    static LONG CALLBACK as_page_error(EXCEPTION_POINTERS* e) {
        EXCEPTION_RECORD& r = *e->ExceptionRecord;
        const u8* const bad = self().at_;
        const u8* const at = reinterpret_cast<const u8*>(r.ExceptionInformation[1]);
        if (r.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && bad && at >= bad && at < bad + 4096) {
            r.ExceptionCode = EXCEPTION_IN_PAGE_ERROR;
            r.NumberParameters = 3;
            r.ExceptionInformation[2] = 0xC000009C;  // STATUS_DEVICE_DATA_ERROR
            ++self().page_errors;
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
    static Faults& self();

    bool installed_ = false;
    std::atomic<u8*> at_{nullptr};
    static inline decltype(&MapViewOfFile) map_ = nullptr;
    static inline decltype(&GetProcAddress) find_ = nullptr;
    static inline Map3 map3_ = nullptr;
    static inline Alloc2 alloc2_ = nullptr;
} g_faults;
Faults& Faults::self() {
    return g_faults;
}

// ---- using an archive
// -------------------------------------------------------------------------------------------

struct Expected {
    bool refused = false;    // must not be called good: by open() or else by test() and extract()
    bool good = false;       // must be read without complaint
    bool all_steps = false;  // use every function, not only some
};

// Treats all disks for a while like those where files must not be mapped into memory: reading and writing go
// other ways.
class Unmapped {
  public:
    explicit Unmapped(bool really) {
        if (really) note("nothing mapped");
        io::never_map(really);
    }
    ~Unmapped() { io::never_map(false); }
    Unmapped(const Unmapped&) = delete;
    Unmapped& operator=(const Unmapped&) = delete;
};

// Everything that happens to one archive takes place in here:
//   box\a.furl  the archive      box\out  where it is extracted      box\cwd  the current folder, which stays
//   empty
class Box {
  public:
    Box() : root_(literal(g_options.folder) + L"\\box") {
        clear(root_);  // an earlier run may have ended suddenly
        for (const wchar_t* sub : {L"\\out", L"\\cwd", L"\\more"}) make_folders(root_ + sub);
        save_file(root_ + L"\\more\\added.txt", Bytes(5000, 'x'));
        SetCurrentDirectoryW((g_options.folder / "box" / "cwd").c_str());
    }
    [[nodiscard]] std::wstring archive() const { return root_ + L"\\a.furl"; }
    [[nodiscard]] std::wstring out() const { return root_ + L"\\out"; }
    [[nodiscard]] std::wstring more() const { return root_ + L"\\more"; }  // beside it

    void try_everything(ByteSpan file, const std::wstring& password, Rng& rng, Expected expected = {}) {
        save_file(archive(), file);
        g_watch->begin();
        use(password, rng, expected);
        g_watch->end();
        clear(out());
        // nothing beside the folder that was named, and nothing in the current one
        list(root_, [&](const std::wstring& leaf, const WIN32_FIND_DATAW&) {
            check(leaf == L"a.furl" || leaf == L"out" || leaf == L"cwd" || leaf == L"more",
                  "wrote \"" + narrow(leaf) + "\" beside the folder");
        });
        list(root_ + L"\\cwd", [&](const std::wstring& leaf, const WIN32_FIND_DATAW&) {
            fail("wrote \"" + narrow(leaf) + "\" to the current folder");
        });
    }

  private:
    // Reasons that make sense for a bad archive. Too little memory or a failing disk mean that something was
    // not checked.
    static bool sensible(const Error& e) {
        return e.code == Errc::corrupt || e.code == Errc::cancelled || e.code == Errc::ok;
    }
    template <class T>
    static void judge(const char* what, const Result<T>& r) {
        ++g_tally[std::string(what) + (r                                   ? " succeeds"
                                       : r.error().code == Errc::cancelled ? " is cancelled"
                                                                           : " fails")];
        note(r ? "ok" : narrow(describe(r.error())));
        if (r) return;
        ++g_checks;
        if (!sensible(r.error())) fail(std::string(what) + " fails with " + narrow(describe(r.error())));
    }

    void use(const std::wstring& password, Rng& rng, Expected expected) {
        const Unmapped unmapped(rng() % 3 == 0);
        auto opened = call("open", [&] { return Archive::open(archive(), password); });
        ++g_tally[opened ? "open succeeds" : "open fails"];
        if (!opened) {
            note(narrow(describe(opened.error())));
            const Errc e = opened.error().code;
            check(e == Errc::corrupt || e == Errc::not_an_archive || e == Errc::unsupported_version ||
                      e == Errc::password_required || e == Errc::wrong_password || e == Errc::ok,
                  "open fails with " + narrow(describe(opened.error())));
            check(!expected.good, "a good archive is refused");
            return;
        }
        Archive& a = **opened;
        const auto entries = a.entries();
        const u64 total = a.info().bytes_unpacked;
        // what claims to be big is only looked at for a moment
        const bool big = total > (u64{300} << 20) || entries.size() > 20000;
        std::stop_source stop;
        std::jthread timer;
        const auto stop_after = [&](std::chrono::microseconds t) {
            timer = std::jthread([t, &stop](const std::stop_token& give_up) {
                std::mutex m;
                std::condition_variable_any sleep;
                std::unique_lock lock(m);
                sleep.wait_for(lock, give_up, t, [] { return false; });
                if (!give_up.stop_requested()) stop.request_stop();
            });
        };
        if (big)
            stop_after(std::chrono::seconds(2));
        else if (rng() % 12 == 0)
            stop_after(std::chrono::microseconds(rng() % 5000));

        const auto tested = call("test", [&] { return a.test({}, stop.get_token()); });
        judge("test", tested);
        check(!(expected.refused && tested), "test succeeds, though content is missing or wrong");
        check(!(expected.good && !tested && tested.error().code != Errc::cancelled),
              "test fails for a good archive");
        const bool good = tested.has_value();
        if (big) return;

        bool in_the_way = false;  // files of the first time when extracting for the second
        if (expected.all_steps || rng() % 3) {
            extract(a, {}, rng, stop.get_token(), good, expected, false);
            in_the_way = rng() % 3 == 0;
            if (!in_the_way) clear(out());
        }
        if (entries.empty()) return;
        std::set<u32> some;
        for (u64 n = 1 + rng() % 4; n; --n) some.insert(static_cast<u32>(rng() % entries.size()));
        const std::vector<u32> which(some.begin(), some.end());
        if (expected.all_steps || rng() % 3) extract(a, which, rng, {}, good, {}, in_the_way);
        if (expected.all_steps)
            for (u32 e = 0; e < std::min<usize>(entries.size(), 10); ++e) some.insert(e);
        for (u32 e : some)
            if (expected.all_steps || rng() % 3 == 0) read(a, e, rng, good);
        opened->reset();  // Windows does not replace files that are open
        if (rng() % 8 == 0) update(password, good, rng);
    }

    void read(Archive& a, u32 e, Rng& rng, bool good) {
        const Entry& entry = a.entries()[e];
        if (entry.kind != EntryKind::file) return;
        const auto all = call("read", [&] { return a.read(e); });
        judge("read", all);
        check(all || !good, "read fails for \"" + narrow(entry.path) + "\", though the test succeeded");
        if (all)
            check(matches(entry, {reinterpret_cast<const u8*>(all->data()), all->size()}),
                  "read returns something wrong for \"" + narrow(entry.path) + "\"");
        const u64 limit = rng() % (entry.size + 2);
        const auto part = call("read a part", [&] { return a.read(e, limit); });
        judge("read a part", part);
        if (part)
            check(part->size() == std::min(entry.size, limit), "read returns another size than asked for");
        if (part && all && !part->empty())
            check(std::equal(part->begin(), part->end(), all->begin()),
                  "read returns another beginning than the whole");
    }

    static bool matches(const Entry& e, ByteSpan data) {
        return data.size() == e.size && (data.empty() || hash_bytes(data) == e.checksum);
    }

    void extract(Archive& a, const std::vector<u32>& which, Rng& rng, std::stop_token stop, bool good,
                 Expected expected, bool in_the_way) {
        ExtractOptions o;
        o.threads = g_options.threads;
        o.restore_attributes = rng() % 2;
        if (rng() % 2)
            o.on_conflict = [&](const ConflictInfo& c) {
                check(c.incoming != nullptr, "a conflict without a file");
                return static_cast<Conflict>(rng() % 3);
            };
        const auto r = call(which.empty() ? "extract" : "extract some",
                            [&] { return a.extract(which, out(), o, {}, stop); });
        judge("extract", r);
        check(!(expected.refused && r && r->skipped.empty()),
              "extract succeeds, though content is missing or wrong");
        check(!(expected.good && !r && r.error().code != Errc::cancelled),
              "extract fails for a good archive");
        check(!(good && !r && r.error().code == Errc::corrupt),
              "extract calls corrupt what the test did not");
        if (r) compare(a, which, *r, in_the_way);
    }

    // What was extracted with success must be there and must be what the checksums say.
    void compare(const Archive& a, const std::vector<u32>& which, const Stats& stats, bool in_the_way) {
        const auto entries = a.entries();
        std::vector<char> on(entries.size(), which.empty());
        for (u32 e : which) {
            on[e] = 1;
            if (entries[e].kind == EntryKind::folder)
                for (usize i = 0; i < entries.size(); ++i)
                    if (entries[i].path.starts_with(entries[e].path + L"/")) on[i] = 1;
        }
        std::set<std::wstring> skipped;
        for (const Skipped& s : stats.skipped) skipped.insert(io::lower(s.path.native()));
        // names that Windows keeps as they are and that nobody else has, not even as a folder or in a file
        // from before
        std::map<std::wstring, int> users;
        for (usize i = 0; i < entries.size(); ++i) {
            if (!on[i] && !in_the_way) continue;
            const std::wstring p = io::lower(entries[i].path);
            users[p] += entries[i].kind == EntryKind::file ? 100 : 1;
            for (usize k = p.find(L'/'); k != p.npos; k = p.find(L'/', k + 1)) ++users[p.substr(0, k)];
        }
        std::map<std::wstring, Found> there;
        look(out(), L"", there);
        usize files = 0;
        for (const auto& [name, f] : there) files += !f.folder;
        usize wanted = 0;
        const bool others_change =
            std::ranges::any_of(entries, [](const Entry& e) { return !is_plain(e.path); });
        for (usize i = 0; i < entries.size(); ++i) {
            const Entry& e = entries[i];
            if (!on[i] || e.kind != EntryKind::file) continue;
            ++wanted;
            if (!is_plain(e.path) || users[io::lower(e.path)] != 100) continue;
            if (others_change && e.path.contains(L'_')) continue;  // which is what others may be called now
            std::wstring p = out() + L"\\" + e.path;
            std::ranges::replace(p, L'/', L'\\');
            if (skipped.contains(io::lower(p)) || skipped.contains(io::lower(p.substr(4)))) continue;
            const auto data = load_file(p);
            if (check(data.has_value(),
                      "\"" + narrow(e.path) + "\" was extracted with success but is not there"))
                check(matches(e, *data),
                      "\"" + narrow(e.path) + "\" was extracted with success but is wrong");
        }
        check(in_the_way || files <= wanted, "more files than asked for");
    }
    static bool is_plain(std::wstring_view path) {
        if (path.size() > 30000) return false;
        for (usize i = 0; i <= path.size();) {
            const usize j = std::min(path.find(L'/', i), path.size());
            const std::wstring part = io::lower(std::wstring(path.substr(i, j - i)));
            if (part.size() > 255 || part.ends_with(L'.') || part.ends_with(L' ')) return false;
            const std::wstring stem = part.substr(0, part.find(L'.'));
            for (const wchar_t* bad : {L"con", L"prn", L"aux", L"nul", L"com", L"lpt"})
                if (stem.starts_with(bad)) return false;
            i = j + 1;
        }
        return true;
    }

    void update(const std::wstring& password, bool good, Rng& rng) {
        UpdateRequest u;
        u.add.push_back({root_ + L"\\more\\added.txt", rng() % 2 ? L"added.txt" : L"new/folder/added.txt"});
        if (rng() % 2) u.remove.push_back(L"docs");
        CreateOptions o;
        o.level = Level::fast;
        o.threads = g_options.threads;
        o.password = password;
        const auto r = call("update", [&] { return furl::update(archive(), u, o); });
        judge("update", r);
        if (!r) return;
        const auto again = call("open after update", [&] { return Archive::open(archive(), password); });
        if (!check(again.has_value(), "an archive cannot be opened after a successful update")) return;
        if (!good) return;
        const auto tested = call("test after update", [&] { return (*again)->test(); });
        check(tested.has_value(), "a good archive is damaged after an update");
    }

    std::wstring root_;
};

std::string how_to_repeat(const char* stage, u64 i) {
    return std::format("fuzz_test --seed {} --only {} --case {}", g_options.seed, stage, i);
}
u64 mix(u64 a, u64 b) {
    return (a ^ (b + 0x9E3779B97F4A7C15ull)) * 0xD6E8FEB86659FD93ull ^ a >> 29;
}

// Runs case(i) for i = from, from + 1, ... until the time is up, or only the case that was asked for.
template <class F>
void run_cases(const char* stage, u64 salt, double seconds, F&& one) {
    const auto start = Clock::now();
    u64 n = 0;
    for (u64 i = g_options.one.value_or(g_options.from);; ++i) {
        Rng rng(mix(mix(g_options.seed, salt), i));
        g_story.begin(how_to_repeat(stage, i));
        one(rng);
        ++n;
        if (g_options.one || seconds_since(start) >= seconds) break;
    }
    std::printf("%-9s %llu cases, %.1f s\n", stage, static_cast<unsigned long long>(n), seconds_since(start));
    std::fflush(stdout);
}

// ---- attacks by hand
// --------------------------------------------------------------------------------------------

struct Attack {
    Model model;
    Lies lies;
    Expected expected;
};

Bytes pattern(usize n) {
    Bytes b(n);
    for (usize i = 0; i < n; ++i) b[i] = static_cast<u8>("furl "[i % 5] + i / 500 % 3);
    return b;
}
// One group with one stored file: something to build on.
Model one_file(usize size) {
    Model m;
    const Bytes content = pattern(size);
    Group g;
    g.raw_size = size;
    if (size)
        g.blocks.push_back(
            block_of(Codec::stored, Lane::stored, {{0, static_cast<u32>(size), static_cast<u32>(size), 0}}));
    m.index.groups.push_back(std::move(g));
    m.payloads.emplace_back();
    if (size) m.payloads[0].push_back(content);
    m.index.items.push_back(file_item(L"file", 0, content));
    return m;
}
// The payload of an LZ block that holds one byte many times over, as few sequences or as many as there can
// be.
Bytes long_run(usize n, bool in_steps) {
    std::vector<lz::Sequence> list;
    if (!in_steps)
        list = {{1, static_cast<u32>(n - 1), 1}, {0, 0, 0}};
    else {
        list.assign(n / 2, {0, 2, 1});
        list.front().literals = 2;
        list.back() = {0, 0, 0};
    }
    LzPayload z;
    z.body = write_sequences(Bytes(n, 'a'), list);
    z.packed = z.body.size();
    return z.join();
}

Attack no_index() {
    Attack a{one_file(100), {}, {.refused = true}};
    a.lies.packed = [](Bytes& b) { b.clear(); };
    return a;
}
Attack empty_halves() {
    Attack a{one_file(100), {}, {.refused = true}};
    a.lies.packed = [](Bytes& b) { b.assign(4, 0); };
    return a;
}
Attack no_dictionary() {
    Attack a{one_file(100), {}, {.refused = true}};
    Group& g = a.model.index.groups[0];
    g.blocks.insert(g.blocks.begin(), block_of(Codec::dictionary, Lane::text));
    a.model.payloads[0].insert(a.model.payloads[0].begin(), Bytes{});
    // somebody has to want it
    g.blocks.push_back(block_of(Codec::lz, Lane::text, {{100, 5, 5, kWords}}));
    a.model.payloads[0].push_back({0, 'h', 'e', 'l', 'l', 'o'});
    g.raw_size += 5;
    a.model.index.items.push_back(file_item(L"words", 100, Bytes{'h', 'e', 'l', 'l', 'o'}));
    return a;
}
// Every block claims as many pieces as there are bytes left.
Attack countless_pieces() {
    Attack a{one_file(100), {}, {.refused = true}};
    a.lies.plain = [](Bytes& groups, Bytes&) {
        constexpr usize kBlocks = 2000, kLeft = 6'000'000;
        ByteWriter w;
        w.byte(2);
        w.fixed64(0);
        w.number(0);
        for (u64 v : {1, 0, 100, 64, 0}) w.number(v);  // one group: start, raw size, position, size
        w.number(kBlocks);
        for (usize i = 0; i < kBlocks; ++i)
            w.byte(static_cast<u32>(Codec::sorted) | static_cast<u32>(Lane::text) << 4);
        for (usize i = 0; i < 5 * kBlocks; ++i) w.byte(0);  // sizes, checksums
        for (usize i = 0; i < kBlocks; ++i) w.number(kLeft);
        w.data().resize(w.size() + kLeft + 100);
        groups = std::move(w.data());
    };
    return a;
}
// Folders whose names are as long as can be and differ in the last character only: a few bytes each in the
// index.
Attack long_paths() {
    Attack a{one_file(100), {}, {}};
    // written by hand, or this process would need as much memory as the engine
    a.lies.plain = [](Bytes&, Bytes& items) {
        ByteWriter w;
        constexpr u32 kItems = 60'000, kLength = 31'999;
        w.number(kItems);
        for (u32 i = 0; i < kItems; ++i) {
            w.number(i ? kLength - 1 : 0);
            w.number(i ? 1 : kLength);
        }
        Bytes text(kLength, 'a');
        for (u32 i = 1; i < kItems; ++i) text.push_back(static_cast<u8>('a' + i % 26));
        w.sized(text);
        for (u32 i = 0; i < kItems; ++i) w.number(1);
        for (u32 i = 0; i < kItems; ++i) w.number(0);
        items = std::move(w.data());
    };
    return a;
}
// Pieces of a single byte that take a whole block before the last transform.
Attack swollen(Codec codec, usize blocks) {
    Attack a{one_file(0), {}, {}};
    const usize n = codec == Codec::sorted ? bwt::kMaxBlock : lz::kMaxBlock;
    Bytes payload = codec == Codec::sorted ? sort_block(Bytes(n, 'a'), 1, true) : long_run(n, false);
    if (codec == Codec::lz) payload.push_back(0);  // no operands
    Group& g = a.model.index.groups[0];
    g.raw_size = blocks;
    for (usize i = 0; i < blocks; ++i) {
        const u8 transform = codec == Codec::sorted ? kRepeats : kCode;
        g.blocks.push_back(block_of(codec, codec == Codec::sorted ? Lane::text : Lane::code,
                                    {{i, 1, static_cast<u32>(n), transform}}));
        a.model.payloads[0].push_back(payload);
    }
    a.model.index.items[0].size = blocks;
    return a;
}
Attack hole_as_file(usize size) {
    Attack a{one_file(3 << 20), {}, {.refused = true}};
    // the end of the file is where the hole is
    Group& g = a.model.index.groups[0];
    g.copies.push_back({g.raw_size, g.raw_size, size});
    g.raw_size += size;
    a.model.index.items[0].size += size;
    return a;
}
Attack gap_as_file() {
    Attack a{one_file(1000), {}, {.refused = true}};
    Group g;
    g.start = 2000;
    a.model.index.groups.push_back(g);
    a.model.payloads.emplace_back();
    a.model.index.items.push_back(file_item(L"gap", 1000, pattern(1000)));
    return a;
}
Attack lane_nobody_reads() {
    Attack a{one_file(1000), {}, {.refused = true}};
    Block& b = a.model.index.groups[0].blocks[0];
    b.codec = Codec::lz;
    b.lane = Lane::table;
    a.model.payloads[0][0] = long_run(1000, false);
    return a;
}
Attack petabyte() {
    Attack a{one_file(1000), {}, {.refused = true}};
    Group g;
    g.start = u64{1} << 50;
    a.model.index.groups.push_back(g);
    a.model.payloads.emplace_back();
    a.model.index.items[0].size = g.start;
    return a;
}
Attack four_gigabytes() {
    Attack a{one_file(100), {}, {}};
    Group& g = a.model.index.groups[0];
    g.copies.push_back({100, 100, (u64{1} << 32) - 100});
    g.raw_size = u64{1} << 32;
    return a;
}
// Copies of two bytes whose source is a place where very many copies of nothing are.
Attack copies_of_nothing() {
    Attack a{one_file(1000), {}, {}};
    Group& g = a.model.index.groups[0];
    for (int i = 0; i < 1'000'000; ++i) g.copies.push_back({1000, 999, 0});
    for (u64 i = 0; i < 1'000'000; ++i) g.copies.push_back({1000 + 2 * i, 999, 2});
    g.copies[1'000'000].size = 1;  // the first one has only one byte in front of it
    for (u64 i = 1; i < 1'000'000; ++i) g.copies[1'000'000 + i].to -= 1;
    g.raw_size = g.copies.back().to + 2;
    a.model.index.items[0].size = g.raw_size;
    return a;
}
// Many dictionaries, and very many pieces to be asked whether they need one.
Attack useless_dictionaries() {
    Attack a{one_file(1000), {}, {}};
    Group& g = a.model.index.groups[0];
    for (int i = 0; i < 300'000; ++i) g.blocks.push_back(block_of(Codec::dictionary, Lane::text));
    a.model.payloads[0].resize(g.blocks.size());
    g.blocks[0].pieces.resize(1'500'000, Piece{1000, 0, 0, 0});
    g.blocks[0].pieces[0] = {0, 1000, 1000, 0};
    return a;
}
// A good archive with two files: the second one is made of many small parts of the first.
Attack scattered_copies() {
    constexpr usize kCopies = 60'000, kSize = 128;
    Attack a{one_file(0), {}, {.good = true, .all_steps = true}};
    Rng rng(1);
    Bytes raw(kCopies * 2 * kSize);
    for (u8& b : raw) b = static_cast<u8>(rng());
    const usize first = raw.size();
    std::vector<usize> order(kCopies);
    for (usize i = 0; i < kCopies; ++i) order[i] = i;
    std::ranges::shuffle(order, rng);
    Group& g = a.model.index.groups[0];
    for (usize i : order) {
        g.copies.push_back({raw.size(), i * 2 * kSize, kSize});
        raw.resize(raw.size() + kSize);
        std::memcpy(raw.data() + raw.size() - kSize, raw.data() + i * 2 * kSize, kSize);
    }
    g.raw_size = raw.size();
    g.blocks.push_back(
        block_of(Codec::stored, Lane::stored, {{0, static_cast<u32>(first), static_cast<u32>(first), 0}}));
    a.model.payloads[0].push_back({raw.begin(), raw.begin() + static_cast<std::ptrdiff_t>(first)});
    a.model.index.items = {file_item(L"first", 0, ByteSpan(raw).first(first)),
                           file_item(L"second", first, ByteSpan(raw).subspan(first))};
    return a;
}
// An LZ block full of short copies from two others, between which there are very many that add nothing to the
// lane: what they restore comes from tables alone, and no file needs it.
Attack empty_blocks() {
    constexpr u32 kEmpty = 300'000, kSize = 1 << 20;
    Attack a{one_file(0), {}, {.good = true, .all_steps = true}};
    Group& g = a.model.index.groups[0];
    const Bytes content(kSize, 'a');
    a.model.index.items.clear();
    const auto add = [&](const wchar_t* name, const Bytes& payload) {
        g.blocks.push_back(block_of(Codec::lz, Lane::code, {{g.raw_size, kSize, kSize, 0}}));
        a.model.payloads[0].push_back(payload);
        a.model.index.items.push_back(file_item(name, g.raw_size, content));
        g.raw_size += kSize;
    };
    add(L"a", long_run(kSize, false));
    for (u32 i = 0; i < kEmpty; ++i)
        g.blocks.push_back(block_of(Codec::lz, Lane::code, {{g.raw_size++, 1, 0, kCode}}));
    a.model.payloads[0].resize(1 + kEmpty);
    add(L"b", long_run(kSize, false));
    std::vector<lz::Sequence>
        list;  // each copy takes the last byte of the first block and the first of the second
    for (u32 at = 0; at < kSize; at += 2) list.push_back({0, 2, kSize + at + 1});
    list.push_back({0, 0, 0});
    LzPayload z;
    z.body = write_sequences(content, list);
    z.packed = z.body.size();
    add(L"c", z.join());
    return a;
}
// A good archive of a quarter gigabyte that has as many sequences as fit.
Attack countless_sequences() {
    constexpr usize kBlocks = 64;
    Attack a{one_file(0), {}, {.good = true}};
    const Bytes payload = long_run(lz::kMaxBlock, true);
    Group& g = a.model.index.groups[0];
    for (usize i = 0; i < kBlocks; ++i) {
        g.blocks.push_back(
            block_of(Codec::lz, Lane::code, {{i * lz::kMaxBlock, lz::kMaxBlock, lz::kMaxBlock, 0}}));
        a.model.payloads[0].push_back(payload);
    }
    g.raw_size = kBlocks * lz::kMaxBlock;
    a.model.index.items = {file_item(L"a", 0, Bytes(g.raw_size, 'a'))};
    return a;
}
// Groups that are one big piece each: every thread that ever restores one keeps memory for it.
Attack big_pieces() {
    constexpr usize kSize = usize{256} << 20;
    constexpr u32 kShortest = 2040, kMost = kShortest + (54u << 12) + 4095;
    Bytes text{
        0, kShortest / 8};  // escape and shortest repeat, sixteen bytes, then the longest repeats there are
    text.insert(text.end(), 16, 'a');
    usize at = 16;
    for (; at + kMost <= kSize; at += kMost) text.insert(text.end(), {0, 255, 63, 63});
    for (; at + kShortest + 199 <= kSize; at += kShortest + 199) text.insert(text.end(), {0, 200});
    text.insert(text.end(), kSize - at, 'a');
    Attack a{one_file(0), {}, {}};
    a.model.index = {};
    a.model.payloads.clear();
    const Bytes payload = sort_block(text, 1, true);
    for (u64 i = 0; i < 40; ++i) {
        Group g;
        g.start = i * kSize;
        g.raw_size = kSize;
        g.blocks.push_back(
            block_of(Codec::sorted, Lane::text, {{0, kSize, static_cast<u32>(text.size()), kRepeats}}));
        a.model.index.groups.push_back(std::move(g));
        a.model.payloads.push_back({payload});
    }
    const u64 sum = hash_bytes(Bytes(kSize, 'a'));
    for (u64 i = 0; i < 40; ++i) {
        Item f;
        f.path = std::to_wstring(i);
        f.start = i * kSize;
        f.size = kSize;
        f.checksum = sum;
        a.model.index.items.push_back(std::move(f));
    }
    return a;
}
// Unlocking this takes minutes, if anybody tries.
Attack slow_password() {
    Attack a{one_file(100), {}, {}};
    a.model.password = L"x";
    a.lies.header = [](Header& h) { h.rounds = 100'000'000; };
    return a;
}

// Goes through all of an archive that is too big to be extracted.
void only_test(Box& box, ByteSpan file) {
    note("archive of " + number(file.size()) + " bytes");
    save_file(box.archive(), file);
    g_watch->begin();
    if (const auto opened = call("open", [&] { return Archive::open(box.archive()); })) {
        const auto r = call("test", [&] { return (*opened)->test(); });
        note(r ? "ok" : narrow(describe(r.error())));
        check(r.has_value() || r.error().code == Errc::corrupt,
              "test fails with " + (r ? "" : narrow(describe(r.error()))));
    }
    g_watch->end();
}
// Names that mean something else to Windows, or lead elsewhere.
void attack_names(Box& box, Rng& rng) {
    // clang-format off
    static const std::wstring kNames[] = {
        L"../up", L"a/../../up", L"..", L".", L"/up", L"//up", L"a//b", L"a/", L"..\\up", L"\\up", L"C:up", L"C:/up", L"C:\\up", L"\\\\?\\C:\\up",
        L"\\\\.\\pipe\\up", L"//localhost/c$/up", L"... ", L".. ", L" ..", L"..\x00a0", L". .", L"a/.. /b", L"a/.. ./b", L"...", L"a/.../b",
        L"\xff0e\xff0e/up", L"\xff0e\xff0e\xff0f\xff0e\xff0e/up", L"\x2024\x2024/up", L"..\x2215up", L"file:stream", L"file::$DATA", L":up",
        L"file:Zone.Identifier", L"con", L"CON", L"nul", L"NUL.txt", L"nul .txt", L"aux", L"prn.tar.gz", L"com1", L"COM\x00b9", L"com\x00b2.txt",
        L"lpt9", L"conin$", L"CONOUT$", L"clock$", L"con /x", L"nul/x", L"trailing.", L"trailing ", L"trailing. . .", L"a ./b", L"a./b.",
        L"tab\there", L"line\nend", std::wstring(L"zero\0byte", 9), L"a*b", L"a?b", L"a|b", L"a<b", L"a>b", L"a\"b", L"\x202egpj.log", L"\xd800",
        L"\xdc00\xd800", L"\xfffe", L"\xffff", L"$MFT", L"desktop.ini", L"LONGNA~1.TXT", std::wstring(255, L'x'), std::wstring(256, L'x'),
        std::wstring(32'000, L'x'), std::wstring(250, L'x') + L"/" + std::wstring(250, L'y')};
    static const std::pair<std::wstring, std::wstring> kTwins[] = {
        {L"x", L"x"}, {L"x", L"X"}, {L"x", L"x/y"}, {L"x/y", L"x"}, {L"X/y", L"x"}, {L"x.", L"x_"}, {L"x /y", L"x_/y"}};
    // clang-format on
    std::wstring deep;
    for (int i = 0; i < 200; ++i) deep += L"folder " + std::to_wstring(i) + L"/";
    std::vector<std::wstring> names(std::begin(kNames), std::end(kNames));
    names.push_back(deep + L"at the bottom");
    const std::string story = g_story.text();
    const auto start = Clock::now();
    if (g_options.quick)
        std::ranges::shuffle(names, rng);  // it only gets to some of them, others with every seed
    for (const std::wstring& n : names)
        for (bool folder : {false, true}) {
            if (enough(start, 0.8)) break;
            g_story.begin(story + "; \"" + narrow(n) + (folder ? "\", a folder" : "\""));
            Model m = one_file(300);
            Item& f = m.index.items[0];
            f.path = n;
            if (folder) f = Item{n, true, 0, 0, 0, 0, 0};
            box.try_everything(write(m), {}, rng, {.all_steps = true});
        }
    // whatever create() accepts, open() has to accept as well: a single bad name must not make everything
    // unreadable
    for (const std::wstring& n : names) {
        if (enough(start, 1.1)) break;
        g_story.begin(story + "; creating \"" + narrow(n) + "\"");
        const Input inputs[] = {{box.more() + L"\\added.txt", L"good"}, {box.more() + L"\\added.txt", n}};
        if (!call("create", [&] { return furl::create(box.archive(), inputs); })) continue;
        const auto a = call("open", [&] { return Archive::open(box.archive()); });
        check(a.has_value(), "create makes an archive that cannot be opened");
    }
    // the same place more than once: as files, as folders, in other letters
    for (const auto& [a, b] : kTwins) {
        g_story.begin(story + "; \"" + narrow(a) + "\" and \"" + narrow(b) + "\"");
        Model m = one_file(300);
        Model more = one_file(400);
        more.index.groups[0].start = 300;
        m.index.items[0].path = a;
        m.index.items.push_back(more.index.items[0]);
        m.index.items[1].path = b;
        m.index.items[1].start = 300;
        m.index.groups.push_back(more.index.groups[0]);
        m.payloads.push_back(more.payloads[0]);
        box.try_everything(write(m), {}, rng, {.all_steps = true});
    }
}

// A file that is replaced may have another name elsewhere, or lead there. What it is there must stay as it
// was.
void attack_links(Box& box, Rng&) {
    Model m = one_file(300);
    save_file(box.archive(), write(m));
    const std::wstring link = box.out() + L"\\file", there = box.more() + L"\\precious";
    const Bytes precious(100, 'p');
    for (const char* kind : {"hard", "symbolic"}) {
        save_file(there, precious);
        const bool made = *kind == 'h' ? CreateHardLinkW(link.c_str(), there.c_str(), nullptr)
                                       : CreateSymbolicLinkW(link.c_str(), there.substr(4).c_str(),
                                                             SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE);
        note(std::string(kind) + (made ? " link" : " link is not possible here"));
        if (!made) continue;
        const auto a = call("open", [&] { return Archive::open(box.archive()); });
        if (!a) continue;
        const auto r = call("extract", [&] { return (*a)->extract({}, box.out()); });
        check(r && r->skipped.empty(), "a link in the way keeps a file from being extracted");
        check(load_file(there) == precious, "extracting changes a file outside through a link");
        clear(box.out());
    }
    DeleteFileW(there.c_str());
}

// Files from an archive that came from the internet carry the same mark, whatever the archive looks like.
void attack_web_mark(Box& box, Rng&) {
    const std::string plain =
        "[ZoneTransfer]\r\nZoneId=3\r\nReferrerUrl=https://example.com/\r\nHostUrl=https://example.com/";
    const auto is_marked = [](const std::wstring& path) {
        const auto b = load_file(path + L":Zone.Identifier");
        return b && std::string_view(reinterpret_cast<const char*>(b->data()), b->size()).find("ZoneId=3") !=
                        std::string_view::npos;
    };
    const auto marked = [&](const std::wstring& name) { return is_marked(box.out() + L"\\" + name); };
    const std::string story = g_story.text();
    for (usize length : {usize{0}, usize{10}, usize{3900}, usize{4096}, usize{10'000}}) {
        g_story.begin(story + "; with an address of " + number(length) + " letters");
        Model m = one_file(300);
        m.index.items.push_back(file_item(L"empty", 0, {}));
        save_file(box.archive(), write(m));
        const std::string mark = plain + std::string(length, 'a') + "\r\n";
        save_file(box.archive() + L":Zone.Identifier",
                  {reinterpret_cast<const u8*>(mark.data()), mark.size()});
        const auto a = call("open", [&] { return Archive::open(box.archive()); });
        if (!check(a.has_value(), "the archive opens")) continue;
        const auto r = call("extract", [&] { return (*a)->extract({}, box.out()); });
        check(r.has_value(), "extract succeeds");
        check(marked(L"file"), "a file from the internet has lost its mark");
        check(marked(L"empty"), "an empty file from the internet has lost its mark");
        clear(box.out());
    }
    for (Attack a : {hole_as_file(100), gap_as_file(), lane_nobody_reads()}) {
        g_story.begin(story + "; content that is not there");
        save_file(box.archive(), write(a.model));
        save_file(box.archive() + L":Zone.Identifier",
                  {reinterpret_cast<const u8*>(plain.data()), plain.size()});
        if (const auto opened = call("open", [&] { return Archive::open(box.archive()); })) {
            static_cast<void>(call("extract", [&] { return (*opened)->extract({}, box.out()); }));
            list(box.out(), [&](const std::wstring& leaf, const WIN32_FIND_DATAW&) {
                check(marked(leaf), "\"" + narrow(leaf) + "\" is there without a mark");
            });
        }
        clear(box.out());
    }
    // changing the archive must not wash it clean
    g_story.begin(story + "; after an update");
    Model m = one_file(300);
    save_file(box.archive(), write(m));
    save_file(box.archive() + L":Zone.Identifier", {reinterpret_cast<const u8*>(plain.data()), plain.size()});
    UpdateRequest u;
    u.comment = L"new";
    const auto r = call("update", [&] { return furl::update(box.archive(), u); });
    check(r.has_value(), "update succeeds");
    check(is_marked(box.archive()), "the archive has lost its mark in an update");
    DeleteFileW(box.archive().c_str());
}

// Fills memory with junk that the next one gets who asks for about as much: nobody may rely on it being
// empty.
void leave_junk(usize n) {
    memory::trim();
    Buffer<u8> junk(n);
    std::memset(junk.data(), 0xdd, n);
}

// Files that cannot be read leave holes behind. All others have to come out again, even if they repeat what
// was to be where the holes are. And when an archive is brought up to date, the old version of such a file
// has to stay.
void attack_unreadable(Box& box, Rng& rng) {
    Content c(rng);
    const std::wstring in = box.more() + L"\\in";
    const std::string story = g_story.text();
    const auto start = Clock::now();
    for (int round = 0; round < 100 && !enough(start, 1); ++round) {
        g_story.begin(story + "; round " + number(static_cast<u64>(round)));
        make_folders(in);
        std::vector<Bytes> parts(
            1, Bytes(1 + some_size(rng, 100'000)));  // zeros, like what a hole is filled with
        for (int i = 0; i < 4; ++i)
            parts.push_back(c.make(static_cast<int>(rng() % Content::kKinds), 1 + some_size(rng, 300'000)));
        if (round % 5 == 0) parts.push_back(c.make(Content::random, 5'000'000));  // read in several slices
        std::vector<Bytes> files(3 + rng() % 8);
        std::vector<HANDLE> locks;
        usize closed = 0, total = 0;
        const auto put = [&](usize i) {
            files[i].clear();
            for (u64 k = 1 + rng() % 4; k; --k) {
                const Bytes& p = any_of(parts, rng);
                const usize from = rng() % 3 ? 0 : below(rng, p.size());
                files[i].insert(files[i].end(), p.begin() + static_cast<std::ptrdiff_t>(from), p.end());
            }
            total += files[i].size();
            const std::wstring path = in + L"\\" + std::to_wstring(i);
            save_file(path, files[i]);
            const u64 lock = rng() % 5;  // nobody else may open it, or read a part of it
            if (lock > 1) return;
            const HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, lock ? FILE_SHARE_READ : 0, nullptr,
                                         OPEN_EXISTING, 0, nullptr);
            OVERLAPPED at{};
            at.Offset = static_cast<DWORD>(below(rng, files[i].size()));
            if (lock) LockFileEx(f, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 100, 0, &at);
            closed += !lock;
            locks.push_back(f);
        };
        const auto unlock = [&] {
            for (HANDLE f : locks) CloseHandle(f);
            locks.clear();
            closed = 0;
        };
        // What the archive has, by the numbers that are the names; nothing if it is not in order.
        const auto content = [&] {
            std::optional<std::map<usize, Bytes>> there;
            const auto a = call("open", [&] { return Archive::open(box.archive()); });
            if (!check(a.has_value(), "the archive cannot be opened")) return there;
            leave_junk(total + kSlack);
            const auto tested = call("test", [&] { return (*a)->test(); });
            if (!check(tested.has_value(), "files are damaged because others could not be read"))
                return there;
            there.emplace();
            for (u32 e = 0; e < (*a)->entries().size(); ++e) {
                const Entry& entry = (*a)->entries()[e];
                if (entry.kind != EntryKind::file) continue;
                leave_junk(total + kSlack);
                const auto r = call("read", [&] { return (*a)->read(e); });
                if (!check(r.has_value(), "a file cannot be read")) continue;
                const u8* const p = reinterpret_cast<const u8*>(r->data());
                (*there)[std::stoul(entry.path.substr(3))] = {p, p + r->size()};  // without "in/"
            }
            return there;
        };
        CreateOptions o;
        o.level = rng() % 2 ? Level::fast : Level::balanced;
        o.threads = g_options.threads;
        const Input input{in, L"in"};
        for (usize i = 0; i < files.size(); ++i) put(i);
        // Locked parts of big files only matter on disks where files are not mapped into memory.
        note(number(files.size()) + " files, " + number(locks.size()) + " of them locked");
        const auto made = [&] {
            const Unmapped unmapped(rng() % 2);
            return call("create", [&] { return furl::create(box.archive(), {&input, 1}, o); });
        }();
        if (!check(made.has_value(), "create fails because of files that cannot be read: " +
                                         (made ? "" : narrow(describe(made.error()))))) {
            unlock();
            continue;
        }
        check(made->skipped.size() >= closed && made->skipped.size() <= locks.size(),
              number(made->skipped.size()) + " files are left out");
        unlock();
        const auto before = content();
        if (!before) continue;
        for (const auto& [i, b] : *before)
            check(b == files[i], "file " + number(i) + " comes back as something else");
        check(before->size() + made->skipped.size() == files.size(),
              "files are neither there nor reported as left out");

        for (usize i = 0; i < files.size(); ++i)
            if (rng() % 2) put(i);
        note("newer versions, " + number(locks.size()) + " of them locked");
        UpdateRequest u;
        u.add.push_back(input);
        const auto updated = call("update", [&] { return furl::update(box.archive(), u, o); });
        unlock();
        clear(in);
        const auto after = content();
        if (!after) continue;
        for (const auto& [i, b] : *before) {
            const auto now = after->find(i);
            if (!check(now != after->end(), "an update has lost file " + number(i))) continue;
            if (now->second == files[i]) continue;
            check(now->second == b, "file " + number(i) + " is neither the old one nor the new one");
            check(!updated || !updated->skipped.empty(), "an old version stays without a word");
        }
        if (updated)
            check(after->size() + updated->skipped.size() >= files.size(),
                  "new files are missing without a word");
        else
            check(*after == *before, "an update that failed has changed something");
    }
    clear(in);
}

// Other programs write to files while they are packed. What gets into the archive is a matter of luck, but it
// has to be what its checksum says.
void attack_busy_files(Box& box, Rng& rng) {
    const std::wstring in = box.more() + L"\\in";
    make_folders(in);
    Content c(rng);
    const Bytes data = c.make(Content::table, 6'000'000);
    for (const wchar_t* name : {L"\\changing", L"\\shrinking", L"\\growing", L"\\coming and going"})
        save_file(in + name, data);
    std::jthread writer([&, r = Rng(rng())](const std::stop_token& stop) mutable {
        constexpr DWORD kAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        const auto open = [&](const wchar_t* name, DWORD how) {
            return CreateFileW((in + name).c_str(), GENERIC_WRITE, kAll, nullptr, how, 0, nullptr);
        };
        const auto put = [&](HANDLE f, usize at, usize n) {
            OVERLAPPED o{};
            o.Offset = static_cast<DWORD>(at);
            DWORD done = 0;
            WriteFile(f, data.data() + below(r, data.size() - n), static_cast<DWORD>(n), &done, &o);
        };
        const HANDLE changing = open(L"\\changing", OPEN_EXISTING),
                     shrinking = open(L"\\shrinking", OPEN_EXISTING),
                     growing = open(L"\\growing", OPEN_EXISTING);
        usize size = data.size();
        for (u64 n = 0; !stop.stop_requested(); ++n) {
            put(changing, below(r, data.size() - 512), 512);
            if (n % 256 == 0) {  // cut off somewhere, then as long as before
                FILE_END_OF_FILE_INFO end{};
                end.EndOfFile.QuadPart = static_cast<LONGLONG>(below(r, data.size()));
                SetFileInformationByHandle(shrinking, FileEndOfFileInfo, &end, sizeof end);
                put(shrinking, data.size() - 100'000, 100'000);
            }
            if (n % 16 == 0 && size < 4 * data.size()) put(growing, size, 1000), size += 1000;
            if (n % 4096 == 0) {
                DeleteFileW((in + L"\\coming and going").c_str());
                if (const HANDLE f = open(L"\\coming and going", CREATE_NEW); f != INVALID_HANDLE_VALUE)
                    put(f, 0, 1'000'000), CloseHandle(f);
            }
        }
        for (HANDLE f : {changing, shrinking, growing}) CloseHandle(f);
    });
    const std::string story = g_story.text();
    const auto start = Clock::now();
    for (int round = 0; seconds_since(start) < 8 && !enough(start, 0.7); ++round) {
        g_story.begin(story + "; round " + number(static_cast<u64>(round)));
        CreateOptions o;
        o.level = Level::fast;
        o.threads = g_options.threads;
        const Input input{in, L"in"};
        const auto made = [&] {
            const Unmapped unmapped(round % 2);
            return call("create", [&] { return furl::create(box.archive(), {&input, 1}, o); });
        }();
        if (!check(made.has_value(),
                   "create fails because files change: " + (made ? "" : narrow(describe(made.error())))))
            continue;
        const auto a = call("open", [&] { return Archive::open(box.archive()); });
        if (!check(a.has_value(), "create makes an archive that cannot be opened")) continue;
        const auto tested = call("test", [&] { return (*a)->test(); });
        check(tested.has_value(), "a file that changed while it was packed is damaged in the archive: " +
                                      (tested ? "" : narrow(describe(tested.error()))));
    }
    writer.request_stop();
    writer.join();
    clear(in);
}

// Content that makes sorting and the search for repeats work hard.
Bytes hard_content(usize n, Rng& rng) {
    const u8 first = rng() % 2 ? u8{'a'} : static_cast<u8>(rng());
    const u64 letters = 1 + rng() % (rng() % 2 ? 4 : 256);
    const auto letter = [&] { return static_cast<u8>(first + rng() % letters); };
    Bytes b;
    switch (rng() % 8) {
        case 0: {  // a period
            const usize p = 1 + some_size(rng, n);
            while (b.size() < n) b.push_back(b.size() < p ? letter() : b[b.size() - p]);
            break;
        }
        case 1: {  // the words of Fibonacci
            Bytes before{letter()};
            b = {before[0], letter()};
            while (b.size() < n) {
                Bytes next = b;
                next.insert(next.end(), before.begin(), before.end());
                before = std::exchange(b, std::move(next));
            }
            break;
        }
        case 2: {  // the sequence of Thue and Morse
            const u8 two[] = {letter(), letter()};
            while (b.size() < n) b.push_back(two[std::popcount(b.size()) & 1]);
            break;
        }
        case 3: {  // runs that get longer and longer
            const usize step = rng() % 20;
            for (usize k = 1; b.size() < n; k += step) b.insert(b.end(), k, letter()), b.push_back(letter());
            break;
        }
        case 4: {  // a few blocks in any order
            std::vector<Bytes> blocks(1 + rng() % 20, Bytes(1 + some_size(rng, 100'000)));
            for (Bytes& x : blocks) std::ranges::generate(x, letter);
            while (b.size() < n) {
                const Bytes& x = any_of(blocks, rng);
                b.insert(b.end(), x.begin(), x.end());
            }
            break;
        }
        case 5:  // the same forwards and backwards
            while (b.size() < n) b.push_back(b.size() <= n / 2 ? letter() : b[n - b.size()]);
            break;
        case 6:  // counting
            for (u32 i = static_cast<u32>(rng()); b.size() < n; ++i)
                for (int k = 0; k < 4; ++k)
                    b.push_back(static_cast<u8>(i >> (letters & 1 ? 8 * k : 24 - 8 * k)));
            break;
        default:
            while (b.size() < n) b.push_back(letter());
    }
    b.resize(n);
    if (rng() % 2)
        for (u64 k = rng() % 1000; k; --k) b[below(rng, n)] = letter();
    return b;
}
void attack_packer(Box& box, Rng& rng) {
    const std::wstring in = box.more() + L"\\in";
    const std::string story = g_story.text();
    const auto start = Clock::now();
    double longest = 0;
    for (int round = 0; round < 100 && !enough(start, 0.8); ++round) {
        g_story.begin(story + "; round " + number(static_cast<u64>(round)));
        make_folders(in);
        std::vector<Bytes> files(1 + rng() % 3);
        for (usize i = 0; i < files.size(); ++i) {
            files[i] = hard_content(1 + some_size(rng, 5'000'000), rng);
            save_file(in + L"\\" + std::to_wstring(i) + (rng() % 2 ? L".txt" : L".bin"), files[i]);
        }
        CreateOptions o;
        o.level = static_cast<Level>(rng() % 4);
        choose_way(rng());
        o.threads = static_cast<unsigned>(1 + rng() % 12);
        const Input input{in, L"in"};
        g_watch->begin();
        const auto begin = Clock::now();
        const auto made = call("create", [&] { return furl::create(box.archive(), {&input, 1}, o); });
        longest = std::max(longest, seconds_since(begin));
        g_watch->end();
        clear(in);
        const auto a = call("open", [&] { return Archive::open(box.archive()); });
        if (!check(made && a, "cannot be packed")) continue;
        check((*a)->test().has_value(), "is damaged after packing");
        for (u32 e = 0; e < (*a)->entries().size(); ++e) {
            const Entry& entry = (*a)->entries()[e];
            if (entry.kind != EntryKind::file) continue;
            const auto r = (*a)->read(e);
            check(r && std::ranges::equal(ByteSpan(reinterpret_cast<const u8*>(r->data()), r->size()),
                                          files[std::stoul(entry.path.substr(3))]),
                  "comes back as something else");
        }
    }
    std::printf("  packing took %.1f seconds at most\n", longest);
}

// Memory runs out in one place or another. The engine may give up, but it has to say so, and to end. Most of
// its memory comes from elsewhere unless it is built with FURL_PLAIN_MEMORY.
void attack_allocations(Box& box, Rng& rng) {
    Content c(rng);
    Model m = one_file(100);
    Group& g = m.index.groups[0];
    // enough sorted blocks for teams of threads to go round their places more than once, and something of the
    // rest
    const Bytes text = c.make(Content::prose, 1'000'000), program = c.make(Content::program, 1'000'000);
    const auto add = [&](Codec codec, Lane lane, const Bytes& content, const Bytes& payload) {
        const u32 n = static_cast<u32>(content.size());
        g.blocks.push_back(block_of(codec, lane, {{g.raw_size, n, n, 0}}));
        m.payloads[0].push_back(payload);
        m.index.items.push_back(file_item(std::to_wstring(g.blocks.size()), g.raw_size, content));
        g.raw_size += n;
    };
    const Bytes sorted = sort_block(text, 64, true), matched = [&] {
        LzPayload z;
        z.body = program;
        return z.join();
    }();
    for (int i = 0; i < 16; ++i) add(Codec::sorted, Lane::text, text, sorted);
    for (int i = 0; i < 4; ++i) add(Codec::lz, Lane::code, program, matched);
    const Bytes file = write(m);
    save_file(box.archive(), file);
    auto opened = Archive::open(box.archive());
    if (!check(opened.has_value(), "the archive opens")) return;
    const std::string story = g_story.text();
    const auto attempt = [&](const char* what, int times, auto&& f) {
        // first see how many there are, then let some of them fail
        g_allocations.count = 0;
        static_cast<void>(f());
        const i64 all = g_allocations.count;
        if (!all) return;  // AddressSanitizer has allocations of its own
        const auto start = Clock::now();
        for (int i = 0; i < times && !enough(start, 0.12); ++i) {
            const i64 which = static_cast<i64>(rng() % static_cast<u64>(all));
            g_story.begin(story + "; " + what + ", allocation " + number(static_cast<u64>(which)) + " of " +
                          number(static_cast<u64>(all)) + " fails");
            g_watch->begin();
            Errc result = Errc::ok;
            bool thrown = false;
            g_allocations.count = 0;
            g_allocations.fails_at = which;
            try {
                result = f();
            } catch (...) {
                thrown = true;
            }
            g_allocations.fails_at = -1;
            g_watch->end();
            check(!thrown, "an exception gets out");
            // some are only for better speed, and a few happen where the system reports another reason
            check(result == Errc::ok || result == Errc::out_of_memory || result == Errc::io,
                  "calls the archive bad: reason " + number(static_cast<u64>(result)));
            ++g_tally[std::string("allocation fails, ") + what +
                      (result == Errc::ok ? ": succeeds" : ": gives up")];
        }
    };
    const auto code = [](const auto& r) { return r ? Errc::ok : r.error().code; };
    const fs::path path = box.archive(), out = box.out();
    attempt("open", 400, [&] { return code(Archive::open(path)); });
    attempt("test", 400, [&] { return code((*opened)->test()); });
    attempt("read", 400, [&] { return code((*opened)->read(3)); });
    ExtractOptions o;
    o.threads = g_options.threads;
    attempt("extract", 400, [&] { return code((*opened)->extract({}, out, o)); });

    // packing, with something for every lane
    const std::wstring in = box.more() + L"\\in";
    const fs::path made =
        box.more() + L"\\made.furl";  // not from a string in the calls below, whose allocation could fail
    make_folders(in);
    const auto put = [&](const wchar_t* name, int kind) { save_file(in + name, c.make(kind, 1'200'000)); };
    put(L"\\book.txt", Content::prose), put(L"\\log.txt", Content::source), put(L"\\table", Content::table),
        put(L"\\lib.dll", Content::program);
    put(L"\\copies", Content::repeats), put(L"\\song.wav", Content::sound), put(L"\\noise", Content::random);
    put(L"\\photo", Content::dense);
    const Input input{in, L"in"};
    CreateOptions p;
    p.threads = g_options.threads;
    const auto pack = [&] {
        if (const auto r = furl::create(made, {&input, 1}, p); !r) return r.error().code;
        const auto a = Archive::open(made);
        return a ? code((*a)->test()) : a.error().code;
    };
    p.level = Level::fast;
    attempt("create, fast", 100, pack);
    p.level = Level::balanced;
    attempt("create", 100, pack);
    choose_way(1);
    attempt("create from large files", 100, pack);
    choose_way(2);
    attempt("create with much text", 100, pack);
    choose_way(0);
    list(box.more(), [&](const std::wstring& leaf, const WIN32_FIND_DATAW&) {
        check(!leaf.ends_with(L".tmp"), "a temporary file stays behind");
    });
    clear(in);
    DeleteFileW(made.c_str());
    print_tally();
}

// One call into the system fails, or one page of a mapped file. Whatever claims to have worked must be right,
// and everything has to come to an end.
void attack_system(Box& box, Rng& rng, bool alone) {
    Content c(rng);
    const std::wstring in = box.more() + L"\\in";
    const fs::path made = box.more() + L"\\made.furl", out = box.out();
    make_folders(in + L"\\deep\\er");
    std::map<std::wstring, Bytes> files;
    const auto put = [&](std::wstring name, int kind, usize n) {
        const Bytes& b = files[L"in/" + name] = c.make(kind, n);
        std::ranges::replace(name, L'/', L'\\');
        save_file(in + L"\\" + name, b);
    };
    put(L"book.txt", Content::prose, 900'000), put(L"log.txt", Content::source, 500'000),
        put(L"table", Content::table, 400'000);
    put(L"lib.dll", Content::program, 700'000), put(L"deep/song.wav", Content::sound, 300'000),
        put(L"deep/noise", Content::random, 300'000), put(L"photo", Content::dense, 700'000);
    for (int i = 0; i < 12; ++i) put(L"deep/er/" + std::to_wstring(i), Content::prose, some_size(rng, 5000));
    if (alone) {
        // One big file, which is packed from where it lies and extracted into its place, in several parts.
        // Some of it repeats what came long before.
        Bytes all;
        while (all.size() < 9'000'000)
            for (const auto& [name, b] : files) all.insert(all.end(), b.begin(), b.end());
        clear(in);
        files.clear();
        save_file(in + L"\\all", files[L"in/all"] = std::move(all));
    }
    const Input input{in, L"in"};
    ExtractOptions x;
    x.threads = g_options.threads;
    const std::string story = g_story.text();
    const auto start = Clock::now();
    for (int round = 0; round < (g_options.quick ? 1000 : 4) && !enough(start, 0.7); ++round) {
        CreateOptions o;
        o.level = round % 2 ? Level::balanced : Level::fast;
        o.threads = g_options.threads;
        const bool unmapped = round % 4 > 1;
        choose_way((round + round / 2) % 2 ? 2 : 0);
        if (!check(furl::create(made, {&input, 1}, o).has_value(), "create")) return;
        std::unique_ptr<Archive> archive;
        std::vector<Skipped> skipped;
        const auto code = [](const auto& r) { return r ? Errc::ok : r.error().code; };
        // what an archive says it has must be there, and what it does not have must have been reported
        const auto is_right = [&] {
            const auto a = Archive::open(made);
            if (!a || !(*a)->test()) return false;
            usize there = 0;
            for (u32 e = 0; e < (*a)->entries().size(); ++e) {
                const Entry& entry = (*a)->entries()[e];
                if (entry.kind != EntryKind::file) continue;
                ++there;
                if (entry.size != files[entry.path].size() ||
                    (entry.size && entry.checksum != hash_bytes(files[entry.path])))
                    return false;
            }
            return there == files.size() || !skipped.empty();
        };
        const auto extracted = [&] {
            const auto plain = [](std::wstring p) {
                std::ranges::replace(p, L'/', L'\\');
                return io::lower(p.starts_with(L"\\\\?\\") ? p.substr(4) : p);
            };
            for (const Entry& entry : archive->entries()) {
                if (entry.kind != EntryKind::file) continue;
                const std::wstring p = box.out() + L"\\" + entry.path;
                // reported as left out, itself or a folder it lies in
                if (std::ranges::any_of(skipped, [&](const Skipped& x) {
                        return plain(p).starts_with(plain(x.path.native()));
                    }))
                    continue;
                std::wstring there = p;
                std::ranges::replace(there, L'/', L'\\');
                if (load_file(there) != files[entry.path]) return false;
            }
            return true;
        };
        const auto attempt = [&](const char* what, int times, DWORD access, const std::function<Errc()>& f,
                                 const std::function<bool()>& right) {
            const Unmapped off(unmapped && !access);
            g_faults.access = access ? access : FILE_MAP_READ;
            g_faults.begin(-1, -1);
            static_cast<void>(f());
            const i64 calls = g_faults.count, pages = g_faults.pages;
            const auto begin = Clock::now();
            for (int i = 0; i < times && !enough(begin, 0.07); ++i) {
                clear(box.out());
                const i64 which =
                    static_cast<i64>(rng() % static_cast<u64>(std::max<i64>(1, access ? pages : calls)));
                g_story.begin(story + "; level " + number(static_cast<u64>(o.level)) +
                              (unmapped && !access ? ", nothing mapped" : "") + "; " + what + ", " +
                              (access ? "page " : "call ") + number(static_cast<u64>(which)) + " fails");
                skipped.clear();
                g_watch->begin();
                g_faults.begin(access ? -1 : which, access ? which : -1);
                Errc r = Errc::ok;
                bool thrown = false;
                try {
                    r = f();
                } catch (...) {
                    thrown = true;
                }
                const std::string failed = access ? "page" : g_faults.what.load();
                const bool touched = !access || g_faults.page_errors;
                g_faults.end();
                g_watch->end();
                note(failed);
                check(!thrown, "an exception gets out");
                check(r != Errc::corrupt && r != Errc::not_an_archive,
                      "calls the archive bad when the system fails");
                if (r == Errc::ok) check(right(), "is wrong, though it was said to have worked");
                if (access && touched && r == Errc::ok)
                    check(!skipped.empty() || right(), "a page error has got lost");
                ++g_tally[std::string(what) + (!touched        ? ": page not needed"
                                               : r == Errc::ok ? ": works all the same"
                                                               : ": gives up")];
            }
        };
        const auto pack = [&] {
            const auto r = furl::create(made, {&input, 1}, o);
            if (r) skipped = r->skipped;
            return code(r);
        };
        attempt("create", 60, 0, pack, is_right);
        attempt("create", 60, FILE_MAP_WRITE, pack, is_right);
        if (alone) attempt("create", 60, FILE_MAP_READ, pack, is_right);
        list(box.more(), [&](const std::wstring& leaf, const WIN32_FIND_DATAW&) {
            if (leaf.ends_with(L".tmp"))
                DeleteFileW((box.more() + L"\\" + leaf).c_str());  // if it was the deleting that failed
        });
        if (!check(furl::create(made, {&input, 1}, o).has_value(), "create")) return;
        auto opened = Archive::open(made);
        if (!check(opened.has_value(), "the archive opens")) return;
        archive = std::move(*opened);
        const auto fine = [] { return true; };
        const auto unpack = [&] {
            const auto r = archive->extract({}, out, x);
            if (r) skipped = r->skipped;
            return code(r);
        };
        choose_way(0);
        attempt("open", 20, 0, [&] { return code(Archive::open(made)); }, fine);
        attempt("test", 60, 0, [&] { return code(archive->test()); }, fine);

        attempt("extract", 60, 0, unpack, extracted);

        attempt("extract", 100, FILE_MAP_WRITE, unpack, extracted);
        archive.reset();
    }
    clear(in);
    RemoveDirectoryW(in.c_str());
    DeleteFileW(made.c_str());
    print_tally();
}

// Groups that share their payload would each get one of their own.
void attack_update(Box& box, Rng&) {
    constexpr u64 kGroups = 300, kSize = u64{1} << 20;
    Model m = one_file(kSize);
    Lies lies;
    lies.index = [](Index& x) {
        for (u64 i = 1; i < kGroups; ++i) {
            x.groups.push_back(x.groups[0]);
            x.groups.back().start = i * kSize;
            x.items.push_back(x.items[0]);
            x.items.back().path = std::to_wstring(i);
            x.items.back().start = i * kSize;
        }
    };
    const Bytes file = write(m, lies);
    save_file(box.archive(), file);
    UpdateRequest u;
    u.comment = L"new";
    const auto r = call("update", [&] { return furl::update(box.archive(), u); });
    if (r)
        check(r->bytes_packed < 3 * file.size(), "an archive of " + number(file.size()) + " bytes grows to " +
                                                     number(r->bytes_packed) + " when its comment changes");
}

// The first group begins as late as the format allows, so there is no room behind it for what is added.
void attack_late_start(Box& box, Rng&) {
    Model m = one_file(1000);
    const Bytes more(1000, 'x');
    for (const u64 start : {(u64{1} << 60) - 1000, u64{1} << 60}) {
        m.index.groups[0].start = start;
        m.index.items[0].start = start;
        save_file(box.archive(), write(m));
        save_file(box.more() + L"\\late", more);
        UpdateRequest u;
        u.add.push_back({box.more() + L"\\late", {}});
        const auto r = call("update", [&] { return furl::update(box.archive(), u); });
        note(r ? "ok" : narrow(describe(r.error())));
        if (!r) continue;
        const auto a = call("open", [&] { return Archive::open(box.archive()); });
        if (check(a.has_value(), "an archive cannot be opened after a successful update"))
            check((*a)->test().has_value(), "or is damaged");
    }
    DeleteFileW((box.more() + L"\\late").c_str());
}

// Changing the comment of an archive with very many groups and files, and with folders in folders in folders.
void attack_big_update(Box& box, Rng&) {
    constexpr u64 kMany = 300'000;
    Model m;
    for (u64 i = 0; i < kMany; ++i) {
        Group g;
        g.start = i;
        g.raw_size = 1;
        g.copies.push_back({0, 0, 1});
        m.index.groups.push_back(std::move(g));
        Item f;
        f.path = std::to_wstring(i);
        f.start = i;
        f.size = 1;
        m.index.items.push_back(std::move(f));
    }
    m.payloads.resize(kMany);
    std::wstring deep;
    while (deep.size() < 31'900) deep += L"d/";
    for (int i = 0; i < 1000; ++i) {
        Item f;
        f.path = deep + std::to_wstring(i);
        f.folder = true;
        m.index.items.push_back(std::move(f));
    }
    save_file(box.archive(), write(m));
    g_watch->begin();
    UpdateRequest u;
    u.comment = L"new";
    u.remove = {L"no such folder"};
    const auto r = call("update", [&] { return furl::update(box.archive(), u); });
    note(r ? "ok" : narrow(describe(r.error())));
    g_watch->end();
}

// A good archive after very many small updates. Too many files to extract: they are only tested.
void attack_small_groups(Box& box, Rng&) {
    constexpr u64 kGroups = 50'000;
    Model m;
    for (u64 i = 0; i < kGroups; ++i) {
        const Bytes content(1, static_cast<u8>(i));
        Group g;
        g.start = i;
        g.raw_size = 1;
        g.blocks.push_back(block_of(Codec::stored, Lane::stored, {{0, 1, 1, 0}}));
        m.index.groups.push_back(std::move(g));
        m.payloads.push_back({content});
        m.index.items.push_back(file_item(std::to_wstring(i), i, content));
    }
    only_test(box, write(m));
}
void attack_big_pieces(Box& box, Rng&) {
    Attack a = big_pieces();
    only_test(box, write(a.model));
}

void test_attacks() {
    Box box;
    const auto archive = [&](Attack (*make)()) {
        return [&box, make](Rng& rng) {
            Attack a = make();
            const Bytes file = write(a.model, a.lies);
            note("archive of " + number(file.size()) + " bytes");
            a = {{a.model.password, {}, {}}, {}, a.expected};
            box.try_everything(file, a.model.password, rng, a.expected);
        };
    };
    const struct {
        const char* name;
        std::function<void(Rng&)> run;
        bool slow = false;  // not for the quick run
    } attacks[] = {
        {"an index of no bytes", archive(no_index)},
        {"an index of two empty halves", archive(empty_halves)},
        {"a dictionary of no bytes", archive(no_dictionary)},
        {"a hole as a small file", archive([] { return hole_as_file(100); })},
        {"a hole as a big file", archive([] { return hole_as_file(2 << 20); })},
        {"a gap as a file", archive(gap_as_file)},
        {"a lane that nobody reads", archive(lane_nobody_reads)},
        {"names", [&](Rng& rng) { attack_names(box, rng); }},
        {"links in the way", [&](Rng& rng) { attack_links(box, rng); }},
        {"the mark of the web", [&](Rng& rng) { attack_web_mark(box, rng); }},
        {"files that cannot be read", [&](Rng& rng) { attack_unreadable(box, rng); }},
        {"files that change", [&](Rng& rng) { attack_busy_files(box, rng); }},
        {"content that is hard to pack", [&](Rng& rng) { attack_packer(box, rng); }},
        {"no memory", [&](Rng& rng) { attack_allocations(box, rng); }},
        {"a system that fails", [&](Rng& rng) { attack_system(box, rng, false); }},
        {"a system that fails, with one big file", [&](Rng& rng) { attack_system(box, rng, true); }},
        {"countless pieces", archive(countless_pieces)},
        {"long paths", archive(long_paths), true},
        {"swollen text", archive([] { return swollen(Codec::sorted, 150); })},
        {"swollen programs", archive([] { return swollen(Codec::lz, 1500); })},
        {"a file of a petabyte", archive(petabyte)},
        {"a group of four gigabytes", archive(four_gigabytes)},
        {"countless sequences", archive(countless_sequences), true},
        {"big pieces", [&](Rng& rng) { attack_big_pieces(box, rng); }},
        {"groups that share their payload", [&](Rng& rng) { attack_update(box, rng); }},
        {"a big update", [&](Rng& rng) { attack_big_update(box, rng); }, true},
        {"a late start", [&](Rng& rng) { attack_late_start(box, rng); }},
        {"copies of nothing", archive(copies_of_nothing), true},
        {"useless dictionaries", archive(useless_dictionaries)},
        {"scattered copies", archive(scattered_copies), true},
        {"empty blocks", archive(empty_blocks), true},
        {"small groups", [&](Rng& rng) { attack_small_groups(box, rng); }, true},
        {"a slow password", archive(slow_password)},
    };
    for (u64 i = g_options.one.value_or(g_options.from); i < std::size(attacks); ++i) {
        if (g_options.quick && attacks[i].slow && !g_options.one) continue;
        const int before = g_failures;
        const auto start = Clock::now();
        Rng rng(mix(g_options.seed, i));
        g_story.begin(how_to_repeat("attacks", i));
        note(attacks[i].name);
        memory::trim();
        attacks[i].run(rng);
        clear(box.out());
        std::printf("  %-34s %s, %.1f s, at most %zu MB\n", attacks[i].name,
                    g_failures == before ? "ok" : "FAILED", seconds_since(start), g_watch->peak() >> 20);
        std::fflush(stdout);
        if (g_options.one) {
            std::printf("    %s\n", g_story.text().c_str());
            break;
        }
    }
}

// ---- decoders alone
// ---------------------------------------------------------------------------------------------

// Memory between two pages that nobody may touch. It is handed out so that it lies directly at one of them:
// then the smallest step too far ends the process.
class Fence {
  public:
    explicit Fence(usize most) : size_((most + kPage) / kPage * kPage) {
        base_ = static_cast<u8*>(VirtualAlloc(nullptr, size_ + 2 * kPage, MEM_RESERVE, PAGE_NOACCESS));
        if (!base_ || !VirtualAlloc(base_ + kPage, size_, MEM_COMMIT, PAGE_READWRITE))
            die("no memory for the fences", 1);
    }
    [[nodiscard]] u8* place(usize n, bool at_front = false) {
        if (n > size_) die("a fence is too small for " + std::to_string(n) + " bytes", 1);
        return base_ + kPage + (at_front ? 0 : size_ - n);
    }
    // The bytes, followed by the slack that every decoder may look at but must not rely on.
    [[nodiscard]] const u8* place(ByteSpan b, Rng& rng) {
        u8* const p = place(b.size() + kSlack, rng() % 8 == 0);
        if (!b.empty()) std::memcpy(p, b.data(), b.size());
        std::memset(p + b.size(), static_cast<int>(rng()), kSlack);
        return p;
    }

  private:
    static constexpr usize kPage = 4096;
    usize size_;
    u8* base_;
};

class Codecs {
  public:
    explicit Codecs(Rng& rng) : content_(rng), pool_(2) {
        for (int kind : {Content::prose, Content::source, Content::source}) {
            const Bytes text = content_.make(kind, 60'000);
            const Buffer<u8> in = with_slack(text);
            std::vector<text::WordCounter> counts(1);
            for (usize at = 0; at < text.size(); at += text::WordCounter::kMost)
                counts[0].add({in.data() + at, std::min(text.size() - at, text::WordCounter::kMost)},
                              kind == Content::prose);
            // in so little text not every word occurs twenty times
            u32 least = static_cast<u32>(1 + rng() % 20);
            auto words = text::Dictionary::build(counts, 1, least, pool_);
            while (words.empty() && (least /= 2)) words = text::Dictionary::build(counts, 1, least, pool_);
            if (words.empty()) die("no words found", 1);
            Buffer<u8> tokens(text::Dictionary::bound(text.size()) + kSlack);
            const usize n = words.encode({in.data(), text.size()}, kind == Content::prose, tokens.data());
            Vocabulary& v = vocabularies_.emplace_back();
            words.serialize(v.words);
            v.tokens.assign(tokens.begin(), tokens.begin() + n);
            v.text = text;
        }
    }

    [[nodiscard]] Content& content() { return content_; }

    void one(Rng& rng) {
        constexpr void (Codecs::* kCases[])(Rng&) = {
            &Codecs::runs,    &Codecs::sorted, &Codecs::repeats, &Codecs::words, &Codecs::lz,
            &Codecs::lz,      &Codecs::code,   &Codecs::code,    &Codecs::quick, &Codecs::quick,
            &Codecs::samples, &Codecs::small,  &Codecs::wide};
        (this->*kCases[rng() % std::size(kCases)])(rng);
    }

  private:
    static constexpr usize kMost = 300'000;
    struct Vocabulary {
        Bytes words, tokens, text;
    };
    [[nodiscard]] Bytes some_data(Rng& rng, usize most) {
        return content_.make(static_cast<int>(rng() % Content::kKinds), 1 + some_size(rng, most));
    }
    // Most input is damaged. What is not has to come out right.
    [[nodiscard]] static bool spoil(Bytes& b, Rng& rng) {
        if (rng() % 10 == 0) return false;
        const Bytes before = b;
        for (u64 n = 1 + rng() % 3; n; --n) spoil_bytes(b, rng);
        if (b.size() > 2 * kMost) b.resize(2 * kMost);
        return b != before;
    }
    static void judge(const char* what, bool ok, bool spoiled, ByteSpan got, ByteSpan wanted) {
        ++g_tally[std::string(what) + (!spoiled ? ", good" : ok ? ", spoiled but accepted" : ", spoiled")];
        if (!spoiled)
            check(ok && std::ranges::equal(got, wanted),
                  std::string(what) + ": good data does not come back");
    }

    void runs(Rng& rng) {
        note("runs");
        const Bytes data = some_data(rng, 40'000);
        const Buffer<u8> in = with_slack(data);
        Buffer<u8> out(runs::bound(data.size()));
        Bytes coded(out.begin(),
                    out.begin() + furl::runs::encode(in.data(), data.size(), out.data(), runs_space_));
        bool spoiled = spoil(coded, rng);
        usize n = data.size();
        if (rng() % 8 == 0) n = 1 + some_size(rng, 60'000), spoiled |= n != data.size();
        u8* const to = target_.place(n, rng() % 8 == 0);
        const bool ok = furl::runs::decode(source_.place(coded, rng), coded.size(), to, n, runs_space_);
        judge("runs", ok, spoiled, {to, n}, data);
    }

    void sorted(Rng& rng) {
        note("block sort");
        const Bytes data = rng() % 40 ? some_data(rng, 60'000)
                                      : content_.make(static_cast<int>(rng() % Content::kKinds), 1'000'000);
        const u32 lanes = static_cast<u32>(1 + rng() % (rng() % 2 ? 8 : bwt::kMaxLanes));
        const Buffer<u8> in = with_slack(data);
        Buffer<u8> out(data.size() + kSlack);
        std::array<u32, bwt::kMaxLanes> starts{};
        bwt::forward(in.data(), data.size(), out.data(), starts.data(), lanes, sort_space_);
        Bytes text(out.begin(), out.begin() + data.size());
        bool spoiled = false;
        if (rng() % 4) spoiled = spoil(text, rng);
        if (text.empty()) return;
        if (rng() % 2) {
            u32& s = starts[rng() % lanes];
            const u32 old = s;
            s = rng() % 2 ? static_cast<u32>(odd_number(s, rng))
                          : static_cast<u32>(rng() % (text.size() + 1));
            note("start " + number(old) + " -> " + number(s));
            spoiled |= s != old;
        }
        const usize n = text.size();
        const u8* const from = source_.place(text, rng);
        u8* const to = target_.place(n + kSlack, rng() % 8 == 0);
        const bool ok = bwt::inverse(from, n, starts.data(), lanes, to, sort_space_);
        judge("block sort", ok, spoiled, {to, n}, data);
        if (rng() % 6) return;
        // the same by several threads: also for damaged data, the number of threads must not make a
        // difference
        note("by several threads");
        Buffer<u8> other(n + kSlack);
        bwt::InverseJob job(from, n, starts.data(), lanes, other.data(), job_space_, rng() % 2);
        {
            std::vector<std::jthread> threads;
            for (int i = 0; i < 3; ++i) threads.emplace_back([&] { job.work(); });
        }
        check(job.finish() == ok, "several threads judge differently than one");
        if (ok && n < 700'000)
            check(std::memcmp(other.data(), to, n) == 0, "several threads get something else than one");
    }

    void repeats(Rng& rng) {
        note("repeats");
        const Bytes data = some_data(rng, 60'000);
        const Buffer<u8> in = with_slack(data);
        Buffer<u8> out(text::lzp_bound(data.size()));
        Bytes coded(out.begin(), out.begin() + text::lzp_encode(in.data(), data.size(),
                                                                static_cast<u32>(8 * (4 + rng() % 60)),
                                                                out.data(), repeat_space_));
        bool spoiled = spoil(coded, rng);
        // escapes with lengths that nobody would write
        if (rng() % 2 && coded.size() > 40) {
            spoiled = true;
            for (u64 n = 1 + rng() % 20; n; --n) {
                const usize at = 2 + below(rng, coded.size() - 6);
                note("escape at " + number(at));
                coded[at] = coded[0];
                for (usize i = 1; i < 4; ++i) coded[at + i] = static_cast<u8>(rng());
            }
        }
        const usize capacity = rng() % 2 ? data.size() : some_size(rng, kMost);
        u8* const to = target_.place(capacity + kSlack, rng() % 8 == 0);
        const usize n =
            text::lzp_decode(source_.place(coded, rng), coded.size(), to, capacity, repeat_space_);
        if (n != SIZE_MAX) check(n <= capacity, "repeats: more bytes than there is room for");
        judge("repeats", n != SIZE_MAX, spoiled || capacity < data.size(), {to, n == SIZE_MAX ? 0 : n}, data);
    }

    void wide(Rng& rng) {
        note("UTF-16");
        const Bytes data =
            rng() % 4 ? content_.make(Content::wide, 1 + some_size(rng, 60'000)) : some_data(rng, 60'000);
        const Buffer<u8> in = with_slack(data);
        Buffer<u8> out(text::narrow_bound(data.size()));
        Bytes coded(out.begin(),
                    out.begin() + text::narrow({in.data(), data.size()}, out.data(), stretches_));
        if (coded.empty()) return;  // nothing to gain
        bool spoiled = spoil(coded, rng);
        usize n = data.size();
        if (rng() % 4 == 0) n = some_size(rng, kMost), spoiled |= n != data.size();
        u8* const from = source_.place(coded.size(), rng() % 8 == 0);
        if (!coded.empty()) std::memcpy(from, coded.data(), coded.size());
        u8* const to = target_.place(n, rng() % 8 == 0);
        const bool ok = text::widen({from, coded.size()}, to, n);
        judge("UTF-16", ok, spoiled, {to, n}, data);
    }

    void words(Rng& rng) {
        note("words");
        const Vocabulary& v = vocabularies_[below(rng, vocabularies_.size())];
        Bytes list = v.words, tokens = v.tokens;
        bool spoiled = false;
        if (rng() % 2) spoiled |= spoil(list, rng);
        if (rng() % 2) spoiled |= spoil(tokens, rng);
        text::Dictionary words;
        // the list is only read inside its bounds
        u8* const at = source_.place(list.size(), rng() % 8 == 0);
        if (!list.empty()) std::memcpy(at, list.data(), list.size());
        if (!words.parse({at, list.size()}) || words.empty())
            return judge("words", false, spoiled, {}, v.text);
        if (rng() % 3 == 0) {
            spoiled = true;
            tokens.resize(1 + some_size(rng, 5000));
            for (u8& t : tokens)
                t = list[4 + below(rng, std::min<usize>(list.size() - 4, 255))];  // mostly codes
        }
        usize n = v.text.size();
        if (rng() % 4 == 0) n = some_size(rng, kMost), spoiled |= n != v.text.size();
        u8* const to = target_.place(n, rng() % 8 == 0);
        const bool ok = words.decode({source_.place(tokens, rng), tokens.size()}, to, n);
        judge("words", ok, spoiled, {to, n}, v.text);
    }

    void lz(Rng& rng) {
        note("LZ");
        const Bytes data = some_data(rng, 60'000);
        // the second part of the data is the block, the first is what lies before it
        const usize before = rng() % 2 ? 0 : below(rng, data.size()), n = data.size() - before;
        const Buffer<u8> in = with_slack(data);
        Bytes coded;
        bool spoiled = false;
        if (rng() % 3) {
            Buffer<u8> out(furl::lz::bound(n) + kSlack);
            coded.assign(out.begin(), out.begin() + furl::lz::encode(in.data(), before, data.size(), {},
                                                                     static_cast<furl::lz::Effort>(rng() % 4),
                                                                     out.data(), lz_space_));
            spoiled = spoil(coded, rng);
        } else {
            note("odd sequences");
            coded = write_sequences(ByteSpan(data).subspan(before), odd_sequences(n, before, rng));
            spoiled = true;
            if (rng() % 4 == 0) static_cast<void>(spoil(coded, rng));
        }
        if (coded.empty()) return;
        u8* const all = target_.place(before + n);
        std::memcpy(all, data.data(), before);
        std::vector<furl::lz::Sequence> copies;
        bool open = false;
        const bool ok = furl::lz::decode(source_.place(coded, rng), coded.size(), all + before, n, before,
                                         copies, open, lz_space_);
        if (ok && open) furl::lz::resolve(all + before, n, copies);
        judge("LZ", ok, spoiled, {all + before, n}, ByteSpan(data).subspan(before));
    }

    void quick(Rng& rng) {
        note("quick");
        Bytes data, coded;
        bool spoiled = false;
        if (rng() % 2) {
            data = some_data(rng, 300'000);
            const Buffer<u8> in = with_slack(data);
            Buffer<u8> out(furl::quick::bound(data.size()) + kSlack);
            const usize size = furl::quick::encode(in.data(), data.size(), out.data(), quick_space_);
            if (!size) return;  // does not get smaller
            coded.assign(out.begin(), out.begin() + size);
        } else {
            note("odd sequences");
            QuickBlock b = odd_quick_block(1 + some_size(rng, 600'000), rng);
            data = std::move(b.content);
            coded = std::move(b.coded);
        }
        spoiled = spoil(coded, rng);
        usize n = data.size();
        if (rng() % 8 == 0) n = 1 + some_size(rng, furl::quick::kMaxBlock), spoiled |= n != data.size();
        u8* const to = target_.place(n, rng() % 8 == 0);
        const bool ok = furl::quick::decode(source_.place(coded, rng), coded.size(), to, n, quick_space_);
        judge("quick", ok, spoiled, {to, n}, data);
    }

    void code(Rng& rng) {
        note("programs");
        const Bytes data =
            content_.make(rng() % 8 ? Content::program : static_cast<int>(rng() % Content::kKinds),
                          1 + some_size(rng, 200'000));
        std::vector<exe::Region> regions;
        const Buffer<u8> in = with_slack(data);
        if (rng() % 4) {
            exe::find_code({in.data(), data.size()}, static_cast<u32>(rng()), regions);
        } else {  // anything can be called code, or a table
            for (usize at = 0; at < data.size();) {
                exe::Region r;
                r.offset = static_cast<u32>(at + below(rng, 100));
                r.size = static_cast<u32>(1 + some_size(rng, 40'000));
                r.address = static_cast<u32>(rng() >> rng() % 32);
                r.kind = static_cast<exe::Kind>(rng() % 6);
                if (r.offset + r.size > data.size()) break;
                regions.push_back(r);
                at = r.offset + r.size;
            }
        }
        std::vector<u8> main, side;
        encoder_.encode({in.data(), data.size()}, regions, main, side);
        bool spoiled = false;
        if (rng() % 3) note("operands"), spoiled |= spoil(side, rng);
        if (rng() % 3 == 0) note("instructions"), spoiled |= spoil(main, rng);
        const usize n = data.size();
        u8* const to = target_.place(n + kSlack, rng() % 8 == 0);
        const bool ok = decoder_.decode({source_.place(main, rng), main.size()},
                                        {second_.place(side, rng), side.size()}, {to, n});
        judge("programs", ok, spoiled, {to, n}, data);
    }

    void samples(Rng& rng) {
        note("samples");
        const Bytes data = content_.make(rng() % 4 ? Content::sound + static_cast<int>(rng() % 2)
                                                   : static_cast<int>(rng() % Content::kKinds),
                                         1 + some_size(rng, 200'000));
        furl::samples::Shape s;
        s.width = static_cast<u8>(1 + rng() % 2);
        s.big = rng() % 2;
        s.negative = rng() % 2;
        s.channels = static_cast<u8>(1 + rng() % furl::samples::kMaxChannels);
        s.row = rng() % 2 ? 0
                          : static_cast<u32>(furl::samples::kMinRow +
                                             rng() % (rng() % 4 ? 1000 : furl::samples::kMaxRow - 31));
        s.skip = static_cast<u32>(rng() % 64);
        Buffer<u8> out(furl::samples::bound(data.size()));
        Bytes coded(out.begin(), out.begin() + furl::samples::encode(data.data(), data.size(), s, out.data(),
                                                                     samples_space_));
        if (!check(!coded.empty(), "samples: cannot be coded")) return;
        bool spoiled = spoil(coded, rng);
        if (rng() % 4 == 0) {
            const auto old = s;
            s.row = static_cast<u32>(odd_number(s.row, rng));
            s.channels = static_cast<u8>(rng() % 12);
            s.skip = static_cast<u32>(rng() % 80);
            note("another shape");
            spoiled |= s != old;
        }
        usize n = data.size();
        if (rng() % 8 == 0) n = 1 + some_size(rng, kMost), spoiled |= n != data.size();
        u8* const to = target_.place(n, rng() % 8 == 0);
        const bool ok =
            furl::samples::decode(source_.place(coded, rng), coded.size(), to, n, s, samples_space_);
        judge("samples", ok, spoiled, {to, n}, data);
    }

    void small(Rng& rng) {
        note("small metadata");
        const Bytes data = some_data(rng, 20'000);
        Bytes packed = pack_small(data);
        const bool spoiled = spoil(packed, rng);
        u8* const at = source_.place(packed.size());
        if (!packed.empty()) std::memcpy(at, packed.data(), packed.size());
        std::vector<u8> back;
        const bool ok = unpack_small({at, packed.size()}, back);
        judge("small metadata", ok, spoiled, back, data);
    }

    Content content_;
    Pool pool_;
    std::vector<Vocabulary> vocabularies_;
    Fence source_{1'500'000}, second_{1'500'000}, target_{1'500'000};
    furl::runs::Workspace runs_space_;
    bwt::Workspace sort_space_, job_space_;
    std::vector<u32> stretches_;
    text::LzpWorkspace repeat_space_;
    furl::lz::Workspace lz_space_;
    furl::quick::Workspace quick_space_;
    furl::samples::Workspace samples_space_;
    exe::Encoder encoder_;
    exe::Decoder decoder_;
};

void test_codecs(double seconds) {
    Rng rng(mix(g_options.seed, 78));
    Codecs codecs(rng);
    g_tally.clear();
    run_cases("codecs", 2, seconds, [&](Rng& r) {
        // everything that is random comes from the case, so that it can be repeated alone
        codecs.content().use(r);
        g_watch->begin();
        try {
            codecs.one(r);
        } catch (const std::exception& e) {
            fail(std::string("threw ") + typeid(e).name() + ", " + e.what());
        }
        g_watch->end();
    });
    print_tally();
}

void test_archives(double seconds) {
    Rng rng(mix(g_options.seed, 77));
    Content c(rng);
    // The first ones are as large as can be, and of the first kinds, so that every lane has something to do.
    const auto files = [&](int count, usize most, std::initializer_list<int> kinds) {
        const wchar_t* const folders[] = {L"", L"docs/", L"docs/deep/er/", L"src/a b c/"};
        std::vector<NewFile> list;
        for (int i = 0; i < count; ++i) {
            const bool first = i < 2;
            const int kind =
                kinds.begin()[first ? static_cast<usize>(i) % kinds.size() : below(rng, kinds.size())];
            list.push_back({folders[rng() % 4] + std::wstring(L"file ") + std::to_wstring(i) +
                                (rng() % 2 ? L".txt" : L".dat"),
                            c.make(kind, first ? most : some_size(rng, most))});
        }
        return list;
    };
    using enum Level;
    std::vector<Base> bases;
    bases.push_back(make_base("text", files(12, 200'000, {Content::prose, Content::source}), balanced));
    bases.push_back(
        make_base("UTF-16", files(8, 300'000, {Content::wide, Content::wide, Content::prose}), balanced));
    bases.push_back(make_base("UTF-16, fast", files(4, 500'000, {Content::wide}), fast));
    bases.push_back(make_base("tables", files(5, 300'000, {Content::table}), balanced));
    bases.push_back(make_base("programs", files(6, 500'000, {Content::program}), balanced));
    bases.push_back(make_base("programs, fast", files(4, 700'000, {Content::program}), fast));
    bases.push_back(
        make_base("sound and pictures", files(6, 400'000, {Content::sound, Content::picture}), balanced));
    bases.push_back(make_base("random", files(6, 100'000, {Content::random}), balanced));
    bases.push_back(make_base("photographs", files(4, 1'200'000, {Content::dense}), balanced));
    bases.push_back(make_base("repeats", files(8, 200'000, {Content::repeats, Content::zeros}), balanced));
    bases.push_back(make_base("mixed", files(20, 100'000, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10}), fast));
    bases.push_back(
        make_base("mixed, smallest", files(8, 150'000, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10}), maximum));
    bases.push_back(make_base("mixed, stored", files(10, 50'000, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10}), store));
    bases.push_back(make_base("many", files(120, 3'000, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10}), balanced));
    bases.push_back(
        make_base("encrypted", files(8, 60'000, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10}), balanced, L"secret"));
    bases.push_back(
        make_base("folders", {{L"a/", {}}, {L"a/b/", {}}, {L"nothing", {}}, {L"c/d", {}}}, balanced));
    {
        auto list = files(8, 80'000, {0, 1, 2, 3, 4});
        list[3].locked = list[6].locked = true;
        bases.push_back(make_base("holes", list, balanced));
    }
    {
        // enough programs for several LZ blocks, most of which a single file does not need
        std::vector<NewFile> list;
        for (int i = 0; i < 8; ++i)
            list.push_back({L"lib " + std::to_wstring(i) + L".dll",
                            c.make(Content::program, 300'000 + below(rng, 200'000))});
        bases.push_back(make_base("libraries", list, fast));
    }
    const usize small = bases.size();
    if (!g_options.quick) {
        // several blocks per lane, which refer to each other, and enough text for teams of threads
        bases.push_back(make_base("big",
                                  {{L"book.txt", c.make(Content::prose, 9'000'000)},
                                   {L"lib.dll", c.make(Content::program, 3'500'000)},
                                   {L"log.txt", c.make(Content::source, 6'000'000)},
                                   {L"table.bin", c.make(Content::table, 2'000'000)},
                                   {L"photo", c.make(Content::dense, 3'000'000)},
                                   {L"song.wav", c.make(Content::sound, 2'000'000)}},
                                  balanced));
        bases.push_back(make_base("big, fast",
                                  {{L"lib.dll", c.make(Content::program, 5'000'000)},
                                   {L"copies", c.make(Content::repeats, 2'500'000)},
                                   {L"log.txt", c.make(Content::source, 3'000'000)}},
                                  fast));
    }
    std::printf("beginning with %zu archives, blocks of codec", bases.size());
    for (const auto& [codec, n] : g_blocks) std::printf(" %d: %d", static_cast<int>(codec), n);
    std::printf("\n");
    for (const auto& [codec, n] : g_blocks)
        if (!is_known(codec))
            std::printf("  codec %d is new to this test, which only spoils its data at random\n",
                        static_cast<int>(codec));
    Box box;
    // first as they are: what cannot be put together again says nothing about the engine
    if (!g_options.one && !g_options.from)
        for (const Base& b : bases) {
            g_story.begin("the unspoiled archive \"" + b.name + "\"");
            Model m = b.model;
            box.try_everything(write(m), m.password, rng, {.good = true, .all_steps = true});
        }
    run_cases("archives", 1, seconds, [&](Rng& r) {
        if (r() % 8 == 0) {
            note("an unlikely archive");
            memory::trim();
            c.use(r);
            Model m = Unlikely(c, r).make();
            return box.try_everything(write(m), {}, r, {.good = true, .all_steps = r() % 2 != 0});
        }
        const Base& b = bases[r() % 25 ? below(r, small) : below(r, bases.size())];
        note("\"" + b.name + "\"");
        memory::trim();  // so that every case is charged for what it takes itself
        Vandal v(b, r);
        const Bytes file = v.work();
        box.try_everything(file, v.password(), r);
    });
    print_tally();
}

}  // namespace

#ifndef __SANITIZE_ADDRESS__  // which has its own
void* operator new(std::size_t n) {
    return g_allocations.get(n, 0);
}
void* operator new(std::size_t n, std::align_val_t a) {
    return g_allocations.get(n, static_cast<usize>(a));
}
void operator delete(void* p) noexcept {
    std::free(p);
}
void operator delete(void* p, std::size_t) noexcept {
    std::free(p);
}
void operator delete(void* p, std::align_val_t a) noexcept {
    static_cast<usize>(a) > 16 ? _aligned_free(p) : std::free(p);
}
void operator delete(void* p, std::size_t, std::align_val_t a) noexcept {
    static_cast<usize>(a) > 16 ? _aligned_free(p) : std::free(p);
}
#endif

int main(int argc, char** argv) {
    const auto start = Clock::now();
    Options& o = g_options;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const auto value = [&]() -> std::string {
            if (++i < argc) return argv[i];
            std::printf("%s needs a value\n", a.c_str());
            std::exit(1);
        };
        if (a == "--quick")
            o.quick = true, o.seconds = 3;
        else if (a == "--keep")
            o.keep = true;
        else if (a == "--stay")
            o.stay = true;
        else if (a == "--seconds")
            o.seconds = std::stod(value());
        else if (a == "--seed")
            o.seed = std::stoull(value());
        else if (a == "--only")
            o.only = value();
        else if (a == "--case")
            o.one = std::stoull(value());
        else if (a == "--from")
            o.from = std::stoull(value());
        else if (a == "--threads")
            o.threads = static_cast<unsigned>(std::stoul(value()));
        else if (a == "--processors")
            o.processors = static_cast<unsigned>(std::stoul(value()));
        else if (a == "--patience")
            o.patience = std::stod(value());
        else if (a == "--memory")
            o.memory = std::stoull(value());
        else if (a == "--folder")
            o.folder = fs::absolute(value());  // gets a folder of ours: it is cleared in the end
        else
            return std::printf("unknown: %s\n", a.c_str()), 1;
    }
    if (o.folder.empty()) o.folder = fs::temp_directory_path();
    o.folder /= o.keep ? "furl-fuzz" : "furl-fuzz-" + std::to_string(GetCurrentProcessId());
    make_folders(literal(o.folder));
    g_story.open(o.folder / "now.txt");
    g_faults.install();  // before the engine asks for functions by name
    io::part_size(u64{1} << 20);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#ifndef __SANITIZE_ADDRESS__
    SetUnhandledExceptionFilter(on_crash);
#endif
    std::set_terminate(on_terminate);
    behave();
    limit_memory((o.memory + 5000) << 20);
    {
        Watch watch;
        g_watch = &watch;
        std::printf("seed %llu\n", static_cast<unsigned long long>(o.seed));
        if (o.only.empty() || o.only == "attacks") test_attacks();
        if (o.only.empty() || o.only == "codecs") test_codecs(o.only.empty() ? o.seconds * 0.3 : o.seconds);
        if (o.only.empty() || o.only == "archives")
            test_archives(o.only.empty() ? o.seconds * 0.7 : o.seconds);
    }
    if (g_failures)
        std::printf("%d of %lld checks FAILED, %.1f s\n", g_failures, g_checks, seconds_since(start));
    else
        std::printf("all %lld checks passed, %.1f s\n", g_checks, seconds_since(start));
    std::fflush(stdout);
    if (!o.keep) {
        SetCurrentDirectoryW(fs::temp_directory_path().c_str());
        g_story.close();
        clear(literal(o.folder));
        RemoveDirectoryW(literal(o.folder).c_str());
    }
    std::_Exit(g_failures != 0);
}
