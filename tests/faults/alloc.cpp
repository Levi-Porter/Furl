// Lets the allocations of furl::create fail one after the other: alloc.exe from step level seconds [test]
#include <windows.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <new>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include "archive/group.hpp"
#include "furl/furl.hpp"
std::atomic<long long> g_count{0}, g_fails{-1};
void* get(size_t n, size_t align) {
    if (g_count.fetch_add(1, std::memory_order_relaxed) == g_fails.load(std::memory_order_relaxed))
        throw std::bad_alloc();
    void* p = align > 16 ? _aligned_malloc(n ? n : 1, align) : malloc(n ? n : 1);
    if (!p) throw std::bad_alloc();
    return p;
}
void* operator new(size_t n) {
    return get(n, 0);
}
void* operator new(size_t n, std::align_val_t a) {
    return get(n, (size_t)a);
}
void operator delete(void* p) noexcept {
    free(p);
}
void operator delete(void* p, size_t) noexcept {
    free(p);
}
void operator delete(void* p, std::align_val_t a) noexcept {
    (size_t)a > 16 ? _aligned_free(p) : free(p);
}
void operator delete(void* p, size_t, std::align_val_t a) noexcept {
    (size_t)a > 16 ? _aligned_free(p) : free(p);
}
std::atomic<long long> g_now{0}, g_since{0};
void dead() {
    printf("TERMINATED at allocation %lld\n", (long long)g_now);
    fflush(stdout);
    if (IsDebuggerPresent()) DebugBreak();
    _Exit(2);
}
LONG WINAPI crashed(EXCEPTION_POINTERS* e) {
    printf("CRASHED at allocation %lld: %lx\n", (long long)g_now, e->ExceptionRecord->ExceptionCode);
    fflush(stdout);
    _Exit(2);
}
int main(int argc, char** argv) {
    namespace fs = std::filesystem;
    const long long from = atoll(argv[1]), step = atoll(argv[2]);
    furl::CreateOptions o;
    o.level = (furl::Level)atoi(argv[3]);
    if (getenv("MUCH_TEXT")) furl::archive::patience.text = 0;
    if (getenv("MUCH_TEXT") || getenv("LARGE_FILES")) furl::archive::patience.file = 0;
    o.threads = 6;
    const double seconds = atof(argv[4]);
    std::mt19937_64 rng(3);
    fs::create_directories("in");
    const auto save = [](const char* n, const std::string& b) {
        FILE* f = fopen(n, "wb");
        fwrite(b.data(), 1, b.size(), f);
        fclose(f);
    };
    std::string prose, source, table, noise, sound, copies, photo;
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
    fs::create_directories("in/x/y/z");
    fs::create_directories("in/w");
    save("in/x/1", "1");
    save("in/x/y/2", "2");
    save("in/x/y/z/3", "3");
    save("in/w/4", "4");
    save("in/a.txt", prose), save("in/b.cpp", source), save("in/c.dat", table), save("in/d.zip", noise),
        save("in/e.wav", sound), save("in/f.bin", copies), save("in/h.jpg", photo);
    {
        char w[260];
        GetWindowsDirectoryA(w, 260);
        CopyFileA((std::string(w) + "\\System32\\shlwapi.dll").c_str(), "in/g.dll", FALSE);
    }
    std::set_terminate(dead);
    SetUnhandledExceptionFilter(crashed);
    std::thread watch([] {
        for (;;) {
            Sleep(200);
            const auto s = g_since.load();
            if (s && GetTickCount64() - s > 5000) {
                printf("HANGS at allocation %lld\n", (long long)g_now);
                fflush(stdout);
                if (IsDebuggerPresent()) DebugBreak();
                _Exit(3);
            }
        }
    });
    watch.detach();
    const furl::Input in{L"in", L"in"};
    const fs::path target = getenv("ARCHIVE") ? getenv("ARCHIVE") : "alloc.furl";
    const auto start = std::chrono::steady_clock::now();
    const std::string mode = argc > 5 ? argv[5] : "create";
    const fs::path out = L"out dir", more = L"in/a.txt";
    long long n = 0, ok = 0, all = 0, k = from;
    if (!furl::create(target, {&in, 1}, o)) return printf("create fails\n"), 1;
    std::unique_ptr<furl::Archive> archive;
    {
        auto a = furl::Archive::open(target);
        if (!a) return printf("open fails\n"), 1;
        archive = std::move(*a);
    }
    if (mode == "update" || mode == "create") archive.reset();
    furl::UpdateRequest request;
    request.add.push_back({more, L"in/a.txt"});
    std::vector<std::uint32_t> some;
    if (mode == "some" || mode == "part") some = {2, 6};
    furl::ExtractOptions x;
    x.threads = 6;
    const auto code = [](const auto& r) { return r ? furl::Errc::ok : r.error().code; };
    const std::function<furl::Errc()> once = [&]() -> furl::Errc {
        if (mode == "create") return code(furl::create(target, {&in, 1}, o));
        if (mode == "update") return code(furl::update(target, request, o));
        if (mode == "open") return code(furl::Archive::open(target));
        if (mode == "test") return code(archive->test());
        if (mode == "read") return code(archive->read(6));
        if (mode == "part") return code(archive->read(6, 100000));
        return code(archive->extract(some, out, x));
    };
    const auto good = [&] {
        if (mode != "create" && mode != "update") return archive->test().has_value();
        auto a = furl::Archive::open(target);
        return a && (*a)->test().has_value();
    };
    for (int i = 0; i < 2; ++i) {
        g_count = 0;
        if (once() != furl::Errc::ok) return printf("%s fails\n", mode.c_str()), 1;
        all = g_count;
    }
    for (; k < all + 50; k += step) {
        if (std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() > seconds) break;
        g_now = k;
        g_since = GetTickCount64();
        g_count = 0;
        g_fails = k;
        const auto r = once();
        g_fails = -1;
        ++n;
        if (r != furl::Errc::ok && r != furl::Errc::out_of_memory && r != furl::Errc::io)
            printf("reason %d at allocation %lld\n", (int)r, k);
        if (r == furl::Errc::ok) ++ok;
        // what comes out must be good; an update that fails must leave the old archive
        if ((r == furl::Errc::ok && mode != "update" || mode == "update") && !good())
            printf("WRONG at allocation %lld\n", k);
        g_since = 0;
    }
    printf("%s: ", mode.c_str());
    printf("%lld of %lld allocations tried, up to %lld: %lld times it worked all the same\n", n, all, k, ok);
    fflush(stdout);
    _Exit(0);
}
