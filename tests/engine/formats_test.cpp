// Tests of archives of other kinds through the public API: made by the engine, and put together by hand with
// everything that is unusual, old, hostile or broken about them.
//   formats_test [--quick] [--seed N] [--only GROUP] [--processors N] [--keep] [--without-7zip]
// --without-7zip: as if there were no 7z.dll, so that the library of Windows has to do everything.
#include <array>
#include <atomic>
#include <functional>
#include <set>
#include <string_view>
#include <thread>

#include "archive/other/seven_zip.hpp"
#include "common.hpp"

#include <winioctl.h>

namespace {

using namespace test;
using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i64 = std::int64_t;

// ---- archives made by hand

std::string number(u64 v, int bytes) {
    std::string s;
    for (; bytes; --bytes, v >>= 8) s += static_cast<char>(v & 255);
    return s;
}
u32 crc32(std::string_view s) {
    static const auto table = [] {
        std::array<u32, 256> t{};
        for (u32 i = 0; i < 256; ++i) {
            t[i] = i;
            for (int k = 0; k < 8; ++k) t[i] = t[i] >> 1 ^ (t[i] & 1 ? 0xedb88320 : 0);
        }
        return t;
    }();
    u32 c = ~0u;
    for (const char x : s) c = c >> 8 ^ table[(c ^ static_cast<u8>(x)) & 255];
    return ~c;
}
void save(const fs::path& p, std::string_view s) {
    test::save(p, std::as_bytes(std::span(s)));
}
std::string text(const Bytes& b) {
    return {reinterpret_cast<const char*>(b.data()), b.size()};
}

struct Member {  // of a ZIP file, with all that can be unusual about it
    std::string name, data;
    u16 flags = 0x800;  // names are in UTF-8
    u16 method = 0;
    u32 outside = 0;  // attributes
    u8 made_by = 0;
    std::string extra;                         // in the directory
    std::optional<std::string> name_in_front;  // of the data, if it is another one
    std::optional<u64> at;                     // where the directory says that it lies
};
struct Zip {
    std::string front, behind, comment;
    bool front_counts = true;  // whether the numbers in the archive know about what is in front
    bool sizes_behind = false, large = false;
    std::optional<u16> count;

