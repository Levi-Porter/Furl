// Lets the system calls of the engine fail one after the other: faults.exe mode from seconds [never_map]
// [password]
#include <windows.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include "archive/group.hpp"
#include "archive/io.hpp"
#include "furl/furl.hpp"

// ---- calls that fail
// ----------------------------------------------------------------------------------------------
std::atomic<long long> g_count{0}, g_fails{-1};
std::atomic<const char*> g_which{""};
bool hit(const char* name) {
    if (g_count.fetch_add(1) != g_fails.load()) return false;
    g_which = name;
    return true;
}
template <int Id, class R, class... A>
struct Hook {
    static inline R (*original)(A...) = nullptr;
    static inline R failure{};
    static inline DWORD error = 0;
    static inline const char* name = "";
    static R call(A... a) {
        if (hit(name)) {
            SetLastError(error);
            return failure;
        }
        return original(a...);
    }
};
template <int Id, class R, class... A>
void install(R (*&slot)(A...), const char* name, R failure, DWORD error) {
    using H = Hook<Id, R, A...>;
    H::original = slot, H::name = name, H::failure = failure, H::error = error;
    DWORD old = 0;
    VirtualProtect(&slot, sizeof slot, PAGE_READWRITE, &old);
    slot = &H::call;
}
#define SLOT(name) extern "C" decltype(&name) __imp_##name;
SLOT(ReadFile)
SLOT(WriteFile)
SLOT(CreateFileW)
SLOT(CreateFileMappingW)
SLOT(MapViewOfFile) SLOT(ReOpenFile) SLOT(GetFileSizeEx) SLOT(SetFileInformationByHandle) SLOT(MoveFileExW)
    SLOT(CreateDirectoryW) SLOT(GetOverlappedResult) SLOT(CreateThread) SLOT(CreateEventW)
        SLOT(GetFileInformationByHandleEx) SLOT(SetFileTime) SLOT(SetFileAttributesW) SLOT(FindFirstFileExW)
            SLOT(FindNextFileW) SLOT(VirtualAlloc) SLOT(GetProcAddress) void install_all() {
    int dummy = 0;
    (void)dummy;
#define FAIL(id, name, failure, error) install<id>(__imp_##name, #name, failure, error)
    FAIL(0, ReadFile, FALSE, ERROR_CRC);
    FAIL(1, WriteFile, FALSE, ERROR_CRC);
    FAIL(2, CreateFileW, INVALID_HANDLE_VALUE, ERROR_SHARING_VIOLATION);
    FAIL(3, CreateFileMappingW, static_cast<HANDLE>(nullptr), ERROR_NOT_ENOUGH_MEMORY);
    FAIL(4, MapViewOfFile, static_cast<LPVOID>(nullptr), ERROR_NOT_ENOUGH_MEMORY);
    FAIL(5, ReOpenFile, INVALID_HANDLE_VALUE, ERROR_SHARING_VIOLATION);
    FAIL(6, GetFileSizeEx, FALSE, ERROR_NOT_READY);
    FAIL(7, SetFileInformationByHandle, FALSE, ERROR_DISK_FULL);
    FAIL(8, MoveFileExW, FALSE, ERROR_ACCESS_DENIED);
    FAIL(9, CreateDirectoryW, FALSE, ERROR_ACCESS_DENIED);
    FAIL(10, GetOverlappedResult, FALSE, ERROR_CRC);
    FAIL(11, CreateThread, static_cast<HANDLE>(nullptr), ERROR_NOT_ENOUGH_MEMORY);
    FAIL(12, CreateEventW, static_cast<HANDLE>(nullptr), ERROR_NOT_ENOUGH_MEMORY);
    FAIL(13, GetFileInformationByHandleEx, FALSE, ERROR_INVALID_PARAMETER);
    FAIL(14, SetFileTime, FALSE, ERROR_ACCESS_DENIED);
    FAIL(15, SetFileAttributesW, FALSE, ERROR_ACCESS_DENIED);
    FAIL(16, FindFirstFileExW, INVALID_HANDLE_VALUE, ERROR_ACCESS_DENIED);
    FAIL(17, FindNextFileW, FALSE, ERROR_CRC);
    FAIL(18, VirtualAlloc, static_cast<LPVOID>(nullptr), ERROR_NOT_ENOUGH_MEMORY);
}

