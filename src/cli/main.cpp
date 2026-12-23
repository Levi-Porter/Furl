// furl: command line front end.
#include <windows.h>

#include <algorithm>
#include <cwctype>
#include <format>
#include <iostream>
#include <print>
#include <string>

#include "core/trace.hpp"
#include "furl/furl.hpp"

namespace {

using namespace std::literals;

constexpr std::string_view kHelp = R"(Furl {} - rolls files up tight

  furl a <archive> <files or folders>...   create an archive, or add to it
  furl x <archive> [names...] [-o folder]  extract
  furl l <archive>                         list what is inside
  furl t <archive>                         test every checksum
  furl d <archive> <names>...              delete from the archive
  furl i <archive>                         show details

The name of a new archive decides on its kind: .furl (small and quick), .zip, .7z, .tar, .tar.gz, .tar.bz2,
.tar.xz, .tar.zst. RAR, ISO, CAB, LZH and many others can be opened, but not made.

Options
  -0 -1 -2 -3     store, fast, balanced (default), maximum
  -p <password>   encrypt (.furl, .zip, .7z), or open an encrypted archive
  -o <folder>     where to extract to (default: current folder)
  -t <threads>    how many threads to use (default: all)
  -x <pattern>    leave out matching names, e.g. -x *.tmp
  -c <text>       comment
  -y              replace existing files without asking
  -s              skip existing files
  -q              quiet
)";

// For the screen. Comments can hold anything, but a terminal would obey control characters.
std::string utf8(std::wstring_view text) {
    std::wstring s(text);
    std::erase(s, L'\r');
    for (wchar_t& c : s)
        if ((c < 32 && c != L'\n' && c != L'\t') || (c >= 0x7f && c < 0xa0)) c = L'\xfffd';
    if (s.empty()) return {};
    std::string out(static_cast<size_t>(WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                                                            nullptr, 0, nullptr, nullptr)),
                    '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(),
                        static_cast<int>(out.size()), nullptr, nullptr);
    return out;
}

std::string bytes(std::uint64_t n) {
    constexpr const char* unit[] = {"bytes", "KB", "MB", "GB", "TB"};
    double v = static_cast<double>(n);
    int u = 0;
    while (v >= 1000 && u < 4) {
        v /= 1000;
        ++u;
    }
    return u ? std::format("{:.{}f} {}", v, v < 10 ? 2 : 1, unit[u]) : std::format("{} bytes", n);
}

std::string date(std::uint64_t t) {
    FILETIME ft{static_cast<DWORD>(t), static_cast<DWORD>(t >> 32)}, local;
    SYSTEMTIME s;
    if (!t || !FileTimeToLocalFileTime(&ft, &local) || !FileTimeToSystemTime(&local, &s))
        return std::string(16, ' ');
    return std::format("{:04}-{:02}-{:02} {:02}:{:02}", s.wYear, s.wMonth, s.wDay, s.wHour, s.wMinute);
}

std::string gain(std::uint64_t in, std::uint64_t out) {
    const double saved = in ? 100.0 - 100.0 * static_cast<double>(out) / static_cast<double>(in) : 0;
    return saved > -0.5 ? std::format("{:.0f}% smaller", std::max(saved, 0.0))
                        : std::format("{:.0f}% larger", -saved);
}

struct Options {
    std::wstring command;
    std::vector<std::wstring> names;
    std::filesystem::path folder;
    furl::CreateOptions create;
    bool replace = false, skip = false, quiet = false, comment = false;
};

int fail(const furl::Error& e) {
    std::println(stderr, "furl: {}", utf8(furl::describe(e)));
    return e.code == furl::Errc::cancelled ? 130 : 1;
}

bool g_terminal = false;
std::stop_source g_stop;

furl::ProgressFn progress(const Options& o) {
    if (o.quiet || !g_terminal) return {};
    return [last = -1](const furl::Progress& p) mutable {
        const int now = p.bytes_total ? static_cast<int>(p.bytes_done * 1000 / p.bytes_total) : 0;
        if (now == last) return;
        last = now;
        const double speed = p.seconds > 0 ? static_cast<double>(p.bytes_done) / p.seconds / 1e6 : 0;
        std::print("\r{:5.1f}%  {} of {}  {:.0f} MB/s   ", now / 10.0, bytes(p.bytes_done),
                   bytes(p.bytes_total), speed);
        std::fflush(stdout);
    };
}
void clear_line() {
    if (g_terminal) std::print("\r{:70}\r", "");
}

