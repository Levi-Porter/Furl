// A fake engine for working on the app: believable archives and believable timing, no files touched, ever.
//
//   any.furl      a mixed project of a few thousand entries
//   any.zip       the same as an archive of another kind; the name says which: any.7z, any.tar.gz ...
//   any.rar       and of a kind that can only be read: any.iso, any.tar.lz4, any.gz ...
//   huge.*        1,000,000 entries, half of them in one folder
//   empty.*       nothing at all
//   locked.*      needs the password "furl"
//   broken.*      fails with Errc::corrupt
//   *torn*        opens, but the end is missing: extracting or testing everything says so in the end
//   *damaged*     one of its files is damaged
//   strange.*     fails with Errc::unsupported
//   links.*       has something in it that would get lost, so it cannot be changed whatever its kind
//   *quick*       jobs take 0.3 s instead of 4 s
//   *clean*       jobs without conflicts and skipped files
// What create() made in this process opens again as the kind it was asked for, with its password.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cwctype>
#include <format>
#include <map>
#include <mutex>
#include <random>
#include <thread>

#include "furl/furl.hpp"

namespace furl {
namespace {

using Clock = std::chrono::steady_clock;

constexpr std::uint64_t kDay = 864'000'000'000ull;
constexpr std::uint64_t kLatest = 134'108'352'000'000'000ull;  // a day in December 2025

std::wstring lower(std::wstring text) {
    for (auto& ch : text) ch = static_cast<wchar_t>(std::towlower(ch));
    return text;
}
std::wstring stem_of(const fs::path& p) {
    auto name = lower(p.filename().wstring());
    name.resize(name.size() - extension_length(name));
    return name;
}
bool has(const std::wstring& text, std::wstring_view part) {
    return text.find(part) != text.npos;
}

// ---------------------------------------------------------------------------------------------
// Contents
// ---------------------------------------------------------------------------------------------

class Tree {
  public:
    explicit Tree(std::uint64_t seed) : random_(seed) {}

    void folder(const std::wstring& path, std::uint64_t age_days) {
        entries_.push_back(
            {.path = path, .kind = EntryKind::folder, .modified = when(age_days), .attributes = 0x10});
    }
    void file(const std::wstring& path, double typical_size, double ratio, std::uint64_t newest_days = 1) {
        // Sizes in the wild spread over orders of magnitude around a typical one.
        std::lognormal_distribution<double> spread(0.0, 0.75);
        const auto size = static_cast<std::uint64_t>(std::max(0.0, typical_size * spread(random_)));
        const double r = std::clamp(ratio * uniform(0.75, 1.25), 0.02, 1.0);
        entries_.push_back(
            {.path = path,
             .kind = EntryKind::file,
             .size = size,
             .packed = std::min(size, static_cast<std::uint64_t>(static_cast<double>(size) * r) + 24),
             .modified = when(newest_days + static_cast<std::uint64_t>(std::pow(uniform(0, 1), 3) * 900)),
             .attributes = 0x20,
             .checksum = random_()});
    }
    double uniform(double a, double b) { return std::uniform_real_distribution<double>(a, b)(random_); }
    std::size_t below(std::size_t n) { return std::uniform_int_distribution<std::size_t>(0, n - 1)(random_); }
    template <std::size_t N>
    std::wstring pick(const std::array<const wchar_t*, N>& from) {
        return from[below(N)];
    }

    std::vector<Entry> take() {
        std::ranges::sort(entries_, {}, &Entry::path);
        const auto [last, end] = std::ranges::unique(entries_, {}, &Entry::path);
        entries_.erase(last, end);
        return std::move(entries_);
    }