// ---- pages of mapped files that cannot be read or written
// -----------------------------------------------------------
std::atomic<long long> g_page{-1};
std::atomic<int> g_views{0};  // of the kind in question
int g_kind = 0, g_view = 0;   // FILE_MAP_READ or FILE_MAP_WRITE; which of these views
std::atomic<unsigned char*> g_bad_page{nullptr};
std::atomic<long long> g_pages{0};  // in that view
decltype(&MapViewOfFile) g_map = nullptr;
std::thread g_late;  // spoils a page after a while; waited for at the end of every round
LPVOID spoil(LPVOID p, DWORD access) {
    if (!p || access != (DWORD)g_kind || g_views.fetch_add(1) != g_view) return p;
    MEMORY_BASIC_INFORMATION m{};
    VirtualQuery(p, &m, sizeof m);
    g_pages = (long long)(m.RegionSize / 4096);
    if (g_page < 0 || g_page >= g_pages) return p;
    unsigned char* const page = (unsigned char*)p + g_page * 4096;
    static const char* const delay = getenv("DELAY");  // at most so many microseconds
    const auto go_bad = [page, base = p] {
        MEMORY_BASIC_INFORMATION now{};
        if (!VirtualQuery(page, &now, sizeof now) || now.AllocationBase != base || now.Type != MEM_MAPPED)
            return;  // gone already
        DWORD old = 0;
        g_bad_page = page;
        VirtualProtect(page, 4096, PAGE_NOACCESS, &old);
    };
    if (!delay) return go_bad(), p;
    g_late = std::thread([go_bad, wait = std::chrono::microseconds((g_page * 7919) % atoll(delay))] {
        const auto until = std::chrono::steady_clock::now() + wait;
        while (std::chrono::steady_clock::now() < until) YieldProcessor();
        go_bad();
    });
    return p;
}
LPVOID WINAPI map_with_bad_page(HANDLE h, DWORD access, DWORD hi, DWORD lo, SIZE_T size) {
    return spoil(g_map(h, access, hi, lo, size), access);
}
// Functions that only newer systems have, which the program asks for by name: they map files in several
// parts.
bool g_spoils_pages = false;
using Map3 = void*(WINAPI*)(HANDLE, HANDLE, void*, ULONG64, SIZE_T, ULONG, ULONG, void*, ULONG);
using Alloc2 = void*(WINAPI*)(HANDLE, void*, SIZE_T, ULONG, ULONG, void*, ULONG);
Map3 g_map3 = nullptr;
Alloc2 g_alloc2 = nullptr;
decltype(&GetProcAddress) g_find = nullptr;
void* WINAPI map3(HANDLE h, HANDLE process, void* base, ULONG64 at, SIZE_T size, ULONG type, ULONG protect,
                  void* more, ULONG count) {
    if (hit("MapViewOfFile3")) return SetLastError(ERROR_NOT_ENOUGH_MEMORY), nullptr;
    void* const p = g_map3(h, process, base, at, size, type, protect, more, count);
    return g_spoils_pages ? spoil(p, FILE_MAP_WRITE) : p;
}
void* WINAPI alloc2(HANDLE process, void* base, SIZE_T size, ULONG type, ULONG protect, void* more,
                    ULONG count) {
    if (hit("VirtualAlloc2")) return SetLastError(ERROR_NOT_ENOUGH_MEMORY), nullptr;
    return g_alloc2(process, base, size, type, protect, more, count);
}
FARPROC WINAPI find_function(HMODULE library, LPCSTR name) {
    const FARPROC there = g_find(library, name);
    if (!there || (ULONG_PTR)name < 65536) return there;
    if (!strcmp(name, "MapViewOfFile3")) return g_map3 = (Map3)(void*)there, (FARPROC)(void*)&map3;
    if (!strcmp(name, "VirtualAlloc2")) return g_alloc2 = (Alloc2)(void*)there, (FARPROC)(void*)&alloc2;
    return there;
}
std::atomic<int> g_page_errors{0};
LONG CALLBACK as_page_error(EXCEPTION_POINTERS* e) {
    EXCEPTION_RECORD& r = *e->ExceptionRecord;
    unsigned char* const bad = g_bad_page;
    if (r.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && bad &&
        (unsigned char*)r.ExceptionInformation[1] >= bad &&
        (unsigned char*)r.ExceptionInformation[1] < bad + 4096) {
        r.ExceptionCode = EXCEPTION_IN_PAGE_ERROR;
        r.NumberParameters = 3;
        r.ExceptionInformation[2] = 0xC000009C;  // the device says that data are bad
        ++g_page_errors;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// ---- what the program does
// ------------------------------------------------------------------------------------------
std::atomic<long long> g_now{0}, g_since{0};
void dead() {
    printf("TERMINATED at call %lld, %s\n", (long long)g_now, g_which.load());
    fflush(stdout);
    if (IsDebuggerPresent()) DebugBreak();
    _Exit(2);
}
LONG WINAPI crashed(EXCEPTION_POINTERS* e) {
    printf("CRASHED at call %lld, %s: %lx\n", (long long)g_now, g_which.load(),
           e->ExceptionRecord->ExceptionCode);
    fflush(stdout);
    _Exit(2);
}
using Bytes = std::string;
Bytes load(const std::filesystem::path& p, bool& there) {
    Bytes b;
    FILE* f = _wfopen(p.c_str(), L"rb");
    there = f != nullptr;
    if (!f) return b;
    char buffer[65536];
    for (size_t n; (n = fread(buffer, 1, sizeof buffer, f)) > 0;) b.append(buffer, n);
    fclose(f);
    return b;
}
int main(int argc, char** argv) {
    namespace fs = std::filesystem;
    const std::string mode = argv[1];
    {  // before the engine asks for the first one
        g_find = __imp_GetProcAddress;
        DWORD old = 0;
        VirtualProtect(&__imp_GetProcAddress, 8, PAGE_READWRITE, &old);
        __imp_GetProcAddress = &find_function;
    }
    furl::io::part_size(1 << 20);  // big files are made in many parts
    const long long from = atoll(argv[2]);
    const double seconds = atof(argv[3]);
    furl::io::never_map(argc > 4 && atoi(argv[4]));
    const std::wstring password = argc > 5 && std::string(argv[5]) == "secret" ? L"secret" : L"";
    std::mt19937_64 rng(3);
    std::map<std::wstring, Bytes> files;
    {
        Bytes prose, source, table, noise, sound, copies, photo;
        std::vector<std::string> words(500);
        for (auto& w : words)
            for (int k = 2 + rng() % 8; k; --k) w += (char)('a' + std::min(rng() % 26, rng() % 26));
        while (prose.size() < 1200000)
            prose += words[std::min(rng() % 500, rng() % 500)] + (rng() % 12 ? " " : "\n");
        while (source.size() < 700000)
            source += "    if (" + words[rng() % 40] + " == " + std::to_string(rng() % 100) + ") return " +
                      words[rng() % 30] + "(" + words[rng() % 99] + ");\n";
        for (unsigned i = 0; table.size() < 500000; ++i) {
            const unsigned row[4] = {i, 1000 + i * 7 + (unsigned)(rng() % 5), (unsigned)(rng() % 300),
                                     0x3f800000u};
            table.append((const char*)row, 16);
        }
        while (noise.size() < 300000) {
            const auto x = rng();
            noise.append((const char*)&x, 8);
        }
        for (int i = 0; sound.size() < 400000; ++i) {
            const short v = (short)(9000 * sin(i * 0.031) + rng() % 64);
            sound.append((const char*)&v, 2);
        }
        while (copies.size() < 600000) {
            if (copies.size() < 3000 || rng() % 3 == 0)
                for (int k = 0; k < 100; ++k) copies += (char)rng();
            else
                copies += copies.substr(rng() % (copies.size() - 2000), 600 + rng() % 1400);
        }
        while (photo.size() < 1500000) photo += (char)(rng() % 10 ? rng() : rng() % 16 * 16);
        files = {{L"a.txt", prose},      {L"b.cpp", source},          {L"c.dat", table},
                 {L"d.zip", noise},      {L"h.jpg", photo},           {L"sub/e.wav", sound},
                 {L"sub/f.bin", copies}, {L"sub/small.txt", "hello"}, {L"sub/empty", ""}};
        bool there;
        wchar_t w[260];
        GetWindowsDirectoryW(w, 260);
        files[L"g.dll"] = load(std::wstring(w) + L"\\System32\\shlwapi.dll", there);
    }
    if (getenv("BIG")) {  // one file that makes up a group of its own and is packed from where it is
        Bytes big;
        while (big.size() < 20000000)
            for (const auto& [name, b] : files) big += b;
        files = {{L"big.bin", big}};
    }
    fs::remove_all("in");
    fs::create_directories("in/sub");
    for (const auto& [name, b] : files) {
        FILE* f = _wfopen((L"in/" + name).c_str(), L"wb");
        fwrite(b.data(), 1, b.size(), f);
        fclose(f);
    }
    std::set_terminate(dead);
    SetUnhandledExceptionFilter(crashed);
    std::thread watch([] {
        for (;;) {
            Sleep(200);
            const auto s = g_since.load();
            if (s && GetTickCount64() - s > 6000) {
                printf("HANGS at call %lld, %s\n", (long long)g_now, g_which.load());
                fflush(stdout);
                if (IsDebuggerPresent()) DebugBreak();
                _Exit(3);
            }
        }
    });
    watch.detach();
    const fs::path target = fs::path("dir") / (getenv("ARCHIVE") ? getenv("ARCHIVE") : "faults.furl"),
                   out = L"out dir", more = L"in/a.txt";
    fs::create_directories("dir");
    const furl::Input in{L"in", L"in"};
    furl::CreateOptions o;
    o.threads = 6;
    o.password = password;
    if (const char* level = getenv("LEVEL")) o.level = (furl::Level)atoi(level);
    if (getenv("MUCH_TEXT")) furl::archive::patience.text = 0;
    if (getenv("MUCH_TEXT") || getenv("LARGE_FILES")) furl::archive::patience.file = 0;
    if (const char* threads = getenv("THREADS")) o.threads = (unsigned)atoi(threads);
    if (!furl::create(target, {&in, 1}, o)) return printf("create fails\n"), 1;
    std::unique_ptr<furl::Archive> archive;
    const auto open = [&] {
        auto a = furl::Archive::open(target, password);
        if (a) archive = std::move(*a);
        return a ? furl::Errc::ok : a.error().code;
    };
    const bool writes = mode == "create" || mode == "update";
    if (!writes && open() != furl::Errc::ok) return printf("open fails\n"), 1;
    furl::UpdateRequest request;
    request.add.push_back({more, L"in/a.txt"});
    std::vector<std::uint32_t> some;
    if (mode == "some") some = {2, 5};
    furl::ExtractOptions x;
    x.threads = 6;
    std::vector<furl::Skipped> skipped;
    std::wstring reason;
    const auto code = [&](const auto& r) {
        reason = r ? L"" : furl::describe(r.error());
        return r ? furl::Errc::ok : r.error().code;
    };
    const std::function<furl::Errc()> once = [&]() -> furl::Errc {
        skipped.clear();
        if (mode == "create") {
            auto r = furl::create(target, {&in, 1}, o);
            if (r) skipped = r->skipped;
            return code(r);
        }
        if (mode == "update") {
            auto r = furl::update(target, request, o);
            if (r) skipped = r->skipped;
            return code(r);
        }
        if (mode == "open") return code(furl::Archive::open(target, password));
        if (mode == "test") return code(archive->test());
        if (mode == "read") return code(archive->read(4));
        auto r = archive->extract(some, out, x);
        if (r) skipped = r->skipped;
        return code(r);
    };
    // what claims to have worked has to be right, whatever has failed
    const auto problem = [&](furl::Errc r) -> std::string {
        if (writes) {
            for (const auto& e : fs::directory_iterator("dir"))
                if (e.path().filename() != target.filename()) {
                    const auto n = e.path().filename().string();
                    fs::remove(e.path());
                    if (std::string(g_which) != "SetFileInformationByHandle") return "leaves " + n;
                }
            auto a = furl::Archive::open(target, password);
            if (!a) return "the archive cannot be opened";
            if (!(*a)->test()) return "the archive is damaged";
            if (r != furl::Errc::ok) return "";
            size_t n = 0;
            for (unsigned e = 0; e < (*a)->entries().size(); ++e) {
                const auto& entry = (*a)->entries()[e];
                if (entry.kind != furl::EntryKind::file) continue;
                ++n;
                const auto b = (*a)->read(e);
                const auto f = files.find(entry.path.substr(3));  // "in/"
                if (f == files.end() || !b || Bytes((const char*)b->data(), b->size()) != f->second)
                    return "the archive has something else in it";
            }
            size_t without = 0;
            for (const auto& s : skipped)
                without += s.path.filename() == L"sub" ? 4 : s.path.filename() == L"in" ? files.size() : 1;
            if (n + without < files.size()) return "files are missing without a word";
            if (mode == "update" && n < files.size()) return "the update has lost a file";
            return "";
        }
        if (mode != "extract" && mode != "some") return "";
        size_t claimed = 0;
        if (r == furl::Errc::ok)
            for (unsigned e = 0; e < archive->entries().size(); ++e) {
                const auto& entry = archive->entries()[e];
                if (entry.kind != furl::EntryKind::file || (mode == "some" && e != 2 && e != 5)) continue;
                bool said = false;
                for (const auto& s : skipped)
                    said |=
                        fs::path(entry.path).filename() == s.path.filename() || s.path.filename() == L"sub";
                if (said) continue;
                bool there;
                if (load(out / entry.path, there) != files[entry.path.substr(3)] || !there)
                    return "a file is not what it should be";
                ++claimed;
            }
        return "";
    };
    if (argc > 6) {  // pages: read|write, which view
        g_kind = std::string(argv[6]) == "write" ? FILE_MAP_WRITE : FILE_MAP_READ;
        g_view = argc > 7 ? atoi(argv[7]) : 0;
        const long long step = argc > 8 ? atoll(argv[8]) : 1;
        AddVectoredExceptionHandler(1, as_page_error);
        g_map = __imp_MapViewOfFile;
        DWORD old = 0;
        VirtualProtect(&__imp_MapViewOfFile, 8, PAGE_READWRITE, &old);
        __imp_MapViewOfFile = &map_with_bad_page;
        g_spoils_pages = true;
        g_which = "page";
        g_views = 0;
        if (once() != furl::Errc::ok) return printf("%s fails\n", mode.c_str()), 1;
        const long long pages = g_pages;
        const auto start = std::chrono::steady_clock::now();
        std::map<std::string, int> tally;
        long long k = from, n = 0;
        for (; k < pages; k += step) {
            if (std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() > seconds)
                break;
            fs::remove_all(out);
            g_now = k;
            g_since = GetTickCount64();
            g_views = 0;
            g_page_errors = 0;
            g_bad_page = nullptr;
            g_page = k;
            const auto r = once();
            g_page = -1;
            if (g_late.joinable()) g_late.join();
            const bool touched = g_page_errors > 0;
            ++n;
            ++tally[(touched ? "touched, " : "not touched, ") +
                    (r == furl::Errc::ok
                         ? skipped.empty() ? std::string("ok") : std::string("skips something")
                         : "error " + std::to_string((int)r))];
            if (touched && r == furl::Errc::ok && skipped.empty() && !writes && mode != "extract" &&
                mode != "some")
                printf("WRONG at page %lld: a page error has got lost\n", k);
            if (const std::string p = problem(r); !p.empty())
                printf("WRONG at page %lld: %s (%s)\n", k, p.c_str(),
                       r == furl::Errc::ok ? "said to have worked" : "said to have failed"),
                    fflush(stdout);
            g_since = 0;
        }
        printf("%s, %s view %d: %lld of %lld pages tried, up to %lld:", mode.c_str(), argv[6], g_view, n,
               pages, k);
        for (const auto& [how, m] : tally) printf(" %s: %d;", how.c_str(), m);
        printf("\n");
        fflush(stdout);
        _Exit(0);
    }
    install_all();
    const auto start = std::chrono::steady_clock::now();
    long long n = 0, ok = 0, all = 0, k = from;
    std::map<std::string, std::map<std::string, int>> tally;
    for (int i = 0; i < 2; ++i) {
        fs::remove_all(out);
        g_count = 0;
        if (const auto r = once(); r != furl::Errc::ok) return printf("%s fails\n", mode.c_str()), 1;
        all = g_count;
    }
    for (; k < all + 30; ++k) {
        if (std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() > seconds) break;
        fs::remove_all(out);
        g_which = "nothing";
        g_now = k;
        g_since = GetTickCount64();
        g_count = 0;
        g_fails = k;
        const auto r = once();
        g_fails = -1;
        ++n;
        ok += r == furl::Errc::ok;
        const std::string which = g_which.load();
        ++tally[which][r == furl::Errc::ok ? skipped.empty() ? "no harm" : "skips something"
                                           : "error " + std::to_string((int)r)];
        if (const std::string p = problem(r); !p.empty())
            printf("WRONG at call %lld, %s: %s (%s)\n", k, which.c_str(), p.c_str(),
                   r == furl::Errc::ok ? "said to have worked" : "said to have failed"),
                fflush(stdout);
        g_since = 0;
    }
    printf("%s: %lld of %lld calls tried, up to %lld\n", mode.c_str(), n, all, k);
    for (const auto& [which, t] : tally) {
        printf("   %-30s", which.c_str());
        for (const auto& [how, m] : t) printf(" %s: %d,", how.c_str(), m);
        printf("\n");
    }
    fflush(stdout);
    _Exit(0);
}