void report_skipped(const std::vector<furl::Skipped>& skipped) {
    for (const auto& s : skipped)
        std::println(stderr, "skipped: {}: {}", utf8(s.path.wstring()), utf8(furl::describe(s.reason)));
}

furl::Result<std::unique_ptr<furl::Archive>> open(const Options& o, const std::wstring& name) {
    auto a = furl::Archive::open(name, o.create.password);
    if (a || !g_terminal ||
        (a.error().code != furl::Errc::password_required && a.error().code != furl::Errc::wrong_password) ||
        !o.create.password.empty())
        return a;
    std::print("Password: ");
    std::fflush(stdout);
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    GetConsoleMode(in, &mode);
    SetConsoleMode(in, mode & ~static_cast<DWORD>(ENABLE_ECHO_INPUT));
    std::wstring password;
    std::getline(std::wcin, password);
    SetConsoleMode(in, mode);
    std::println("");
    return furl::Archive::open(name, password);
}

int add(Options& o) {
    if (o.names.size() < 2) {
        std::println(stderr, "furl: name the archive and at least one file or folder to add");
        return 2;
    }
    std::filesystem::path archive = o.names[0];
    if (!archive.has_extension()) archive += furl::kExtension;
    std::vector<furl::Input> inputs;
    for (size_t i = 1; i < o.names.size(); ++i) inputs.push_back({o.names[i], {}});
    std::error_code ec;
    const bool exists = std::filesystem::exists(archive, ec);
    furl::Result<furl::Stats> r = [&] {
        if (!exists) return furl::create(archive, inputs, o.create, progress(o), g_stop.get_token());
        furl::UpdateRequest u;
        u.add = inputs;
        if (o.comment) u.comment = o.create.comment;
        return furl::update(archive, u, o.create, progress(o), g_stop.get_token());
    }();
    clear_line();
    if (!r) return fail(r.error());
    report_skipped(r->skipped);
    if (const auto* kind = furl::find_format(furl::format_of(archive).value_or(furl::Format::furl));
        o.comment && kind && !kind->comments)
        std::println(stderr, "furl: {} archives cannot hold a comment, so it was left out", utf8(kind->name));
    if (!o.quiet)
        std::println("{}: {} files, {} -> {} ({}), {:.2f} s, {:.0f} MB/s", utf8(archive.filename().wstring()),
                     r->files, bytes(r->bytes_in), bytes(r->bytes_packed), gain(r->bytes_in, r->bytes_packed),
                     r->seconds, static_cast<double>(r->bytes_in) / 1e6 / std::max(r->seconds, 1e-9));
    return r->skipped.empty() ? 0 : 1;
}