    [[nodiscard]] std::string make(const std::vector<Member>& members) const {
        std::string out, directory;
        const u64 shift = front_counts ? front.size() : 0;
        for (const Member& m : members) {
            const u16 flags = static_cast<u16>(m.flags | (sizes_behind ? 8 : 0));
            const u32 crc = crc32(m.data);
            const u64 at = m.at.value_or(shift + out.size()), size = m.data.size();
            const std::string& front_name = m.name_in_front ? *m.name_in_front : m.name;
            const std::string when = number(0x6000, 2) + number(0x5a21, 2);  // 2025-01-01 12:00
            const std::string facts = number(crc, 4) + number(size, 4) + number(size, 4);
            out += "PK\3\4" + number(20, 2) + number(flags, 2) + number(m.method, 2) + when +
                   (sizes_behind ? std::string(12, '\0') : facts) + number(front_name.size(), 2) +
                   number(0, 2) + front_name + m.data;
            if (sizes_behind) out += "PK\7\10" + facts;
            const std::string big =
                large ? number(1, 2) + number(24, 2) + number(size, 8) + number(size, 8) + number(at, 8)
                      : std::string();
            directory += "PK\1\2" + number(20, 1) + number(m.made_by, 1) + number(20, 2) + number(flags, 2) +
                         number(m.method, 2) + when + number(crc, 4) + number(large ? ~0u : size, 4) +
                         number(large ? ~0u : size, 4) + number(m.name.size(), 2) +
                         number(m.extra.size() + big.size(), 2) + number(0, 2) + number(0, 2) + number(0, 2) +
                         number(m.outside, 4) + number(large ? ~0u : at, 4) + m.name + m.extra + big;
        }
        const u64 at = shift + out.size(), all = members.size();
        const u16 said = count.value_or(static_cast<u16>(all));
        out += directory;
        if (large) {
            const u64 end = shift + out.size();
            out += "PK\6\6" + number(44, 8) + number(45, 2) + number(45, 2) + number(0, 8) + number(all, 8) +
                   number(all, 8) + number(directory.size(), 8) + number(at, 8);
            out += "PK\6\7" + number(0, 4) + number(end, 8) + number(1, 4);
        }
        out += "PK\5\6" + number(0, 4) + number(large ? 0xffff : said, 2) + number(large ? 0xffff : said, 2) +
               number(large ? ~0u : directory.size(), 4) + number(large ? ~0u : at, 4) +
               number(comment.size(), 2) + comment;
        return front + out + behind;
    }
};

struct TarMember {
    std::string name, data;
    char type = '0';
    std::string link;
    std::optional<u64> size;  // that it claims to have
    std::string map = {};     // of type 'S': where its parts belong, as the header has it
};
std::string tar(const std::vector<TarMember>& members, bool finish = true) {
    std::string out;
    for (const TarMember& m : members) {
        std::string h(512, '\0');
        const auto put = [&](std::size_t at, std::string_view s) { h.replace(at, s.size(), s); };
        const auto octal = [&](std::size_t at, int digits, u64 v) {
            char b[32];
            std::snprintf(b, sizeof b, "%0*llo", digits, static_cast<unsigned long long>(v));
            put(at, b);
        };
        put(0, std::string_view(m.name).substr(0, 100));
        octal(100, 7, 0644);
        octal(108, 7, 0);
        octal(116, 7, 0);
        octal(124, 11, m.size.value_or(m.data.size()));
        octal(136, 11, 1'735'732'800);
        put(148, "        ");
        h[156] = m.type;
        put(157, std::string_view(m.link).substr(0, 100));
        put(257, m.type == 'S' ? "ustar  " : "ustar");  // the first of these is GNU's
        if (m.type != 'S') put(263, "00");
        put(386, m.map);
        u32 sum = 0;
        for (const char c : h) sum += static_cast<u8>(c);
        octal(148, 6, sum);
        h[154] = '\0';
        out += h + m.data + std::string((512 - m.data.size() % 512) % 512, '\0');
    }
    if (finish) out += std::string(1024, '\0');
    return out;
}
std::string pax(const std::vector<std::pair<std::string, std::string>>& facts) {
    std::string out;
    for (const auto& [key, value] : facts) {
        const std::size_t rest = key.size() + value.size() + 3;
        std::size_t n = rest + 1;
        while (std::to_string(n).size() + rest != n) n = std::to_string(n).size() + rest;
        out += std::to_string(n) + " " + key + "=" + value + "\n";
    }
    return out;
}

// A 7z archive in which nothing is packed. No member may be empty.
std::string seven_zip(const std::vector<Member>& members) {
    const auto count = [](u64 v) { return "\xff" + number(v, 8); };
    std::string data, sizes, sums, names(1, '\0'), attributes("\1\0", 2);
    for (const Member& m : members) {
        data += m.data;
        if (&m != &members.back()) sizes += count(m.data.size());
        sums += number(crc32(m.data), 4);
        for (const char c : m.name) names += number(static_cast<u8>(c), 2);
        names += number(0, 2);
        attributes += number(m.outside, 4);
    }
    const std::string header = std::string("\1\4\6", 3) + count(0) + count(1) + "\x09" + count(data.size()) +
                               number(0, 1) + "\7\x0b" + count(1) + number(0, 1) + count(1) + number(1, 2) +
                               "\x0c" + count(data.size()) + number(0, 1) + "\x08\x0d" +
                               count(members.size()) + "\x09" + sizes + "\x0a\1" + sums + number(0, 2) +
                               "\5" + count(members.size()) + "\x11" + count(names.size()) + names + "\x15" +
                               count(attributes.size()) + attributes + number(0, 2);
    const std::string start = number(data.size(), 8) + number(header.size(), 8) + number(crc32(header), 4);
    return std::string("7z\xBC\xAF\x27\x1C\0\4", 8) + number(crc32(start), 4) + start + data + header;
}

// One member of a GZIP file; the data is not packed.
std::string gzip(std::string_view data, int flags = 0) {
    std::string out =
        std::string("\x1f\x8b\x08", 3) + static_cast<char>(flags) + std::string("\0\0\0\0\0\x0b", 6);
    if (flags & 4) out += number(5, 2) + "extra";
    if (flags & 8) out += std::string("name\0", 5);
    if (flags & 16) out += std::string("comment\0", 8);
    if (flags & 2) out += number(crc32(out) & 0xffff, 2);
    std::string_view rest = data;
    do {
        const std::string_view part = rest.substr(0, 65535);
        rest.remove_prefix(part.size());
        out += static_cast<char>(rest.empty());
        out += number(part.size(), 2) + number(part.size() ^ 0xffff, 2);
        out += part;
    } while (!rest.empty());
    return out + number(crc32(data), 4) + number(data.size(), 4);
}

// RAR 5 with files that are just stored. More than that only WinRAR may make.
std::string rar(const std::vector<std::pair<std::string, std::string>>& files) {
    const auto put = [](u64 v) {
        std::string s;
        for (; v >= 0x80; v >>= 7) s += static_cast<char>(v | 0x80);
        return s + static_cast<char>(v);
    };
    const auto header = [&](const std::string& body) {
        const std::string all = put(body.size()) + body;
        return number(crc32(all), 4) + all;
    };
    std::string out = std::string("Rar!\x1a\7\1\0", 8) + header(put(1) + put(0) + put(0));
    for (const auto& [name, data] : files) {
        // a file with data behind it, with time and checksum, from Windows
        out += header(put(2) + put(2) + put(data.size()) + put(2 | 4) + put(data.size()) + put(0x20) +
                      number(1'735'732'800, 4) + number(crc32(data), 4) + put(0) + put(0) + put(name.size()) +
                      name);
        out += data;
    }
    return out + header(put(5) + put(0) + put(0));
}

// ---- looking at them

using Files = std::map<std::wstring, std::string>;

Files files_in(const fs::path& folder) {
    Files f;
    for (auto& [name, x] : look(folder))
        if (!x.folder) f[name] = text(x.data);
    return f;
}
std::string names_of(const Files& f) {
    std::string s;
    for (const auto& [name, data] : f) s += (s.empty() ? "" : ", ") + narrow(name);
    return s;
}
bool same_files(const Files& have, const Files& want, const std::string& what) {
    if (!check(have.size() == want.size(),
               what + ": has " + names_of(have) + " instead of " + names_of(want)))
        return false;
    for (const auto& [name, data] : want) {
        const auto it = have.find(name);
        if (!check(it != have.end(), what + ": " + narrow(name) + " is missing among " + names_of(have)))
            return false;
        if (!check(it->second == data, what + ": " + narrow(name) + " differs")) return false;
    }
    return true;
}

// Opens an archive, compares what it lists, reads single files, extracts everything, tests it.
struct Expected {
    Files files;
    bool sound = true;        // what test() says
    std::size_t refused = 0;  // links and the like
    std::optional<Format> format;
};
std::unique_ptr<Archive> expect(Scratch& s, const fs::path& path, const Expected& e, const std::string& what,
                                std::wstring_view password = {}) {
    auto a = Archive::open(path, password);
    if (!succeeded(a, what + ": open")) return nullptr;
    Archive& archive = **a;
    check(!archive.info().damaged, what + ": is said to be damaged");
    if (e.format)
        check(archive.info().format == *e.format, what + ": format is " + narrow(archive.info().format_name));
    const auto entries = archive.entries();
    std::size_t files = 0;
    for (u32 i = 0; i < entries.size(); ++i) {
        const Entry& x = entries[i];
        if (x.kind != EntryKind::file) continue;
        ++files;
        const auto it = e.files.find(x.path);
        if (it == e.files.end()) continue;  // a link, or extracting complains
        check(x.size == it->second.size(), what + ": " + narrow(x.path) + " has another size");
        if (auto r = archive.read(i); succeeded(r, what + ": read " + narrow(x.path)))
            check(text(*r) == it->second, what + ": read " + narrow(x.path) + " gives something else");
        const u64 part = it->second.size() / 2;
        if (auto r = archive.read(i, part); succeeded(r, what + ": read the beginning of " + narrow(x.path)))
            check(text(*r) == it->second.substr(0, part), what + ": the beginning of " + narrow(x.path));
    }
    check(files == e.files.size() + e.refused && archive.info().files == files,
          what + ": lists " + std::to_string(files) + " files");
    const auto t = archive.test();
    if (e.sound)
        succeeded(t, what + ": test");
    else
        failed_with(t, Errc::corrupt, what + ": test");
    const fs::path to = s.fresh();
    const auto r = archive.extract({}, to);
    if (e.sound) {
        if (succeeded(r, what + ": extract"))
            check(r->skipped.size() == e.refused,
                  what + ": " + std::to_string(r->skipped.size()) + " files were skipped");
    }
    same_files(files_in(to), e.files, what);
    return std::move(*a);
}

std::wstring in_code_page(std::string_view s, UINT code_page) {
    std::wstring w(s.size(), L'\0');
    w.resize(static_cast<std::size_t>(MultiByteToWideChar(code_page, 0, s.data(), static_cast<int>(s.size()),
                                                          w.data(), static_cast<int>(s.size()))));
    return w;
}
// ---- made by the engine

struct Kind {
    Format format;
    const wchar_t* name;
    bool exact_times, attributes;
};
constexpr Kind kKinds[] = {
    {Format::zip, L"a.zip", true, true},           {Format::seven_zip, L"a.7z", true, true},
    {Format::tar, L"a.tar", false, false},         {Format::tar_gz, L"a.tar.gz", false, false},
    {Format::tar_bz2, L"a.tar.bz2", false, false}, {Format::tar_xz, L"a.tar.xz", false, false},
    {Format::tar_zst, L"a.tar.zst", false, false}};

// Leaves out what this kind cannot keep.
Tree as_kept(Tree t, const Kind& k) {
    for (auto& [name, x] : t) {
        if (!k.exact_times) x.modified /= 10'000'000;
        if (!k.attributes || x.folder) x.attributes = 0;
        if (x.folder) x.modified = 0;
    }
    return t;
}

void test_made(Context& c) {
    Scratch s(c.base, "made");
    Content content(c.rng);
    const fs::path in = s / "in";
    some_files(in, c.rng, content, 40, c.quick ? 60'000 : 300'000);
    fs::create_directories(in / "empty folder" / "nested");
    test::save(in / "nothing", {});
    test::save(in / "docs" / "large.bin", content.make(Content::mixed, c.quick ? 1'500'000 : 20'000'000));
    test::save(in / "locked.txt", content.make(Content::text, 5000));
    SetFileAttributesW((in / "locked.txt").c_str(), FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN);
    test::save(in / (std::wstring(150, L'n') + L".txt"),
               content.make(Content::text, 100));  // too long for old TAR
    const Tree tree = look(in);
    for (const Kind& k : kKinds) {
        u64 last = ~0ull;
        for (const Level level : {Level::store, Level::fast, Level::balanced, Level::maximum}) {
            if (c.quick && level != Level::store && level != Level::balanced) continue;
            const std::string what = narrow(k.name) + ", " + name_of(level);
            const fs::path archive = s / k.name;
            CreateOptions o;
            o.level = level;
            const auto r = pack(archive, in, o);
            if (!succeeded(r, what + ": create")) continue;
            check(r->bytes_packed == fs::file_size(archive) && r->files == 44, what + ": counts");
            if (k.format != Format::tar && k.format != Format::tar_bz2)
                check(r->bytes_packed <= last + last / 20, what + ": larger than a lower level");
            last = r->bytes_packed;
            auto a = Archive::open(archive);
            if (!succeeded(a, what + ": open")) continue;
            const ArchiveInfo& info = (*a)->info();
            check(info.format == k.format && info.can_change && info.files == 44 && !info.encrypted,
                  what + ": facts");
            check(info.has_checksums == (k.format != Format::tar), what + ": checksums");
            succeeded((*a)->test(), what + ": test");
            const fs::path to = s.fresh();
            if (succeeded((*a)->extract({}, to), what + ": extract"))
                same(as_kept(tree, k), as_kept(look(to), k), what);
        }
        // the same however many threads there are
        std::vector<Bytes> seen;
        for (const unsigned threads : {1u, 3u, 16u}) {
            CreateOptions o;
            o.threads = threads;
            const fs::path archive = s / (std::to_wstring(threads) + k.name);
            if (succeeded(pack(archive, in, o), narrow(k.name) + ": create")) seen.push_back(load(archive));
        }
        check(
            seen.size() > 1 && std::ranges::count(seen, seen[0]) == static_cast<std::ptrdiff_t>(seen.size()),
            narrow(k.name) + ": depends on the number of threads");
    }
    // a format that the name does not say
    CreateOptions o;
    o.format = Format::zip;
    if (succeeded(pack(s / "photos.cbz", in, o), "ZIP by another name"))
        if (auto a = Archive::open(s / "photos.cbz"); succeeded(a, "ZIP by another name"))
            check((*a)->info().format == Format::zip, "ZIP by another name: format");
    // names of archives that only others can make
    for (const wchar_t* const name : {L"a.rar", L"a.iso", L"notes.txt.gz", L"A.CAB"}) {
        failed_with(pack(s / name, in), Errc::unsupported, "creating " + narrow(name));
        check(!fs::exists(s / name), "creating " + narrow(name) + " left something behind");
    }
    // nothing at all
    fs::create_directories(s / "none");
    for (const Kind& k : kKinds) {
        const fs::path archive = s / (std::wstring(L"empty ") + k.name);
        if (succeeded(create(archive, std::vector<Input>{{s / "none", L"none"}}),
                      narrow(k.name) + ": one empty folder"))
            if (auto a = Archive::open(archive); succeeded(a, narrow(k.name) + ": open one empty folder"))
                check((*a)->info().folders == 1 && (*a)->info().files == 0,
                      narrow(k.name) + ": one empty folder");
    }
}

// What is peculiar about the files that go into an archive, or about its own name.
void test_sources(Context& c) {
    Scratch s(c.base, "sources");
    int n = 0;
    const auto file = [&](const std::wstring& name, const std::string& data) {
        const fs::path p = s / std::to_wstring(++n) / name;
        save(p, data);
        return p;
    };
    const fs::path one = file(L"readme.txt", "1"), two = file(L"README.txt", "2");
    const fs::path new_one = file(L"readme.txt", "3"), new_two = file(L"readme.txt", "4");
    const fs::path half = file(L"half \xd83d.txt", "5"), other_half = file(L"half \xd83e.txt", "6");
    file(L"docs/a.txt", "7");
    const fs::path docs = s / std::to_wstring(n) / "docs";
    file(L"docs/a.txt", "8");
    const fs::path more_docs = s / std::to_wstring(n) / "docs";
    for (const wchar_t* const name : {L"a.furl", L"a.zip", L"a.7z", L"a.tar", L"a.tar.zst"}) {
        const std::string what = narrow(name) + " from files of the same name";
        // different files, and one of them twice
        const auto r = create(s / name, std::vector<Input>{{one, {}}, {two, {}}, {one, {}}});
        if (!succeeded(r, what)) continue;
        check(r->files == 2 && r->skipped.empty(), what + ": count");
        expect(s, s / name, {{{L"readme.txt", "1"}, {L"README (2).txt", "2"}}}, what);
        // new ones replace the old one of that name, but not one that just has the number they would get
        UpdateRequest u;
        u.add = {{new_one, {}}, {new_two, {}}};
        succeeded(update(s / name, u), what + ": update");
        expect(s, s / name, {{{L"readme.txt", "3"}, {L"readme (3).txt", "4"}, {L"README (2).txt", "2"}}},
               what + ": update");
        // folders become one
        succeeded(create(s / name, std::vector<Input>{{docs, {}}, {more_docs, {}}}), what + ": folders");
        expect(s, s / name, {{{L"docs/a.txt", "7"}, {L"docs/a (2).txt", "8"}}}, what + ": folders");
        // half a letter: UTF-8 has no way to write that
        const bool any_name = format_of(name) == Format::furl || format_of(name) == Format::seven_zip;
        const auto h = create(s / name, std::vector<Input>{{one, {}}, {half, {}}, {other_half, {}}});
        if (!succeeded(h, what + ": half a letter")) continue;
        check(h->files == (any_name ? 3u : 1u) && h->skipped.size() == (any_name ? 0u : 2u),
              what + ": half a letter: " + std::to_string(h->files) + " files");
        for (const Skipped& x : h->skipped)
            check(x.reason.code == Errc::invalid_argument,
                  what + ": half a letter: " + narrow(describe(x.reason)));
        if (format_of(name) == Format::furl || (any_name && furl::archive::other::SevenZip::get()))
            expect(s, s / name,
                   {{{L"readme.txt", "1"}, {L"half \xd83d.txt", "5"}, {L"half \xd83e.txt", "6"}}},
                   what + ": half a letter");
        // so long that nothing can be added to the name
        const fs::path folder = s / "long",
                       p = folder / (std::wstring(255 - std::wcslen(name) + 1, L'n') + (name + 1));
        fs::create_directories(folder);
        succeeded(create(p, std::vector<Input>{{one, {}}}), what + ": long name");
        succeeded(update(p, u), what + ": long name, update");
        expect(s, p, {{{L"readme.txt", "3"}, {L"readme (2).txt", "4"}}}, what + ": long name");
        check(std::distance(fs::directory_iterator(folder), {}) == 1,
              what + ": long name: something stayed behind");
        fs::remove_all(L"\\\\?\\" + folder.native());
    }
    failed_with(create(s / "none" / "a.zip", std::vector<Input>{{one, {}}}), Errc::not_found,
                "a folder that is not there");
    failed_with(create(s / (std::wstring(260, L'n') + L".zip"), std::vector<Input>{{one, {}}}),
                Errc::invalid_argument, "a name that is too long");
    failed_with(create(s / "a?.zip", std::vector<Input>{{one, {}}}), Errc::invalid_argument,
                "a name that cannot be");
    if (c.quick) return;
    // Larger than 4 GB, but the folder does not know: that was written through another name of the file.
    const fs::path a = file(L"a", ""), b = a.parent_path() / "b";
    CreateHardLinkW(b.c_str(), a.c_str(), nullptr);
    const HANDLE h = CreateFileW(b.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    DWORD done = 0;
    LARGE_INTEGER at;
    at.QuadPart = i64{4'300} << 20;
    DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &done, nullptr);
    SetFilePointerEx(h, at, nullptr, FILE_BEGIN);
    WriteFile(h, "end", 3, &done, nullptr);
    CloseHandle(h);
    CreateOptions fast;
    fast.level = Level::fast;
    const auto r = create(s / "large.zip", std::vector<Input>{{a, {}}, {one, {}}}, fast);
    if (succeeded(r, "a file of unknown size"))
        check(r->skipped.empty(),
              "a file of unknown size: " + narrow(r->skipped.empty() ? L"" : describe(r->skipped[0].reason)));
    if (auto x = Archive::open(s / "large.zip"); succeeded(x, "a file of unknown size")) {
        check((*x)->entries()[0].size == (u64{4'300} << 20) + 3, "a file of unknown size: size");
        succeeded((*x)->test(), "a file of unknown size: test");
    }
}

void test_updates(Context& c) {
    Scratch s(c.base, "updates");
    Content content(c.rng);
    for (const Kind& k : kKinds) {
        const std::string kind = narrow(k.name);
        const fs::path in = s / k.name / "in", archive = s / k.name;
        const fs::path file = s / (std::wstring(L"x") + k.name);
        some_files(in, c.rng, content, 12, 60'000);
        if (!succeeded(pack(file, in), kind + ": create")) continue;
        Files want = files_in(in);
        for (int round = 0; round < (c.quick ? 5 : 20); ++round) {
            const std::string what = kind + ", round " + std::to_string(round);
            UpdateRequest u;
            for (int n = static_cast<int>(c.rng() % 3); n; --n) {
                std::wstring name = L"new/ä" + std::to_wstring(c.rng() % 9) + L".txt";
                if (!want.empty() && c.rng() % 3 == 0)
                    name = std::next(want.begin(), static_cast<std::ptrdiff_t>(c.rng() % want.size()))->first;
                if (std::ranges::any_of(u.add, [&](const Input& i) { return i.archive_path == name; }))
                    continue;
                const Bytes data =
                    content.make(static_cast<int>(c.rng() % Content::kKinds), c.rng() % 50'000);
                const fs::path source = s / ("add" + std::to_string(c.rng()));
                test::save(source, data);
                u.add.push_back({source, name});
                want[name] = text(data);
            }
            if (!want.empty() && c.rng() % 2) {
                const std::wstring gone =
                    std::next(want.begin(), static_cast<std::ptrdiff_t>(c.rng() % want.size()))->first;
                if (std::ranges::none_of(u.add, [&](const Input& i) { return i.archive_path == gone; })) {
                    u.remove.push_back(gone);
                    want.erase(gone);
                }
            }
            if (round == 2) {
                u.remove.push_back(L"docs");
                std::erase_if(want, [&](const auto& x) {
                    return x.first.starts_with(L"docs/") && std::ranges::none_of(u.add, [&](const Input& i) {
                               return i.archive_path == x.first;
                           });
                });
            }
            if (k.format == Format::zip && c.rng() % 3 == 0)
                u.comment = L"Nummer " + std::to_wstring(round) + L" für dich";
            if (!succeeded(update(file, u), what)) break;
            const auto a = expect(s, file, {.files = want, .format = k.format}, what);
            if (a && u.comment) check(a->info().comment == *u.comment, what + ": comment");
        }
    }
    // Archives that cannot be changed stay as they are.
    const std::string data = "content";
    const std::map<std::wstring, std::string> fixed{
        {L"front.zip", Zip{.front = "MZ program"}.make({{"a.txt", data}})},
        {L"behind.zip", Zip{.behind = "something"}.make({{"a.txt", data}})},
        {L"more.tar", tar({{"a.txt", data}}) + tar({{"b.txt", data}})},
        {L"part.tar.001", tar({{"a.txt", data}})},
        {L"notes.txt.gz", gzip(data)},
        {L"cut.tar", tar({{"a.txt", data}, {"b.txt", data}}).substr(0, 1500)},
    };
    save(s / "one.txt", data);
    for (const auto& [name, bytes] : fixed) {
        const fs::path p = s / "fixed" / name;
        save(p, bytes);
        if (auto a = Archive::open(p); succeeded(a, narrow(name)))
            check(!(*a)->info().can_change || name == L"more.tar",  // that shows when it is copied
                  narrow(name) + ": says that it can be changed");
        UpdateRequest u;
        u.add.push_back({s / "one.txt", {}});
        failed_with(update(p, u), Errc::unsupported, narrow(name) + ": was changed");
        check(text(load(p)) == bytes, narrow(name) + " is not the same any more");
    }
    // What others have made stays as it is: names that Windows does not take or that only differ in case,
    // links, modes. A new file takes the place of the one with exactly its name.
    UpdateRequest u;
    u.add.push_back({s / "one.txt", L"case"});
    CreateOptions stored;
    stored.level = Level::store;
    const Files want{{L"12_30", "1"}, {L"12_30 (2)", "2"}, {L"Case", "3"}, {L"case (2)", data}};
    const std::vector<Member> members{{"12:30", "1", 0x800, 0, 0x81ed8020},
                                      {"12?30", "2", 0x800, 0, 0x81a48020},
                                      {"Case", "3"},
                                      {"case", "4"}};
    save(s / "others.zip", Zip{}.make(members));
    if (succeeded(update(s / "others.zip", u), "a ZIP file of others")) {
        expect(s, s / "others.zip", {want}, "a ZIP file of others");
        const std::string now = text(load(s / "others.zip"));
        check(now.contains("12:30") && now.contains("12?30"), "a ZIP file of others: names");
    }
    save(s / "others.7z", seven_zip(members));
    if (succeeded(update(s / "others.7z", u, stored), "a 7z archive of others")) {
        expect(s, s / "others.7z", {want}, "a 7z archive of others");
        const std::string now = text(load(s / "others.7z"));
        std::string wide;
        for (const char x : std::string_view("12:30")) wide += number(static_cast<u8>(x), 2);
        check(now.contains(wide), "a 7z archive of others: names");
        check(now.contains(number(0x81ed8020, 4)) || !furl::archive::other::SevenZip::get(),
              "a 7z archive of others: modes");
    }
    const std::string for_all = tar({{"g", pax({{"comment", "for all"}}), 'g'}}, false);
    const std::string kept = tar({{"./", "", '5'},
                                  {"12:30", "1"},
                                  {"12?30", "2"},
                                  {"Case", "3"},
                                  {"back\\slash", "", '2', "..\\up"},
                                  {"needed", "old"},
                                  {"hard", "", '1', "needed"},
                                  {"needed", "new"}},
                                 false);
    // a header that counts for all entries stays even if the one behind it goes
    save(s / "others.tar",
         for_all + tar({{"x", "4"}}, false) + kept + tar({{"case", "4"}, {"x", "5"}, {"x", "6"}}));
    u.remove.push_back(L"x");
    if (succeeded(update(s / "others.tar", u), "a TAR archive of others")) {
        Files all = want;
        all[L"needed"] = "new";
        all[L"hard"] = "old";
        expect(s, s / "others.tar", {all, true, 1}, "a TAR archive of others");
        check(text(load(s / "others.tar")).starts_with(for_all + kept),
              "a TAR archive of others is not the same");
        const Bytes before = load(s / "others.tar");
        UpdateRequest gone;
        gone.remove.push_back(L"needed");
        failed_with(update(s / "others.tar", gone), Errc::unsupported,
                    "a file with another name was removed");
        check(load(s / "others.tar") == before, "a file with another name: the archive was changed");
        gone.remove.push_back(L"hard");
        succeeded(update(s / "others.tar", gone), "a file with all its names");
    }
}

void test_secrets(Context& c) {
    Scratch s(c.base, "secrets");
    Content content(c.rng);
    const fs::path in = s / "in";
    some_files(in, c.rng, content, 12, 200'000);
    const Files want = files_in(in);
    for (const wchar_t* const name : {L"a.zip", L"a.7z"})
        for (const std::wstring_view password : {L"secret", L"Straße 日本 🙂", L" "})
            for (const Level level : {Level::balanced, Level::store}) {
                const Format format = *format_of(name);
                // the library of Windows cannot open these
                if (format == Format::seven_zip && !furl::archive::other::SevenZip::get()) continue;
                CreateOptions o;
                o.password = password;
                o.level = level;
                const fs::path archive = s / name;
                if (!succeeded(pack(archive, in, o), "create with a password")) continue;
                failed_with(Archive::open(archive), Errc::password_required, "without the password");
                failed_with(Archive::open(archive, L"wrong"), Errc::wrong_password, "with a wrong password");
                if (const auto a =
                        expect(s, archive, {.files = want, .format = format}, "with the password", password))
                    check(a->info().encrypted, "it says that it is encrypted");
                // nothing of the contents can be seen
                const std::string bytes = text(load(archive));
                for (const auto& [file, data] : want)
                    if (data.size() > 64)
                        check(!bytes.contains(std::string_view(data).substr(0, 48)), "contents can be seen");
                // what is added is encrypted as well, and what is there stays
                save(s / "more.txt", "something more");
                UpdateRequest u;
                u.add.push_back({s / "more.txt", {}});
                if (succeeded(update(archive, u, o), "add to an encrypted archive")) {
                    Files more = want;
                    more[L"more.txt"] = "something more";
                    expect(s, archive, {.files = more, .format = format}, "encrypted, after adding",
                           password);
                    check(!text(load(archive)).contains("something more"), "what was added is not encrypted");
                }
            }
    for (const Kind& k : kKinds) {
        if (find_format(k.format)->passwords) continue;
        CreateOptions o;
        o.password = L"secret";
        const fs::path archive = s / k.name;
        failed_with(pack(archive, in, o), Errc::invalid_argument, narrow(k.name) + " with a password");
        check(!fs::exists(archive), narrow(k.name) + " with a password left something behind");
    }
}

// ---- made by hand

void test_zip(Context& c) {
    Scratch s(c.base, "zip");
    Content content(c.rng);
    const std::string large = text(content.make(Content::text, 700'000));
    const std::vector<Member> members{{"notes.txt", "some notes"},
                                      {"folder/", ""},
                                      {"folder/gr\xc3\xb6\xc3\x9f"
                                       "e.txt",
                                       large},
                                      {"folder/empty", ""},
                                      {"\xe6\x97\xa5\xe6\x9c\xac/x.bin", std::string(5000, '\7')}};
    const Files files{{L"notes.txt", "some notes"},
                      {L"folder/größe.txt", large},
                      {L"folder/empty", ""},
                      {L"日本/x.bin", std::string(5000, '\7')}};
    const fs::path p = s / "a.zip";
    int n = 0;
    for (const char* front : {"", "MZ not really a program"})
        for (const bool front_counts : {true, false})
            for (const char* behind : {"", "\r\n", "PK\5\6"})
                for (const char* comment : {"", "a comment"})
                    for (const bool sizes_behind : {false, true})
                        for (const bool more : {false, true}) {
                            const Zip z{front, behind, comment, front_counts, sizes_behind, more, {}};
                            std::string what = "ZIP";
                            if (*front)
                                what += front_counts ? " behind something"
                                                     : " behind something it does not know about";
                            if (*behind) what += ", something behind it";
                            if (*comment) what += ", a comment";
                            if (sizes_behind) what += ", sizes behind the data";
                            if (more) what += ", numbers of 64 bits";
                            save(p, z.make(members));
                            const auto a = expect(s, p, {files, !*behind, 0, Format::zip}, what);
                            if (!a) continue;
                            check(narrow(a->info().comment) == comment, what + ": comment");
                            check(a->info().can_change == (!*front && !*behind), what + ": can_change");
                            check(a->info().folders == 1, what + ": folders");
                            check(a->entries()[0].modified != 0, what + ": time");
                            ++n;
                        }
    check(n == 96, "kinds of ZIP files");

    // more files than the number in the archive can count to
    std::vector<Member> many;
    Files all;
    for (int i = 0; i < 66'000; ++i)
        many.push_back({std::to_string(i % 100) + "/" + std::to_string(i), std::to_string(i)});
    save(p, Zip{}.make(many));
    if (auto a = Archive::open(p); succeeded(a, "66,000 files")) {
        check((*a)->info().files == 66'000, "66,000 files are listed");
        succeeded((*a)->test(), "66,000 files: test");
    }
    // names in the character set of the command line, and what a newer program added
    const std::string old_name = "\x84\x94\x81.txt";
    save(p, Zip{}.make({{old_name, "1", 0},
                        {"plain.txt", "2", 0},
                        {"\xe2\x82\xac.txt", "3", 0},  // UTF-8 although nothing says so
                        {"z.txt", "4", 0, 0, 0, 0,
                         number(0x7075, 2) + number(5 + 6, 2) + "\1" + number(crc32("z.txt"), 4) +
                             "\xc5\xbc.txt"}}));
    expect(s, p,
           {{{in_code_page(old_name, CP_OEMCP), "1"}, {L"plain.txt", "2"}, {L"€.txt", "3"}, {L"ż.txt", "4"}}},
           "names of all ages");
    // folders and links of other systems
    save(p, Zip{}.make({{"dir", "", 0x800, 0, 0x10},
                        {"unix", "", 0x800, 0, 0040755u << 16, 3},
                        {"link", "target", 0x800, 0, 0120777u << 16, 3},
                        {"file", "x", 0x800, 0, 0100644u << 16, 3}}));
    if (const auto a = expect(s, p, {{{L"file", "x"}}, true, 1}, "folders and links"))
        check(a->info().folders == 2, "folders without a slash");
    // the two places that tell about a file contradict each other
    save(p, Zip{}.make({{"a.txt", "1"}, {"b.txt", "2", 0x800, 0, 0, 0, {}, "c.txt"}}));
    if (auto a = Archive::open(p); succeeded(a, "contradiction")) {
        failed_with((*a)->test(), Errc::corrupt, "contradiction: test");
        const fs::path to = s.fresh();
        succeeded((*a)->extract({}, to), "contradiction: extract");
        same_files(files_in(to), {{L"a.txt", "1"}, {L"b.txt", "2"}}, "contradiction");
    }
    // a size that has become zero
    std::string emptied = Zip{.sizes_behind = true}.make({{"a.txt", "1"}, {"b.txt", "2"}});
    emptied.replace(emptied.rfind("PK\1\2") + 24, 4, 4, '\0');
    save(p, emptied);
    if (auto a = Archive::open(p); succeeded(a, "a size that has become zero")) {
        failed_with((*a)->test(), Errc::corrupt, "a size that has become zero: test");
        const fs::path to = s.fresh();
        if (auto r = (*a)->extract({}, to); succeeded(r, "a size that has become zero: extract"))
            check(r->skipped.size() == 1, "a size that has become zero: not a word");
        same_files(files_in(to), {{L"a.txt", "1"}}, "a size that has become zero");
    }
    // two entries that share their data, as in archives that are made to blow up
    save(p, Zip{}.make({{"a.txt", large}, {"b.txt", large, 0x800, 0, 0, 0, {}, {}, 0}}));
    if (auto a = Archive::open(p)) {
        const fs::path to = s.fresh();
        (void)(*a)->test();
        (void)(*a)->extract({}, to);
        for (const auto& [name, data] : files_in(to))
            check(data == large, "shared data: " + narrow(name) + " is wrong");
    }
    // methods nobody knows
    save(p, Zip{}.make({{"a.txt", "1"}, {"b.txt", "2", 0x800, 77}}));
    if (auto a = Archive::open(p); succeeded(a, "unknown method")) {
        check(!(*a)->test(), "unknown method: test");
        const fs::path to = s.fresh();
        if (auto r = (*a)->extract({}, to); succeeded(r, "unknown method: extract"))
            check(r->skipped.size() == 1 && r->skipped[0].reason.code == Errc::unsupported,
                  "unknown method: skipped");
        same_files(files_in(to), {{L"a.txt", "1"}}, "unknown method");
    }
    // no usable directory: what is there can still be had
    const std::string whole = Zip{}.make(members);
    for (const std::size_t gone : {std::size_t{5}, std::size_t{100}, std::size_t{0}}) {
        save(p, gone ? std::string_view(whole).substr(0, whole.size() - gone)
                     : std::string_view(whole).substr(0, whole.find("PK\1\2")));
        const std::string what = "ZIP without its last " + std::to_string(gone) + " bytes";
        auto a = Archive::open(p);
        if (!succeeded(a, what)) continue;
        check((*a)->info().damaged, what + ": says nothing about it");
        failed_with((*a)->test(), Errc::corrupt, what + ": test");
        const fs::path to = s.fresh();
        failed_with((*a)->extract({}, to), Errc::corrupt, what + ": extract");
        same_files(files_in(to), files, what);
    }
}

void test_names(Context& c) {
    Scratch s(c.base, "names");
    struct Case {
        std::string name;
        std::wstring expected;  // on the disk
    };
    const std::vector<Case> cases{{"../evil.txt", L"__/evil.txt"},
                                  {"a/../../evil2.txt", L"a/__/__/evil2.txt"},
                                  {"/absolute.txt", L"absolute.txt"},
                                  {"C:/drive.txt", L"C_/drive.txt"},
                                  {"C:relative.txt", L"C_relative.txt"},
                                  {"//server/share/x.txt", L"server/share/x.txt"},
                                  {"./here.txt", L"here.txt"},
                                  {"double//slash.txt", L"double/slash.txt"},
                                  {"stream.txt:hidden", L"stream.txt_hidden"},
                                  {"nul", L"nul_"},
                                  {"con.txt", L"con_.txt"},
                                  {"COM1.log/x", L"COM1_.log/x"},
                                  {"dots...", L"dots.._"},
                                  {"space ", L"space_"},
                                  {"line\nbreak", L"line_break"},
                                  {"all<>|?*\"", L"all______"},
                                  {"case.txt", L"case.txt"},
                                  {"CASE.txt", L"CASE (2).txt"},
                                  {"twice/file", L"twice/file"},
                                  {"both", L"both (2)"},
                                  {"both/inside", L"both/inside"},
                                  // different here, but not for Windows
                                  {"12:30", L"12_30"},
                                  {"12?30", L"12_30 (2)"},
                                  {"12_30", L"12_30 (3)"},
                                  {"dot.", L"dot_"},
                                  {"dot_", L"dot_ (2)"},
                                  {"nul_", L"nul_ (2)"},
                                  {"gap /x", L"gap_/x"},
                                  {"gap_/x", L"gap_/x (2)"}};
    std::vector<Member> members;
    std::vector<TarMember> tar_members;
    Files want;
    for (std::size_t i = 0; i < cases.size(); ++i) {
        members.push_back({cases[i].name, std::to_string(i)});
        tar_members.push_back({cases[i].name, std::to_string(i)});
        want[cases[i].expected] = std::to_string(i);
    }
    // the last one with the very same name counts
    members.push_back({"twice/file", "last"});
    tar_members.push_back({"twice/file", "last"});
    want[L"twice/file"] = "last";
    save(s / "a.zip", Zip{}.make(members));
    save(s / "a.tar", tar(tar_members));
    save(s / "a.tar.gz", gzip(tar(tar_members)));
    for (const wchar_t* const name : {L"a.zip", L"a.tar", L"a.tar.gz"}) {
        const std::string what = "names in " + narrow(name);
        auto a = Archive::open(s / name);
        if (!succeeded(a, what)) continue;
        for (const Entry& e : (*a)->entries())
            check(!e.path.empty() && !e.path.starts_with(L'/') && !(L"/" + e.path + L"/").contains(L"/../") &&
                      e.path.find_first_of(L"\\:*?\"<>|") == e.path.npos,
                  what + ": " + narrow(e.path) + " is listed");
        const fs::path outside = s.fresh(), to = outside / "in" / "here";
        if (auto r = (*a)->extract({}, to); succeeded(r, what))
            check(r->skipped.empty(),
                  what + ": " + std::to_string(r->skipped.size()) + " files were skipped");
        same_files(files_in(to), want, what);
        check(files_in(outside).size() == want.size(), what + ": something was written elsewhere");
    }
    check(!fs::exists("C:/drive.txt") && !fs::exists("relative.txt"), "something was written elsewhere");
    // a backslash separates in ZIP files, but in TAR archives it is just a letter
    save(s / "b.zip", Zip{}.make({{"a\\b.txt", "1"}, {"..\\up.txt", "2"}}));
    expect(s, s / "b.zip", {{{L"a/b.txt", "1"}, {L"__/up.txt", "2"}}}, "backslashes in ZIP");
    save(s / "b.tar", tar({{"a\\b.txt", "1"}, {"..\\up.txt", "2"}}));
    expect(s, s / "b.tar", {{{L"a_b.txt", "1"}, {L".._up.txt", "2"}}}, "backslashes in TAR");
    // Files that are in the way get another name, which must not be that of a file yet to come.
    for (const wchar_t* const name : {L"d.furl", L"d.zip"}) {
        save(s / "x", "1");
        save(s / "y", "2");
        const std::vector<Input> in{
            {s / "x", L"a.txt"}, {s / "y", L"a (2).txt"}, {s / "x", L"b."}, {s / "y", L"B_"}};
        if (!succeeded(create(s / name, in), "names that are taken")) continue;
        const fs::path to = s.fresh();
        save(to / "a.txt", "0");
        ExtractOptions o;
        o.on_conflict = [](const ConflictInfo&) { return Conflict::rename; };
        if (auto r = unpack(s / name, to, {}, o); succeeded(r, "names that are taken"))
            check(r->skipped.empty(), "names that are taken: files were skipped");
        same_files(
            files_in(to),
            {{L"a.txt", "0"}, {L"a (3).txt", "1"}, {L"a (2).txt", "2"}, {L"B_", "2"}, {L"b_ (2)", "1"}},
            "names that are taken in " + narrow(name));
    }
    // A short name can stand for thousands of folders. Their paths together would take gigabytes.
    std::vector<Member> deep;
    for (int i = 0; i < 40; ++i) {
        std::string path = std::to_string(i);
        for (int k = 0; k < 15'000; ++k) path += "/a";
        deep.push_back({path, "1"});
    }
    save(s / "deep.zip", Zip{}.make(deep));
    if (auto a = Archive::open(s / "deep.zip"); succeeded(a, "deep folders"))
        check((*a)->info().files == deep.size(), "deep folders: files");
    // names that are too long, or none at all
    save(s / "c.zip", Zip{}.make({{std::string(40'000, 'x'), "1"}, {"", "2"}, {"ok", "3"}}));
    if (auto a = Archive::open(s / "c.zip"); succeeded(a, "endless name")) {
        const fs::path to = s.fresh();
        (void)(*a)->extract({}, to);
        const Files f = files_in(to);
        check(f.contains(L"ok") && f.at(L"ok") == "3", "endless name: the others are extracted");
    }
}

void test_tar(Context& c) {
    Scratch s(c.base, "tar");
    Content content(c.rng);
    const std::string large = text(content.make(Content::code, 300'000));
    const fs::path p = s / "a.tar";
    const std::string long_name = "folder/" + std::string(180, 'l') + "/\xc3\xa4.txt";
    std::wstring wide_name = L"folder/" + std::wstring(180, L'l') + L"/ä.txt";
    save(p, tar({{"notes.txt", "1"},
                 {"folder/", "", '5'},
                 {"folder/large.txt", large},
                 {"\xc3\xbc.txt", "3"},
                 {"pax", pax({{"path", long_name}, {"mtime", "1700000000.5"}}), 'x'},
                 {"short", "4"},
                 {"././@LongLink", long_name + "2" + std::string(1, '\0'), 'L'},
                 {"short", "5"},
                 {"folder/again.txt", "", '1', "folder/large.txt"},
                 {"soft", "", '2', "notes.txt"},
                 {"lost", "", '1', "not/there"},
                 {"notes.txt", "newer"}}));
    expect(s, p,
           {{{L"notes.txt", "newer"},
             {L"folder/large.txt", large},
             {L"ü.txt", "3"},
             {wide_name, "4"},
             {wide_name + L"2", "5"},
             {L"folder/again.txt", large}},
            true,
            2,
            Format::tar},
           "TAR");
    // stretches of zeros that are left out, one of them at the end
    const auto place = [](u64 v) {
        char b[16];
        std::snprintf(b, sizeof b, "%011llo", static_cast<unsigned long long>(v));
        return std::string(b, 12);
    };
    save(p, tar({{"holes",
                  "12345",
                  'S',
                  "",
                  {},
                  place(1000) + place(5) + place(90'000) + place(0) + std::string(49, '\0') + place(90'000)},
                 {"next", "6"}}));
    expect(s, p,
           {{{L"holes", std::string(1000, '\0') + "12345" + std::string(88'995, '\0')}, {L"next", "6"}}},
           "TAR with holes");
    // more than may wait for other threads, when there are none
    std::vector<TarMember> many;
    Files all;
    for (int i = 0; i < 40; ++i) {
        many.push_back({std::to_string(i), std::string(1'000'000, static_cast<char>('0' + i))});
        all[std::to_wstring(i)] = many.back().data;
    }
    save(p, tar(many));
    ExtractOptions alone;
    alone.threads = 1;
    const fs::path where = s.fresh();
    if (succeeded(unpack(p, where, {}, alone), "TAR with one thread"))
        same_files(files_in(where), all, "TAR with one thread");
    // names in the character set of the command line
    save(p, tar({{"\x84\x94.txt", "1"}, {"plain", "2"}}));
    expect(s, p, {{{in_code_page("\x84\x94.txt", CP_OEMCP), "1"}, {L"plain", "2"}}}, "TAR with old names");
    // cut off in the middle: what is there can be had, and somebody hears of it
    const std::string whole = tar({{"a.txt", "1"}, {"b.txt", large}, {"c.txt", "3"}});
    for (const std::size_t size :
         {whole.size() - 1024 - 512, whole.size() - 1024 - 700, std::size_t{100'000}}) {
        save(p, std::string_view(whole).substr(0, size));
        const std::string what = "TAR of " + std::to_string(size) + " bytes";
        auto a = Archive::open(p);
        if (!succeeded(a, what)) continue;
        const fs::path to = s.fresh();
        const auto r = (*a)->extract({}, to);
        check(!r || !r->skipped.empty(), what + ": nobody hears that something is missing");
        const Files f = files_in(to);
        check(f.contains(L"a.txt") && f.at(L"a.txt") == "1", what + ": a.txt");
        for (const auto& [name, data] : f) check(name != L"b.txt" || data == large, what + ": half a file");
    }
    // The checksum of what is packed as a whole counts, however far behind the end of the archive it stands.
    for (const wchar_t* const name : {L"far.tar.zst", L"far.tar.xz", L"far.tar.bz2", L"far.tar.gz"}) {
        const std::string what = narrow(name);
        const Bytes random = content.make(Content::random, 200'000);
        for (const std::size_t size : {std::size_t{128 * 1024 - 1536 - 512}, std::size_t{128 * 1024 - 1536},
                                       std::size_t{128 * 1024 - 1024}, std::size_t{50'000}}) {
            test::save(s / "far.bin", std::span(random).first(size));
            if (!succeeded(create(s / name, std::vector<Input>{{s / "far.bin", {}}}), what)) continue;
            Bytes b = load(s / name);
            b[b.size() / 2] ^= std::byte{1};
            test::save(s / name, b);
            if (auto a = Archive::open(s / name))
                failed_with((*a)->test(), Errc::corrupt,
                            what + " of " + std::to_string(size) + " bytes: test");
        }
    }
    // a damaged header: the files before and behind it can be had
    std::string damaged = whole;
    damaged[damaged.find("b.txt")] ^= 1;
    save(p, damaged);
    if (auto a = Archive::open(p); succeeded(a, "TAR with a damaged header")) {
        check((*a)->info().damaged && !(*a)->info().can_change, "TAR with a damaged header: not a word");
        failed_with((*a)->test(), Errc::corrupt, "TAR with a damaged header: test");
        const fs::path rest = s.fresh();
        failed_with((*a)->extract({}, rest), Errc::corrupt, "TAR with a damaged header: extract");
        same_files(files_in(rest), {{L"a.txt", "1"}, {L"c.txt", "3"}}, "TAR with a damaged header");
    }
    // sizes that cannot be
    for (const u64 size : {u64{1} << 32, (u64{1} << 33) - 1}) {
        save(p, tar({{"a.txt", "1"}, {"b.txt", "2", '0', "", size}}));
        if (auto a = Archive::open(p)) {
            const fs::path to = s.fresh();
            check(!(*a)->test(), "TAR with a size that cannot be: test");
            (void)(*a)->extract({}, to);
            check(!files_in(to).contains(L"b.txt"), "TAR with a size that cannot be: half a file");
        }
    }
}

void test_gzip(Context& c) {
    Scratch s(c.base, "gzip");
    Content content(c.rng);
    const std::string data = text(content.make(Content::text, 200'000));
    struct Case {
        const wchar_t *name, *inside;
        std::string bytes, data;
        bool sound = true;
    };
    const std::vector<Case> cases{
        {L"notes.txt.gz", L"notes.txt", gzip(data), data},
        {L"flags.gz", L"flags", gzip(data, 2 | 4 | 8 | 16), data},
        {L"two.gz", L"two", gzip(data) + gzip("more"), data + "more"},
        {L"padded.gz", L"padded", gzip(data) + std::string(700, '\0'), data},
        {L"padding between.gz", L"padding between", gzip(data) + std::string(7, '\0') + gzip("more"),
         data + "more"},
        {L"empty.gz", L"empty", gzip(""), ""},
        {L"zeros.gz", L"zeros", gzip(std::string(5000, '\0')), std::string(5000, '\0')},
        {L"no ending", L"no ending", gzip(data), data},
    };
    for (const Case& x : cases) {
        save(s / x.name, x.bytes);
        if (const auto a =
                expect(s, s / x.name, {{{x.inside, x.data}}, true, 0, Format::other}, narrow(x.name)))
            check(a->info().has_checksums && a->info().format_name == L"GZIP", narrow(x.name) + ": facts");
    }
    // every kind of damage is noticed
    const std::string good = gzip("hello, hello");
    for (std::size_t i = 10; i < good.size(); ++i)
        for (int bit = 0; bit < 8; ++bit) {
            std::string bad = good;
            bad[i] = static_cast<char>(bad[i] ^ 1 << bit);
            if (i == 10 && bit > 2) continue;  // nobody uses these
            save(s / "bad.gz", bad);
            const auto a = Archive::open(s / "bad.gz");
            check(!a || !(*a)->test(), "GZIP: damage in byte " + std::to_string(i));
        }
    for (const auto& [what, bad] :
         std::map<std::string, std::string>{{"cut", good.substr(0, good.size() - 3)},
                                            {"garbage behind", good + "x"},
                                            {"second part cut", good + good.substr(0, 20)}}) {
        save(s / "bad.gz", bad);
        const auto a = Archive::open(s / "bad.gz");
        check(!a || !(*a)->test(), "GZIP: " + what);
    }
    // a TAR archive in it, whatever it is called
    for (const wchar_t* const name : {L"a.tar.gz", L"b.tgz", L"c.bin", L"d.gz"}) {
        save(s / name, gzip(tar({{"x/y.txt", data}})) + gzip(""));
        expect(s, s / name, {{{L"x/y.txt", data}}, true, 0, Format::tar_gz}, narrow(name));
    }
}

void test_rar(Context& c) {
    Scratch s(c.base, "rar");
    Content content(c.rng);
    const std::string large = text(content.make(Content::text, 300'000));
    const std::string good = rar({{"notes.txt", "some notes"},
                                  {"folder/gr\xc3\xb6\xc3\x9f"
                                   "e.txt",
                                   large}});
    const Files files{{L"notes.txt", "some notes"}, {L"folder/größe.txt", large}};
    const fs::path p = s / "a.rar";
    save(p, good);
    const auto a = expect(s, p, {files, true, 0, Format::other}, "RAR");
    if (!a) return;
    check(a->info().format_name == L"RAR 5" && !a->info().can_change, "RAR: facts");
    save(s / "more.txt", "more");
    UpdateRequest u;
    u.add.push_back({s / "more.txt", {}});
    failed_with(update(p, u), Errc::unsupported, "RAR was changed");
    check(text(load(p)) == good, "RAR is not the same any more");
    // the library of Windows does not look at the checksums of such files, and that has to be said
    const bool looks = furl::archive::other::SevenZip::get() != nullptr;
    check(a->info().has_checksums == looks, "RAR: whether damage would show");
    std::string bad = good;
    bad[bad.size() - 1000] ^= 1;
    save(p, bad);
    if (auto b = Archive::open(p); succeeded(b, "damaged RAR") && looks)
        failed_with((*b)->test(), Errc::corrupt, "damaged RAR: test");
}

// Archives that are cut into parts of the same size.
void test_parts(Context& c) {
    Scratch s(c.base, "parts");
    Content content(c.rng);
    const fs::path in = s / "in";
    some_files(in, c.rng, content, 10, 100'000);
    const Files want = files_in(in);
    for (const Kind& k : kKinds) {
        const fs::path whole = s / k.name;
        if (!succeeded(pack(whole, in), narrow(k.name) + ": create")) continue;
        const Bytes b = load(whole);
        const std::size_t part = b.size() / 5 + 1;
        const auto part_name = [&](std::size_t n) {
            return s / "cut" / (std::wstring(k.name) + L".00" + std::to_wstring(n));
        };
        for (std::size_t n = 0; n * part < b.size(); ++n)
            test::save(part_name(n + 1), std::span(b).subspan(n * part, std::min(part, b.size() - n * part)));
        expect(s, part_name(1), {want, true, 0, k.format}, narrow(k.name) + " in parts");
        // one of them is gone
        fs::remove(part_name(3));
        if (auto a = Archive::open(part_name(1))) {
            const fs::path to = s.fresh();
            const auto r = (*a)->extract({}, to);
            check(!r || !r->skipped.empty(), narrow(k.name) + ": nobody hears that a part is missing");
            for (const auto& [name, data] : files_in(to))
                check(want.contains(name) && want.at(name) == data,
                      narrow(k.name) + ": part missing: " + narrow(name));
        }
    }
}

// Single flipped bits, missing ends, exchanged bytes: whatever test() says is in order must be right.
void test_damage(Context& c) {
    Scratch s(c.base, "damage");
    Content content(c.rng);
    const fs::path in = s / "in";
    some_files(in, c.rng, content, 6, 3000);
    const Files want = files_in(in);
    for (const Kind& k : kKinds)
        for (const Level level : {Level::balanced, Level::store}) {
            const fs::path whole = s / k.name;
            CreateOptions o;
            o.level = level;
            if (!succeeded(pack(whole, in, o), narrow(k.name) + ": create")) continue;
            const Bytes good = load(whole);
            int noticed = 0;
            const int rounds = c.quick ? 40 : 400;
            for (int round = 0; round < rounds; ++round) {
                Bytes b = good;
                std::string what = narrow(k.name) + (level == Level::store ? ", stored: " : ": ");
                const std::size_t at = c.rng() % b.size();
                if (round % 5 == 4) {
                    b.resize(at);
                    what += "cut to " + std::to_string(at) + " bytes";
                } else if (round % 5 == 3) {
                    for (std::size_t i = at; i < std::min(at + 8, b.size()); ++i)
                        b[i] = static_cast<std::byte>(c.rng());
                    what += "other bytes at " + std::to_string(at);
                } else {
                    const int bit = static_cast<int>(c.rng() % 8);
                    b[at] ^= static_cast<std::byte>(1 << bit);
                    what += "byte " + std::to_string(at) + ", bit " + std::to_string(bit);
                }
                const fs::path p = s / "bad" / k.name;
                test::save(p, b);
                auto a = Archive::open(p);
                if (!a) {
                    ++noticed;
                    continue;
                }
                const bool sound = (*a)->test().has_value();
                noticed += !sound;
                const fs::path to = s / "bad" / "to";
                const auto r = (*a)->extract({}, to);
                const Files have = files_in(to);
                if (k.format != Format::tar) {
                    if (sound) {
                        same_files(have, want, what);
                        check(r.has_value() && r->skipped.empty(),
                              what + ": extracting fails, the test does not");
                    }
                    // a file that is there is right, or it was reported
                    if (r && r->skipped.empty() && (*a)->info().files == want.size())
                        for (const auto& [name, data] : have)
                            if (want.contains(name))
                                check(want.at(name) == data, what + ": " + narrow(name) + " is wrong");
                }
                std::error_code e;
                fs::remove_all(to, e);
            }
            std::printf("  %-10s %-9s %3d of %3d noticed\n", narrow(k.name).c_str(), name_of(level), noticed,
                        rounds);
        }
}

// One archive object in the hands of several threads.
void test_together(Context& c) {
    Scratch s(c.base, "together");
    Content content(c.rng);
    const fs::path in = s / "in";
    some_files(in, c.rng, content, 20, 100'000);
    const Files want = files_in(in);
    for (const Kind& k : kKinds) {
        const std::string what = narrow(k.name) + " in several threads";
        if (!succeeded(pack(s / k.name, in), what)) continue;
        auto a = Archive::open(s / k.name);
        if (!succeeded(a, what)) continue;
        Archive& archive = **a;
        std::atomic<bool> over{false};
        std::atomic<int> wrong{0};
        {
            std::vector<std::jthread> readers;
            for (u32 first = 0; first < 3; ++first)
                readers.emplace_back([&, first] {
                    for (u32 i = first; !over; i = (i + 1) % static_cast<u32>(archive.entries().size())) {
                        const Entry& e = archive.entries()[i];
                        if (e.kind == EntryKind::folder) continue;
                        const auto r = archive.read(i);
                        wrong += !r || text(*r) != want.at(e.path);
                    }
                });
            for (int i = 0; i < (c.quick ? 4 : 20); ++i) wrong += !archive.test();
            over = true;
        }
        check(wrong == 0, what + ": " + std::to_string(wrong) + " times wrong");
    }
}

void test_cancelling(Context& c) {
    Scratch s(c.base, "cancelling");
    Content content(c.rng);
    const fs::path in = s / "in";
    some_files(in, c.rng, content, 30, c.quick ? 60'000 : 400'000);
    test::save(in / "large", content.make(Content::text, c.quick ? 1'000'000 : 6'000'000));
    for (const Kind& k : kKinds) {
        const std::string what = narrow(k.name);
        const fs::path archive = s / k.name;
        if (!succeeded(pack(archive, in), what)) continue;
        const Bytes before = load(archive);
        for (int round = 0; round < (c.quick ? 2 : 6); ++round) {
            const int after = static_cast<int>(c.rng() % 6);
            const auto stopping = [&](std::stop_source& stop) {
                return [&stop, n = std::make_shared<std::atomic<int>>(0), after](const Progress&) {
                    if (n->fetch_add(1) >= after) stop.request_stop();
                };
            };
            const auto fine = [&](const Result<Stats>& r, const std::string& doing) {
                check(r || r.error().code == Errc::cancelled, what + ": " + doing + ", cancelled");
            };
            std::stop_source one, two, three, four;
            std::vector<Input> inputs;
            for (const auto& e : fs::directory_iterator(in)) inputs.push_back({e.path(), {}});
            fine(create(archive, inputs, {}, stopping(one), one.get_token()), "creating");
            auto a = Archive::open(archive);
            if (!succeeded(a, what + ": open after a cancelled run")) break;
            fine((*a)->test(stopping(two), two.get_token()), "testing");
            const fs::path to = s.fresh();
            fine((*a)->extract({}, to, {}, stopping(three), three.get_token()), "extracting");
            for (const auto& [name, data] : files_in(to))
                check(text(load(in / (name == L"large again" ? std::wstring(L"large") : name))) == data,
                      what + ": half a file after cancelling: " + narrow(name));
            UpdateRequest u;
            u.add.push_back({in / "large", L"large again"});
            a->reset();
            fine(update(archive, u, {}, stopping(four), four.get_token()), "changing");
            for (const auto& e : fs::directory_iterator(s / "."))
                check(e.is_directory() ||
                          std::ranges::any_of(kKinds,
                                              [&](const Kind& x) { return e.path().filename() == x.name; }),
                      what + ": left " + narrow(e.path().filename().native()) + " behind");
        }
    }
}

// Files that are no archives at all, or only look like some.
void test_strangers(Context& c) {
    Scratch s(c.base, "strangers");
    Content content(c.rng);
    const std::map<std::wstring, std::string> cases{
        {L"empty.zip", ""},
        {L"text.zip", "This is not an archive."},
        {L"random.7z", text(content.make(Content::random, 5000))},
        {L"head.7z", std::string("7z\xBC\xAF\x27\x1C\0\4", 8)},
        {L"head.rar", std::string("Rar!\x1A\7\1\0", 8)},
        {L"zeros.tar", std::string(3000, '\0')},
        {L"head.gz", "\x1f\x8b\x08"},
        {L"head.xz", std::string("\xFD"
                                 "7zXZ\0\0\4",
                                 8)},
        {L"head.zst", "\x28\xB5\x2F\xFD"},
        {L"picture.iso", text(content.make(Content::dense, 60'000))}};
    for (const auto& [name, bytes] : cases) {
        save(s / name, bytes);
        const auto a = Archive::open(s / name);
        if ((name == L"zeros.tar" || name == L"head.rar") && a) continue;  // these pass for empty archives
        check(!a && (a.error().code == Errc::not_an_archive || a.error().code == Errc::corrupt ||
                     a.error().code == Errc::unsupported),
              narrow(name) + (a ? " was opened" : ": " + narrow(describe(a.error()))));
    }
    failed_with(Archive::open(s / "missing.zip"), Errc::not_found, "a file that is not there");
    // empty archives are fine
    save(s / "nothing.zip", Zip{}.make({}));
    expect(s, s / "nothing.zip", {{}, true, 0, Format::zip}, "ZIP without files");
    // anything at all
    for (int i = 0; i < (c.quick ? 100 : 3000); ++i) {
        Bytes b = content.make(static_cast<int>(c.rng() % Content::kKinds), 1 + c.rng() % 3000);
        const std::array<std::string_view, 12> heads{std::string_view("PK\3\4"),
                                                     "PK\5\6",
                                                     std::string_view("7z\xBC\xAF\x27\x1C\0\4", 8),
                                                     std::string_view("Rar!\x1A\7\0", 7),
                                                     "MSCF",
                                                     "\x1f\x8b\x08",
                                                     "BZh9",
                                                     std::string_view("\xFD"
                                                                      "7zXZ\0",
                                                                      6),
                                                     "\x28\xB5\x2F\xFD",
                                                     "xar!",
                                                     "070701",
                                                     "!<arch>\n"};
        const std::string_view h = heads[c.rng() % heads.size()];
        for (std::size_t k = 0; k < std::min(h.size(), b.size()); ++k) b[k] = static_cast<std::byte>(h[k]);
        test::save(s / "any", b);
        if (auto a = Archive::open(s / "any")) (void)(*a)->test();
        ++g_checks;
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<char*> rest;
    for (int i = 0; i < argc; ++i)
        if (std::string_view(argv[i]) == "--without-7zip")
            furl::archive::other::SevenZip::hide();
        else
            rest.push_back(argv[i]);
    static constexpr test::Test kTests[] = {{"made", test_made},         {"sources", test_sources},
                                            {"updates", test_updates},   {"secrets", test_secrets},
                                            {"zip", test_zip},           {"names", test_names},
                                            {"tar", test_tar},           {"gzip", test_gzip},
                                            {"rar", test_rar},           {"parts", test_parts},
                                            {"damage", test_damage},     {"together", test_together},
                                            {"cancel", test_cancelling}, {"strangers", test_strangers}};
    return test::run(static_cast<int>(rest.size()), rest.data(), kTests);
}
