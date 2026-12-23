// Hostile archives of other kinds: ZIP, TAR, GZIP and 7z files put together from random parts. Their
// checksums are right, but sizes, offsets, names, kinds and flags often are not. The engine may refuse them.
// It must not crash or hang, list names that lead elsewhere or come twice, write outside the chosen folder,
// keep quiet about files that are missing, or change or lose anything in an update that only adds a file.
//
//   formats_fuzz [--seconds N] [--seed N] [--count N] [--only KIND] [--processors N] [--without-7zip]
//                [--keep]
//
// KIND is zip, tar, gzip or 7z. Goes on for a minute unless told otherwise. Every case has a seed of its own:
// a failure prints it, and "--seed THAT --count 1 --keep" repeats just this one and leaves the archive in the
// folder it names, "as it was" and as the update made it. When the process dies, the archive it died of is
// still there. Best used with the address sanitizer.
#include <array>
#include <iterator>
#include <optional>
#include <set>

#include "archive/other/pack.hpp"
#include "archive/other/seven_zip.hpp"
#include "common.hpp"

namespace {

using namespace test;
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

// ---- chance

Rng g_rng;
u64 below(u64 n) {
    return n ? g_rng() % n : 0;
}
bool one_in(u64 n) {
    return below(n) == 0;
}
template <class T, std::size_t N>
const T& any_of(const std::array<T, N>& all) {
    return all[below(N)];
}
std::string noise(u64 n) {
    std::string s;
    while (s.size() < n) s += static_cast<char>(g_rng());
    return s;
}
// A number as it is, or now and then one that is dangerous.
u64 spoiled(u64 v, u64 rarity = 25) {
    if (!one_in(rarity)) return v;
    const std::array<u64, 8> others{
        0, v + 1, v - 1, ~u64{0}, 0xffffffff, 0x7fffffffffffffff, g_rng(), v ^ u64{1} << below(64)};
    return any_of(others);
}
std::string some_data() {
    switch (below(6)) {
        case 0:
            return "";
        case 1:
            return "x";
        case 2:
            return noise(below(3000));
        case 3:
            return std::string(below(200'000), static_cast<char>('a' + below(26)));
        case 4: {
            std::string s;
            for (u64 n = below(500); n; --n) s += "word" + std::to_string(below(50)) + " ";
            return s;
        }
        default:
            return noise(below(100));
    }
}
std::string some_name() {
    static const std::array<std::string, 34> parts{"a",
                                                   "b",
                                                   "A",
                                                   "B",
                                                   "..",
                                                   ".",
                                                   "",
                                                   "c.txt",
                                                   "C.TXT",
                                                   "nul",
                                                   "con.txt",
                                                   "a.",
                                                   "a ",
                                                   "a_",
                                                   "x:y",
                                                   "x?y",
                                                   "x_y",
                                                   "C:",
                                                   "\\",
                                                   "..\\up",
                                                   "\\\\srv\\x",
                                                   "com1",
                                                   "\xc3\xa4",
                                                   "\xff\xfe",
                                                   "\x84",
                                                   "\x01",
                                                   "\n",
                                                   "~1",
                                                   "PROGRA~1",
                                                   "a:$DATA",
                                                   "%41",
                                                   "\xed\xa0\x80",
                                                   "a::$INDEX_ALLOCATION",
                                                   std::string(260, 'n')};
    std::string s = one_in(20) ? "/" : "";
    for (u64 n = 1 + below(4); n; --n) {
        s += any_of(parts);
        if (n > 1) s += one_in(10) ? '\\' : '/';
    }
    if (one_in(30)) s += '/';
    if (one_in(50))
        for (u64 n = below(100); n; --n) s = "d/" + s;
    return s;
}

// ---- parts of archives

std::string number(u64 v, int bytes) {
    std::string s;
    for (; bytes; --bytes, v >>= 8) s += static_cast<char>(v & 255);
    return s;
}
u32 crc32(std::string_view s) {
    u32 c = ~0u;
    for (const char x : s) {
        c ^= static_cast<u8>(x);
        for (int k = 0; k < 8; ++k) c = c >> 1 ^ (c & 1 ? 0xedb88320u : 0u);
    }
    return ~c;
}
std::string deflated(std::string_view data) {
    if (one_in(6)) return noise(below(200));
    if (data.empty()) return std::string("\3\0", 2);
    using namespace furl::archive::other;
    const auto packed =
        pack_part(Method::deflate, Level::balanced, {reinterpret_cast<const u8*>(data.data()), data.size()});
    std::string s(packed.begin(), packed.end());
    if (one_in(10)) s[below(s.size())] ^= static_cast<char>(1 << below(8));
    if (one_in(20)) s.resize(below(s.size() + 1));
    return s;
}

std::string a_zip_file() {
    static constexpr std::array<u64, 16> kMethods{0, 0, 0, 8, 8, 8, 8, 9, 12, 14, 93, 95, 98, 99, 1, 77};
    static constexpr std::array<u64, 4> kOutside{0, 0, 0100755u << 16, 0120777u << 16};
    std::string out = one_in(20) ? noise(below(50)) : "", directory, last_name = "a";
    const u64 front = out.size(), count = below(8);
    for (u64 k = 0; k < count; ++k) {
        const std::string name = last_name = one_in(7) ? last_name : some_name(), data = some_data();
        const u64 method = any_of(kMethods), at = out.size();
        const std::string packed = method == 0                  ? data
                                   : method == 8 || method == 9 ? deflated(data)
                                                                : noise(below(300));
        const u64 crc = one_in(20) ? g_rng() : crc32(data);
        u64 flags = one_in(3) ? 0 : 0x800;  // names in UTF-8
        if (one_in(10)) flags |= 8;         // sizes behind the data
        if (one_in(25)) flags |= 1;         // encrypted
        if (one_in(30)) flags |= below(65536);
        const std::string head = number(flags, 2) + number(method, 2) + number(below(1u << 16 << 15), 4);
        const std::string facts = number(crc, 4) + number(packed.size(), 4) + number(data.size(), 4);
        const std::string extra = one_in(8) ? noise(below(30)) : "";
        out += "PK\3\4" + number(20, 2) + head + (flags & 8 ? std::string(12, '\0') : facts) +
               number(spoiled(name.size(), 100), 2) + number(spoiled(extra.size(), 100), 2) +
               (one_in(30) ? some_name() : name) + extra + packed;
        if (flags & 8) out += "PK\7\10" + facts;
        if (one_in(25)) out += noise(below(60));

        u64 size = spoiled(data.size()), packed_size = spoiled(packed.size()), where = spoiled(at);
        std::string fields;
        if (one_in(12)) {  // numbers of 64 bits
            fields += number(1, 2) + number(spoiled(24, 10), 2) + number(size, 8) + number(packed_size, 8) +
                      number(where, 8);
            size = packed_size = where = 0xffffffff;
        }
        if (one_in(10))
            fields += number(0x000a, 2) + number(spoiled(32, 10), 2) + number(0, 4) + number(1, 2) +
                      number(24, 2) + noise(24);
        if (one_in(10)) fields += number(0x5455, 2) + number(spoiled(5, 10), 2) + "\1" + noise(4);
        if (one_in(12)) {  // another name
            const std::string other = some_name();
            fields += number(0x7075, 2) + number(spoiled(5 + other.size()), 2) + "\1" +
                      number(crc32(name), 4) + other;
        }
        if (one_in(20)) fields += noise(below(20));
        directory += "PK\1\2" + number(20, 1) + number(one_in(3) ? 3 : 0, 1) + number(20, 2) + head +
                     number(crc, 4) + number(packed_size, 4) + number(size, 4) +
                     number(spoiled(name.size(), 100), 2) + number(spoiled(fields.size(), 100), 2) +
                     number(0, 2) + number(spoiled(0, 100), 2) + number(0, 2) +
                     number(one_in(8) ? g_rng() : any_of(kOutside), 4) + number(where, 4) + name + fields;
    }
    const u64 at = out.size();
    out += directory;
    if (one_in(8)) {
        const u64 end = out.size();
        out += "PK\6\6" + number(44, 8) + number(45, 2) + number(45, 2) + number(0, 8) +
               number(spoiled(count), 8) + number(spoiled(count), 8) + number(spoiled(directory.size()), 8) +
               number(spoiled(at), 8);
        out += "PK\6\7" + number(0, 4) + number(spoiled(end), 8) + number(1, 4);
    }
    const std::string comment = one_in(10) ? noise(below(200)) : "";
    out += "PK\5\6" + number(0, 4) + number(spoiled(count, 50), 2) + number(spoiled(count, 50), 2) +
           number(spoiled(directory.size(), 50), 4) + number(spoiled(one_in(2) ? at : at - front, 50), 4) +
           number(spoiled(comment.size(), 50), 2) + comment;
    return one_in(25) ? out + noise(below(100)) : out;
}

std::string octal(u64 v, int digits) {
    char b[32];
    std::snprintf(b, sizeof b, "%0*llo", digits, static_cast<unsigned long long>(v));
    return std::string(b).substr(0, static_cast<std::size_t>(digits));
}
// `map`: of a file with holes, where its parts belong, as the header has it.
std::string tar_member(std::string_view name, std::string_view data, char type, std::string_view link,
                       u64 size, bool gnu, std::string_view map = {}) {
    std::string h(512, '\0');
    const auto put = [&](std::size_t at, std::string_view s) { h.replace(at, s.size(), s); };
    put(0, name.substr(0, 100));
    put(100, octal(one_in(5) ? below(1 << 21) : 0755, 7));
    put(108, octal(below(3) * 1000, 7));
    put(116, octal(0, 7));
    put(124, octal(size, 11));
    if (size >> 33 || one_in(30)) {  // a binary number, with a mark in front
        for (std::size_t i = 0; i < 8; ++i) h[135 - i] = static_cast<char>(size >> 8 * i);
        h[124] = one_in(10) ? '\xff' : '\x80';
        h[125] = h[126] = h[127] = '\0';
    }
    put(136, octal(below(u64{1} << 33), 11));
    put(148, "        ");
    h[156] = type;
    put(157, link.substr(0, 100));
    put(257, gnu ? "ustar  " : "ustar");
    if (!gnu) put(263, "00");
    if (one_in(5)) put(265, "tom");
    if (type == '3' || type == '4') put(329, octal(1, 7)), put(337, octal(3, 7));
    put(386, map);
    u32 sum = 0;
    for (const char c : h) sum += static_cast<u8>(c);
    put(148, octal(sum + (one_in(100) ? 1 : 0), 6));
    h[154] = '\0';
    return h + std::string(data) + std::string((512 - data.size() % 512) % 512, '\0');
}
std::string pax(std::string_view key, std::string_view value) {
    const std::size_t rest = key.size() + value.size() + 3;
    std::size_t n = rest + 1;
    while (std::to_string(n).size() + rest != n) n = std::to_string(n).size() + rest;
    return std::to_string(spoiled(n, 50)) + " " + std::string(key) + "=" + std::string(value) + "\n";
}
std::string a_tar_archive() {
    static constexpr std::array<char, 20> kTypes{'0', '0', '0', '0', '0', '\0', '5', '5', '1', '1',
                                                 '2', '3', '4', '6', '7', 'V',  'D', 'M', 'S', 'Z'};
    static constexpr std::array<std::string_view, 14> kKeys{"path",
                                                            "linkpath",
                                                            "size",
                                                            "mtime",
                                                            "GNU.sparse.size",
                                                            "GNU.sparse.numblocks",
                                                            "GNU.sparse.map",
                                                            "GNU.sparse.realsize",
                                                            "GNU.sparse.major",
                                                            "hdrcharset",
                                                            "SCHILY.xattr.a",
                                                            "SCHILY.fflags",
                                                            "uid",
                                                            "atime"};
    std::string out;
    std::vector<std::string> names{"a"};
    const bool gnu = one_in(2);
    for (u64 k = below(10); k; --k) {
        const std::string data = some_data();
        names.push_back(one_in(5) ? names[below(names.size())] : some_name());
        const std::string name = names.back(), other = one_in(3) ? some_name() : names[below(names.size())];
        if (one_in(16)) {
            const std::string facts = pax("comment", "x");
            out += tar_member("g", facts, 'g', "", facts.size(), gnu);
        }
        if (one_in(7)) {
            const std::string facts =
                pax(any_of(kKeys), one_in(2) ? some_name() : std::to_string(g_rng() >> below(64)));
            out += tar_member("x", facts, 'x', "", facts.size(), gnu);
        }
        if (one_in(16)) {
            const std::string facts = some_name() + std::string(below(300), 'l') + std::string(1, '\0');
            out += tar_member("././@LongLink", facts, one_in(3) ? 'K' : 'L', "", facts.size(), true);
        }
        const char type = any_of(kTypes);
        if (type == 'S') {
            std::string map;
            u64 at = 0, left = data.size();
            for (u64 n = 1 + below(4); n; --n) {
                const u64 part = n == 1 ? left : below(left + 1);
                at += below(100'000);
                map += octal(spoiled(at), 11) + '\0' + octal(spoiled(part), 11) + '\0';
                at += part;
                left -= part;
            }
            map.resize(97, '\0');
            map += octal(spoiled(at + below(100'000)), 11);
            out += tar_member(name, data, type, "", data.size(), true, map);
            continue;
        }
        const bool full = type == '0' || type == '\0' || type == '7' || type == 'Z' || one_in(20);
        const std::string_view content = full ? std::string_view(data) : std::string_view();
        out += tar_member(name, content, type, type == '1' || type == '2' ? other : "",
                          spoiled(content.size(), 50), gnu);
        if (one_in(50)) out += noise(512);
    }
    if (!one_in(10)) out += std::string(1024, '\0');
    if (one_in(25)) out += noise(below(2000));
    if (one_in(25)) out.resize(below(out.size() + 1));
    return out;
}

std::string a_gzip_file() {
    const std::string data = one_in(4) ? some_data() : a_tar_archive();
    std::string out;
    for (u64 k = one_in(10) ? 1 + below(3) : 1; k; --k) {
        const u64 flags = one_in(3) ? below(one_in(10) ? 256 : 32) : 0;
        out += "\x1f\x8b\x08" + number(flags, 1) + noise(6);
        if (flags & 4) out += number(5, 2) + "extra";
        for (const u64 text : {8u, 16u})
            if (flags & text) out += "text" + std::string(one_in(30) ? 0 : 1, '\0');
        if (flags & 2) out += noise(2);
        out += deflated(data) + number(one_in(20) ? g_rng() : crc32(data), 4) +
               number(spoiled(data.size(), 40), 4);
        if (one_in(20)) out += std::string(below(20), '\0');
    }
    return one_in(30) ? out + noise(below(20)) : out;
}

// The first byte tells with its upper bits how many more there are.
std::string count(u64 v) {
    v = spoiled(v, 100);
    u32 first = 0, mask = 0x80;
    int more = 0;
    for (; more < 8 && v >= u64{1} << 7 * (more + 1); ++more, mask >>= 1) first |= mask;
    if (more < 8) first |= static_cast<u32>(v >> 8 * more);
    return number(first, 1) + number(v, more);
}
std::string a_7z_archive() {
    std::string data, sizes, sums, names(1, '\0'), attributes("\1\0", 2), times("\1\0", 2), none, empty;
    const u64 all = 1 + below(6);
    std::vector<std::string> contents;
    for (u64 k = 0; k < all; ++k) contents.push_back(some_data());
    const u64 full = all - static_cast<u64>(std::ranges::count(contents, std::string()));
    u64 seen = 0;
    u32 no_stream = 0, no_folder = 0, zeros = 0;  // bits, the first one is the highest
    for (u64 k = 0; k < all; ++k) {
        const std::string& x = contents[k];
        data += x;
        if (x.empty()) {
            no_stream |= 0x80u >> k;
            if (one_in(2)) no_folder |= 0x80u >> zeros;
            ++zeros;
        } else {
            if (++seen < full) sizes += count(x.size());
            sums += number(one_in(30) ? g_rng() : crc32(x), 4);
        }
        for (const char c : some_name()) names += number(static_cast<u8>(c), 2);
        names += number(0, 2);
        attributes += number(one_in(3) ? g_rng() : 0x20, 4);
        times += number(g_rng() >> 8, 8);
    }
    const auto property = [](int id, const std::string& s) {
        return number(static_cast<u64>(id), 1) + count(s.size()) + s;
    };
    std::string header = "\1";
    if (full)
        header += "\4\6" + count(0) + count(1) + "\x09" + count(data.size()) + number(0, 1) + "\7\x0b" +
                  count(1) + number(0, 1) + count(1) + number(1, 2) + "\x0c" + count(data.size()) +
                  number(0, 1) + "\x08\x0d" + count(full) + "\x09" + sizes + "\x0a\1" + sums + number(0, 2);
    header += "\5" + count(all);
    if (no_stream) {
        header += property(0x0e, number(no_stream, 1)) + property(0x0f, number(no_folder, 1));
        if (one_in(10)) header += property(0x10, number(no_folder, 1));  // says that a file has to go
    }
    header += property(0x11, names) + property(0x14, times) + property(0x15, attributes) + number(0, 2);
    if (one_in(20)) header[below(header.size())] ^= static_cast<char>(1 << below(8));
    const std::string start =
        number(spoiled(data.size(), 100), 8) + number(header.size(), 8) + number(crc32(header), 4);
    return std::string("7z\xBC\xAF\x27\x1C\0\4", 8) + number(crc32(start), 4) + start + data + header;
}

// ---- what the engine makes of them

struct Kind {
    std::string_view name;
    const wchar_t* file;
    std::string (*make)();
};
constexpr std::array kKinds{Kind{"zip", L"a.zip", a_zip_file}, Kind{"tar", L"a.tar", a_tar_archive},
                            Kind{"gzip", L"a.tar.gz", a_gzip_file}, Kind{"7z", L"a.7z", a_7z_archive}};

std::wstring lower(std::wstring s) {
    const int size = static_cast<int>(s.size());
    LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, s.c_str(), size, s.data(), size, nullptr, nullptr,
                  0);
    return s;
}
// Whether a path stays below the folder it is put into, and means nothing special to Windows.
bool is_harmless(const std::wstring& path) {
    const std::wstring p = L"/" + path + L"/";
    return p.find(L"//") == p.npos && p.find(L"/./") == p.npos && p.find(L"/../") == p.npos &&
           path.find_first_of(L"\\:*?\"<>|") == path.npos &&
           std::ranges::none_of(path, [](wchar_t c) { return c < 32; });
}
// The content of all files, or nothing where it cannot be read.
std::map<std::wstring, std::optional<Bytes>> contents_of(Archive& a) {
    std::map<std::wstring, std::optional<Bytes>> c;
    for (u32 i = 0; i < a.entries().size(); ++i) {
        const Entry& e = a.entries()[i];
        if (e.kind == EntryKind::folder) continue;
        auto r = a.read(i);
        if (r) check(r->size() == e.size, narrow(e.path) + " has another size than it says");
        c[e.path] = r ? std::optional(std::move(*r)) : std::nullopt;
    }
    return c;
}

void examine(const fs::path& base, const fs::path& file, const std::string& bytes, const std::string& what) {
    auto a = Archive::open(file);
    if (!a) return;
    std::set<std::wstring> paths;
    std::size_t files = 0;
    u64 size = 0;
    for (const Entry& e : (*a)->entries()) {
        check(is_harmless(e.path), what + ": lists " + narrow(e.path));
        check(paths.insert(lower(e.path)).second, what + ": lists " + narrow(e.path) + " twice");
        files += e.kind == EntryKind::file;
        size += e.size;
    }
    check(files == (*a)->info().files, what + ": wrong number of files");
    if (size > 200'000'000) return;  // only the time it takes would be of interest

    const bool sound = (*a)->test().has_value();
    const fs::path outer = base / "outer", to = outer / "in" / "to";
    fs::create_directories(to);
    const auto r = (*a)->extract({}, to);
    std::size_t there = 0;
    for (const auto& e : fs::recursive_directory_iterator(far_reaching(outer))) {
        SetFileAttributesW(e.path().c_str(), FILE_ATTRIBUTE_NORMAL);
        there += !e.is_directory();
    }
    std::size_t in_place = 0;
    for (const auto& e : fs::recursive_directory_iterator(far_reaching(to))) in_place += !e.is_directory();
    check(there == in_place, what + ": something was written outside of the folder");
    check(!r || there + r->skipped.size() >= files, what + ": files are missing, and nobody says so");
    check(!sound || r, what + ": test() finds nothing, but extract() fails");
    fs::remove_all(far_reaching(outer));

    const auto before = contents_of(**a);
    const bool can_change = (*a)->info().can_change;
    a->reset();
    if (!can_change) return;
    UpdateRequest u;
    u.add.push_back({base / "more.txt", L"zz more.txt"});
    if (!update(file, u)) {
        const Bytes now = load(file);
        check(std::string(reinterpret_cast<const char*>(now.data()), now.size()) == bytes,
              what + ": was changed although the update failed");
        return;
    }
    auto b = Archive::open(file);
    if (!check(b.has_value(), what + ": cannot be opened after an update")) return;
    const auto after = contents_of(**b);
    check(after.contains(L"zz more.txt"), what + ": what was added is missing");
    if (!sound) return;
    check(after.size() == before.size() + 1, what + ": files came or went with an update");
    for (const auto& [name, data] : before) {
        const auto it = after.find(name);
        check(it != after.end() && it->second == data, what + ": an update has changed " + narrow(name));
    }
}

}  // namespace

int main(int argc, char** argv) {
    u64 seed = std::random_device{}(), most = ~u64{0};
    double seconds = 60;
    bool keep = false;
    std::string only;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const auto value = [&] { return i + 1 < argc ? std::string(argv[++i]) : std::string("0"); };
        if (a == "--seconds")
            seconds = std::stod(value());
        else if (a == "--seed")
            seed = std::stoull(value());
        else if (a == "--count")
            most = std::stoull(value());
        else if (a == "--only")
            only = value();
        else if (a == "--processors")
            SetProcessAffinityMask(GetCurrentProcess(), (DWORD_PTR{1} << std::stoul(value())) - 1);
        else if (a == "--without-7zip")
            furl::archive::other::SevenZip::hide();
        else if (a == "--keep")
            keep = true;
    }
    const fs::path base =
        fs::temp_directory_path() / ("furl-formats-fuzz-" + std::to_string(GetCurrentProcessId()));
    fs::create_directories(base);
    test::save(base / "more.txt", Bytes(5, std::byte{'x'}));
    const auto start = std::chrono::steady_clock::now();
    const auto now = [&] {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    };
    double slowest = 0;
    u64 n = 0, slowest_seed = 0;
    for (; n < most && now() < seconds; ++n, ++seed) {
        g_rng.seed(seed);
        const Kind& kind = kKinds[seed % kKinds.size()];
        if (!only.empty() && only != kind.name) continue;
        const std::string bytes = kind.make();
        const fs::path file = base / kind.file;
        test::save(file, std::as_bytes(std::span(bytes)));
        if (keep) test::save(base / "as it was", std::as_bytes(std::span(bytes)));
        const double before = now();
        examine(base, file, bytes, "--seed " + std::to_string(seed) + " (" + std::string(kind.name) + ")");
        if (now() - before > slowest) slowest = now() - before, slowest_seed = seed;
    }
    std::printf("%llu cases, %lld checks, %d failed, the slowest took %.1f s (--seed %llu)\n",
                static_cast<unsigned long long>(n), g_checks, g_failures, slowest,
                static_cast<unsigned long long>(slowest_seed));
    if (keep) {
        std::printf("left in %s\n", base.string().c_str());
    } else {
        std::error_code e;
        fs::remove_all(far_reaching(base), e);
    }
    return g_failures != 0;
}