// Only ever goes back to the last star. Names come from the archive, and a few hundred letters are enough to
// keep a matcher busy for ever that tries everything.
bool matches(std::wstring_view pattern, std::wstring_view name) {
    size_t p = 0, n = 0, star = pattern.npos, resume = 0;
    while (n < name.size()) {
        if (p < pattern.size() && pattern[p] == L'*') {
            star = p++, resume = n;
        } else if (p < pattern.size() &&
                   (pattern[p] == L'?' || std::towlower(pattern[p]) == std::towlower(name[n]))) {
            ++p, ++n;
        } else if (star != pattern.npos) {
            p = star + 1, n = ++resume;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == L'*') ++p;
    return p == pattern.size();
}

// Names on the command line may be paths inside the archive or patterns.
std::vector<std::uint32_t> select(const furl::Archive& a, std::span<const std::wstring> names,
                                  bool& missing) {
    std::vector<std::uint32_t> out;
    for (std::wstring n : names) {
        std::ranges::replace(n, L'\\', L'/');
        while (n.ends_with(L'/')) n.pop_back();
        const bool pattern = n.find_first_of(L"*?") != n.npos;
        const size_t before = out.size();
        const auto e = a.entries();
        for (std::uint32_t i = 0; i < e.size(); ++i) {
            if (pattern ? matches(n, e[i].path) : _wcsicmp(n.c_str(), e[i].path.c_str()) == 0)
                out.push_back(i);
        }
        if (out.size() == before) {
            std::println(stderr, "furl: nothing in the archive is called {}", utf8(n));
            missing = true;
        }
    }
    return out;
}

int extract(Options& o) {
    auto a = open(o, o.names[0]);
    if (!a) return fail(a.error());
    bool missing = false;
    const auto which = select(**a, std::span(o.names).subspan(1), missing);
    if (o.names.size() > 1 && which.empty()) return 1;
    furl::ExtractOptions x;
    x.threads = o.create.threads;
    furl::Conflict all = furl::Conflict::replace;
    bool ask = g_terminal && !o.replace && !o.skip && !o.quiet;
    if (o.skip) all = furl::Conflict::skip;
    if (o.skip || ask)
        x.on_conflict = [&](const furl::ConflictInfo& c) {
            if (!ask) return all;
            clear_line();
            std::print("{} exists. [r]eplace, [s]kip, [k]eep both, [R]eplace all, [S]kip all, [c]ancel? ",
                       utf8(c.destination.wstring()));
            std::fflush(stdout);
            std::string line;
            if (!std::getline(std::cin, line) || line.empty()) return furl::Conflict::abort;
            switch (line[0]) {
                case 'R':
                    ask = false;
                    return all = furl::Conflict::replace;
                case 'S':
                    ask = false;
                    return all = furl::Conflict::skip;
                case 'r':
                    return furl::Conflict::replace;
                case 's':
                    return furl::Conflict::skip;
                case 'k':
                    return furl::Conflict::rename;
                default:
                    return furl::Conflict::abort;
            }
        };
    const auto r = (*a)->extract(which, o.folder.empty() ? std::filesystem::current_path() : o.folder, x,
                                 progress(o), g_stop.get_token());
    clear_line();
    if (!r) return fail(r.error());
    report_skipped(r->skipped);
    if (!o.quiet)
        std::println("{} files, {}, {:.2f} s, {:.0f} MB/s", r->files, bytes(r->bytes_in), r->seconds,
                     static_cast<double>(r->bytes_in) / 1e6 / std::max(r->seconds, 1e-9));
    return r->skipped.empty() && !missing ? 0 : 1;
}

int list(Options& o) {
    auto a = open(o, o.names[0]);
    if (!a) return fail(a.error());
    std::string out = std::format("{:16}  {:>14}  {:>14}  {}\n", "Modified", "Size", "Packed", "Name");
    for (const auto& e : (*a)->entries()) {
        const bool folder = e.kind == furl::EntryKind::folder;
        out += std::format("{:16}  {:>14}  {:>14}  {}{}\n", date(e.modified),
                           folder ? "" : std::to_string(e.size), folder ? "" : std::to_string(e.packed),
                           utf8(e.path), folder ? "/" : "");
        if (out.size() > 1 << 16) {
            std::print("{}", out);
            out.clear();
        }
    }
    const auto& i = (*a)->info();
    std::println("{}{} files, {} folders, {} -> {} ({})", out, i.files, i.folders, bytes(i.bytes_unpacked),
                 bytes(i.bytes_packed), gain(i.bytes_unpacked, i.bytes_packed));
    return 0;
}

int test(Options& o) {
    auto a = open(o, o.names[0]);
    if (!a) return fail(a.error());
    const auto r = (*a)->test(progress(o), g_stop.get_token());
    clear_line();
    if (!r) return fail(r.error());
    if (!o.quiet)
        std::println("{} {} files, {}, {:.2f} s, {:.0f} MB/s",
                     (*a)->info().has_checksums
                         ? "Everything is in order."
                         : "Everything can be read, but archives of this kind have no checksums.",
                     r->files, bytes(r->bytes_in), r->seconds,
                     static_cast<double>(r->bytes_in) / 1e6 / std::max(r->seconds, 1e-9));
    return 0;
}

int info(Options& o) {
    auto a = open(o, o.names[0]);
    if (!a) return fail(a.error());
    const auto& i = (*a)->info();
    constexpr const char* level[] = {"store", "fast", "balanced", "maximum"};
    const bool own = i.format == furl::Format::furl;
    std::println("Archive    {}", utf8(std::filesystem::absolute((*a)->path()).wstring()));
    std::println("Format     {}", own ? std::format("Furl, version {}, {} blocks", i.format_version, i.blocks)
                                      : utf8(i.format_name));
    std::println("Contents   {} files, {} folders, {}", i.files, i.folders, bytes(i.bytes_unpacked));
    std::println("Packed     {} ({})", bytes(i.bytes_packed), gain(i.bytes_unpacked, i.bytes_packed));
    if (i.bytes_deduplicated) std::println("Repeated   {} stored only once", bytes(i.bytes_deduplicated));
    if (own) std::println("Level      {}", level[static_cast<int>(i.level)]);
    std::println("Encrypted  {}", i.encrypted ? "yes" : "no");
    if (!i.has_checksums) std::println("Checksums  none for the contents of files");
    if (i.damaged) std::println("Damaged    yes, something may be missing");
    if (i.created) std::println("Created    {}", date(i.created));
    if (!i.comment.empty()) std::println("Comment    {}", utf8(i.comment));
    if (!own && i.methods.size() == 1) return 0;  // it only repeats what stands above
    for (const auto& m : i.methods)
        std::println("  {:9} {:>10} -> {:>10} ({})", utf8(m.name), bytes(m.bytes_in), bytes(m.bytes_packed),
                     gain(m.bytes_in, m.bytes_packed));
    return 0;
}

int remove(Options& o) {
    if (o.names.size() < 2) {
        std::println(stderr, "furl: name what to delete");
        return 2;
    }
    furl::UpdateRequest u;
    {
        auto a = open(o, o.names[0]);
        if (!a) return fail(a.error());
        bool missing = false;
        for (std::uint32_t e : select(**a, std::span(o.names).subspan(1), missing))
            u.remove.push_back((*a)->entries()[e].path);
        if (missing || u.remove.empty()) return 1;
    }
    const auto r = furl::update(o.names[0], u, o.create, progress(o), g_stop.get_token());
    clear_line();
    if (!r) return fail(r.error());
    if (!o.quiet) std::println("{} files left, {}", r->files, bytes(r->bytes_packed));
    return 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    FURL_SPAN("(main)");
    SetConsoleOutputCP(CP_UTF8);
    DWORD mode;
    g_terminal = GetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), &mode);
    SetConsoleCtrlHandler(
        [](DWORD) -> BOOL {
            g_stop.request_stop();
            return TRUE;
        },
        TRUE);
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::wstring_view a = argv[i];
        const auto value = [&]() -> std::wstring {
            if (i + 1 >= argc) {
                std::println(stderr, "furl: {} needs a value", utf8(a));
                std::exit(2);
            }
            return argv[++i];
        };
        if (a.size() < 2 || a[0] != L'-') {
            if (o.command.empty()) {
                o.command = a;
            } else {
                o.names.emplace_back(a);
            }
        } else if (a == L"-0" || a == L"-1" || a == L"-2" || a == L"-3") {
            o.create.level = static_cast<furl::Level>(a[1] - L'0');
        } else if (a == L"-p") {
            o.create.password = value();
        } else if (a == L"-o") {
            o.folder = value();
        } else if (a == L"-t") {
            o.create.threads = static_cast<unsigned>(std::max(0, _wtoi(value().c_str())));
        } else if (a == L"-x") {
            o.create.exclude.push_back(value());
        } else if (a == L"-c") {
            o.create.comment = value();
            o.comment = true;
        } else if (a == L"-y") {
            o.replace = true;
        } else if (a == L"-s") {
            o.skip = true;
        } else if (a == L"-q") {
            o.quiet = true;
        } else if (a == L"--version") {
            std::println("furl {}", utf8(furl::kVersion));
            return 0;
        } else if (a == L"-h" || a == L"--help") {
            o.command = L"help";
            break;
        } else {
            std::println(stderr, "furl: unknown option {}", utf8(a));
            return 2;
        }
    }
    const std::wstring& c = o.command;
    if (c.empty() || c == L"help" || o.names.empty()) {
        const std::string version = utf8(furl::kVersion);
        std::print("{}", std::vformat(kHelp, std::make_format_args(version)));
        return c.empty() || c == L"help" ? 0 : 2;
    }
    if (c == L"a" || c == L"add" || c == L"create") return add(o);
    if (c == L"x" || c == L"extract" || c == L"unfurl") return extract(o);
    if (c == L"l" || c == L"list") return list(o);
    if (c == L"t" || c == L"test") return test(o);
    if (c == L"d" || c == L"delete") return remove(o);
    if (c == L"i" || c == L"info") return info(o);
    std::println(stderr, "furl: unknown command {}", utf8(c));
    return 2;
}
