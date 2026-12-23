// Tests of the archive engine through its public API.
//   engine_test [--quick] [--seed N] [--only GROUP] [--keep] [folders with real files...]
#include <atomic>
#include <numeric>
#include <set>
#include <thread>

#include "archive/group.hpp"
#include "archive/io.hpp"
#include "common.hpp"
#include "core/agenda.hpp"
#include "core/memory.hpp"
#include "core/per_thread.hpp"

namespace {

using namespace test;

// All ways to pack. What the standard level does depends on how large the files are and how much text there
// is, so that one comes three times.
struct Way {
    Level level;
    enum : unsigned char { small_files, little_text, much_text } like = small_files;

    operator Level() const { return level; }
    void choose(CreateOptions& o) const {
        o.level = level;
        archive::patience.file = like == small_files ? std::uint64_t{48} << 10 : 0;
        archive::patience.text = like == much_text ? 0 : std::uint64_t{64} << 20;
    }
};
constexpr Way kStore{Level::store}, kFast{Level::fast}, kBalanced{Level::balanced},
    kLittle{Level::balanced, Way::little_text}, kMuch{Level::balanced, Way::much_text},
    kMaximum{Level::maximum};
constexpr Way kWays[] = {kStore, kFast, kBalanced, kLittle, kMuch, kMaximum};
std::string name_of(const Way& w) {
    return std::string(test::name_of(w.level)) + (w.like == Way::much_text     ? " as for much text"
                                                  : w.like == Way::little_text ? " as for large files"
                                                                               : "");
}

// ---- tests
// ----------------------------------------------------------------------------------------------------

void test_tree(Context& c) {
    Scratch s(c.base, "tree");
    Content content(c.rng);
    const fs::path in = s / "in";
    some_files(in, c.rng, content, 60, 900'000);
    fs::create_directories(in / "empty folder" / "nested");
    save(in / "nothing", {});
    save(in / "docs" / "same.bin", content.make(Content::random, 300'000));
    save(in / "src" / "same again.bin", load(in / "docs" / "same.bin"));
    save(in / "locked.txt", content.make(Content::text, 5000));
    SetFileAttributesW((in / "locked.txt").c_str(), FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN);
    fs::path deep = in;
    for (int i = 0; i < 12; ++i) deep /= L"a rather long folder name to get beyond the old limit";
    std::error_code e;
    fs::create_directories(far_reaching(deep), e);
    save(deep / "at the bottom.txt", content.make(Content::text, 2000));
    for (const Way& l : kWays) {
        CreateOptions o;
        l.choose(o);
        round_trip(s, in, o, name_of(l));
    }
    // reading through a password
    CreateOptions o;
    o.password = L"pass wörd";
    round_trip(s, in, o, "encrypted");
}

void test_sizes(Context& c) {
    Scratch s(c.base, "sizes");
    Content content(c.rng);
    std::set<std::size_t> sizes;
    for (std::size_t n = 0; n < 70; ++n) sizes.insert(n);
    for (std::size_t p :
         {128, 256, 512, 1024, 4096, 16384, 32768, 40960, 65536, 262144, 1 << 20, 3 << 19, 1 << 21, 1 << 22})
        for (int d : {-65, -64, -63, -1, 0, 1, 63, 64, 65}) sizes.insert(p + static_cast<std::size_t>(d));
    if (c.quick)
        std::erase_if(sizes, [&](std::size_t n) {
            return n > 70 && n < 100'000 ? c.rng() % 3 != 0 : n > 100'000 && c.rng() % 6 != 0;
        });
    // beyond the largest pieces and blocks
    for (std::size_t n : {5'900'000, 9'000'001, 17'000'000}) sizes.insert(n);
    const int limit = c.quick ? 1 : 3;
    for (const Way& l : kWays) {
        if (l == Level::store && c.quick) continue;
        for (std::size_t n : sizes)
            for (int k = 0; k < limit; ++k) {
                const int kind = static_cast<int>(c.rng() % Content::kKinds);
                const Bytes data = content.make(kind, n);
                const fs::path file = s / "one", archive = s / "one.furl";
                save(file, data);
                CreateOptions o;
                l.choose(o);
                const std::string what = std::string(name_of(l)) + ", " + std::to_string(n) +
                                         " bytes of kind " + std::to_string(kind);
                const Input in{file, L"f"};
                if (!succeeded(create(archive, {&in, 1}, o), what)) continue;
                auto a = Archive::open(archive);
                if (!succeeded(a, what)) continue;
                const auto back = (*a)->read(0);
                if (succeeded(back, what)) check(*back == data, what + ": content differs");
                if (n > 100) {
                    const std::size_t part = 1 + c.rng() % n;
                    const auto begin = (*a)->read(0, part);
                    if (succeeded(begin, what + ", first part"))
                        check(begin->size() == part && std::equal(begin->begin(), begin->end(), data.begin()),
                              what + ": first part differs");
                }
            }
    }
}

void test_passwords(Context& c) {
    Scratch s(c.base, "passwords");
    Content content(c.rng);
    save(s / "in" / "secretname.txt", content.make(Content::text, 200'000));
    CreateOptions o;
    o.password = L"correct horse";
    const fs::path archive = s / "locked.furl";
    if (!succeeded(pack(archive, s / "in", o), "create")) return;
    failed_with(Archive::open(archive), Errc::password_required, "no password");
    failed_with(Archive::open(archive, L"wrong"), Errc::wrong_password, "wrong password");
    succeeded(unpack(archive, s.fresh(), L"correct horse"), "right password");
    const Bytes raw = load(archive);
    const std::string_view all(reinterpret_cast<const char*>(raw.data()), raw.size());
    check(all.find("secretname") == all.npos, "names are encrypted");
    // damage must not pass as a wrong password or go unnoticed
    for (int i = 0; i < (c.quick ? 20 : 200); ++i) {
        Bytes bad = raw;
        bad[40 + c.rng() % (bad.size() - 40)] ^= static_cast<std::byte>(1 + c.rng() % 255);
        save(s / "bad.furl", bad);
        auto a = Archive::open(s / "bad.furl", L"correct horse");
        check(!a || !(*a)->test(), "damage found, try " + std::to_string(i));
    }
    // changing an encrypted archive keeps the password
    UpdateRequest u;
    save(s / "more.txt", content.make(Content::text, 1000));
    u.add.push_back({s / "more.txt", {}});
    failed_with(update(archive, u), Errc::password_required, "update without password");
    succeeded(update(archive, u, o), "update");
    failed_with(Archive::open(archive), Errc::password_required, "still locked");
    auto a = Archive::open(archive, L"correct horse");
    if (succeeded(a, "open after update")) {
        check((*a)->entries().size() == 2, "two entries");
        succeeded((*a)->test(), "test after update");
    }
}

void test_update(Context& c) {
    Scratch s(c.base, "update");
    Content content(c.rng);
    const fs::path in = s / "in", archive = s / "a.furl";
    some_files(in, c.rng, content, 25, 200'000);
    if (!succeeded(pack(archive, in), "create")) return;
    std::map<std::wstring, Bytes> want;
    for (auto& [name, x] : look(in))
        if (!x.folder) want[name] = std::move(x.data);
    const auto verify = [&](const std::string& what) {
        auto a = Archive::open(archive);
        if (!succeeded(a, what)) return;
        succeeded((*a)->test(), what + ": test");
        std::map<std::wstring, Bytes> have;
        const auto entries = (*a)->entries();
        for (std::uint32_t i = 0; i < entries.size(); ++i)
            if (entries[i].kind == EntryKind::file)
                if (auto r = (*a)->read(i); succeeded(r, what + ": read"))
                    have[entries[i].path] = std::move(*r);
        check(have == want, what + ": contents");
    };
    verify("fresh");
    for (int round = 0; round < (c.quick ? 6 : 30); ++round) {
        UpdateRequest u;
        const std::string what = "round " + std::to_string(round);
        for (int k = static_cast<int>(c.rng() % 4); k > 0; --k) {
            std::wstring name = L"new/" + std::to_wstring(c.rng() % 12) + L".bin";
            if (!want.empty() && c.rng() % 3 == 0)
                name = std::next(want.begin(), static_cast<std::ptrdiff_t>(c.rng() % want.size()))->first;
            Bytes data = content.make(static_cast<int>(c.rng() % Content::kKinds), c.rng() % 100'000);
            const fs::path file = s / ("add" + std::to_string(round) + "_" + std::to_string(k));
            save(file, data);
            if (std::ranges::any_of(u.add, [&](const Input& i) { return i.archive_path == name; })) continue;
            u.add.push_back({file, name});
            want[name] = std::move(data);
        }
        if (!want.empty() && c.rng() % 2) {
            const std::wstring gone =
                std::next(want.begin(), static_cast<std::ptrdiff_t>(c.rng() % want.size()))->first;
            if (std::ranges::none_of(u.add, [&](const Input& i) { return i.archive_path == gone; })) {
                u.remove.push_back(gone);
                want.erase(gone);
            }
        }
        if (round == 3) {
            u.remove.push_back(L"docs");
            std::erase_if(want, [&](const auto& x) {
                return x.first.starts_with(L"docs/") &&
                       std::ranges::none_of(u.add, [&](const Input& i) { return i.archive_path == x.first; });
            });
        }
        if (c.rng() % 4 == 0) u.comment = L"note " + std::to_wstring(round);
        succeeded(update(archive, u), what);
        verify(what);
        if (u.comment)
            if (auto a = Archive::open(archive))
                check((*a)->info().comment == *u.comment, what + ": comment");
    }
}

void test_partial(Context& c) {
    Scratch s(c.base, "partial");
    Content content(c.rng);
    const fs::path in = s / "in", archive = s / "a.furl";
    some_files(in, c.rng, content, 80, 700'000);
    save(in / "docs" / "twin a", content.make(Content::mixed, 400'000));
    save(in / "src" / "twin b", load(in / "docs" / "twin a"));
    const Tree all = look(in);
    for (const Way& l : {kFast, kBalanced, kLittle, kMuch}) {
        CreateOptions o;
        l.choose(o);
        if (!succeeded(pack(archive, in, o), "create")) return;
        auto a = Archive::open(archive);
        if (!succeeded(a, "open")) return;
        const auto entries = (*a)->entries();
        for (int round = 0; round < (c.quick ? 10 : 60); ++round) {
            std::set<std::uint32_t> pick;
            for (std::size_t k = 1 + c.rng() % 5; k; --k)
                pick.insert(static_cast<std::uint32_t>(c.rng() % entries.size()));
            const std::vector<std::uint32_t> which(pick.begin(), pick.end());
            const fs::path to = s.fresh();
            const std::string what = std::string(name_of(l)) + ", selection " + std::to_string(round);
            if (!succeeded((*a)->extract(which, to), what)) continue;
            const Tree got = look(to);
            std::size_t files = 0;
            for (const auto& e : entries) {
                const bool wanted = std::ranges::any_of(which, [&](std::uint32_t i) {
                    return entries[i].path == e.path || e.path.starts_with(entries[i].path + L"/");
                });
                if (!wanted || e.kind != EntryKind::file) continue;
                ++files;
                const auto it = got.find(e.path);
                if (check(it != got.end(), what + ": " + narrow(e.path) + " is there"))
                    check(it->second.data == all.at(e.path).data, what + ": " + narrow(e.path));
            }
            check(static_cast<std::size_t>(
                      std::ranges::count_if(got, [](const auto& x) { return !x.second.folder; })) == files,
                  what + ": nothing else");
        }
    }
}

void test_damage(Context& c) {
    Scratch s(c.base, "damage");
    Content content(c.rng);
    const fs::path in = s / "in", archive = s / "a.furl";
    some_files(in, c.rng, content, 30, 120'000);
    const Tree all = look(in);
    for (const Way& l : {kStore, kBalanced, kLittle, kMuch}) {
        CreateOptions o;
        l.choose(o);
        if (!succeeded(pack(archive, in, o), "create")) return;
        const Bytes good = load(archive);
        int noticed = 0;
        const int rounds = c.quick ? 60 : 1500;
        for (int i = 0; i < rounds; ++i) {
            Bytes bad = good;
            const int how = static_cast<int>(c.rng() % 8);
            if (how == 0) {
                bad.resize(c.rng() % bad.size());
            } else if (how == 1) {
                bad.resize(bad.size() + 1 + c.rng() % 1000, std::byte{7});
            } else if (how == 2 && bad.size() > 5000) {
                const std::size_t at = c.rng() % (bad.size() - 4096), n = c.rng() % 4096;
                std::fill_n(bad.begin() + static_cast<std::ptrdiff_t>(at), n, std::byte{});
            } else if (how == 3) {
                for (int k = 0; k < 64; ++k) bad[k] = i % 2 ? bad[k] : static_cast<std::byte>(c.rng());
                bad[c.rng() % 64] ^= std::byte{1};
            } else {
                // the end holds the index: hit it often
                const std::size_t tail = std::min<std::size_t>(bad.size(), 3000);
                const std::size_t at = how < 6 ? bad.size() - 1 - c.rng() % tail : c.rng() % bad.size();
                bad[at] ^= static_cast<std::byte>(1 + c.rng() % 255);
            }
            save(s / "bad.furl", bad);
            auto a = Archive::open(s / "bad.furl");
            if (!a) {
                ++noticed;
                continue;
            }
            const auto t = (*a)->test();
            noticed += !t;
            if (!t) {
                // what can still be read must be right, and nothing may crash
                const auto entries = (*a)->entries();
                for (int k = 0; k < 3 && !entries.empty(); ++k) {
                    const std::uint32_t e = static_cast<std::uint32_t>(c.rng() % entries.size());
                    if (entries[e].kind != EntryKind::file) continue;
                    if (const auto r = (*a)->read(e))
                        check(*r == all.at(entries[e].path).data,
                              "a file read from a damaged archive is right");
                }
            } else if (how != 1 && bad != good) {
                check(false, std::string(name_of(l)) + ": damage of kind " + std::to_string(how) +
                                 " went unnoticed");
            }
        }
        check(noticed > rounds / 2, "most damage is noticed");
    }
    for (std::size_t n : {0, 1, 7, 8, 63, 64, 65, 1000}) {
        save(s / "junk.furl", content.make(Content::random, n));
        failed_with(Archive::open(s / "junk.furl"), Errc::not_an_archive,
                    "junk of " + std::to_string(n) + " bytes");
    }
    failed_with(Archive::open(s / "none.furl"), Errc::not_found, "missing file");
}

void test_cancel(Context& c) {
    Scratch s(c.base, "cancel");
    Content content(c.rng);
    const fs::path in = s / "in", archive = s / "a.furl";
    for (int i = 0; i < 6; ++i) save(in / ("f" + std::to_string(i)), content.make(i, 12'000'000));
    if (!succeeded(pack(archive, in), "create")) return;
    const Bytes before = load(archive);
    std::vector<Input> inputs;
    for (const auto& e : fs::directory_iterator(in)) inputs.push_back({e.path(), {}});
    int cancelled = 0;
    for (int i = 0; i < (c.quick ? 6 : 40); ++i) {
        std::stop_source stop;
        const auto delay = std::chrono::microseconds(c.rng() % 90'000);
        std::jthread later([&] {
            std::this_thread::sleep_for(delay);
            stop.request_stop();
        });
        const auto r = create(archive, inputs, {}, {}, stop.get_token());
        if (!r) {
            check(r.error().code == Errc::cancelled, "the reason is right");
            check(load(archive) == before, "the old archive is untouched");
            ++cancelled;
        }
        std::size_t files = 0;
        for (const auto& e : fs::directory_iterator(archive.parent_path())) files += e.is_regular_file();
        check(files == 1, "no temporary files stay");
        if (r) save(archive, before);
    }
    auto a = Archive::open(archive);
    if (succeeded(a, "open"))
        for (int i = 0; i < (c.quick ? 6 : 40); ++i) {
            std::stop_source stop;
            const auto delay = std::chrono::microseconds(c.rng() % 60'000);
            std::jthread later([&] {
                std::this_thread::sleep_for(delay);
                stop.request_stop();
            });
            const fs::path to = s.fresh();
            const auto r = (*a)->extract({}, to, {}, {}, stop.get_token());
            if (!r) {
                check(r.error().code == Errc::cancelled, "extract: the reason is right");
                ++cancelled;
                // whatever is there is complete
                for (const auto& [name, x] : look(to))
                    if (!x.folder)
                        check(x.data == load(in / name), "extract: " + narrow(name) + " is complete");
            }
        }
    check(cancelled > 0, "something was cancelled");
}

void test_conflicts(Context& c) {
    Scratch s(c.base, "conflicts");
    Content content(c.rng);
    const Bytes ours = content.make(Content::text, 1000), theirs = content.make(Content::text, 2000);
    save(s / "in" / "a.txt", ours);
    save(s / "in" / "b.txt", ours);
    if (!succeeded(pack(s / "a.furl", s / "in"), "create")) return;
    for (Conflict what : {Conflict::replace, Conflict::skip, Conflict::rename, Conflict::abort}) {
        const fs::path to = s.fresh();
        save(to / "a.txt", theirs);
        ExtractOptions o;
        int asked = 0;
        o.on_conflict = [&](const ConflictInfo& i) {
            ++asked;
            check(i.existing_size == 2000 && i.incoming && i.incoming->path == L"a.txt", "conflict details");
            return what;
        };
        const auto r = unpack(s / "a.furl", to, {}, o);
        check(asked == 1, "asked once");
        if (what == Conflict::abort) {
            failed_with(r, Errc::cancelled, "abort");
            check(load(to / "a.txt") == theirs, "abort leaves the file");
            continue;
        }
        succeeded(r, "extract");
        check(load(to / "b.txt") == ours, "the other file");
        check(load(to / "a.txt") == (what == Conflict::replace ? ours : theirs), "the file in the way");
        std::size_t files = 0;
        for (const auto& e : fs::directory_iterator(to)) files += e.is_regular_file();
        check(files == (what == Conflict::rename ? 3u : 2u), "number of files");
    }
}

// Names that would leave the destination or mean something else to Windows.
void test_names(Context& c) {
    Scratch s(c.base, "names");
    Content content(c.rng);
    const Bytes data = content.make(Content::text, 300);
    save(s / "f", data);
    const wchar_t* const names[] = {L"../up.txt",
                                    L"..\\..\\up2.txt",
                                    L"C:/root.txt",
                                    L"/root2.txt",
                                    L"\\\\server\\share\\x",
                                    L"a/../../up3.txt",
                                    L"con",
                                    L"aux.txt",
                                    L"trailing.",
                                    L"space ",
                                    L"a:stream",
                                    L"what?*.txt",
                                    L"./dot",
                                    L"NUL/x",
                                    L"tab\tin name.x",
                                    L"a//b",
                                    L"...",
                                    L"com1.log",
                                    L"\x202e\x0066dp.txt"};
    int i = 0;
    for (const wchar_t* n : names) {
        const fs::path archive = s / "n.furl", to = s / ("out" + std::to_string(i++)) / "inner";
        fs::create_directories(to);
        const Input in{s / "f", n};
        if (!create(archive, {&in, 1})) continue;  // refusing is fine as well
        const auto r = unpack(archive, to);
        std::size_t inside = 0, outside = 0;
        for (const auto& e : fs::recursive_directory_iterator(to.parent_path()))
            if (e.is_regular_file()) (e.path().native().starts_with(to.native()) ? inside : outside) += 1;
        check(outside == 0, "\"" + narrow(n) + "\" stays inside");
        check(!r || inside == 1, "\"" + narrow(n) + "\" is extracted");
    }
    check(!fs::exists(L"C:/root.txt") && !fs::exists(L"C:/root2.txt"), "nothing in the root folder");
}

// More than one group, files that continue in the next one, and the same bytes from any number of threads.
// An archive without its header and index, which hold random numbers and the time of creation.
Bytes contents_of(const fs::path& archive) {
    Bytes all = load(archive);
    std::uint64_t index_at;
    std::memcpy(&index_at, all.data() + 16, 8);
    all.resize(static_cast<std::size_t>(index_at));
    all.erase(all.begin(), all.begin() + 64);
    return all;
}

// How big files are divided for a while.
struct Parts {
    explicit Parts(std::uint64_t bytes) : before(io::part_size()) { io::part_size(bytes); }
    ~Parts() { io::part_size(before); }
    const std::uint64_t before;
};

void test_big(Context& c) {
    Scratch s(c.base, "big");
    Content content(c.rng);
    const fs::path in = s / "in";
    const std::size_t M = 1 << 20;
    save(in / "a.dat", content.make(Content::table, 150 * M));
    save(in / "b.dat", content.make(Content::repeats, 170 * M + 12345));
    save(in / "c.txt", content.make(Content::text, 20 * M));
    save(in / "d.txt", content.make(Content::code, 3 * M));
    CreateOptions o;
    o.level = Level::fast;
    round_trip(s, in, o, "three hundred megabytes");
    {
        // one file of all kinds, with repeats near and far, that goes to the disk part by part
        const fs::path one = s / "one";
        const std::size_t size = (c.quick ? 70 : 290) * M + 4321;
        Bytes all;
        while (all.size() < size) {
            const Bytes part =
                content.make(static_cast<int>(c.rng() % Content::kKinds), 1 + c.rng() % (5 * M));
            all.insert(all.end(), part.begin(), part.end());
            if (all.size() < 4 * M || c.rng() % 3) continue;
            const std::size_t n = 1 + c.rng() % (3 * M), from = c.rng() % (all.size() - n);
            const Bytes again(all.begin() + static_cast<std::ptrdiff_t>(from),
                              all.begin() + static_cast<std::ptrdiff_t>(from + n));
            all.insert(all.end(), again.begin(), again.end());
        }
        all.resize(size);
        save(one / "one.bin", all);
        for (const Way& l : kWays) {
            l.choose(o);
            const Parts parts(std::uint64_t{l == Level::balanced ? 16u : 1u} << 20);
            round_trip(s, one, o, std::string("a big file of all kinds, ") + name_of(l));
        }
        fs::remove_all(one);
        // Data that hardly shrink, with repeats in between. What is left of a piece without its repeats has
        // memory of its own; still, such pieces are read once more from the group's, when everybody else may
        // have let go of that.
        const auto append = [](Bytes& to, const Bytes& from) {
            to.insert(to.end(), from.begin(), from.end());
        };
        Bytes some = content.make(Content::table, 500'000);
        for (int i = 0; i < 6; ++i) {
            const Bytes part = content.make(Content::dense, 400'000);
            append(some, part);
            append(some, Bytes(part.begin() + 1000, part.begin() + 30'000));
        }
        all.clear();
        while (all.size() < 20'000'000) append(all, some);
        save(one / "again.bin", all);
        for (int i = 0; i < (c.quick ? 12 : 60); ++i) {
            o.level = i % 4 ? Level::maximum : Level::balanced;
            o.threads = 4 + static_cast<unsigned>(c.rng() % 4);
            round_trip(s, one, o, std::string("data that hardly shrink, ") + name_of(Way{o.level}));
        }
        fs::remove_all(one);
        o.level = Level::fast;
        o.threads = 0;
    }
    fs::remove(in / "a.dat");
    fs::remove(in / "b.dat");
    some_files(in, c.rng, content, 40, 3'000'000);
    Bytes first;
    for (unsigned threads : {1u, 2u, 5u, 32u, 100u}) {
        for (const Way& l : {kFast, kBalanced, kLittle, kMuch}) {
            l.choose(o);
            o.threads = threads;
            const fs::path archive = s / "t.furl";
            if (!succeeded(pack(archive, in, o), std::to_string(threads) + " threads")) return;
            ExtractOptions x;
            x.threads = threads;
            const fs::path to = s.fresh();
            if (succeeded(unpack(archive, to, {}, x), std::to_string(threads) + " threads: extract"))
                same(look(in), look(to), std::to_string(threads) + " threads");
            Bytes now = contents_of(archive);
            static std::map<std::string, Bytes> one;
            auto& ref = one[name_of(l)];
            if (ref.empty()) {
                ref = std::move(now);
            } else {
                check(ref == now, std::string(name_of(l)) + ": " + std::to_string(threads) +
                                      " threads give the same archive as one");
            }
        }
    }
}

// Tasks that add tasks: all of them have to run exactly once, whatever the number of threads, and an error in
// one of them must end the whole thing instead of leaving somebody waiting.
void test_agenda(Context& c) {
    struct Count {
        std::atomic<int> tasks{0}, begun{0}, ended{0}, portions{0};
    };
    class Together final : public Agenda::Team {
      public:
        Together(Agenda& agenda, Count& count, int portions, bool big)
            : agenda_(agenda), count_(count), left_(portions), big_(big) {}
        std::size_t memory() const noexcept override {
            return big_ ? std::size_t{1} << 40 : std::size_t{5} << 20;
        }
        void begin() override { ++count_.begun; }
        void work() override {
            while (left_.fetch_sub(1) > 0) {
                ++count_.portions;
                if (count_.portions % 7 == 0) std::this_thread::yield();
            }
        }
        void end() override {
            ++count_.ended;
            agenda_.add([this_ = &count_] { ++this_->tasks; });
        }

      private:
        Agenda& agenda_;
        Count& count_;
        std::atomic<int> left_;
        bool big_;
    };
    for (int round = 0; round < (c.quick ? 300 : 3000); ++round) {
        const unsigned threads = 1 + static_cast<unsigned>(c.rng() % 12);
        const std::size_t n = c.rng() % 40, fatal = round % 3 ? ~std::size_t{0} : c.rng() % 60;
        const int teams = static_cast<int>(c.rng() % 4), portions = 1 + static_cast<int>(c.rng() % 50);
        Pool pool(threads);
        Agenda agenda(pool);
        Count count;
        bool thrown = false;
        try {
            agenda.run(n, [&](std::size_t i) {
                ++count.tasks;
                if (i == fatal) throw std::runtime_error("on purpose");
                for (int k = 0; k < teams; ++k)
                    agenda.add(std::make_unique<Together>(agenda, count, portions,
                                                          (i + static_cast<std::size_t>(k)) % 2));
                agenda.add([&, i] {
                    ++count.tasks;
                    if (i + 40 == fatal) throw std::runtime_error("on purpose, later");
                    agenda.add([&] { ++count.tasks; });
                });
            });
        } catch (const std::runtime_error&) {
            thrown = true;
        }
        const std::string what =
            "agenda " + std::to_string(round) + " with " + std::to_string(threads) + " threads";
        check(thrown == (fatal < n || (fatal >= 40 && fatal - 40 < n)), what + ": errors come out");
        if (thrown) continue;
        const int all = static_cast<int>(n);
        check(count.tasks == all * (3 + teams), what + ": every task once");
        check(count.begun == all * teams && count.ended == all * teams, what + ": every team once");
        check(count.portions == all * teams * portions, what + ": every portion once");
    }
}

// Blocks of memory that are given back and handed out again, and the stretches that tasks use one after the
// other: no two of them may overlap, whatever their sizes and the order they are given back in.
void test_memory(Context& c) {
    struct Taken {
        std::byte* at;
        std::size_t size;
        std::byte mark;
    };
    const auto fill = [&](std::byte* p, std::size_t n, std::byte mark) {
        // the ends and some places in between: enough to notice when something overlaps
        for (std::size_t i = 0; i < n; i += 4096) p[i] = mark;
        p[n - 1] = mark;
    };
    const auto intact = [&](const Taken& t) {
        for (std::size_t i = 0; i < t.size; i += 4096)
            if (t.at[i] != t.mark) return false;
        return t.at[t.size - 1] == t.mark;
    };
    const auto exercise = [&](const std::string& what, int steps, std::size_t most, bool like_a_pile) {
        std::vector<Taken> all;
        for (int i = 0; i < steps; ++i) {
            if (all.empty() || c.rng() % 5 < 3) {
                const std::size_t n = 1 + c.rng() % (1 + c.rng() % most);
                Taken t{static_cast<std::byte*>(memory::take(n)), n, static_cast<std::byte>(c.rng())};
                check(reinterpret_cast<std::uintptr_t>(t.at) % 64 == 0, what + ": aligned");
                fill(t.at, n, t.mark);
                all.push_back(t);
            } else {
                const std::size_t k = like_a_pile ? all.size() - 1 : c.rng() % all.size();
                check(intact(all[k]), what + ": contents stay");
                memory::give(all[k].at, all[k].size);
                all.erase(all.begin() + static_cast<std::ptrdiff_t>(k));
            }
        }
        for (const Taken& t : all) {
            check(intact(t), what + ": contents stay until the end");
            memory::give(t.at, t.size);
        }
    };
    const int rounds = c.quick ? 20 : 200;
    for (int round = 0; round < rounds; ++round) {
        exercise("blocks", 60, round % 4 ? 3'000'000 : 60'000'000, false);
        {
            memory::Arena arena;
            for (int again = 0; again < 3; ++again) {
                const memory::Arena::Use use(arena);
                exercise("a pile", 60, 6'000'000, true);
                exercise("in any order", 30, 3'000'000, false);
                const memory::Arena::Outside outside;
                exercise("outside", 10, 1'000'000, false);
            }
            {
                // more than there is room for comes from elsewhere
                const memory::Arena::Use use(arena);
                exercise("too much", 8, 100'000'000, false);
            }
        }
        if (round % 5 == 0) {
            Pool pool(3);
            trim_memory(pool);
        }
    }
    memory::trim();
    check(memory::usage().kept == 0, "nothing is kept in the end");

    // What threads of a pool have for themselves is gone when the pool is.
    struct Tracked {
        std::atomic<int>* alive = nullptr;
        ~Tracked() {
            if (alive) --*alive;
        }
    };
    std::atomic<int> alive{0}, used{0};
    {
        Pool pool(6);
        pool.each(500, Priority::normal, [&](std::size_t) {
            thread_local PerThread<Tracked> own;
            Tracked& mine = *own;
            if (!mine.alive) mine.alive = &alive, ++alive;
            ++used;
        });
        check(used == 500 && alive >= 1 && alive <= 6, "one for each thread");
    }
    check(alive == 0, "all are gone with the pool");
}

// A file that is filled through several views, which are let go of one by one while others are still in use.
void fill_in_parts(Context& c, const fs::path& path, std::uint64_t part, std::uint64_t size) {
    const std::string what = "views of " + std::to_string(size) + " bytes";
    Bytes data(size);
    for (std::size_t i = 0; i < size; i += 8) {
        const std::uint64_t x = i * 0x9E3779B97F4A7C15;
        std::memcpy(data.data() + i, &x, std::min<std::size_t>(8, size - i));
    }
    auto file = io::File::create(path, true);
    if (!succeeded(file, what)) return;
    {
        auto m = io::Mapping::in_parts(*file, size);
        if (!succeeded(m, what)) return;
        if (check(m->valid(), what + ": mapped"); !m->valid()) return;
        const std::size_t views = static_cast<std::size_t>((size + part - 1) / part);
        std::vector<std::size_t> order(views);
        std::iota(order.begin(), order.end(), std::size_t{0});
        std::ranges::shuffle(order, c.rng);
        const std::size_t early = c.rng() % (views + 1);
        for (const std::size_t v : order) {
            const std::size_t at = v * part, n = std::min<std::size_t>(part, size - at);
            check(m->put(at, data.data() + at, n), what + ": written");
        }
        for (std::size_t k = 0; k < early; ++k) {
            m->let_go(order[k]);
            for (std::size_t j = k + 1; views > 1 && j < views; ++j) {  // the others are still there
                const std::size_t at = order[j] * part, n = std::min<std::size_t>(4096, size - at);
                check(!std::memcmp(m->data() + at, data.data() + at, n), what + ": the others stay");
            }
        }
        io::Mapping other = std::move(*m);
        check(other.valid() && !m->valid(), what + ": moved");
    }
    file->close();
    check(load(path) == data, what + ": all of it has arrived");
}

void test_views(Context& c) {
    Scratch s(c.base, "views");
    for (const std::uint64_t part : {std::uint64_t{1} << 20, std::uint64_t{16} << 20}) {
        const Parts parts(part);
        for (const std::uint64_t size :
             {std::uint64_t{300'000}, part - 1, part, part + 1, 2 * part, 3 * part - 4096, 3 * part + 5000})
            fill_in_parts(c, s / "file", part, size);
    }
}

// On disks that are not run by one of Microsoft's file systems nothing is mapped into memory. Everything has
// to come out the same.
void test_unmapped(Context& c) {
    Scratch s(c.base, "unmapped");
    Content content(c.rng);
    const fs::path in = s / "in";
    const std::size_t M = 1 << 20;
    save(in / "big.dat", content.make(Content::repeats, (c.quick ? 40 : 300) * M + 777));
    save(in / "middle.txt", content.make(Content::text, 9 * M + 1));
    save(in / "small.bin", content.make(Content::table, 256 * 1024));
    some_files(in, c.rng, content, 60, 1'500'000);
    struct Pretend {
        Pretend() { io::never_map(true); }
        ~Pretend() { io::never_map(false); }
    };
    CreateOptions o;
    for (const Way& l : {kStore, kFast, kBalanced, kLittle, kMuch}) {
        const std::string what = name_of(l);
        l.choose(o);
        const fs::path usual = s / ("usual-" + what + ".furl"), plain = s / ("plain-" + what + ".furl");
        if (!succeeded(pack(usual, in, o), what)) return;
        const fs::path to = s.fresh(), back = s.fresh();
        {
            const Pretend pretend;
            const auto file = io::File::open(in / "big.dat");
            check(file && !io::View::of(*file, 0, M).valid(), "no views while files are not to be mapped");
            if (!succeeded(pack(plain, in, o), what + " without mappings")) return;
            if (succeeded(unpack(usual, to), what + ": extract without mappings"))
                same(look(in), look(to), what + " extracted without mappings");
        }
        if (succeeded(unpack(plain, back), what + ": extract"))
            same(look(in), look(back), what + " made without mappings");
        check(contents_of(usual) == contents_of(plain),
              what + ": the same archive with and without mappings");
    }
    const Pretend pretend;
    o.level = Level::fast;
    o.password = L"secret";
    round_trip(s, in, o, "with a password and without mappings");
}

// Folder listings lag behind for files written through another name, and files may grow while they are read.
void test_moving_targets(Context& c) {
    Scratch s(c.base, "moving");
    Content content(c.rng);
    save(s / "in" / "a.txt", {});
    fs::create_directories(s / "other");
    std::error_code e;
    fs::create_hard_link(s / "in" / "a.txt", s / "other" / "a.txt", e);
    if (e) return;
    for (std::size_t n : {100, 70'000, 6'000'000}) {
        const Bytes data = content.make(Content::text, n);
        save(s / "other" / "a.txt", data);
        if (!succeeded(pack(s / "a.furl", s / "in"), "create")) return;
        auto a = Archive::open(s / "a.furl");
        if (!succeeded(a, "open")) return;
        const auto r = (*a)->read(0);
        if (succeeded(r, "read")) check(*r == data, "the true content is stored");
    }
    // something writes to the file all the time: the archive holds some state of it and is intact
    std::atomic<bool> done{false};
    save(s / "in" / "log.txt", content.make(Content::text, 500'000));
    std::jthread writer([&] {
        HANDLE h = CreateFileW((s / "in" / "log.txt").c_str(), FILE_APPEND_DATA,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        while (!done) {
            DWORD n;
            WriteFile(h, "another line in the log\r\n", 25, &n, nullptr);
        }
        CloseHandle(h);
    });
    for (int i = 0; i < 10; ++i) {
        if (!succeeded(pack(s / "b.furl", s / "in"), "create while writing")) break;
        auto a = Archive::open(s / "b.furl");
        if (succeeded(a, "open")) succeeded((*a)->test(), "test");
    }
    done = true;
}

void test_real(Context& c) {
    Scratch s(c.base, "real");
    for (const fs::path& folder : c.real)
        for (const Way& l : kWays) {
            CreateOptions o;
            l.choose(o);
            const fs::path archive = s / "real.furl";
            const Input in{folder, L"it"};
            const std::string what = folder.filename().string() + ", " + name_of(l);
            const auto r = create(archive, {&in, 1}, o);
            if (!succeeded(r, what)) continue;
            const fs::path to = s.fresh();
            if (!succeeded(unpack(archive, to), what)) continue;
            if (fs::is_directory(folder)) {
                same(look(folder), look(to / "it"), what);
            } else {
                check(load(folder) == load(to / "it"), what);
            }
            std::printf("  %-40s %12llu -> %11llu\n", what.c_str(),
                        static_cast<unsigned long long>(r->bytes_in),
                        static_cast<unsigned long long>(r->bytes_packed));
            std::error_code e;
            fs::remove_all(to, e);
        }
}

}  // namespace

int main(int argc, char** argv) {
    static constexpr test::Test kTests[] = {{"tree", test_tree},
                                            {"sizes", test_sizes},
                                            {"passwords", test_passwords},
                                            {"update", test_update},
                                            {"partial", test_partial},
                                            {"damage", test_damage},
                                            {"cancel", test_cancel},
                                            {"conflicts", test_conflicts},
                                            {"names", test_names},
                                            {"moving", test_moving_targets},
                                            {"agenda", test_agenda},
                                            {"memory", test_memory},
                                            {"views", test_views},
                                            {"unmapped", test_unmapped},
                                            {"big", test_big},
                                            {"real", test_real}};
    io::part_size(std::uint64_t{1} << 20);  // so that many files have several
    return test::run(argc, argv, kTests);
}