  private:
    std::uint64_t when(std::uint64_t days) {
        return kLatest - days * kDay - static_cast<std::uint64_t>(uniform(0, 1) * static_cast<double>(kDay));
    }
    std::mt19937_64 random_;
    std::vector<Entry> entries_;
};

constexpr std::array kNouns = {L"anchor",     L"beacon",  L"buoy",    L"cargo",   L"chart",  L"compass",
                               L"crane",      L"current", L"deck",    L"dock",    L"ferry",  L"fog",
                               L"harbour",    L"horizon", L"hull",    L"jetty",   L"keel",   L"lantern",
                               L"lighthouse", L"mast",    L"mooring", L"pier",    L"pilot",  L"quay",
                               L"rigging",    L"rope",    L"rudder",  L"sail",    L"signal", L"tide",
                               L"tug",        L"wake",    L"water",   L"weather", L"winch"};
constexpr std::array kRoles = {L"cache",  L"controller", L"editor",    L"factory", L"index", L"layout",
                               L"loader", L"model",      L"panel",     L"parser",  L"pool",  L"queue",
                               L"reader", L"renderer",   L"scheduler", L"state",   L"store", L"system",
                               L"table",  L"test",       L"view",      L"writer"};

std::vector<Entry> project() {
    Tree t(20'251'221);
    // Source code: many small files that shrink well.
    t.folder(L"src", 1);
    for (const auto* module : {L"audio", L"core", L"editor", L"engine", L"net", L"physics", L"render",
                               L"scripting", L"ui", L"world"}) {
        const std::wstring base = std::wstring(L"src/") + module;
        t.folder(base, 1);
        for (int i = 0; i < 74; ++i) {
            const auto name = base + L"/" + t.pick(kNouns) + L"_" + t.pick(kRoles);
            t.file(name + L".cpp", 14'000, 0.19);
            t.file(name + L".hpp", 3'600, 0.26);
        }
        t.folder(base + L"/detail", 5);
        for (int i = 0; i < 18; ++i)
            t.file(base + L"/detail/" + t.pick(kNouns) + L"_" + t.pick(kRoles) + L".inl", 5'200, 0.24);
    }
    t.folder(L"src/render/shaders", 3);
    for (int i = 0; i < 96; ++i)
        t.file(
            L"src/render/shaders/" + t.pick(kNouns) + L"_" + t.pick(kNouns) + (i % 2 ? L".vert" : L".frag"),
            2'900, 0.3);

    // Textures, sprites, photographs.
    t.folder(L"assets", 2);
    t.folder(L"assets/textures", 2);
    for (const auto* set : {L"harbour", L"interior", L"ships", L"sky", L"terrain"}) {
        const std::wstring base = std::wstring(L"assets/textures/") + set;
        t.folder(base, 8);
        for (int i = 0; i < 38; ++i) {
            const auto name = std::format(L"{}/{}_{:02}", base, t.pick(kNouns), i + 1);
            t.file(name + L"_albedo.png", 96'000, 0.93), t.file(name + L"_normal.dds", 170'000, 0.52);
        }
    }
    t.folder(L"assets/reference", 30);
    for (int i = 0; i < 64; ++i)
        t.file(std::format(L"assets/reference/IMG_{:04}.jpg", 2217 + i * 3), 310'000, 0.985, 20);

    // Sound.
    t.folder(L"assets/audio", 4), t.folder(L"assets/audio/music", 4), t.folder(L"assets/audio/effects", 4);
    for (const auto* track :
         {L"01 Morning on the quay", L"02 Slack water", L"03 The long pier", L"04 Fog signal",
          L"05 Under way", L"06 Night ferry", L"07 Lanterns", L"08 Home before the tide"})
        t.file(std::wstring(L"assets/audio/music/") + track + L".flac", 2'100'000, 0.97, 12);
    for (int i = 0; i < 140; ++i)
        t.file(std::format(L"assets/audio/effects/{}_{:02}.wav", t.pick(kNouns), i % 12 + 1), 88'000, 0.58);

    // Programs and libraries.
    t.folder(L"bin", 1);
    for (const auto* name : {L"harbour.exe", L"harbour-editor.exe", L"asset-packer.exe"})
        t.file(std::wstring(L"bin/") + name, 4'600'000, 0.31);
    for (const auto* name :
         {L"physics.dll", L"audio.dll", L"net.dll", L"scripting.dll", L"d3dcompiler_47.dll", L"freetype.dll"})
        t.file(std::wstring(L"bin/") + name, 1'400'000, 0.34);
    t.folder(L"bin/symbols", 1);
    for (const auto* name : {L"harbour.pdb", L"harbour-editor.pdb", L"physics.pdb"})
        t.file(std::wstring(L"bin/symbols/") + name, 7'200'000, 0.17);

    // Writing, in many languages.
    t.folder(L"docs", 6), t.folder(L"docs/guides", 9), t.folder(L"docs/meeting notes", 2);
    for (const auto* name :
         {L"Getting started.md", L"Building on Windows.md", L"Level design.md", L"Lighting.md",
          L"Sound direction.md", L"Release checklist.md", L"Style guide.pdf",
          L"Contract - final (signed).pdf", L"Budget 2026.xlsx", L"Pitch.pptx"})
        t.file(std::wstring(L"docs/guides/") + name, 42'000, 0.36);
    for (int month = 1; month <= 12; ++month)
        for (int day : {3, 10, 17, 24})
            t.file(std::format(L"docs/meeting notes/2025-{:02}-{:02}.md", month, day), 6'400, 0.38);
    t.folder(L"localisation", 3);
    for (const auto* name :
         {L"English.json", L"Deutsch.json", L"Français.json", L"Español.json", L"Português (Brasil).json",
          L"Polski.json", L"Čeština.json", L"Türkçe.json", L"Ελληνικά.json", L"Русский.json",
          L"Українська.json", L"العربية.json", L"עברית.json", L"हिन्दी.json", L"ไทย.json", L"한국어.json",
          L"日本語.json", L"简体中文.json", L"繁體中文.json"})
        t.file(std::wstring(L"localisation/") + name, 118'000, 0.24);
    t.folder(L"localisation/港の歌 - 歌詞と注釈", 14);
    for (const auto* name : {L"第一章 朝の埠頭.txt", L"第二章 霧笛.txt", L"第三章 帰港.txt"})
        t.file(std::wstring(L"localisation/港の歌 - 歌詞と注釈/") + name, 21'000, 0.42);

    // Deep folders and long names.
    std::wstring deep = L"tools";
    t.folder(deep, 5);
    for (const auto* part : {L"asset-pipeline", L"plugins", L"texture-compression", L"vendor", L"third-party",
                             L"bc7enc", L"test-data", L"expected-output"}) {
        deep += std::wstring(L"/") + part;
        t.folder(deep, 40);
        t.file(deep + L"/README.md", 2'800, 0.4);
    }
    t.file(deep +
               L"/A very long file name that somebody exported from a presentation tool without ever looking "
               L"at it - copy (2) - reviewed.png",
           640'000, 0.96);
    for (int i = 0; i < 60; ++i) t.file(std::format(L"{}/case_{:03}.bin", deep, i + 1), 36'000, 0.7);
    for (int i = 0; i < 40; ++i)
        t.file(L"tools/" + t.pick(kNouns) + L"_" + t.pick(kRoles) + L".py", 5'100, 0.27);

    t.folder(L"tests", 2);
    for (int i = 0; i < 180; ++i)
        t.file(L"tests/" + t.pick(kNouns) + L"_" + t.pick(kRoles) + L"_test.cpp", 7'400, 0.2);
    t.folder(L"tests/empty folder", 60);

    t.file(L"README.md", 7'200, 0.4), t.file(L"LICENSE.txt", 11'300, 0.33),
        t.file(L"CHANGELOG.md", 48'000, 0.31);
    t.file(L"CMakeLists.txt", 6'100, 0.28), t.file(L"harbour.sln", 9'400, 0.16),
        t.file(L".gitignore", 900, 0.5);
    t.file(L"build.ps1", 3'100, 0.4), t.file(L"cover.png", 740'000, 0.95),
        t.file(L"trailer.mp4", 9'800'000, 0.99);
    return t.take();
}

std::vector<Entry> huge() {
    std::vector<Entry> out;
    out.reserve(1'000'000);
    std::mt19937_64 random(7);
    const auto add = [&](std::wstring path, std::uint64_t typical, unsigned percent) {
        const auto size = typical / 2 + random() % typical;
        out.push_back({.path = std::move(path),
                       .size = size,
                       .packed = size * percent / 100,
                       .modified = kLatest - random() % (kDay * 600),
                       .attributes = 0x20,
                       .checksum = random()});
    };
    out.push_back({.path = L"frames", .kind = EntryKind::folder, .modified = kLatest, .attributes = 0x10});
    for (int i = 0; i < 500'000; ++i) add(std::format(L"frames/frame_{:06}.png", i), 180'000, 94);
    out.push_back({.path = L"sensors", .kind = EntryKind::folder, .modified = kLatest, .attributes = 0x10});
    for (int station = 0; station < 498; ++station) {
        const auto base = std::format(L"sensors/station {:03}", station);
        out.push_back({.path = base, .kind = EntryKind::folder, .modified = kLatest, .attributes = 0x10});
        for (int i = 0; i < 1000; ++i)
            add(std::format(L"{}/{}-{:03}.{}", base, kNouns[random() % kNouns.size()], i,
                            i % 5 ? L"csv" : L"json"),
                24'000, 11);
    }
    while (out.size() < 1'000'000) add(std::format(L"sensors/summary {}.log", out.size()), 9'000, 9);
    std::ranges::sort(out, {}, &Entry::path);
    return out;
}

// ---------------------------------------------------------------------------------------------
// Pretend work
// ---------------------------------------------------------------------------------------------

// Counts up to `total` bytes over `seconds`, with a speed that wanders, naming files as it goes.
class Work {
  public:
    Work(Phase phase, std::uint64_t total, double ratio, std::uint32_t files, double seconds,
         const ProgressFn& progress, std::stop_token stop)
        : phase_(phase),
          total_(total),
          ratio_(ratio),
          files_(files),
          seconds_(seconds),
          progress_(progress),
          stop_(std::move(stop)) {}

    // `name(i)` gives the i-th file; `at_file(i)` may stop the work by returning false.
    template <class Name, class AtFile>
    bool run(Name&& name, AtFile&& at_file) {
        const auto start = Clock::now();
        double paused = 0, done = 0;
        std::uint32_t last_file = 0;
        for (;;) {
            if (stop_.stop_requested()) return false;
            const double t = std::min(
                1.0, (std::chrono::duration<double>(Clock::now() - start).count() - paused) / seconds_);
            done = t + 0.035 * std::sin(t * 9.4248) * (1 - t) + 0.02 * std::sin(t * 25.1327) * (1 - t);
            done = std::clamp(t >= 1 ? 1.0 : done, 0.0, 1.0);
            const auto file = std::min(files_, static_cast<std::uint32_t>(done * files_));
            for (; last_file < file; ++last_file) {
                const auto before = Clock::now();
                if (!at_file(last_file)) return false;
                paused += std::chrono::duration<double>(Clock::now() - before).count();
            }
            const auto current = files_ ? name(std::min(file, files_ - 1)) : std::wstring();
            Progress p;
            p.phase = t >= 1 ? Phase::finishing : phase_;
            p.bytes_total = total_,
            p.bytes_done = static_cast<std::uint64_t>(done * static_cast<double>(total_));
            p.bytes_packed = static_cast<std::uint64_t>(static_cast<double>(p.bytes_done) * ratio_);
            p.files_total = files_, p.files_done = file;
            p.seconds = std::chrono::duration<double>(Clock::now() - start).count();
            p.current = current;
            if (progress_) progress_(p);
            if (t >= 1) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
    }

  private:
    Phase phase_;
    std::uint64_t total_;
    double ratio_;
    std::uint32_t files_;
    double seconds_;
    const ProgressFn& progress_;
    std::stop_token stop_;
};

double duration_for(const fs::path& path, double normal) {
    return has(stem_of(path), L"quick") ? 0.3 : normal;
}

// What update() did to an archive in this process, so that opening it again shows the change.
struct Edits {
    std::vector<std::wstring> added, removed;
};
std::mutex g_edits_mutex;
std::map<std::wstring, Edits> g_edits;

// What an archive is, by its name or by how it was created.
struct Nature {
    Format format = Format::furl;
    std::wstring password;
};
std::map<std::wstring, Nature> g_created;  // same mutex

Nature nature_of(const fs::path& path) {
    const std::lock_guard lock(g_edits_mutex);
    if (const auto it = g_created.find(lower(path.wstring())); it != g_created.end()) return it->second;
    return {format_of(path).value_or(Format::other), stem_of(path) == L"locked" ? L"furl" : L""};
}

std::wstring name_of(Format format, const fs::path& path) {
    if (const auto* info = find_format(format)) return std::wstring(info->name);
    auto name = path.filename().wstring();
    name = name.substr(name.size() - extension_length(name) + 1);
    for (auto& ch : name) ch = static_cast<wchar_t>(std::towupper(ch));
    if (name == L"RAR") return L"RAR 5";
    if (const auto dot = name.find(L'.'); dot != name.npos) name.replace(dot, 1, L", ");
    return name;
}

class MockArchive final : public Archive {
  public:
    MockArchive(fs::path path, std::vector<Entry> entries, Format format, bool encrypted)
        : path_(std::move(path)), entries_(std::move(entries)) {
        const bool own = format == Format::furl;
        info_.format = format, info_.format_name = name_of(format, path_);
        info_.can_change = format != Format::other && !has(stem_of(path_), L"links") && !torn();
        info_.encrypted = encrypted;
        info_.has_checksums = format != Format::tar && info_.format_name != L"ISO";
        if (own) info_.created = kLatest + 3 * kDay, info_.format_version = 1;
        for (auto& e : entries_) {
            if (!own) e.checksum = 0;
            if (format == Format::tar) e.packed = e.size;
        }
        std::map<std::wstring, MethodShare> methods;
        for (const auto& e : entries_) {
            if (e.kind == EntryKind::folder) {
                ++info_.folders;
                continue;
            }
            ++info_.files;
            info_.bytes_unpacked += e.size, info_.bytes_packed += e.packed;
            const double r = e.size ? static_cast<double>(e.packed) / static_cast<double>(e.size) : 0;
            const wchar_t* name = r > 0.9    ? L"Stored"
                                  : r > 0.45 ? L"Picture and sound"
                                  : e.path.ends_with(L".exe") || e.path.ends_with(L".dll") ? L"Executable"
                                                                                           : L"Text";
            auto& m = methods[own                     ? std::wstring(name)
                              : format != Format::zip ? info_.format_name
                              : r > 0.9               ? L"Stored"
                                                      : L"Deflate"];
            m.bytes_in += e.size, m.bytes_packed += e.packed;
        }
        info_.bytes_packed += 412 + info_.files * (own ? 6ull : 600ull);
        const auto* kind = find_format(format);
        if (info_.files && kind && kind->comments)
            info_.comment = L"Nightly build of the harbour project, with symbols.";
        for (auto& [name, m] : methods) m.name = name, info_.methods.push_back(m);
        std::ranges::sort(info_.methods, std::greater{}, &MethodShare::bytes_in);
        if (!own) return;
        info_.blocks = static_cast<std::uint32_t>(info_.bytes_unpacked / (4u << 20) + (info_.files > 0));
        info_.bytes_deduplicated = info_.bytes_unpacked / 37;
    }

    const fs::path& path() const noexcept override { return path_; }
    const ArchiveInfo& info() const noexcept override { return info_; }
    std::span<const Entry> entries() const noexcept override { return entries_; }

    Result<Stats> extract(std::span<const std::uint32_t> which, const fs::path& destination,
                          const ExtractOptions& options, const ProgressFn& progress,
                          std::stop_token stop) override {
        const auto files = files_in(which);
        Stats stats;
        for (const auto i : files)
            stats.bytes_in += entries_[i].size, stats.bytes_packed += entries_[i].packed;
        const double seconds = files.size() == 1 ? 0.12 : duration_for(path_, 4.0);
        const bool clean = has(stem_of(path_), L"clean") || files.size() == 1;
        const auto start = Clock::now();
        const auto total = static_cast<std::uint32_t>(files.size());
        Work work(Phase::extracting, stats.bytes_in,
                  stats.bytes_in
                      ? static_cast<double>(stats.bytes_packed) / static_cast<double>(stats.bytes_in)
                      : 1,
                  total, seconds, progress, stop);
        bool aborted = false;
        const bool finished = work.run(
            [&](std::uint32_t i) { return entries_[files[i]].path; },
            [&](std::uint32_t i) {
                const auto& e = entries_[files[i]];
                const auto target = destination / fs::path(e.path).filename();
                if (has(stem_of(path_), L"damaged") && e.path == kDamagedFile)
                    stats.skipped.push_back(
                        {target, {Errc::corrupt, L"A checksum does not agree.", target, 0}});
                // Three files are "already there".
                if (!clean && options.on_conflict && total > 8 &&
                    (i == total / 5 || i == total / 3 || i == total / 2)) {
                    const ConflictInfo info{target, e.size + e.size / 9, e.modified - 40 * kDay, &e};
                    const auto choice = options.on_conflict(info);
                    if (choice == Conflict::abort) aborted = true;
                    if (choice == Conflict::skip)
                        stats.skipped.push_back(
                            {target,
                             {Errc::already_exists, L"Kept the file that was already there.", target, 0}});
                    if (aborted) return false;
                }
                return true;
            });
        if (!finished || aborted) return std::unexpected(Error{Errc::cancelled, L"Cancelled.", {}, 0});
        if (torn() && total >= info_.files) return std::unexpected(Error{Errc::corrupt, L"", path_, 0});
        if (!clean && total > 100) {
            const auto target = destination / L"bin" / L"harbour.exe";
            stats.skipped.push_back(
                {target,
                 {Errc::access_denied, L"harbour.exe is running. Close it and extract it again.", target,
                  32}});
        }
        stats.files = total;
        stats.seconds = std::chrono::duration<double>(Clock::now() - start).count();
        return stats;
    }

    Result<Stats> test(const ProgressFn& progress, std::stop_token stop) override {
        const auto start = Clock::now();
        Work work(Phase::testing, info_.bytes_unpacked,
                  static_cast<double>(info_.bytes_packed) /
                      static_cast<double>(std::max<std::uint64_t>(1, info_.bytes_unpacked)),
                  info_.files, duration_for(path_, 2.4), progress, stop);
        const auto files = files_in({});
        if (!work.run([&](std::uint32_t i) { return entries_[files[i]].path; },
                      [](std::uint32_t) { return true; }))
            return std::unexpected(Error{Errc::cancelled, L"Cancelled.", {}, 0});
        if (torn()) return std::unexpected(Error{Errc::corrupt, L"", path_, 0});
        if (has(stem_of(path_), L"damaged"))
            return std::unexpected(
                Error{Errc::corrupt, L"Block 17 of 26 does not match its checksum.", kDamagedFile, 0});
        Stats s;
        s.bytes_in = info_.bytes_unpacked, s.bytes_packed = info_.bytes_packed, s.files = info_.files,
        s.folders = info_.folders;
        s.seconds = std::chrono::duration<double>(Clock::now() - start).count();
        return s;
    }

    Result<std::vector<std::byte>> read(std::uint32_t entry, std::uint64_t limit) override {
        if (entry >= entries_.size())
            return std::unexpected(Error{Errc::invalid_argument, L"No such entry.", {}, 0});
        return std::vector<std::byte>(
            static_cast<std::size_t>(std::min({entries_[entry].size, limit, std::uint64_t{1} << 20})),
            std::byte{'~'});
    }

  private:
    static constexpr const wchar_t* kDamagedFile = L"assets/audio/music/04 Fog signal.flac";
    [[nodiscard]] bool torn() const { return has(stem_of(path_), L"torn"); }

    std::vector<std::uint32_t> files_in(std::span<const std::uint32_t> which) const {
        std::vector<std::uint32_t> out;
        if (which.empty()) {
            for (std::uint32_t i = 0; i < entries_.size(); ++i)
                if (entries_[i].kind == EntryKind::file) out.push_back(i);
            return out;
        }
        for (const auto w : which) {
            if (entries_[w].kind == EntryKind::file) {
                out.push_back(w);
                continue;
            }
            const auto prefix = entries_[w].path + L"/";
            auto it = std::ranges::lower_bound(entries_, prefix, {}, &Entry::path);
            for (; it != entries_.end() && it->path.starts_with(prefix); ++it)
                if (it->kind == EntryKind::file)
                    out.push_back(static_cast<std::uint32_t>(it - entries_.begin()));
        }
        return out;
    }

    fs::path path_;
    ArchiveInfo info_;
    std::vector<Entry> entries_;
};

void apply_edits(const fs::path& path, std::vector<Entry>& entries) {
    const std::lock_guard lock(g_edits_mutex);
    const auto it = g_edits.find(lower(path.wstring()));
    if (it == g_edits.end()) return;
    for (const auto& gone : it->second.removed)
        std::erase_if(entries,
                      [&](const Entry& e) { return e.path == gone || e.path.starts_with(gone + L"/"); });
    for (const auto& added : it->second.added) {
        std::erase_if(entries, [&](const Entry& e) { return e.path == added; });
        entries.push_back({.path = added,
                           .size = 184'000,
                           .packed = 61'000,
                           .modified = kLatest + 5 * kDay,
                           .attributes = 0x20,
                           .checksum = 1});
    }
    std::ranges::sort(entries, {}, &Entry::path);
}

}  // namespace

std::wstring describe(const Error& error) {
    const auto name = error.path.filename().wstring();
    const auto it = name.empty() ? std::wstring(L"The file") : name;
    switch (error.code) {
        case Errc::ok:
            return L"Everything is fine.";
        case Errc::cancelled:
            return L"Cancelled.";
        case Errc::not_found:
            return it + L" is no longer there. It may have been moved or deleted.";
        case Errc::access_denied:
            return error.os_code == 32
                       ? it + L" is open in another program. Close it and try again."
                       : L"Windows does not allow access to " + (name.empty() ? L"this file." : name + L".");
        case Errc::already_exists:
            return it + L" already exists.";
        case Errc::disk_full:
            return L"The disk is full. Free some space and try again.";
        case Errc::io:
            return L"The disk reported an error while working on " +
                   (name.empty() ? L"the file." : name + L".");
        case Errc::not_an_archive:
            return it + L" is not an archive that Furl can open.";
        case Errc::unsupported_version:
            return it + L" was made by a newer version of Furl. Update Furl to open it.";
        case Errc::corrupt:
            return it + L" is damaged and cannot be read completely.";
        case Errc::password_required:
            return it + L" is protected with a password.";
        case Errc::wrong_password:
            return L"That password does not open this archive.";
        case Errc::out_of_memory:
            return L"There is not enough memory for this.";
        case Errc::unsupported:
            return error.detail.empty() ? it + L" needs something that Furl does not support." : error.detail;
        case Errc::invalid_argument:
            break;
    }
    return error.detail.empty() ? L"Something went wrong." : error.detail;
}

Result<std::unique_ptr<Archive>> Archive::open(const fs::path& path, std::wstring_view password,
                                               std::stop_token) {
    const auto stem = stem_of(path);
    if (!is_archive_name(path.native()))
        return std::unexpected(Error{Errc::not_an_archive, L"No known signature at the start.", path, 0});
    if (stem == L"missing")
        return std::unexpected(
            Error{Errc::not_found, L"The system cannot find the file specified.", path, 2});
    if (stem == L"broken")
        return std::unexpected(
            Error{Errc::corrupt,
                  L"The index does not match its checksum (expected 9F2C 11D0, found 0000 0000).", path, 0});
    if (stem == L"strange")
        return std::unexpected(
            Error{Errc::unsupported, L"This archive uses a method that Furl does not support.", path, 0});
    const Nature nature = nature_of(path);
    if (password != nature.password && !nature.password.empty())
        return std::unexpected(
            Error{password.empty() ? Errc::password_required : Errc::wrong_password, L"", path, 0});
    std::vector<Entry> entries;
    if (stem == L"huge") {
        entries = huge();
    } else if (stem != L"empty") {
        entries = project();
    }
    apply_edits(path, entries);
    return std::make_unique<MockArchive>(path, std::move(entries), nature.format, !nature.password.empty());
}

Result<Stats> create(const fs::path& archive, std::span<const Input> inputs, const CreateOptions& options,
                     const ProgressFn& progress, std::stop_token stop) {
    if (inputs.empty())
        return std::unexpected(
            Error{Errc::invalid_argument, L"There is nothing to put into the archive.", {}, 0});
    if (has(stem_of(archive), L"full"))
        return std::unexpected(
            Error{Errc::disk_full, L"There is not enough space on the disk.", archive, 112});
    const Format format = options.format.value_or(format_of(archive).value_or(Format::furl));
    const auto* kind = find_format(format);
    if (!kind) return std::unexpected(Error{Errc::unsupported, L"That kind can only be read.", archive, 0});
    if (!options.password.empty() && !kind->passwords)
        return std::unexpected(Error{
            Errc::unsupported, std::format(L"{} archives cannot have a password.", kind->name), archive});
    const auto names = project();
    const double ratio = format == Format::tar             ? 1
                         : options.level == Level::fast    ? 0.27
                         : options.level == Level::maximum ? 0.19
                                                           : 0.21;
    const double pace = options.level == Level::fast ? 0.5 : options.level == Level::maximum ? 1.6 : 1;
    const auto start = Clock::now();
    Stats stats;
    stats.files = 1284, stats.folders = 96, stats.bytes_in = 212ull << 20;
    stats.bytes_packed = static_cast<std::uint64_t>(static_cast<double>(stats.bytes_in) * ratio);
    Work work(Phase::compressing, stats.bytes_in, ratio, stats.files, duration_for(archive, 4.0 * pace),
              progress, stop);
    if (!work.run([&](std::uint32_t i) { return names[i * 3ull % names.size()].path; },
                  [](std::uint32_t) { return true; }))
        return std::unexpected(Error{Errc::cancelled, L"Cancelled.", {}, 0});
    if (!has(stem_of(archive), L"clean")) {
        const auto base = inputs.front().source;
        stats.skipped.push_back(
            {base / L"Outlook.pst", {Errc::access_denied, L"", base / L"Outlook.pst", 32}});
        stats.skipped.push_back({base / L"cache" / L"index.lock",
                                 {Errc::access_denied, L"", base / L"cache" / L"index.lock", 5}});
        stats.skipped.push_back(
            {base / L"Temp" / L"~WRL2714.tmp", {Errc::not_found, L"", base / L"Temp" / L"~WRL2714.tmp", 2}});
    }
    stats.seconds = std::chrono::duration<double>(Clock::now() - start).count();
    const std::lock_guard lock(g_edits_mutex);
    g_created[lower(archive.wstring())] = {format, options.password};
    return stats;
}

Result<Stats> update(const fs::path& archive, const UpdateRequest& request, const CreateOptions&,
                     const ProgressFn& progress, std::stop_token stop) {
    if (nature_of(archive).format == Format::other || has(stem_of(archive), L"links"))
        return std::unexpected(Error{Errc::unsupported, L"That one can only be read.", archive, 0});
    const auto start = Clock::now();
    Stats stats;
    stats.files = static_cast<std::uint32_t>(request.add.size() + request.remove.size());
    stats.bytes_in = (request.add.size() + 1) * 6'400'000ull, stats.bytes_packed = stats.bytes_in / 4;
    std::vector<std::wstring> names = request.remove;
    for (const auto& input : request.add)
        names.push_back(input.archive_path.empty() ? input.source.filename().wstring() : input.archive_path);
    if (names.empty()) names.push_back(L"comment");
    Work work(Phase::compressing, stats.bytes_in, 0.25, static_cast<std::uint32_t>(names.size()),
              duration_for(archive, 0.9), progress, stop);
    if (!work.run([&](std::uint32_t i) { return names[i]; }, [](std::uint32_t) { return true; }))
        return std::unexpected(Error{Errc::cancelled, L"Cancelled.", {}, 0});
    const std::lock_guard lock(g_edits_mutex);
    auto& edits = g_edits[lower(archive.wstring())];
    for (const auto& gone : request.remove) {
        std::erase_if(edits.added,
                      [&](const std::wstring& a) { return a == gone || a.starts_with(gone + L"/"); });
        edits.removed.push_back(gone);
    }
    for (std::size_t i = request.remove.size(); i < names.size() && !request.add.empty(); ++i) {
        // One name stands for files that are open in another program.
        if (const auto& source = request.add[i - request.remove.size()].source;
            source.filename() == L"Outlook.pst") {
            stats.skipped.push_back({source, {Errc::access_denied, L"", source, 32}});
            continue;
        }
        std::erase(edits.removed, names[i]);
        edits.added.push_back(names[i]);
    }
    stats.seconds = std::chrono::duration<double>(Clock::now() - start).count();
    return stats;
}

}  // namespace furl
