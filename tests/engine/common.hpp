// What the tests of the engine have in common: checks, made-up contents, folders that can be compared.
#pragma once

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <map>
#include <random>
#include <span>
#include <string>
#include <vector>

#include "furl/furl.hpp"

namespace test {

using namespace furl;
using Bytes = std::vector<std::byte>;
using Rng = std::mt19937_64;

inline int g_failures = 0;
inline long long g_checks = 0;

inline std::string narrow(std::wstring_view s) {
    std::string out;
    for (wchar_t c : s) out += c < 128 ? static_cast<char>(c) : '?';
    return out;
}
inline void fail(const std::string& what) {
    std::printf("  FAILED: %s\n", what.c_str());
    std::fflush(stdout);
    if (++g_failures >= 25) std::_Exit(1);
}
inline bool check(bool ok, const std::string& what) {
    ++g_checks;
    if (!ok) fail(what);
    return ok;
}
template <class T>
inline bool succeeded(const Result<T>& r, const std::string& what) {
    return check(r.has_value(), what + (r ? "" : ": " + narrow(describe(r.error()))));
}
template <class T>
inline bool failed_with(const Result<T>& r, Errc code, const std::string& what) {
    return check(!r && r.error().code == code,
                 what + (r ? ": succeeded" : ": " + narrow(describe(r.error()))));
}

// ---- files
// ----------------------------------------------------------------------------------------------------

// Paths of any length.
inline fs::path far_reaching(const fs::path& p) {
    const std::wstring s = fs::absolute(p).make_preferred().native();
    return s.starts_with(L"\\\\") ? fs::path(s) : fs::path(L"\\\\?\\" + s);
}

inline Bytes load(const fs::path& p) {
    std::ifstream f(far_reaching(p), std::ios::binary);
    f.seekg(0, std::ios::end);
    Bytes b(static_cast<std::size_t>(std::max<std::streamoff>(f.tellg(), 0)));
    f.seekg(0);
    f.read(reinterpret_cast<char*>(b.data()), static_cast<std::streamsize>(b.size()));
    return b;
}
inline void save(const fs::path& p, std::span<const std::byte> b) {
    std::error_code e;
    fs::create_directories(far_reaching(p.parent_path()), e);
    std::ofstream f(far_reaching(p), std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

class Content {
  public:
    explicit Content(Rng& rng) : rng_(rng) {
        for (int i = 0; i < 700; ++i) {
            std::string w;
            for (std::size_t n = 2 + rng_() % 9; n; --n)
                w += static_cast<char>('a' + std::min(rng_() % 26, rng_() % 26));
            words_.push_back(w);
        }
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        program_ = load(self);
    }
    enum Kind {
        zeros,
        random,
        text,
        code,
        table,
        program,
        repeats,
        sound,
        dense,
        wide,
        foreign,
        mixed,
        kKinds
    };

    Bytes make(int kind, std::size_t n) {
        Bytes b;
        b.reserve(n + 64);
        const auto put = [&](std::string_view s) {
            for (char c : s) b.push_back(static_cast<std::byte>(c));
        };
        switch (kind) {
            case zeros:
                b.resize(n);
                break;
            case random:
                for (; b.size() < n;)
                    put(std::string_view(reinterpret_cast<const char*>(&(word_ = rng_())), 8));
                break;
            case text:
                while (b.size() < n) {
                    std::string w = words_[rng_() % (1 + rng_() % words_.size())];
                    if (rng_() % 9 == 0) w[0] = static_cast<char>(w[0] - 32);
                    put(w);
                    put(rng_() % 11 == 0 ? ". " : rng_() % 14 == 0 ? "\r\n" : " ");
                }
                break;
            case code:
                while (b.size() < n) {
                    put("    if (" + words_[rng_() % 40] + "_" + words_[rng_() % 9] +
                        " == " + std::to_string(rng_() % 100) + ") return " + words_[rng_() % 30] + ";\n");
                }
                break;
            case table:
                for (std::uint32_t i = 0; b.size() < n; ++i) {
                    const std::uint32_t row[4] = {i, 1000 + i * 7 + static_cast<std::uint32_t>(rng_() % 5),
                                                  static_cast<std::uint32_t>(rng_() % 300), 0x3f800000u};
                    put(std::string_view(reinterpret_cast<const char*>(row), sizeof row));
                }
                break;
            case program: {
                const std::size_t at = program_.size() > n ? rng_() % (program_.size() - n) : 0;
                b.assign(program_.begin() + static_cast<std::ptrdiff_t>(at),
                         program_.begin() + static_cast<std::ptrdiff_t>(std::min(at + n, program_.size())));
                while (b.size() < n) b.push_back(program_[rng_() % program_.size()]);
                break;
            }
            case repeats: {
                const Bytes part = make(random, 700 + rng_() % 3000);
                while (b.size() < n) {
                    b.insert(b.end(), part.begin(), part.end());
                    if (rng_() % 4 == 0) put(words_[rng_() % words_.size()]);
                }
                break;
            }
            case sound:  // two channels of 16 bits
                for (std::uint32_t i = 0; b.size() < n; ++i)
                    for (const std::uint32_t pitch : {97u, 131u}) {
                        const std::uint32_t at = i * pitch % 32768, wave = at < 16384 ? at : 32768 - at;
                        const auto v = static_cast<std::uint16_t>(wave / 2 - 4096 + rng_() % 32);
                        put(std::string_view(reinterpret_cast<const char*>(&v), sizeof v));
                    }
                break;
            case dense:  // like the pictures of a camera: not random, but next to nothing can be saved
                while (b.size() < n)
                    b.push_back(static_cast<std::byte>(rng_() % 10 ? rng_() : rng_() % 16 * 16));
                break;
            case wide:  // UTF-16 with its mark, and now and then a letter of another kind
                put("\xff\xfe");
                while (b.size() < n) {
                    for (const char c : words_[rng_() % (1 + rng_() % words_.size())] + " ") {
                        const auto letter = static_cast<std::uint16_t>(rng_() % 99 ? c : rng_());
                        put(std::string_view(reinterpret_cast<const char*>(&letter), sizeof letter));
                    }
                }
                break;
            case foreign:  // UTF-8 with two bytes to a letter
                while (b.size() < n) {
                    for (const char c : words_[rng_() % (1 + rng_() % words_.size())]) {
                        const int letter = 0x430 + (c - 'a') % 32;
                        b.push_back(static_cast<std::byte>(0xc0 | letter >> 6));
                        b.push_back(static_cast<std::byte>(0x80 | (letter & 63)));
                    }
                    put(rng_() % 11 == 0 ? ".\n" : " ");
                }
                break;
            default:
                while (b.size() < n) {
                    const Bytes part = make(static_cast<int>(rng_() % mixed), 1 + rng_() % (n / 3 + 1));
                    b.insert(b.end(), part.begin(), part.end());
                }
        }
        b.resize(n);
        return b;
    }

  private:
    Rng& rng_;
    std::uint64_t word_ = 0;
    std::vector<std::string> words_;
    Bytes program_;
};

struct Seen {
    bool folder = false;
    std::uint32_t attributes = 0;
    std::uint64_t modified = 0;
    Bytes data;
};
using Tree = std::map<std::wstring, Seen>;

inline Tree look(const fs::path& where) {
    Tree t;
    const fs::path root = far_reaching(where);
    for (const auto& e : fs::recursive_directory_iterator(root)) {
        Seen s;
        s.folder = e.is_directory();
        WIN32_FILE_ATTRIBUTE_DATA d{};
        GetFileAttributesExW(e.path().c_str(), GetFileExInfoStandard, &d);
        s.attributes = d.dwFileAttributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN);
        s.modified = static_cast<std::uint64_t>(d.ftLastWriteTime.dwHighDateTime) << 32 |
                     d.ftLastWriteTime.dwLowDateTime;
        if (!s.folder) s.data = load(e.path());
        std::wstring name = e.path().native().substr(root.native().size() + 1);
        std::ranges::replace(name, L'\\', L'/');
        t.emplace(std::move(name), std::move(s));
    }
    return t;
}
inline bool same(const Tree& a, const Tree& b, const std::string& what, bool times = true) {
    if (!check(a.size() == b.size(),
               what + ": " + std::to_string(a.size()) + " entries became " + std::to_string(b.size())))
        return false;
    for (const auto& [name, x] : a) {
        const auto it = b.find(name);
        if (!check(it != b.end(), what + ": " + narrow(name) + " is missing")) return false;
        const Seen& y = it->second;
        if (!check(x.folder == y.folder && x.data == y.data, what + ": " + narrow(name) + " differs"))
            return false;
        if (!check(!times || x.modified == y.modified, what + ": " + narrow(name) + " has another time"))
            return false;
        if (!check(x.attributes == y.attributes, what + ": " + narrow(name) + " has other attributes"))
            return false;
    }
    return true;
}

// ---- a private folder for one test
// ------------------------------------------------------------------------------

class Scratch {
  public:
    Scratch(const fs::path& base, const std::string& name) : path_(base / name) {
        fs::create_directories(path_);
    }
    [[nodiscard]] fs::path operator/(const fs::path& p) const { return path_ / p; }
    // A folder nobody has used yet.
    [[nodiscard]] fs::path fresh() {
        const fs::path p = path_ / ("x" + std::to_string(++count_));
        fs::create_directories(p);
        return p;
    }

  private:
    fs::path path_;
    int count_ = 0;
};

struct Context {
    fs::path base;
    Rng rng;
    bool quick = false;
    std::vector<fs::path> real;
};

inline Result<Stats> pack(const fs::path& archive, const fs::path& source, const CreateOptions& o = {}) {
    // the contents of the folder, not the folder itself
    std::vector<Input> in;
    for (const auto& e : fs::directory_iterator(source)) in.push_back({e.path(), {}});
    return create(archive, in, o);
}
inline Result<Stats> unpack(const fs::path& archive, const fs::path& to, std::wstring_view password = {},
                            const ExtractOptions& o = {}) {
    auto a = Archive::open(archive, password);
    if (!a) return std::unexpected(a.error());
    return (*a)->extract({}, to, o);
}
inline void round_trip(Scratch& s, const fs::path& source, const CreateOptions& o, const std::string& what) {
    const fs::path archive = s / "round.furl";
    if (!succeeded(pack(archive, source, o), what + ": create")) return;
    auto a = Archive::open(archive, o.password);
    if (!succeeded(a, what + ": open")) return;
    succeeded((*a)->test(), what + ": test");
    const fs::path to = s.fresh();
    if (succeeded((*a)->extract({}, to), what + ": extract")) same(look(source), look(to), what);
}

inline constexpr Level kLevels[] = {Level::store, Level::fast, Level::balanced, Level::maximum};
inline const char* name_of(Level l) {
    constexpr const char* n[] = {"store", "fast", "balanced", "maximum"};
    return n[static_cast<int>(l)];
}

inline void some_files(const fs::path& root, Rng& rng, Content& content, int count, std::size_t most) {
    const wchar_t* const folders[] = {L"",       L"docs",     L"docs/deep/er", L"Größe ünïcode",
                                      L"日本語", L"src/a b c"};
    const wchar_t* const ends[] = {L".txt", L".cpp", L".dat", L".exe", L"", L".log"};
    for (int i = 0; i < count; ++i) {
        const std::size_t size = rng() % (1 + rng() % most);
        save(root / folders[rng() % 6] / (L"file " + std::to_wstring(i) + ends[rng() % 6]),
             content.make(static_cast<int>(rng() % Content::kKinds), size));
    }
}

// ---- running

struct Test {
    const char* name;
    void (*run)(Context&);
};
// Understands --quick, --keep, --seed N, --only GROUP, --processors N (as if there were no more); everything
// else is a folder with real files.
inline int run(int argc, char** argv, std::span<const Test> tests) {
    Context c;
    std::uint64_t seed = 1;
    std::string only;
    bool keep = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--quick") {
            c.quick = true;
        } else if (a == "--keep") {
            keep = true;
        } else if (a == "--seed" && i + 1 < argc) {
            seed = std::stoull(argv[++i]);
        } else if (a == "--only" && i + 1 < argc) {
            only = argv[++i];
        } else if (a == "--processors" && i + 1 < argc) {
            SetProcessAffinityMask(GetCurrentProcess(), (DWORD_PTR{1} << std::stoul(argv[++i])) - 1);
        } else {
            c.real.push_back(fs::absolute(a));
        }
    }
    c.base = fs::temp_directory_path() / ("furl-test-" + std::to_string(GetCurrentProcessId()));
    for (const auto& t : tests) {
        if (!only.empty() && only != t.name) continue;
        c.rng.seed(seed * 1000003 + static_cast<std::uint64_t>(&t - tests.data()));
        const auto start = std::chrono::steady_clock::now();
        const int before = g_failures;
        const long long checks = g_checks;
        t.run(c);
        std::printf("%-10s %s, %lld checks, %.1f s\n", t.name, g_failures == before ? "ok" : "FAILED",
                    g_checks - checks,
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
        std::fflush(stdout);
    }
    if (!keep) {
        // read-only files resist
        std::error_code e;
        for (auto it = fs::recursive_directory_iterator(c.base, e); it != fs::recursive_directory_iterator();
             it.increment(e))
            SetFileAttributesW((L"\\\\?\\" + it->path().native()).c_str(), FILE_ATTRIBUTE_NORMAL);
        fs::remove_all(L"\\\\?\\" + c.base.native(), e);
    }
    if (g_failures) {
        std::printf("%d of %lld checks FAILED\n", g_failures, g_checks);
    } else {
        std::printf("all %lld checks passed\n", g_checks);
    }
    return g_failures != 0;
}

}  // namespace test
