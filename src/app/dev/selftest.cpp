// FurlApp.exe --selftest [--warp] [--keep-going]
// Runs the real app in a real window that is never activated and sits far off screen, drives it with
// messages, and says what is wrong. Uses its own settings file and a folder of its own for temporary files;
// writes nothing else and never touches the registry.
#include <chrono>
#include <format>
#include <fstream>
#include <random>
#include <set>
#include <thread>

#include "app/base/format.hpp"
#include "app/base/json.hpp"
#include "app/dev/stage.hpp"
#include "app/shell/platform.hpp"
#include "app/shell/window.hpp"
#include "app/ui/menu.hpp"
#include "app/ui/text_field.hpp"
#include "app/views/archive_view.hpp"
#include "app/views/create_view.hpp"
#include "app/views/home_view.hpp"
#include "app/views/job_view.hpp"
#include "app/views/title_bar.hpp"

namespace furl::app {
namespace {

using Clock = std::chrono::steady_clock;

class Report {
  public:
    void section(std::wstring_view name) { say(std::format(L"\r\n{}", name)); }
    bool check(bool ok, std::wstring_view what) {
        ++(ok ? passed : failed);
        say(std::format(L"  {}  {}", ok ? L"ok  " : L"FAIL", what));
        return ok;
    }
    void note(std::wstring_view text) { say(std::format(L"        {}", text)); }
    int passed = 0, failed = 0;
};

// A drag of files as Explorer would offer it.
class PretendFiles final : public IDataObject {
  public:
    explicit PretendFiles(std::vector<std::wstring> paths) : paths_(std::move(paths)) {}
    STDMETHODIMP QueryInterface(REFIID id, void** out) override {
        if (id != IID_IUnknown && id != IID_IDataObject) return *out = nullptr, E_NOINTERFACE;
        *out = this;
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++references_; }
    STDMETHODIMP_(ULONG) Release() override {
        const auto left = --references_;
        if (!left) delete this;
        return left;
    }
    STDMETHODIMP GetData(FORMATETC* f, STGMEDIUM* m) override {
        if (f->cfFormat != CF_HDROP) return DV_E_FORMATETC;
        std::wstring list;
        for (const auto& p : paths_) list += p, list += L'\0';
        list += L'\0';
        const HGLOBAL memory = GlobalAlloc(GHND, sizeof(DROPFILES) + list.size() * sizeof(wchar_t));
        auto* drop = static_cast<DROPFILES*>(GlobalLock(memory));
        drop->pFiles = sizeof(DROPFILES), drop->fWide = TRUE;
        std::memcpy(drop + 1, list.data(), list.size() * sizeof(wchar_t));
        GlobalUnlock(memory);
        *m = {};
        m->tymed = TYMED_HGLOBAL, m->hGlobal = memory;
        return S_OK;
    }
    STDMETHODIMP GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    STDMETHODIMP QueryGetData(FORMATETC* f) override {
        return f->cfFormat == CF_HDROP ? S_OK : DV_E_FORMATETC;
    }
    STDMETHODIMP GetCanonicalFormatEtc(FORMATETC*, FORMATETC*) override { return E_NOTIMPL; }
    STDMETHODIMP SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    STDMETHODIMP EnumFormatEtc(DWORD, IEnumFORMATETC**) override { return E_NOTIMPL; }
    STDMETHODIMP DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }
    STDMETHODIMP DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    STDMETHODIMP EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

  private:
    ~PretendFiles() = default;
    std::atomic<ULONG> references_{1};
    std::vector<std::wstring> paths_;
};

double cpu_seconds() {
    FILETIME created{}, ended{}, kernel{}, user{};
    GetProcessTimes(GetCurrentProcess(), &created, &ended, &kernel, &user);
    const auto ticks = [](const FILETIME& t) {
        return static_cast<double>(static_cast<std::uint64_t>(t.dwHighDateTime) << 32 | t.dwLowDateTime);
    };
    return (ticks(kernel) + ticks(user)) / 1e7;
}

class Test {
  public:
    Test(HINSTANCE instance, bool software, Report& report)
        : r(report),
          window({.software = software,
                  .test = true,
                  .settings = settings_file(),
                  .updates = [this](std::function<void()> changed) {
                      auto pretend = std::make_unique<PretendUpdates>(std::move(changed));
                      updates = pretend.get();
                      return pretend;
                  }}) {
        std::error_code ignored;
        fs::remove(settings_file(), ignored);
        started = window.create(instance);
        if (started) window.app().run_command_line({}), window.show(SW_SHOWNOACTIVATE);
        pause(0.3);
    }
    ~Test() {
        std::error_code ignored;
        fs::remove(settings_file(), ignored);
    }

    static fs::path settings_file() {
        std::error_code ignored;
        return fs::temp_directory_path(ignored) /
               std::format(L"furl-selftest-{}.json", GetCurrentProcessId());
    }

    // ---- Driving
    App& app() { return window.app(); }
    HWND hwnd() { return window.handle(); }

    // Handles messages for a while, noting the longest time the window was deaf.
    void pause(double seconds) {
        until([] { return false; }, seconds);
    }
    bool until(const std::function<bool()>& done, double at_most) {
        const auto end = Clock::now() + std::chrono::duration<double>(at_most);
        while (!done()) {
            const auto now = Clock::now();
            if (now >= end) return false;
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - now).count() + 1;
            MsgWaitForMultipleObjectsEx(0, nullptr, static_cast<DWORD>(std::min<long long>(left, 50)),
                                        QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            MSG m{};
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                const auto before = Clock::now();
                TranslateMessage(&m);
                DispatchMessageW(&m);
                const double took = std::chrono::duration<double>(Clock::now() - before).count();
                if (took > longest) longest = took, longest_message = m.message;
                if (m.message == kMark) marks_seen = static_cast<int>(m.wParam);
                if (m.message == WM_QUIT) ended = true;
                if (done()) return true;
                if (Clock::now() >= end) return false;  // an animation keeps the queue from ever being empty
            }
        }
        return true;
    }
    LPARAM pixels(Point p) {
        const float s = app().ui.scale();
        return MAKELPARAM(static_cast<int>(std::lround(p.x * s)), static_cast<int>(std::lround(p.y * s)));
    }
    // Returns once everything posted so far has been handled, however busy the machine is.
    void settle() {
        const auto want = ++marks_sent;
        PostMessageW(hwnd(), kMark, static_cast<WPARAM>(want), 0);
        until([&] { return marks_seen >= want; }, 10);
    }
    void click(Point p, int times = 1) {
        PostMessageW(hwnd(), WM_MOUSEMOVE, 0, pixels(p));
        for (int i = 0; i < times; ++i) {
            PostMessageW(hwnd(), WM_LBUTTONDOWN, MK_LBUTTON, pixels(p));
            PostMessageW(hwnd(), WM_LBUTTONUP, 0, pixels(p));
        }
        settle();
        Sleep(times == 1 ? 0 : GetDoubleClickTime());  // or the next click would count on
    }
    bool click(std::string_view tag) {
        app().ui.layout_now();
        const auto* w = app().ui.find(tag);
        if (!w || !w->visible() || !w->enabled())
            return r.check(false, std::format(L"there is a {} to click", from_utf8(tag)));
        click(w->rect().centre());
        return true;
    }
    void key(int vk) {
        PostMessageW(hwnd(), WM_KEYDOWN, static_cast<WPARAM>(vk), 1);
        PostMessageW(hwnd(), WM_KEYUP, static_cast<WPARAM>(vk), static_cast<LPARAM>(0xC0000001));
        settle();
    }
    // Posted messages carry no Ctrl or Alt state, so combinations go to the tree directly.
    void chord(int vk, Mods mods) { app().ui.key_down({.vk = vk, .mods = mods}), settle(); }
    void type(std::wstring_view text) {
        for (const wchar_t ch : text) PostMessageW(hwnd(), WM_CHAR, ch, 1);
        settle();
    }
    template <class V>
    V* view() {
        return dynamic_cast<V*>(app().view());
    }
    ArchiveView* open(const wchar_t* path, double at_most = 60) {
        app().open_archive(path);
        until(
            [&] {
                return view<ArchiveView>() && app().session && app().session->path == path &&
                       app().session->model && !app().ui.modal();
            },
            at_most);
        pause(0.35);
        return view<ArchiveView>();
    }
    std::wstring name_at(std::size_t row) {
        auto& list = view<ArchiveView>()->list();
        return std::wstring(app().session->model->node(list.rows()[row]).name());
    }
    Point row(std::size_t i, float x = 60) {
        app().ui.layout_now();
        const Rect rect = view<ArchiveView>()->list().row_rect(i);
        return {rect.x + x, rect.centre().y};
    }

    void press_caption(std::string_view tag, WPARAM code);

    // ---- Tests
    void basics();
    void navigation();
    void sorting();
    void searching();
    void selecting();
    void creating();
    void extracting();
    void changing(const wchar_t* path);
    void passwords();
    void dragging();
    void resizing();
    void themes();
    void device_loss();
    void scales();
    void idling();
    void million();
    void accessibility();
    void opening_files();
    void closing();
    void real_work();

    Report& r;
    Window window;
    bool started = false;
    double longest = 0;
    UINT longest_message = 0;
    static constexpr UINT kMark = WM_APP + 77;  // posted after input, to see when that has been handled
    int marks_sent = 0, marks_seen = 0;
    bool ended = false;                 // Windows was told that the program is over
    PretendUpdates* updates = nullptr;  // the app's
};

// ---------------------------------------------------------------------------------------------
// Without a window
// ---------------------------------------------------------------------------------------------

const std::wstring kProgram = L"C:\\Furl\\FurlApp.exe";

// A registry in which other programs have been before us.
PretendRegistry used_registry() {
    PretendRegistry registry;
    registry.write({L"*\\shell\\Other", L"MUIVerb", L"Another program"});
    registry.write({L".furl", L"Content Type", L"application/x-furl"});
    registry.write({L".zip", L"", L"CompressedFolder"});
    registry.write({L".zip\\OpenWithProgids", L"Other.zip", L""});
    registry.write({L".rar", L"", L"Other.rar"});
    registry.write({L"SystemFileAssociations\\.zip\\shell\\Other", L"MUIVerb", L"Unzip"});
    return registry;
}

// The third switch: archives of other kinds. It adds to the first two and never takes anything over.
void test_explorer_others(Report& r) {
    auto registry = used_registry();
    const auto before = registry.keys;
    const auto offered = [&](const wchar_t* extension) {
        return registry.read(std::wstring(extension) + L"\\OpenWithProgids", L"Furl.OtherArchive")
            .has_value();
    };
    const auto extracts = [&](const wchar_t* extension) {
        const auto shell = std::format(L"SystemFileAssociations\\{}\\shell\\", extension);
        return registry.read(shell + L"Furl.Extract1Here\\command", L"") ==
                   L"\"C:\\Furl\\FurlApp.exe\" --extract-here \"%1\"" &&
               registry.read(shell + L"Furl.Extract2To\\command", L"") ==
                   L"\"C:\\Furl\\FurlApp.exe\" --extract \"%1\"";
    };
    const std::array others = {L".zip", L".7z", L".rar", L".tar", L".tgz", L".gz", L".xz", L".zst", L".iso"};
    ExplorerState state;
    bool ok = explorer_apply(registry, {.open = true, .menu = false, .others = true}, kProgram, state);
    r.check(ok && std::ranges::all_of(others, offered) && std::ranges::none_of(others, extracts),
            L"\"Open with\" offers Furl for other archives too");
    r.check(registry.read(L"Furl.OtherArchive\\shell\\open\\command", L"") ==
                    L"\"C:\\Furl\\FurlApp.exe\" \"%1\"" &&
                !registry.exists(L".tar.gz"),
            L"with a program behind it, and by the last part of the name");
    ok = explorer_apply(registry, {.open = true, .menu = true, .others = true}, kProgram, state);
    r.check(ok && std::ranges::all_of(others, extracts) && std::ranges::all_of(others, offered),
            L"and they get entries for extracting");
    // Windows would take any ".001" for the first part of a ZIP archive.
    r.check(!registry.exists(L".001") && !registry.exists(L"SystemFileAssociations\\.001") &&
                !registry.exists(L".7z.001"),
            L"but not files whose last part says nothing");
    // Whatever is on: the program that opens a file is only ever set for .furl.
    std::vector<std::wstring> taken;
    for (const auto& [key, values] : registry.keys)
        if (key.starts_with(L".") && !key.contains(L'\\') && values.contains(L""))
            if (values.at(L"").starts_with(L"Furl.")) taken.push_back(key);
    r.check(taken == std::vector<std::wstring>{L".furl"} &&
                registry.read(L".zip", L"") == L"CompressedFolder" &&
                registry.read(L".rar", L"") == L"Other.rar" && !registry.read(L".7z", L""),
            L"what opens them stays as it was");

    // However somebody gets there, the same switches leave the same registry.
    std::map<int, decltype(registry.keys)> seen;
    std::mt19937 random(4);
    bool same = true;
    for (int i = 0; i < 300; ++i) {
        const auto bits = static_cast<int>(random() % 8);
        const ExplorerWish wish{(bits & 1) != 0, (bits & 2) != 0, (bits & 4) != 0};
        same &= explorer_apply(registry, wish, kProgram, state);
        // Nothing is on: nothing is left. The third switch alone does nothing.
        if (!wish.open && !wish.menu) same &= registry.keys == before && state.others == wish.others;
        const auto [it, fresh] = seen.try_emplace(bits, registry.keys);
        same &= it->second == registry.keys;
        same &= state.open.empty() != wish.open && state.menu.empty() != wish.menu &&
                state.open_others.empty() != (wish.open && wish.others) &&
                state.menu_others.empty() != (wish.menu && wish.others);
    }
    r.check(same && seen.size() == 8, L"the order in which they are switched makes no difference");

    // Windows gives up somewhere in the middle: that part is taken back, the rest stays usable.
    explorer_apply(registry, {}, kProgram, state);
    bool clean = true;
    for (int n = 0; n < 40; ++n) {
        registry.refuses_after = n;
        const bool all =
            explorer_apply(registry, {.open = true, .menu = true, .others = true}, kProgram, state);
        registry.refuses_after = -1;
        clean &= !all && state.menu_others.empty();
        clean &= state.open.empty() == !registry.exists(L"Furl.Archive");
        clean &= state.open_others.empty() == !registry.exists(L"Furl.OtherArchive");
        explorer_apply(registry, {}, kProgram, state);
        clean &= registry.keys == before;
    }
    r.check(clean, L"a registry that stops taking changes is left in order");
}

// What the installer starts with --add-menu.
void test_add_to_menu(Report& r) {
    auto registry = used_registry();
    const auto before = registry.keys;
    std::error_code ignored;
    const auto folder =
        fs::temp_directory_path(ignored) / std::format(L"furl-selftest-{}-new", GetCurrentProcessId());
    const auto file = folder / L"settings.json";  // a new PC has neither
    const bool done = add_to_menu(registry, file, kProgram);
    const auto after = registry.keys;
    r.check(done && registry.exists(L"*\\shell\\Furl.Create\\command") &&
                registry.exists(L"Directory\\shell\\Furl.Create\\command") &&
                registry.exists(L"SystemFileAssociations\\.furl\\shell\\Furl.Extract3Test\\command") &&
                registry.exists(L"SystemFileAssociations\\.zip\\shell\\Furl.Extract1Here\\command") &&
                !registry.exists(L"Furl.Archive") && !registry.exists(L"Furl.OtherArchive"),
            L"the installer adds the right-click entries, for all archives, and nothing else");
    auto s = Settings::load(file);
    r.check(!s.explorer.menu.empty() && !s.explorer.menu_others.empty() && s.explorer.others &&
                s.explorer.open.empty() && s.explorer.open_others.empty(),
            L"the settings show them as switched on");
    s.theme = ThemeChoice::dark;
    s.save(file);
    r.check(add_to_menu(registry, file, kProgram) && registry.keys == after &&
                Settings::load(file).theme == ThemeChoice::dark,
            L"a second time changes nothing");
    r.check(clean_up(registry, file) && registry.keys == before, L"the uninstaller takes them back");
    fs::create_directories(folder / L"taken.json", ignored);  // so no file can have this name
    r.check(!add_to_menu(registry, folder / L"taken.json", kProgram) && registry.keys == before,
            L"entries that cannot be written down do not stay");
    fs::remove_all(folder, ignored);
}

// What the uninstaller starts with --clean-up.
void test_clean_up(Report& r) {
    auto registry = used_registry();
    const auto before = registry.keys;
    std::error_code ignored;
    const auto file =
        fs::temp_directory_path(ignored) / std::format(L"furl-selftest-{}-old.json", GetCurrentProcessId());
    Settings s;
    s.theme = ThemeChoice::light;
    s.save(file);
    r.check(!clean_up(registry, file) && !clean_up(registry, file.parent_path() / L"not there.json") &&
                registry.keys == before,
            L"the uninstaller has nothing to take back when no switch was on");
    explorer_apply(registry, {.open = true, .menu = true, .others = true}, kProgram, s.explorer);
    const bool written = registry.keys != before;
    s.save(file);
    const bool found = clean_up(registry, file);
    const auto left = Settings::load(file);
    r.check(written && found && registry.keys == before, L"it takes back exactly what they have written");
    r.check(left.explorer.open.empty() && left.explorer.menu.empty() && left.explorer.open_others.empty() &&
                left.explorer.menu_others.empty() && left.theme == ThemeChoice::light &&
                !clean_up(registry, file),
            L"and the settings know it, so that a second time finds nothing");
    fs::remove(file, ignored);
}

void test_parts(Report& r) {
    r.section(L"Parts");

    // Settings survive a round trip, and damage never does more than reset what it hits.
    Settings s;
    s.theme = ThemeChoice::light, s.level = Level::maximum, s.format = Format::tar_zst, s.beside = false,
    s.folder = L"D:\\Bäckups \"x\"\\日本", s.threads = 5;
    s.window = {-1200, 40, 1300, 800, true};
    s.columns = {90, 80, 120, 150, 140}, s.sort_column = 3, s.sort_descending = true;
    s.remember({L"D:\\a.furl",
                1ull << 41,
                77,
                134'108'352'000'000'000ull,
                {{Kind::code, 0.25f}, {Kind::media, 0.75f}}});
    s.explorer.menu = {explorer_values(ExplorerPart::menu, kProgram), {L"Furl.Archive"}};
    s.explorer.menu_others = {explorer_values(ExplorerPart::menu_others, kProgram), {L".zip"}};
    s.explorer.others = true;
    s.look_for_updates = false, s.updates_checked = 134'108'352'123'456'789ull;
    const auto json = s.to_json();
    const auto back = Settings::from_json(json);
    r.check(back.to_json() == json && back.folder == s.folder && back.recent.size() == 1 &&
                back.recent[0].size == s.recent[0].size && back.recent[0].opened == s.recent[0].opened &&
                back.explorer.menu == s.explorer.menu && back.window.x == -1200 &&
                back.format == Format::tar_zst && back.explorer.menu_others == s.explorer.menu_others &&
                back.explorer.others && back.explorer.open_others.empty() && !back.look_for_updates &&
                back.updates_checked == s.updates_checked,
            L"settings come back as they were saved");
    constexpr std::uint64_t kHour = 36'000'000'000ull, kNow = 134'108'352'000'000'000ull;
    Settings looked;
    looked.updates_checked = kNow;
    r.check(Settings::from_json("{}").updates_due(kNow) && !looked.updates_due(kNow + 23 * kHour) &&
                looked.updates_due(kNow + 24 * kHour) && !back.updates_due(kNow + 99'999 * kHour),
            L"it is time to look for updates once a day, or never when that is switched off");
    r.check(looked.updates_due(kNow - 400 * 24 * kHour), L"a clock that was wrong does not put it off");
    r.check(Settings::from_json("{}").format == Format::furl &&
                Settings::from_json("{\"format\": \".rar\"}").format == Format::furl &&
                Settings::from_json("{\"format\": 7}").format == Format::furl &&
                Settings::from_json("{\"format\": \".zip\"}").format == Format::zip,
            L"a kind of archive that cannot be created is not taken from them");
    std::mt19937 random(1);
    for (int i = 0; i < 4000; ++i) {
        auto broken = json;
        for (int k = 0; k < 3; ++k) broken[random() % broken.size()] = static_cast<char>(random());
        broken.resize(random() % (broken.size() + 1));
        (void)Settings::from_json(broken);
    }
    r.check(true, L"4,000 damaged settings files are read without harm");
    r.check(!Json::parse("{\"a\":1,}") && !Json::parse("[1 2]") && !Json::parse(std::string(5000, '[')) &&
                Json::parse(" {\"a\" : [1, true, null, \"\\u00e9\"]} "),
            L"JSON reader accepts what is right and nothing else");

    // Names
    r.check(compare_names(L"file2.txt", L"File10.txt") < 0 && compare_names(L"a001b", L"a1c") < 0 &&
                compare_names(L"Éclair", L"ecru") < 0 && compare_names(L"x", L"x1") < 0 &&
                compare_names(L"same", L"same") == 0,
            L"names sort the way people read them");
    std::vector<std::wstring> names;
    for (int i = 0; i < 400; ++i) {
        std::wstring n;
        for (int k = 0, len = static_cast<int>(random() % 7); k < len; ++k)
            n += L"aAb0129_é.Zz"[random() % 12];
        names.push_back(n);
    }
    bool consistent = true;
    for (const auto& a : names)
        for (const auto& b : names) {
            const int ab = compare_names(a, b), ba = compare_names(b, a);
            consistent &= (ab < 0) == (ba > 0) && (ab == 0) == (a == b);
            const auto ka = name_key(a), kb = name_key(b);
            if (ka != kb) consistent &= (ka < kb) == (ab < 0);
        }
    for (int i = 0; i < 200'000; ++i) {
        const auto &a = names[random() % names.size()], &b = names[random() % names.size()],
                   &c = names[random() % names.size()];
        if (compare_names(a, b) < 0 && compare_names(b, c) < 0) consistent &= compare_names(a, c) < 0;
    }
    r.check(consistent, L"the order is a proper order, and the quick keys agree with it");
    const Query q(L"*.PNG light");
    r.check(q.matches(L"a/lighthouse.png", 2) && !q.matches(L"a/house.png", 2) &&
                Query(L"light png").matches(L"a/lighthouse.png", 2) &&
                Query(L"*.PNG").matches(L"a/lighthouse.png", 2) &&
                !Query(L"*.png").matches(L"a/png.txt", 2) && Query(L"a/li").matches(L"a/lighthouse.png", 2) &&
                Query(L"resume").matches(L"Résumé.pdf", 0),
            L"search understands words, patterns, paths and accents");

    r.check(visible_name(L"photo\x202Egpj.exe") == L"photo\xFFFDgpj.exe" &&
                visible_name(L"Ελληνικά.txt") == L"Ελληνικά.txt",
            L"names cannot disguise what they are");

    // Names of archives
    r.check(bare_name(L"a.tar.gz") == L"a" && bare_name(L"b.7z.001") == L"b" &&
                bare_name(L"Photos.ZIP") == L"Photos" && bare_name(L"v1.2.7z") == L"v1.2" &&
                bare_name(L"b.furl") == L"b" && bare_name(L"notes.txt") == L"notes" &&
                bare_name(L"data") == L"data",
            L"a name loses all of its extension, also when that has two parts");
    r.check(folder_name(L"a.tar.gz") == L"a" && folder_name(L"data") == L"data files" &&
                folder_name(L".zip") == L".zip files" && folder_name(L"Wait... .zip") == L"Wait" &&
                folder_name(L"..zip") == L"Archive",
            L"the folder to extract into never has the name of the archive, or one that Windows changes");
    Draft draft;
    draft.format = Format::zip;
    const auto kind_of_name = [&](const wchar_t* name) { return draft.name = name, draft.kind().format; };
    r.check(kind_of_name(L"a") == Format::zip && kind_of_name(L"a.tar") == Format::tar &&
                kind_of_name(L"a.tar.g") == Format::zip && kind_of_name(L"a.TAR.GZ") == Format::tar_gz &&
                kind_of_name(L"a.rar") == Format::zip && kind_of_name(L"a.zip.furl") == Format::furl,
            L"a typed extension decides what an archive becomes, for as long as it is there");
    const auto patterns = archive_patterns();
    const auto found = [&](const std::wstring& name) {
        return PathMatchSpecExW(name.c_str(), patterns.c_str(), PMSF_MULTIPLE) == S_OK;
    };
    r.check(patterns.starts_with(L"*.furl;*.zip;") && !found(L"x.txt") && !found(L"zip") &&
                std::ranges::all_of(archive_extensions(),
                                    [&](std::wstring_view e) { return found(L"x" + std::wstring(e)); }),
            L"the file dialog finds archives of every kind, and nothing else");
    {
        std::error_code ignored;
        const auto folder =
            fs::temp_directory_path(ignored) / std::format(L"furl-selftest-{}.zip", GetCurrentProcessId());
        fs::create_directory(folder, ignored);
        r.check(DragFiles{{L"C:\\x\\a.tar.gz"}}.single_archive() &&
                    DragFiles{{L"C:\\x\\B.RAR"}}.single_archive() &&
                    !DragFiles{{L"C:\\x\\a.txt"}}.single_archive() && !DragFiles{{folder}}.single_archive() &&
                    !DragFiles{{L"C:\\x\\a.zip", L"C:\\x\\b.zip"}}.single_archive(),
                L"one archive is told from several, and from a folder that is called like one");
        fs::remove(folder, ignored);
    }

    // Formatting
    r.check(format_size(0) == L"0 B" && format_size(999).starts_with(L"999 B") &&
                format_seconds(0.31).ends_with(L"31 s") && format_clock(3725) == L"1:02:05" &&
                saved_percent(100, 13) == 87 && saved_percent(10, 20) == 0 &&
                saved_percent(1'000'000, 1) == 99 && saved_text(100, 13) == L"87% smaller" &&
                saved_text(10, 20).empty(),
            L"numbers are written as designed");

    // Colours
    bool readable = true;
    for (const auto* theme : {&dark_theme(), &light_theme()}) {
        for (const Tok ink : {Tok::text1, Tok::text2})
            for (const Tok paper : {Tok::bg, Tok::surface1, Tok::surface2, Tok::surface3}) {
                const double ratio = contrast((*theme)[ink], (*theme)[paper]);
                if (ratio < 4.5)
                    readable = false,
                    r.note(std::format(L"{} theme, ink {} on {}: {:.2f}", theme->dark ? L"dark" : L"light",
                                       static_cast<int>(ink), static_cast<int>(paper), ratio));
            }
        for (const Tok fill : {Tok::accent, Tok::accent_hover, Tok::accent_pressed}) {
            const double ratio = contrast((*theme)[Tok::on_accent], (*theme)[fill]);
            if (ratio < 4.5)
                readable = false,
                r.note(std::format(L"{} theme, on accent {}: {:.2f}", theme->dark ? L"dark" : L"light",
                                   static_cast<int>(fill), ratio));
        }
        if (contrast((*theme)[Tok::on_danger], (*theme)[Tok::danger]) < 4.5)
            readable = false, r.note(L"danger button");
        if (contrast((*theme)[Tok::bad], (*theme)[Tok::bg]) < 4.5) readable = false, r.note(L"error text");
        if (contrast((*theme)[Tok::focus], (*theme)[Tok::bg]) < 3 ||
            contrast((*theme)[Tok::focus], (*theme)[Tok::accent]) < 1.4)
            readable = false, r.note(L"focus ring");
        for (const auto& kind : theme->kinds)
            if (contrast(kind, (*theme)[Tok::bg]) < 3)
                readable = false,
                r.note(std::format(L"content colour {:.2f}", contrast(kind, (*theme)[Tok::bg])));
    }
    r.check(readable, L"every text colour has a contrast of at least 4.5 on every surface");

    // Explorer switches, on a pretend registry with things in it that belong to others
    auto registry = used_registry();
    const auto before = registry.keys;
    const auto open = explorer_add(registry, explorer_values(ExplorerPart::open_files, kProgram));
    const auto menu = explorer_add(registry, explorer_values(ExplorerPart::menu, kProgram));
    r.check(!open.empty() && !menu.empty() && explorer_intact(registry, open) &&
                explorer_intact(registry, menu) && registry.keys != before,
            L"Explorer entries are written");
    registry.write({L"Furl.Archive\\shell\\open\\command", L"", L"changed by someone"});
    explorer_remove(registry, open), explorer_remove(registry, menu);
    r.check(registry.read(L"Furl.Archive\\shell\\open\\command", L"") == L"changed by someone",
            L"a value someone else changed is left alone");
    registry.erase(L"Furl.Archive\\shell\\open\\command", L"");
    for (const auto* key : {L"Furl.Archive\\shell\\open\\command", L"Furl.Archive\\shell\\open",
                            L"Furl.Archive\\shell", L"Furl.Archive"})
        registry.prune(key);
    r.check(registry.keys == before, L"switching off removes exactly what was written");
    test_explorer_others(r);
    test_add_to_menu(r);
    test_clean_up(r);
}

[[maybe_unused]] void test_command_line(Report& r) {
    r.section(L"Command line");
    const auto stage = [](std::vector<std::wstring> arguments) {
        auto s = std::make_unique<Stage>(Stage::Setup{});
        s->app->one_task = arguments.front().starts_with(L"--") && arguments.front() != L"--create";
        s->app->run_command_line(std::move(arguments));
        return s;
    };
    const auto job_finished = [](Stage& s) {
        s.wait_for([&] {
            const auto* v = dynamic_cast<JobView*>(s.app->view());
            return v && v->finished();
        });
        const auto* v = dynamic_cast<JobView*>(s.app->view());
        return v ? v->headline() : std::wstring(L"no job");
    };
    {
        auto s = stage({L"D:\\Backups\\Harbour.furl"});
        s->wait_for([&] { return dynamic_cast<ArchiveView*>(s->app->view()) && s->app->session->model; });
        r.check(dynamic_cast<ArchiveView*>(s->app->view()) != nullptr, L"an archive opens");
    }
    {
        auto s = stage({L"--create", L"D:\\x\\a.txt", L"D:\\x\\b.txt"});
        r.check(dynamic_cast<CreateView*>(s->app->view()) && s->app->draft->items.size() == 2 &&
                    s->app->draft->name == L"x",
                L"--create fills in the New archive view");
        s->app->add_paths_late({L"D:\\x\\c.txt"});
        r.check(s->app->draft->items.size() == 3, L"and takes files that arrive later");
    }
    {
        auto s = stage({L"--extract-here", L"D:\\Backups\\quick clean.furl"});
        r.check(job_finished(*s).starts_with(L"Unfurled in"), L"--extract-here extracts at once");
        s->app->view()->back();
        r.check(s->host.closed, L"and Done closes the window");
    }
    {
        auto s = stage({L"--extract", L"D:\\Backups\\quick clean.furl"});
        s->wait_for([&] { return s->app->session && s->app->session->model; });
        s->advance(0.3);
        r.check(s->host.asked_for_folder == 1 && job_finished(*s).starts_with(L"Unfurled in"),
                L"--extract asks where, then extracts");
    }
    {
        auto s = stage({L"--test", L"D:\\Backups\\quick.furl"});
        r.check(job_finished(*s) == L"No problems found", L"--test tests");
    }
    {
        auto s = stage({L"--test", L"D:\\Backups\\missing.furl"});
        s->wait_for([&] { return s->app->ui.modal(); });
        r.check(s->app->ui.modal() && !s->host.closed, L"a missing file is reported");
        s->key(VK_ESCAPE);
        r.check(s->host.closed, L"and that ends it");
    }
}

void open_on(Stage& s, const wchar_t* path) {
    s.app->open_archive(path);
    s.wait_for([&] {
        return s.app->ui.modal() || (dynamic_cast<ArchiveView*>(s.app->view()) && s.app->session->model &&
                                     s.app->session->path == path);
    });
    s.advance(0.3);
}

// The entries of the menu that is open.
std::vector<Widget::Item> menu_items(Stage& s) {
    std::vector<Widget::Item> out;
    if (const auto* menu = dynamic_cast<Menu*>(s.app->ui.top()))
        for (std::size_t i = 0; i < menu->items().second; ++i) out.push_back(menu->item(i));
    return out;
}
const Widget::Item* named(const std::vector<Widget::Item>& items, std::wstring_view name) {
    const auto it = std::ranges::find(items, name, &Widget::Item::name);
    return it == items.end() ? nullptr : &*it;
}

// Choosing what kind of archive to create.
[[maybe_unused]] void test_formats(Report& r) {
    r.section(L"Kinds of new archives");
    std::error_code ignored;
    const auto temp = fs::temp_directory_path(ignored);
    Stage s({});
    const auto begin = [&] {
        s.app->show_create();
        dynamic_cast<CreateView&>(*s.app->view()).add_ready(L"D:\\x\\Harbour", true, {});
        s.app->draft->folder = temp;
        s.advance(0.3);
    };
    const auto text = [&](const char* tag) {
        const auto* w = s.find(tag);
        if (const auto* button = dynamic_cast<const Button*>(w)) return button->text();
        if (const auto* field = dynamic_cast<const TextField*>(w)) return field->text();
        return w ? w->label() : std::wstring();
    };
    const auto kind = [&] { return s.app->draft->kind().format; };
    const auto target = [&] {
        return dynamic_cast<CreateForm&>(*s.find("format")->parent()).target().filename().wstring();
    };
    const auto pick = [&](std::wstring_view letter) {
        s.focus("format"), s.key(VK_SPACE), s.type(letter), s.key(VK_RETURN), s.advance(0.3);
    };
    const auto retype = [&](std::wstring_view name) {
        s.focus("name"), s.key('A', {.ctrl = true}), s.type(name), s.advance(0.1);
    };

    begin();
    r.check(text("format") == L".furl" && text("name") == L"Harbour" && target() == L"Harbour.furl",
            L"a new archive is one of Furl's own until told otherwise");
    s.focus("name"), s.key(VK_TAB);
    r.check(s.app->ui.focused() == s.find("format") && s.find("format")->label() == L"Format: Furl",
            L"Tab goes from the name to the kind, which has a name for screen readers");
    s.key(VK_DOWN);
    auto items = menu_items(s);
    const auto* menu = dynamic_cast<Menu*>(s.app->ui.top());
    r.check(items.size() == creatable_formats().size() && menu && menu->focused_item() == 0 &&
                named(items, L"ZIP, Opens everywhere without any program"),
            L"the arrow key opens a menu that starts on the current one and explains each");
    s.key(VK_ESCAPE);
    r.check(!s.app->ui.modal() && kind() == Format::furl && s.app->ui.focused() == s.find("format"),
            L"Escape changes nothing");
    s.key(VK_DOWN), s.key(VK_DOWN), s.key(VK_RETURN);
    r.check(kind() == Format::zip && text("format") == L".zip" && target() == L"Harbour.zip" &&
                s.find("format")->label() == L"Format: ZIP" && s.app->ui.focused() == s.find("format"),
            L"choosing one changes the extension");
    r.check(s.app->settings.format == Format::zip, L"and is remembered");
    s.click("format"), s.advance(0.3);
    items = menu_items(s);
    const auto* seven = named(items, L"7z, For people who use 7-Zip");
    if (r.check(seven != nullptr, L"a click opens the menu as well")) s.click_at(seven->rect.centre());
    r.check(kind() == Format::seven_zip && !s.app->ui.modal(), L"and another one chooses");

    // Passwords
    pick(L"t");
    r.check(!s.find("protect")->enabled() &&
                s.find("protect")->label() ==
                    L"Protect with a password. Not with TAR.GZ, only with Furl, ZIP and 7z",
            L"a kind without passwords says so");
    s.click("protect"), s.advance(0.2);
    r.check(s.find("protect")->checked() == 0 && !s.app->draft->protect, L"and cannot be protected");
    pick(L"z"), s.click("protect"), s.advance(0.3);
    s.type(L"Slack water"), s.key(VK_TAB), s.type(L"Slack water");
    r.check(s.find("strength")->visible() && text("strength") == L"Strong. File names stay readable.",
            L"a ZIP archive can be, but shows its names");
    pick(L"f");
    r.check(text("strength") == L"Strong. File names are encrypted too.", L"unlike Furl's own");
    pick(L"t");
    r.check(!s.find("password")->visible() && s.find("protect")->checked() == 0 &&
                s.app->draft->password == L"Slack water",
            L"going on to one without passwords puts the password away");
    pick(L"7");
    r.check(s.find("protect")->enabled(), L"7z archives can be protected, too");
    if (s.find("protect")->checked()) s.click("protect"), s.advance(0.3);
    s.app->draft->folder = temp, retype(L"quick clean");
    dynamic_cast<CreateView&>(*s.app->view()).create();
    r.check(s.app->job() && s.app->job()->plan().options.format == Format::seven_zip &&
                s.app->job()->plan().options.password.empty() &&
                s.app->job()->plan().archive.filename() == L"quick clean.7z",
            L"the archive is created as what was chosen, and without it");
    const auto finished = [&] {
        s.wait_for([&] {
            const auto* v = dynamic_cast<JobView*>(s.app->view());
            return v && v->finished();
        });
        const auto* v = dynamic_cast<JobView*>(s.app->view());
        return v ? v->headline() : std::wstring(L"no job");
    };
    r.check(finished().starts_with(L"Furled in"), L"which works");
    s.click("open"), s.wait_for([&] { return s.app->session && s.app->session->model; }), s.advance(0.3);
    r.check(s.app->session->model->info().format == Format::seven_zip, L"and opens as that");

    s.app->show_home(), begin();
    r.check(kind() == Format::seven_zip && target() == L"Harbour.7z",
            L"the next one starts with the same kind");
    pick(L"z"), s.click("protect"), s.advance(0.3);
    s.type(L"Slack water"), s.key(VK_TAB), s.type(L"Slack water");
    retype(L"quick clean secret"), dynamic_cast<CreateView&>(*s.app->view()).create();
    r.check(s.app->job() && s.app->job()->plan().options.password == L"Slack water" &&
                finished().starts_with(L"Furled in"),
            L"a ZIP archive gets its password");
    s.click("open"), s.wait_for([&] { return s.app->ui.modal(); });
    r.check(s.find("password") != nullptr, L"and asks for it");
    s.key(VK_ESCAPE);

    // Without compression
    s.app->show_home(), begin();
    s.focus("format"), s.key(VK_SPACE), s.key(VK_END), s.key(VK_RETURN), s.advance(0.2);
    const auto level = s.app->draft->level;
    const Rect cards = s.find("level")->rect();
    s.click_at({cards.x + 60, cards.y + 20}), s.find("level")->invoke_item(2);
    r.check(kind() == Format::tar && !s.find("level")->enabled() && s.app->draft->level == level &&
                s.find("level")->tooltip() == L"TAR does not compress",
            L"TAR has no levels to choose from");
    pick(L"f");
    s.click_at({cards.x + 60, cards.y + 20});
    r.check(s.find("level")->enabled() && s.app->draft->level == Level::fast, L"the others do");

    // Extensions that are typed
    retype(L"Harbour 2.tar.gz");
    r.check(kind() == Format::tar_gz && target() == L"Harbour 2.tar.gz" && text("format") == L"TAR.GZ" &&
                s.app->settings.format == Format::furl,
            L"a typed extension chooses the kind and is not put there twice");
    s.key(VK_BACK), s.key(VK_BACK), s.key(VK_BACK);
    r.check(kind() == Format::tar && target() == L"Harbour 2.tar", L"for as long as it is there");
    for (int i = 0; i < 4; ++i) s.key(VK_BACK);
    r.check(kind() == Format::furl && target() == L"Harbour 2.furl" && text("format") == L".furl",
            L"then the choice from the menu counts again");
    retype(L"Tools.jar");
    r.check(kind() == Format::zip && target() == L"Tools.jar",
            L"other extensions of a kind are left as they are");
    pick(L"7");
    r.check(kind() == Format::seven_zip && text("name") == L"Tools" && target() == L"Tools.7z",
            L"the menu takes a typed extension away again");
    retype(L"old.rar");
    r.check(kind() == Format::seven_zip && target() == L"old.rar.7z",
            L"what cannot be created is part of the name");

    // Suggestions
    const auto suggested = [&](const wchar_t* path, bool folder) {
        s.app->show_home(), s.app->show_create();
        dynamic_cast<CreateView&>(*s.app->view()).add_ready(path, folder, {});
        return target();
    };
    r.check(suggested(L"D:\\x\\photos.tar.gz", false) == L"photos.7z" &&
                suggested(L"D:\\x\\Site.zip", true) == L"Site.7z" &&
                suggested(L"D:\\x\\Letter.txt", false) == L"Letter.7z" &&
                suggested(L"D:\\x\\v1.2", true) == L"v1.2.7z",
            L"a suggested name never chooses the kind");

    // A file with that name is there already.
    const auto folder = temp / std::format(L"furl-selftest-{}", GetCurrentProcessId());
    fs::create_directory(folder, ignored);
    for (const auto* name : {L"quick clean.tar.gz", L"quick clean (2).tar.gz", L"quick clean.jar"})
        std::ofstream(folder / name) << "x";
    const auto keep_both = [&](std::wstring_view name) {
        s.app->show_home(), begin(), retype(name);
        s.app->draft->folder = folder;
        dynamic_cast<CreateView&>(*s.app->view()).create(), s.advance(0.3);
        s.key(VK_RETURN);
        const auto file = s.app->job() ? s.app->job()->plan().archive.filename().wstring() : std::wstring();
        finished();
        return file;
    };
    r.check(keep_both(L"quick clean.tar.gz") == L"quick clean (3).tar.gz" &&
                keep_both(L"quick clean.jar") == L"quick clean (2).jar",
            L"keeping both puts the number before all of the extension");
    fs::remove_all(folder, ignored);
    s.app->show_home();
}

// Archives that others have made.
[[maybe_unused]] void test_other_archives(Report& r) {
    r.section(L"Archives of other kinds");
    Stage s({});
    std::wstring said;
    s.app->ui.on_message = [&](const std::wstring& message) { said = message; };
    const auto facts = [&] { return s.app->view()->value(); };
    const auto list = [&]() -> ArchiveList& { return dynamic_cast<ArchiveView&>(*s.app->view()).list(); };
    const auto item_enabled = [&](std::wstring_view name) {
        const auto items = menu_items(s);
        const auto* item = named(items, name);
        return item && item->enabled;
    };

    open_on(s, L"D:\\Backups\\Harbour.furl");
    r.check(facts().starts_with(L"2,615 files, "), L"the header does not mention what is normal");
    open_on(s, L"D:\\Backups\\Harbour.zip");
    r.check(facts().starts_with(L"ZIP: 2,615 files, ") && s.find("add")->enabled() &&
                s.find("add")->tooltip().empty(),
            L"but says what kind another one is, which can be changed all the same");
    open_on(s, L"D:\\Backups\\Harbour.tar.gz");
    const Rect extract = s.find("extract")->rect();
    s.click_at({extract.right() - 12, extract.centre().y}), s.advance(0.2);
    r.check(item_enabled(L"Unfurl to...") && item_enabled(L"Unfurl here") &&
                item_enabled(L"Unfurl to \"Harbour\\\""),
            L"it can be unfurled, and the folder for that loses both extensions");
    s.key(VK_ESCAPE), s.advance(0.2);
    s.focus("files"), s.key(VK_DOWN);
    s.click_at({extract.right() - 12, extract.centre().y}), s.advance(0.2);
    const bool one = item_enabled(L"Unfurl selected here");
    s.key(VK_ESCAPE), s.advance(0.2);
    s.focus("files"), s.key(VK_DOWN, {.shift = true}), s.key(VK_DOWN, {.shift = true});
    s.click_at({extract.right() - 12, extract.centre().y}), s.advance(0.2);
    r.check(one && item_enabled(L"Unfurl 3 selected to..."), L"or what is selected in it");
    s.key(VK_ESCAPE);

    // Only to be read
    open_on(s, L"D:\\Backups\\Harbour.rar");
    const std::wstring why = L"RAR 5 archives can only be read";
    r.check(facts().starts_with(L"RAR 5: 2,615 files, ") && !s.find("add")->enabled() &&
                !s.find("delete")->enabled() && s.find("add")->tooltip() == why &&
                s.find("delete")->tooltip() == why,
            L"nothing can be added to a RAR archive or deleted, and the buttons say why");
    s.focus("files"), s.key(VK_DOWN), s.key(VK_DOWN);
    r.check(list().selected_count() == 1 && !s.find("delete")->enabled(), L"also when something is selected");
    s.key(VK_DELETE);
    r.check(!s.app->ui.modal() && !s.app->job() && said == why, L"the Delete key says so too");
    s.app->ui.layout_now();
    const Rect row = list().row_rect(1);
    s.right_click_at({row.x + 60, row.centre().y});
    r.check(item_enabled(L"Open") && item_enabled(L"Copy name") && !item_enabled(L"Delete"),
            L"and so does the menu of a file");
    s.key(VK_END);
    const auto* menu = dynamic_cast<Menu*>(s.app->ui.top());
    r.check(menu && menu->item(menu->focused_item()).name == L"Copy name", L"which the keyboard skips");
    s.key(VK_ESCAPE);
    dynamic_cast<ArchiveView&>(*s.app->view()).browse(L"docs"), s.advance(0.3);
    s.right_click_at({400, 600});
    r.check(!item_enabled(L"Add files...") && !item_enabled(L"Add folder...") && item_enabled(L"Select all"),
            L"and the one of the list");
    s.key(VK_ESCAPE);
    said.clear();
    r.check(!s.app->accepts_drop() && !s.app->drag_over({L"D:\\x\\a.txt"}) && said == why,
            L"files are refused while they are still held over it");
    s.app->drop({L"D:\\x\\a.txt"}), s.app->add_to_archive({L"D:\\x\\a.txt"});
    s.app->delete_from_archive({L"docs"});
    r.check(!s.app->job() && s.app->session->model->attached(), L"and nothing gets in or out by another way");
    // After a change, until the file has been read again
    open_on(s, L"D:\\Backups\\Harbour.tar.gz");
    s.app->session->model = s.app->session->model->detached();
    s.app->show_archive(), s.advance(0.4), said.clear();
    s.focus("files"), s.key(VK_DOWN), s.key(VK_DELETE);
    r.check(!s.find("extract")->enabled() && !s.find("add")->enabled() && !s.find("delete")->enabled() &&
                !s.app->drag_over({L"D:\\x\\a.txt"}) && said.empty() && !s.app->ui.modal(),
            L"while only the old contents are there, nothing can be done with them");
    s.app->reload_archive(L"Added a.txt");
    s.wait_for([&] { return s.app->session->model->attached(); }), s.advance(0.3);
    r.check(s.find("extract")->enabled() && s.find("add")->enabled() && said == L"Added a.txt",
            L"and everything once the new ones are");
    open_on(s, L"D:\\Backups\\links.tar.gz");
    r.check(s.find("add")->tooltip() == L"This TAR.GZ archive can only be read" && !s.find("add")->enabled(),
            L"a single archive that cannot be changed does not speak for its kind");
    open_on(s, L"D:\\Backups\\empty.rar");
    r.check(facts() == L"RAR 5: no files", L"an empty one does not ask for files");

    // Testing: only checksums can tell that the contents are right.
    const auto verdict = [&](const wchar_t* path) {
        open_on(s, path);
        s.click("test");
        const auto* view = dynamic_cast<JobView*>(s.app->view());
        s.wait_for([&] { return view && view->finished(); });
        const auto label = view ? view->label() : std::wstring();
        s.advance(0.3), s.click("done"), s.advance(0.3);
        return label;
    };
    r.check(verdict(L"D:\\Backups\\quick.rar").starts_with(L"No problems found. 2,615 files checked in "),
            L"an archive with checksums is checked");
    r.check(
        verdict(L"D:\\Backups\\quick.tar").starts_with(L"Everything could be read. 2,615 files read in ") &&
            verdict(L"D:\\Backups\\quick.iso")
                .ends_with(L"This archive has no checksums, so damage inside a file would not show."),
        L"one without is read, and that is what it says");
    r.check(verdict(L"D:\\Backups\\quick damaged.zip").starts_with(L"This archive is damaged. "),
            L"a damaged one is called that");

    // Extracting from a damaged one: there is something, but it may not be everything.
    const auto unfurl = [&](const wchar_t* path) -> JobView* {
        open_on(s, path);
        s.app->extract_into({}, {}, L"D:\\Nowhere\\Harbour", fs::path(path).filename().wstring());
        auto* view = dynamic_cast<JobView*>(s.app->view());
        r.check(view && view->label() == L"Extracting " + fs::path(path).filename().wstring(),
                L"a screen reader hears plain words while it runs");
        s.wait_for([&] { return view->finished(); }), s.advance(0.3);
        return view;
    };
    auto* torn = unfurl(L"D:\\Backups\\quick clean torn.zip");
    r.check(torn->headline() == L"Not everything was extracted" &&
                torn->label().ends_with(L"What could be read is in Harbour, but something may be missing.") &&
                s.find("show") && s.find("done"),
            L"what came out of a damaged archive can be looked at, with a warning");
    s.click("done"), s.advance(0.3);
    r.check(dynamic_cast<ArchiveView*>(s.app->view()) && !s.find("add")->enabled(), L"and leads back to it");
    auto* sound = unfurl(L"D:\\Backups\\quick clean.zip");
    r.check(sound->headline().starts_with(L"Unfurled in ") && sound->label().starts_with(L"Done in ") &&
                sound->label().ends_with(L", extracted to Harbour"),
            L"a sound one is unfurled, and the line under it explains that");
    s.click("done"), s.advance(0.3);
    open_on(s, L"D:\\Backups\\damaged.zip");
    dynamic_cast<ArchiveView&>(*s.app->view()).browse(L"assets/audio/music");
    const auto& tracks = list().rows();
    const auto bad = std::ranges::find_if(
        tracks, [&](NodeId id) { return s.app->session->model->node(id).name() == L"04 Fog signal.flac"; });
    std::error_code ignored;
    const auto temporary = fs::temp_directory_path(ignored) / L"Furl";
    const bool had = fs::exists(temporary, ignored);
    s.app->open_entry(*bad);
    s.wait_for([&] { return s.app->ui.modal() && !s.app->job(); });
    if (!had) fs::remove_all(temporary, ignored);
    r.check(s.app->ui.top()->label() == L"The file could not be opened" &&
                s.app->ui.top()->value().contains(L"04 Fog signal.flac"),
            L"a damaged file is not opened, and the message says which");
    s.key(VK_ESCAPE);

    // Info
    const auto info_has = [&](const wchar_t* path, std::initializer_list<std::wstring_view> yes,
                              std::initializer_list<std::wstring_view> no) {
        open_on(s, path);
        s.click("info"), s.advance(0.3);
        const auto text = s.find("facts")->label();
        s.key(VK_ESCAPE), s.advance(0.3);
        const auto in = [&](std::wstring_view part) { return text.contains(part); };
        if (std::ranges::all_of(yes, in) && std::ranges::none_of(no, in)) return true;
        r.note(text);
        return false;
    };
    r.check(info_has(L"D:\\Backups\\Harbour.furl",
                     {L"Format: Furl, version 1, ", L"Level: Balanced", L"Created: ", L"Duplicates: ",
                      L"How it was packed"},
                     {}) &&
                info_has(L"D:\\Backups\\Harbour.rar", {L"Format: RAR 5, can only be read"},
                         {L"Level: ", L"Created: ", L"Duplicates: ", L"version", L"How it was packed"}) &&
                info_has(L"D:\\Backups\\Harbour.zip", {L"Format: ZIP", L"Comment: ", L"How it was packed"},
                         {L"can only be read", L"Level: "}),
            L"the info dialog leaves out what an archive does not have");

    // Errors and passwords
    open_on(s, L"D:\\Backups\\strange.rar");
    const auto* dialog = s.app->ui.top();
    r.check(dialog && dialog->label() == L"strange.rar could not be opened" &&
                dialog->value() == L"This archive uses a method that Furl does not support.",
            L"something that nobody can read is explained");
    s.key(VK_ESCAPE);
    s.app->open_archive(L"D:\\Backups\\locked.zip");
    s.wait_for([&] { return s.app->ui.modal(); });
    s.type(L"furl"), s.key(VK_RETURN);
    s.wait_for([&] { return s.app->session->path.filename() == L"locked.zip" && s.app->session->model; });
    s.advance(0.3);
    r.check(facts().ends_with(L", protected"), L"a ZIP archive with a password opens with it");

    for (const auto* path : {L"D:\\x\\a.txt", L"D:\\x\\b.zip"}) {
        s.app->show_home(), s.app->drop({path, L"D:\\x\\c.zip"});
        r.check(dynamic_cast<CreateView*>(s.app->view()) && s.app->draft->items.size() == 2,
                std::format(L"{} and an archive go into a new one", fs::path(path).filename().wstring()));
    }
    s.app->show_home(), s.app->drop({L"D:\\x\\Harbour.tar.xz"});
    s.wait_for([&] { return s.app->session && s.app->session->model; });
    r.check(s.app->session && s.app->session->model->info().format == Format::tar_xz,
            L"a single one is opened, whatever its kind");
}

// Buttons and menus have room for their words, in the narrowest window and at every scale.
[[maybe_unused]] void test_labels(Report& r) {
    r.section(L"Labels");
    for (const float scale : {1.f, 1.25f, 1.5f, 1.75f, 2.f}) {
        Stage s({.scale = scale, .size = {760, 520}});
        std::set<std::wstring> seen, cut;
        const auto look = [&] {
            s.app->ui.layout_now();
            const Rect window{0, 0, 760, 520};
            const auto fits = [&](const std::wstring& text, const Rect& box, float wanted) {
                seen.insert(text);
                if (wanted > box.w + 0.5f || box.x < 0 || box.right() > window.w) cut.insert(text);
            };
            const std::function<void(Widget*)> walk = [&](Widget* w) {
                if (!w->visible()) return;
                if (auto* b = dynamic_cast<Button*>(w); b && !b->text().empty())
                    fits(b->text(), b->rect(), b->measure(0).w);
                if (const auto* menu = dynamic_cast<Menu*>(w))
                    for (std::size_t i = 0; i < menu->items().second; ++i)
                        fits(menu->item(i).name, menu->item(i).rect, 0);
                for (const auto& child : w->children()) walk(child.get());
            };
            walk(s.app->view()), walk(s.app->ui.frame());
            if (auto* top = s.app->ui.top()) walk(top);
        };
        const auto job = [&](const std::function<void()>& start) {
            start(), look();
            s.wait_for([&] {
                const auto* v = dynamic_cast<JobView*>(s.app->view());
                return v && v->finished();
            });
            look();
        };
        s.app->show_home(), look();
        s.app->show_create();
        dynamic_cast<CreateView&>(*s.app->view()).add_ready(L"D:\\x\\Harbour", true, {});
        s.app->draft->folder = L"C:\\", s.app->draft->name_typed = true;
        for (const auto* name : {L"quick clean", L"quick clean.tar.bz2"})
            s.focus("name"), s.key('A', {.ctrl = true}), s.type(name), look();
        s.click("format"), look(), s.key(VK_ESCAPE);
        job([&] { dynamic_cast<CreateView&>(*s.app->view()).create(); });
        for (const auto* path : {L"D:\\Backups\\quick clean.zip", L"D:\\Backups\\quick clean torn.zip"}) {
            open_on(s, path), look();
            s.focus("files"), s.key('A', {.ctrl = true});
            const Rect button = s.find("extract")->rect();
            s.click_at({button.right() - 12, button.centre().y}), look(), s.key(VK_ESCAPE);
            job([&] { s.app->extract_into({}, {}, L"D:\\Nowhere", L"x"); });
        }
        s.app->show_home(), s.app->show_settings(), look();
        s.updates->tell(PretendUpdates::news()), s.advance(0.3), look();
        // By keyboard, which scrolls to it first.
        s.focus("get-update"), s.key(VK_RETURN), s.advance(0.3), look();
        s.click("update-now"), s.advance(0.3), look();
        s.updates->tell(UpdateStatus::Stage::failed), s.advance(0.3), look();
        s.key(VK_ESCAPE), s.advance(0.3), s.updates->from_installer = false;
        s.focus("get-update"), s.key(VK_RETURN), s.advance(0.3), look();
        std::wstring list;
        for (const auto& text : cut) list += L" \"" + text + L"\"";
        if (!list.empty()) r.note(L"cut off:" + list);
        const bool all = std::ranges::all_of(
            std::array{L"Furl files", L"Furl", L"Unfurl", L"Unfurl 16 selected to \"quick clean\\\"",
                       L"Show in folder", L"TAR.BZ2", L"Check for updates", L"Update", L"Update now",
                       L"Later", L"Cancel", L"Try again", L"Open download page"},
            [&](const wchar_t* text) { return seen.contains(text); });
        r.check(cut.empty() && all,
                std::format(L"{} labels fit at {:.0f} %", seen.size(), static_cast<double>(scale) * 100));
    }
}

// The three Explorer switches in the settings.
[[maybe_unused]] void test_explorer_switches(Report& r) {
    r.section(L"Explorer switches");
    auto registry = used_registry();
    const auto before = registry.keys;
    const auto zip_offered = [&] { return registry.exists(L"Furl.OtherArchive"); };
    const auto zip_extracts = [&] {
        return registry.exists(L"SystemFileAssociations\\.zip\\shell\\Furl.Extract1Here");
    };
    Settings left;
    {
        Stage s({});
        s.host.registry = &registry;
        s.app->show_settings(), s.advance(0.4);
        const auto on = [&](const char* tag) { return s.find(tag)->checked() == 1; };
        const auto* others = s.find("explorer-others");
        r.check(!others->enabled() && !on("explorer-others") && !on("explorer-menu") &&
                    !on("explorer-open") && others->tooltip() == L"Turn on one of the two above first",
                L"all are off, and the third one waits for one of the first two");
        s.click("explorer-menu");
        r.check(on("explorer-menu") && others->enabled() && !zip_extracts(),
                L"which it does not follow by itself");
        s.focus("explorer-others"), s.key(VK_SPACE);
        r.check(on("explorer-others") && zip_extracts() && !zip_offered(),
                L"it adds to the one that is on, by keyboard too");
        s.click("explorer-open");
        r.check(zip_offered() && zip_extracts() && registry.read(L".zip", L"") == L"CompressedFolder",
                L"and to the other one once that is on");
        s.click("explorer-menu");
        r.check(zip_offered() && !zip_extracts() && others->enabled(), L"and goes with it again");
        s.click("explorer-open");
        r.check(registry.keys == before && !others->enabled() && on("explorer-others"),
                L"with both off nothing is left, but it remembers its position");
        s.click("explorer-open");
        left = Settings::from_json(s.app->settings.to_json());
    }
    {
        Stage s({});
        s.host.registry = &registry;
        s.app->settings.explorer = left.explorer;
        s.app->show_settings(), s.advance(0.4);
        r.check(s.find("explorer-open")->checked() == 1 && s.find("explorer-others")->checked() == 1 &&
                    s.find("explorer-menu")->checked() == 0,
                L"the next start shows them as they were left");
        registry.erase(L".7z\\OpenWithProgids", L"Furl.OtherArchive");
        s.key(VK_ESCAPE), s.advance(0.3), s.app->show_settings(), s.advance(0.4);
        r.check(s.find("explorer-open")->checked() == 1 && s.find("explorer-others")->checked() == 0,
                L"what somebody else took out shows as off");
        s.click("explorer-others");
        r.check(registry.read(L".7z\\OpenWithProgids", L"Furl.OtherArchive").has_value(),
                L"and can be repaired");
        s.click("explorer-open");
        r.check(registry.keys == before, L"without leaving anything behind in the end");
        std::wstring said;
        s.app->ui.on_message = [&](const std::wstring& message) { said = message; };
        registry.refuses_after = 3;
        s.click("explorer-menu");
        r.check(s.find("explorer-menu")->checked() == 0 && registry.keys == before &&
                    said == L"Windows did not allow that change.",
                L"a refusal is reported and turns the switch back");
    }
}

// New versions of Furl, from the first look to the installer. Nothing of it leaves this process.
[[maybe_unused]] void test_updates(Report& r) {
    r.section(L"Updates");
    using enum UpdateStatus::Stage;
    const auto words = [](Stage& s, const char* tag) { return dynamic_cast<Button&>(*s.find(tag)).text(); };
    const auto line = [](Stage& s) { return s.find("update-progress")->label(); };
    const auto shows = [](Stage& s, const char* tag) { return s.find(tag)->visible(); };
    {
        Stage s({});
        s.app->show_home(), s.app->look_for_updates(), s.advance(2);
        const bool early = s.updates->checks > 0;
        s.advance(4);
        r.check(!early && s.updates->checks == 1 && s.app->settings.updates_checked > 0,
                L"Furl looks a few seconds after the start, and remembers when");
        s.updates->tell(current), s.advance(0.1);
        s.app->look_for_updates(), s.advance(6);
        r.check(s.updates->checks == 1 && !shows(s, "update") && !s.app->ui.modal(),
                L"not again on the same day, and it keeps quiet when there is nothing");
    }
    {
        Stage off({}), task({}), late({});
        off.app->settings.look_for_updates = false, task.app->one_task = true;
        for (auto* s : {&off, &task, &late}) s->app->show_home(), s->app->look_for_updates(), s->advance(1);
        late.app->settings.look_for_updates = false;
        for (auto* s : {&off, &task, &late}) s->advance(6);
        r.check(off.updates->checks + task.updates->checks + late.updates->checks == 0,
                L"never when that is switched off, nor in a window that does a single task");
    }
    {
        Stage s({});
        s.app->show_home(), s.focus("open");
        const auto* focus = s.app->ui.focused();
        s.updates->tell(PretendUpdates::news()), s.advance(0.3);
        const auto order = s.app->ui.tab_order();
        r.check(shows(s, "update") && s.find("update")->tooltip() == L"Furl 1.1.0 is available" &&
                    std::ranges::contains(order, s.find("update")) && s.app->ui.focused() == focus &&
                    !s.app->ui.modal(),
                L"a new version is a button in the title bar, and nothing else happens");
        s.focus("update"), s.key(VK_RETURN), s.advance(0.4);
        r.check(words(s, "update-now") == L"Update now" && words(s, "update-later") == L"Later" &&
                    s.app->ui.focused() == s.find("update-now") &&
                    line(s) == L"Furl closes for a moment and opens again.",
                L"it opens the sheet, which says beforehand that Furl will close");
        s.key(VK_RETURN), s.advance(0.2);
        r.check(s.updates->downloads == 1 && !shows(s, "update-now") &&
                    words(s, "update-later") == L"Cancel" && s.app->ui.focused() == s.find("update-later"),
                L"Enter starts the download, which can be cancelled");
        s.updates->tell(downloading, 0.42), s.advance(0.1);
        r.check(s.find("update-progress")->value() == L"42%", L"the sheet shows how far it is");
        s.key(VK_ESCAPE), s.advance(0.3);
        r.check(s.updates->cancels == 1 && s.app->ui.modal() && words(s, "update-now") == L"Update now" &&
                    s.find("update-now")->enabled(),
                L"Escape cancels it and leaves the sheet open");

        s.click("update-now"), s.advance(0.1), s.updates->deaf = true;
        s.click("update-later"), s.advance(0.3);
        const bool waits = !s.find("update-now")->enabled() && line(s) == L"Stopping the download...";
        s.updates->tell(available), s.advance(0.1);
        r.check(waits && s.find("update-now")->enabled() && s.updates->installs == 0,
                L"until the download has really stopped there is no new one");
        const int asked = s.updates->downloads;
        s.click("update-now"), s.advance(0.3);
        r.check(s.updates->downloads == asked + 1 && words(s, "update-now") == L"Update now" &&
                    !s.app->updating(),
                L"a download that does not begin is not waited for");
        s.updates->deaf = false;

        s.click("update-now"), s.advance(0.1);
        s.updates->tell(failed, 0, L"The connection was interrupted."), s.advance(0.3);
        r.check(words(s, "update-now") == L"Try again" && line(s) == L"The connection was interrupted." &&
                    s.app->ui.focused() == s.find("update-now"),
                L"a failure is told in the sheet, together with a way to try again");
        s.click("update-later"), s.advance(0.4);
        r.check(!s.app->ui.modal() && shows(s, "update"), L"after which the button is still there");
        s.app->show_settings(), s.advance(0.4);
        r.check(shows(s, "get-update") && !shows(s, "check-updates") &&
                    s.find("update-state")->label() == L"Furl 1.1.0 is available",
                L"and the settings offer the version as well");
        s.click("get-update"), s.advance(0.4);
        s.updates->starts = false, s.click("update-now"), s.advance(0.1);
        s.updates->tell(ready, 1), s.advance(0.3);
        r.check(s.updates->installs == 1 && !s.host.closed && words(s, "update-now") == L"Try again" &&
                    line(s) == L"Windows did not start the installer. Try again.",
                L"an installer that does not start is told in the same way, and Furl stays open");

        s.updates->starts = true, s.host.others = true, s.click("update-now"), s.advance(0.1);
        s.updates->tell(ready, 1), s.advance(0.3);
        const int loaded = s.updates->downloads;
        r.check(s.updates->installs == 1 && !s.host.closed && line(s).starts_with(L"Another Furl window"),
                L"nothing is installed while another window is in the middle of a job");
        s.click("update-later"), s.advance(0.4), s.click("get-update"), s.advance(0.4);
        r.check(words(s, "update-now") == L"Update now",
                L"which is forgotten when the sheet is opened again");
        s.host.others = false, s.click("update-now"), s.advance(0.3);
        r.check(s.updates->installs == 2 && s.updates->downloads == loaded && s.host.closed,
                L"afterwards it needs no second download, and Furl closes without a question");
    }
    {
        // More to read than fits: the keys that move through text move it, whichever button has the focus.
        Stage s({.size = {760, 520}});
        auto news = PretendUpdates::news();
        for (std::uint32_t i = 1; i < 9; ++i)
            news.notes.push_back({Version{{1, 0, 9 - i, 0}}, {L"One thing.", L"Another thing."}});
        s.app->show_home(), s.updates->tell(std::move(news)), s.advance(0.2);
        s.click("update"), s.advance(0.4);
        const auto top = [&] {
            const std::function<const Widget*(const Widget*)> look = [&](const Widget* w) -> const Widget* {
                if (w->role() == Role::list) return w;
                for (const auto& child : w->children())
                    if (const auto* found = look(child.get())) return found;
                return nullptr;
            };
            s.app->ui.layout_now();
            return look(s.app->ui.top())->rect().y;
        };
        const float start = top();
        s.key(VK_DOWN), s.advance(0.5);
        const float down = top();
        s.key(VK_NEXT), s.advance(0.5);
        const float page = top();
        s.key(VK_PRIOR), s.advance(0.5), s.key(VK_UP), s.advance(0.5);
        r.check(down < start && page < down - 100 && std::abs(top() - start) < 1 && s.updates->downloads == 0,
                L"long notes can be read with the arrow and page keys");
    }
    {
        // There is a newer number, but it is not what it should be. The sentence is all there is to see.
        Stage s({});
        auto doubtful = PretendUpdates::news(failed);
        doubtful.message = L"Furl 1.1.0 is there, but its signature is not right. Do not install it.";
        s.app->show_home(), s.app->show_settings(), s.advance(0.4);
        s.focus("check-updates"), s.key(VK_RETURN), s.advance(0.1);
        r.check(s.updates->checks == 1 && s.find("update-state")->label() == L"Checking..." &&
                    s.app->ui.focused() == s.find("check-updates"),
                L"the button in the settings looks at once and keeps the focus");
        s.key(VK_RETURN), s.advance(0.1);
        r.check(s.updates->checks == 1, L"one look at a time");
        s.updates->tell(doubtful), s.advance(0.2);
        r.check(!shows(s, "update") && !shows(s, "get-update") && shows(s, "check-updates") &&
                    s.find("update-state")->label() == doubtful.message,
                L"a version that is not signed is never offered");
        s.updates->tell(current), s.advance(0.2);
        r.check(s.find("update-state")->label() == L"Furl is up to date" && shows(s, "check-updates"),
                L"Furl is up to date");
        s.updates->tell(PretendUpdates::news()), s.advance(0.2);
        r.check(shows(s, "get-update") && !shows(s, "check-updates") &&
                    s.app->ui.focused() == s.find("get-update"),
                L"with a new version the button becomes Update, and still has the focus");
        s.click("look-for-updates");
        r.check(!s.app->settings.look_for_updates, L"looking at every start can be switched off");
    }
    {
        Stage s({});
        s.updates->from_installer = false;
        s.app->show_home(), s.updates->tell(PretendUpdates::news()), s.advance(0.2);
        s.click("update"), s.advance(0.4);
        const bool told = line(s).starts_with(L"This copy was not put here by the installer");
        const bool offered = words(s, "update-now") == L"Open download page";
        s.click("update-now"), s.advance(0.4);
        r.check(told && offered && s.host.page == s.updates->page() && !s.app->ui.modal() &&
                    s.updates->downloads == 0,
                L"a copy that cannot replace itself opens the download page instead");
    }
    {
        Stage s({});
        s.updates->tell(PretendUpdates::news()), s.app->show_create();
        dynamic_cast<CreateView&>(*s.app->view()).add_ready(L"D:\\x\\Harbour", true, {});
        s.app->draft->folder = L"C:\\", s.app->draft->name = L"Harbour clean",
        s.app->draft->name_typed = true;
        dynamic_cast<CreateView&>(*s.app->view()).create(), s.advance(0.3);
        const bool busy = s.host.busy;
        s.click("update"), s.advance(0.4);
        const auto* button = s.find("update-now");
        const bool off = !button->enabled() && button->tooltip() == line(s) &&
                         line(s) == L"Wait until Furl has finished what it is doing.";
        s.click("update-now"), s.advance(0.1);
        r.check(s.app->job() && busy && off && s.updates->downloads == 0 && s.app->ui.modal(),
                L"during a job the sheet says why it has to wait");
        s.app->job()->cancel(), s.wait_for([&] { return !s.app->job(); }), s.advance(0.1);
        r.check(button->enabled() && line(s) == L"Furl closes for a moment and opens again." && !s.host.busy,
                L"and goes on by itself when the job is over");
    }
    {
        Stage s({});
        std::wstring said;
        s.app->ui.on_message = [&](const std::wstring& message) { said = message; };
        s.app->run_command_line({L"--updated"}), s.advance(0.3);
        r.check(dynamic_cast<HomeView*>(s.app->view()) &&
                    said == std::format(L"Furl has been updated to {}.", Version::current().text()),
                L"after an update Furl says so");
    }
}

// ---------------------------------------------------------------------------------------------
// With a window
// ---------------------------------------------------------------------------------------------

// The installer of an update closes every window of Furl. One that is in the middle of a job does not let it,
// and the others know. On a thread of its own, because a window that closes ends the messages of its thread.
[[maybe_unused]] void test_two_windows(Report& r, HINSTANCE instance, bool software) {
    r.section(L"Two windows");
    std::thread([&] {
        if (FAILED(OleInitialize(nullptr))) return r.note(L"skipped");
        {
            PretendUpdates* updates = nullptr;
            const auto pretend = [&](std::function<void()> changed) {
                auto made = std::make_unique<PretendUpdates>(std::move(changed));
                updates = made.get();
                return made;
            };
            Window one({.software = software, .test = true, .settings = {}, .updates = pretend}),
                two({.software = software, .test = true, .settings = {}});
            if (r.check(one.create(instance) && two.create(instance), L"both open")) {
                const auto wait = [&](const std::function<bool()>& done, double at_most) {
                    const auto end = Clock::now() + std::chrono::duration<double>(at_most);
                    while (!done() && Clock::now() < end) one.pump(), Sleep(2);
                    return done();
                };
                for (auto* w : {&one, &two}) w->app().run_command_line({}), w->show(SW_SHOWNOACTIVATE);
                const auto asks = [&](LPARAM why) {
                    return SendMessageW(two.handle(), WM_QUERYENDSESSION, 0, why) != 0;
                };
                r.check(!one.others_busy() && asks(ENDSESSION_CLOSEAPP),
                        L"without a job either may be closed");
                two.app().open_archive(L"D:\\Backups\\Harbour clean.furl");
                wait([&] { return two.app().session && two.app().session->model; }, 20);
                two.app().extract_into({}, {}, L"D:\\Nowhere", L"Harbour.furl");
                r.check(two.app().job() && one.others_busy() && !two.others_busy(),
                        L"the first one knows that the second one is busy");
                r.check(!asks(ENDSESSION_CLOSEAPP) && asks(0),
                        L"which refuses an installer then, but not the end of the Windows session");
                updates->tell(PretendUpdates::news(UpdateStatus::Stage::ready));
                wait([&] { return one.app().update_offered(); }, 5);
                one.app().update_now();
                r.check(one.handle() && updates->installs == 0 &&
                            one.app().update_failure().starts_with(L"Another Furl window"),
                        L"so the first one does not even start the installer");
                if (two.app().job()) two.app().job()->cancel();
                wait([&] { return !two.app().job(); }, 20);
                r.check(!one.others_busy() && asks(ENDSESSION_CLOSEAPP), L"until the job is over");
                SendMessageW(two.handle(), WM_ENDSESSION, TRUE, ENDSESSION_CLOSEAPP);
                r.check(!two.handle() && one.handle(), L"and closes when the installer goes ahead");
                one.app().update_now();
                r.check(updates->installs == 1 && !one.handle(),
                        L"an update closes the window that began it");
            }
        }
        OleUninitialize();
    }).join();
}

void Test::basics() {
    r.section(L"Window");
    r.check(GetForegroundWindow() != hwnd() && GetActiveWindow() != hwnd(),
            L"the test window did not take the focus");
    r.check(window.frames() > 0,
            std::format(L"it draws ({})",
                        window.gfx().software() ? L"on the processor" : L"on the graphics card"));
    r.check(view<HomeView>() != nullptr, L"it starts at home");
    RECT client{}, frame{};
    GetClientRect(hwnd(), &client), GetWindowRect(hwnd(), &frame);
    POINT origin{};
    ClientToScreen(hwnd(), &origin);
    r.check(origin.y == frame.top && origin.x > frame.left && client.bottom < frame.bottom - frame.top,
            L"our title bar, Windows' own borders");
    const auto hit = [&](Point p) {
        POINT at{static_cast<int>(p.x * app().ui.scale()), static_cast<int>(p.y * app().ui.scale())};
        ClientToScreen(hwnd(), &at);
        return SendMessageW(hwnd(), WM_NCHITTEST, 0, MAKELPARAM(at.x, at.y));
    };
    const auto centre = [&](std::string_view tag) { return app().ui.find(tag)->rect().centre(); };
    r.check(hit(centre("maximize")) == HTMAXBUTTON && hit(centre("minimize")) == HTMINBUTTON &&
                hit(centre("close")) == HTCLOSE && hit({400, 20}) == HTCAPTION &&
                hit({28, 22}) == HTSYSMENU && hit(centre("settings")) == HTCLIENT && hit({400, 2}) == HTTOP &&
                hit({3, 2}) == HTTOPLEFT && hit({500, 300}) == HTCLIENT,
            L"every part of the title bar means the right thing to Windows (snap layouts, system menu, "
            L"resizing)");
    // Anything Windows takes for the title bar never gets a click.
    updates->tell(PretendUpdates::news()), pause(0.2);
    const Point there = centre("update");
    const bool button = app().ui.find("update")->visible() && hit(there) == HTCLIENT &&
                        hit(centre("settings")) == HTCLIENT && hit({400, 20}) == HTCAPTION;
    updates->tell(UpdateStatus::Stage::current), pause(0.2);
    r.check(button && !app().ui.find("update")->visible() && hit(there) == HTCAPTION,
            L"the update button is a button while it is there, and title bar again afterwards");
    POINT left{frame.left + 2, frame.top + 300};
    r.check(SendMessageW(hwnd(), WM_NCHITTEST, 0, MAKELPARAM(left.x, left.y)) == HTLEFT,
            L"the left border resizes");
    MINMAXINFO limits{};
    SendMessageW(hwnd(), WM_GETMINMAXINFO, 0, reinterpret_cast<LPARAM>(&limits));
    r.check(limits.ptMinTrackSize.x >= 760 && limits.ptMinTrackSize.y >= 520, L"it has a minimum size");
    press_caption("minimize", HTMINBUTTON);
    r.check(until([&] { return IsIconic(hwnd()) != FALSE; }, 3), L"the minimise button minimises");
    ShowWindow(hwnd(), SW_SHOWNOACTIVATE);
    until([&] { return !IsIconic(hwnd()); }, 3), pause(0.3);
    r.check(!IsIconic(hwnd()) && app().ui.size().w > 700, L"and it comes back as it was");
    // Only within this thread: the window in front of the user stays where it is.
    const HWND front = GetForegroundWindow();
    SendMessageW(hwnd(), WM_ACTIVATE, WA_ACTIVE, 0);
    r.check(GetFocus() == hwnd() && GetForegroundWindow() == front,
            L"becoming active brings the keyboard focus");
    SetFocus(nullptr);
    SendMessageW(hwnd(), WM_ACTIVATE, WA_ACTIVE, 0);
}

// Presses a caption button the way the mouse does: down outside the client area, up with the mouse captured.
void Test::press_caption(std::string_view tag, WPARAM code) {
    const Point p = app().ui.find(tag)->rect().centre();
    POINT at{static_cast<int>(p.x * app().ui.scale()), static_cast<int>(p.y * app().ui.scale())};
    ClientToScreen(hwnd(), &at);
    PostMessageW(hwnd(), WM_NCMOUSEMOVE, code, MAKELPARAM(at.x, at.y));
    PostMessageW(hwnd(), WM_NCLBUTTONDOWN, code, MAKELPARAM(at.x, at.y));
    PostMessageW(hwnd(), WM_LBUTTONUP, 0, pixels(p));
    settle();
}

void Test::navigation() {
    r.section(L"Getting around");
    click("create");
    r.check(view<CreateView>() != nullptr, L"Furl files opens the New archive view");
    key(VK_ESCAPE);
    r.check(view<HomeView>() != nullptr, L"Escape goes back home");
    chord('N', {.ctrl = true});
    r.check(view<CreateView>() != nullptr, L"Ctrl+N works too");
    click("back");
    r.check(view<HomeView>() != nullptr, L"so does the back button");
    chord(VK_OEM_COMMA, {.ctrl = true});
    r.check(app().ui.modal(), L"Ctrl+, opens the settings");
    pause(0.3);
    std::set<Widget*> reached;
    for (int i = 0; i < 40; ++i) key(VK_TAB), reached.insert(app().ui.focused());
    r.check(reached.size() >= 7 && !reached.contains(nullptr) &&
                std::ranges::all_of(reached, [&](Widget* w) { return w->within(app().ui.top()); }),
            std::format(L"Tab walks through {} controls and stays in the sheet", reached.size()));
    key(VK_ESCAPE);
    r.check(!app().ui.modal(), L"Escape closes them");

    auto* archive = open(L"D:\\Backups\\Harbour.furl");
    if (!r.check(archive && archive->list().count() > 10, L"an archive opens")) return;
    const auto top_rows = archive->list().count();
    click(row(0), 2);
    r.check(app().session->folder == L"assets", L"a double click enters a folder");
    key(VK_BACK);
    r.check(app().session->folder.empty() && archive->list().count() == top_rows, L"Backspace leaves it");
    r.check(archive->list().selected_count() == 1 && archive->list().selected(0),
            L"and the folder is still selected");
    key(VK_RETURN);
    r.check(app().session->folder == L"assets", L"Enter opens the selected folder");
    chord(VK_LEFT, {.alt = true});
    r.check(app().session->folder.empty(), L"Alt+Left goes back");
    chord(VK_RIGHT, {.alt = true});
    r.check(app().session->folder == L"assets", L"Alt+Right goes forward");
    archive->browse(
        L"tools/asset-pipeline/plugins/texture-compression/vendor/third-party/bc7enc/test-data/"
        L"expected-output");
    r.check(app().session->folder.ends_with(L"expected-output") && archive->list().count() == 62,
            L"deep folders open");
    chord(VK_UP, {.alt = true});
    r.check(app().session->folder.ends_with(L"test-data"), L"Alt+Up goes one up");
    type(L"exp");
    r.check(archive->list().focus_row() != ListBase::kNone &&
                name_at(archive->list().focus_row()) == L"expected-output",
            L"typing jumps to a name");
    archive->browse({});
    r.check(app().settings.recent.size() == 1, L"the archive is in the recent list");
}

void Test::sorting() {
    r.section(L"Sorting");
    auto* archive = open(L"D:\\Backups\\Harbour.furl");
    if (!archive) return;
    archive->browse(L"src/core");
    const auto& model = *app().session->model;
    const auto ordered = [&](auto key, bool descending) {
        const auto& rows = archive->list().rows();
        for (std::size_t i = 1; i < rows.size(); ++i) {
            const auto &a = model.node(rows[i - 1]), &b = model.node(rows[i]);
            if (a.folder != b.folder) {
                if (b.folder) return false;
                continue;
            }
            if (descending ? key(a) < key(b) : key(a) > key(b)) return false;
        }
        return rows.size() > 10;
    };
    const auto header = [&](Column column) {
        const Rect rect = archive->list().rect();
        const auto widths = archive->list().widths();
        // Right of the name, which takes what the others leave.
        float x = rect.right() - 16;
        for (int i = 4; i >= static_cast<int>(column) - 1 && i >= 0; --i)
            x -= widths[static_cast<std::size_t>(i)];
        click({(column == Column::name ? rect.x + 60 : x + 30), rect.y + 15});
    };
    header(Column::size);
    r.check(ordered([](const Node& n) { return n.size; }, true), L"a click on Size puts the largest first");
    header(Column::size);
    r.check(ordered([](const Node& n) { return n.size; }, false), L"another one the smallest");
    header(Column::modified);
    r.check(ordered([](const Node& n) { return n.modified; }, true), L"Modified puts the newest first");
    header(Column::packed), header(Column::saved), header(Column::type);
    r.check(archive->list().sort().column == Column::type && archive->list().count() > 10,
            L"the other columns sort");
    header(Column::name);
    bool names = true;
    for (std::size_t i = 1; i < archive->list().count(); ++i)
        if (model.node(archive->list().rows()[i]).folder == model.node(archive->list().rows()[i - 1]).folder)
            names &= compare_names(name_at(i - 1), name_at(i)) < 0;
    r.check(names, L"Name sorts by name, folders first");
}

void Test::searching() {
    r.section(L"Searching");
    auto* archive = open(L"D:\\Backups\\Harbour.furl");
    if (!archive) return;
    chord('F', {.ctrl = true});
    r.check(app().ui.focused() == &archive->search_field(), L"Ctrl+F goes to the search field");
    type(L"light");
    const auto& model = *app().session->model;
    r.check(archive->list().count() > 10 && std::ranges::all_of(archive->list().rows(),
                                                                [&](NodeId id) {
                                                                    return Query(L"light").matches(
                                                                        model.node(id).path,
                                                                        model.node(id).name_at);
                                                                }),
            std::format(L"typing filters the whole archive ({} found)", archive->list().count()));
    const auto some = archive->list().count();
    type(L"h");
    r.check(archive->list().count() <= some && archive->list().count() > 0, L"more letters find less");
    key(VK_DOWN);
    r.check(app().ui.focused() == &archive->list() && archive->list().selected_count() == 1,
            L"the arrow key moves on to the results");
    archive->search_field().set_text(L"");
    archive->search(L"*.wav");
    r.check(archive->list().count() > 50, L"patterns work");
    archive->search(L"no such thing");
    r.check(archive->list().count() == 0, L"nothing found is an empty list");
    archive->search_field().set_text(L"no such thing");
    key(VK_ESCAPE);
    r.check(archive->list().count() > 10 && app().session->query.empty() && view<ArchiveView>(),
            L"Escape ends the search and stays in the archive");
}

void Test::selecting() {
    r.section(L"Selecting");
    auto* archive = open(L"D:\\Backups\\Harbour.furl");
    if (!archive) return;
    archive->browse(L"assets/audio/effects");
    pause(0.1);
    auto& list = archive->list();
    click(row(1));
    r.check(list.selected_count() == 1 && list.selected(1), L"a click selects one");
    chord(VK_DOWN, {.shift = true}), chord(VK_DOWN, {.shift = true});
    r.check(list.selected_count() == 3, L"Shift+Down extends");
    chord('A', {.ctrl = true});
    r.check(list.selected_count() == list.count(), L"Ctrl+A selects everything");
    const Rect area = list.rect();
    const Point from{area.x + 700, row(2).y}, to{area.x + 400, row(6).y};
    PostMessageW(hwnd(), WM_LBUTTONDOWN, MK_LBUTTON, pixels(from));
    for (int i = 1; i <= 8; ++i)
        PostMessageW(hwnd(), WM_MOUSEMOVE, MK_LBUTTON,
                     pixels({from.x + (to.x - from.x) * static_cast<float>(i) / 8,
                             from.y + (to.y - from.y) * static_cast<float>(i) / 8}));
    PostMessageW(hwnd(), WM_LBUTTONUP, 0, pixels(to));
    settle();
    r.check(list.selected_count() == 5 && list.selected(2) && list.selected(6),
            L"a rubber band selects what it touches");
    PostMessageW(hwnd(), WM_RBUTTONDOWN, MK_RBUTTON, pixels(row(4)));
    PostMessageW(hwnd(), WM_RBUTTONUP, 0, pixels(row(4)));
    settle();
    r.check(app().ui.modal() && list.selected_count() == 5,
            L"a right click opens the menu and keeps the selection");
    key(VK_ESCAPE);
    settle();
    for (int i = 0; i < 3; ++i) PostMessageW(hwnd(), WM_MOUSEWHEEL, MAKEWPARAM(0, -WHEEL_DELTA), 0);
    settle(), pause(0.6);
    r.check(list.scroll_offset() > 200,
            L"the wheel scrolls what has the focus when the pointer is not over the window");
    list.scroll_to(0, true);
    POINT over{static_cast<int>(400 * app().ui.scale()), static_cast<int>(400 * app().ui.scale())};
    ClientToScreen(hwnd(), &over);
    for (int i = 0; i < 10; ++i)
        PostMessageW(hwnd(), WM_MOUSEWHEEL, MAKEWPARAM(0, -WHEEL_DELTA), MAKELPARAM(over.x, over.y));
    settle(), pause(0.8);
    r.check(list.scroll_offset() > 800,
            std::format(L"and scrolls when it is over the list ({:.0f})", list.scroll_offset()));
}

void Test::creating() {
    r.section(L"Creating");
    app().show_home();
    pause(0.3);
    app().show_create();
    auto* create = view<CreateView>();
    if (!r.check(create != nullptr, L"the New archive view opens")) return;
    r.check(!app().ui.find("create")->enabled(), L"nothing to pack yet, so the button is off");
    // This program's own folder: real files to look at, none of them touched.
    const fs::path here = fs::path([] {
                              std::wstring p(1024, 0);
                              p.resize(GetModuleFileNameW(nullptr, p.data(), 1024));
                              return p;
                          }())
                              .parent_path();
    create->add_paths({here, here / L"FurlApp.exe"});
    until(
        [&] {
            return app().draft->items.size() == 2 && app().draft->items[0].counted &&
                   app().draft->items[1].counted;
        },
        20);
    r.check(app().draft->items[0].folder && app().draft->items[0].totals.files > 0 &&
                app().draft->items[1].totals.bytes > 100'000,
            L"files and folders are counted in the background");
    create->add_paths({here});
    r.check(app().draft->items.size() == 2, L"the same folder twice counts once");
    app().ui.focus(app().ui.find("protect"), true);
    key(VK_SPACE);
    auto* secret = dynamic_cast<TextField*>(app().ui.find("password"));
    r.check(secret && app().ui.focused() == secret && secret->text().empty(),
            L"Space turns protection on and leaves no space in the password");
    type(L"Slack water"), key(VK_TAB), type(L"Slack water");
    if (!r.check(app().draft->password == L"Slack water" && app().draft->repeated == L"Slack water",
                 L"both fields can be typed into")) {
        const auto* w = app().ui.focused();
        r.note(std::format(L"\"{}\" and \"{}\", focus on {}", app().draft->password, app().draft->repeated,
                           w ? from_utf8(w->tag()) : L"nothing"));
    }
    app().draft->folder = here;
    app().draft->name = L"clean";
    click("create");
    if (!r.check(view<JobView>() && app().job(), L"Create starts a job")) {
        r.note(std::format(L"view: {}, job {}, modal {}, headline {}",
                           view<CreateView>()    ? L"create"
                           : view<JobView>()     ? L"job"
                           : view<ArchiveView>() ? L"archive"
                                                 : L"home",
                           app().job() != nullptr, app().ui.modal(),
                           view<JobView>() ? view<JobView>()->headline() : L"-"));
        return;
    }
    double seen = 0;
    until([&] { return !app().job() || (seen = std::max(seen, 0.0), app().job()->cancelled()); }, 1.0);
    click("cancel");
    until([&] { return !app().job(); }, 5);
    r.check(view<CreateView>() && app().draft && app().draft->items.size() == 2,
            L"Cancel stops it and brings everything back");
    app().draft->name = L"quick clean";
    app().draft->folder = here;
    view<CreateView>()->create();
    const auto start = Clock::now();
    until([&] { return view<JobView>() && view<JobView>()->finished(); }, 10);
    const double took = std::chrono::duration<double>(Clock::now() - start).count();
    r.check(view<JobView>() && view<JobView>()->headline().starts_with(L"Furled in"),
            std::format(L"a quick one is done, and says so after {:.2f} s", took));
    r.check(took < 1.5, L"without waiting for the animation");
    pause(0.6);
    app().draft->name = L"full";
    r.check(app().settings.recent.front().path.filename() == L"quick clean.furl",
            L"the new archive is remembered");
    click("done");
    r.check(view<HomeView>() != nullptr, L"Done goes home");

    app().show_create();
    view<CreateView>()->add_paths({here / L"FurlApp.exe"});
    app().draft->name = L"full", app().draft->name_typed = true, app().draft->folder = here;
    view<CreateView>()->create();
    until([&] { return view<JobView>() && view<JobView>()->finished(); }, 5);
    r.check(view<JobView>() && view<JobView>()->headline() == L"The archive was not created",
            L"a full disk is reported");
    click("done");
    r.check(view<CreateView>() && !app().draft->items.empty(), L"and leads back to the form");
}

void Test::extracting() {
    r.section(L"Extracting and testing");
    auto* archive = open(L"D:\\Backups\\Harbour.furl");
    if (!archive) return;
    app().extract_into({}, {}, L"D:\\Nowhere", L"Harbour.furl");
    r.check(view<JobView>() && app().job(), L"the job view shows");
    double cost = 0;
    int counted = 0;
    const auto measure_from = Clock::now();
    const bool asked = until(
        [&] {
            if (Clock::now() - measure_from > std::chrono::milliseconds(300))
                cost += window.last_frame_seconds(), ++counted;
            return app().ui.modal();
        },
        6);
    if (counted) r.note(std::format(L"a frame of the job view takes {:.2f} ms", cost / counted * 1000));
    r.check(asked && app().ui.find("both"), L"an existing file brings up the question");
    click("rest"), click("both");
    r.check(until([&] { return !app().job(); }, 10) && !app().ui.modal(), L"one answer does for the rest");
    r.check(view<JobView>() && view<JobView>()->headline().starts_with(L"Unfurled in"), L"and it finishes");
    pause(0.8);
    click("done");
    r.check(view<ArchiveView>() != nullptr, L"Done returns to the archive");
    pause(0.3);

    app().extract_into({}, {}, L"D:\\Nowhere", L"Harbour.furl");
    until([&] { return app().ui.modal(); }, 6);
    app().job()->cancel();
    r.check(until([&] { return !app().job(); }, 3), L"cancelling works while a question is open");
    pause(0.3);
    r.check(view<ArchiveView>() != nullptr && !app().ui.modal(),
            L"closes the question, and returns to the archive");

    app().test_archive();
    until([&] { return view<JobView>() && view<JobView>()->finished(); }, 10);
    r.check(view<JobView>() && view<JobView>()->headline() == L"No problems found",
            L"a good archive passes its test");
    pause(0.3), click("done");
    open(L"D:\\Backups\\quick damaged.furl");
    app().test_archive();
    until([&] { return view<JobView>() && view<JobView>()->finished(); }, 10);
    r.check(view<JobView>() && view<JobView>()->headline() == L"This archive is damaged",
            L"a damaged one does not");
    app().show_home();
    pause(0.3);
}

void Test::changing(const wchar_t* path) {
    r.section(std::format(L"Adding and deleting: {}", fs::path(path).filename().wstring()));
    auto* archive = open(path);
    if (!archive) return;
    const auto files = app().session->model->info().files;
    archive->browse(L"docs");
    pause(0.1);
    app().add_to_archive({L"D:\\x\\Brand new.txt"});
    until(
        [&] {
            return !app().job() && app().session->model && app().session->model->attached() &&
                   app().session->model->info().files == files + 1;
        },
        8);
    pause(0.2);
    archive = view<ArchiveView>();
    r.check(archive && app().session->model->info().files == files + 1 && app().session->folder == L"docs",
            L"a file is added to the folder on screen");
    const auto& rows = archive->list().rows();
    const auto at = std::ranges::find_if(
        rows, [&](NodeId id) { return app().session->model->node(id).name() == L"Brand new.txt"; });
    if (!r.check(at != rows.end() && archive->list().selected(static_cast<std::size_t>(at - rows.begin())),
                 L"and is selected there"))
        return;
    key(VK_DELETE);
    r.check(app().ui.modal(), L"Delete asks first");
    pause(0.3);
    key(VK_RETURN);
    until(
        [&] {
            return !app().job() && app().session->model && app().session->model->attached() &&
                   app().session->model->info().files == files;
        },
        8);
    r.check(app().session->model->info().files == files && view<ArchiveView>(),
            L"then deletes, and the view stays");
    pause(0.2);
    app().add_to_archive({L"D:\\x\\Outlook.pst"});
    until([&] { return !app().job() && app().session->model->attached() && app().ui.modal(); }, 8);
    r.check(app().session->model->info().files == files && app().ui.top() &&
                app().ui.top()->label() == L"1 file was not added" &&
                app().ui.top()->value().starts_with(L"Outlook.pst is open in another program."),
            L"a file that cannot be read is not said to be added");
    key(VK_ESCAPE), pause(0.2);
}

void Test::passwords() {
    r.section(L"Passwords and errors");
    app().show_home();
    pause(0.3);
    app().open_archive(L"D:\\Backups\\locked.furl");
    until([&] { return app().ui.modal(); }, 5);
    r.check(app().ui.find("password") && app().ui.focused() == app().ui.find("password"),
            L"a protected archive asks for its password");
    type(L"wrong"), key(VK_RETURN);
    until(
        [&] {
            return app().ui.modal() && app().ui.find("password") &&
                   static_cast<TextField*>(app().ui.find("password"))->text().empty();
        },
        5);
    r.check(app().ui.modal(), L"a wrong one asks again");
    type(L"furl"), key(VK_RETURN);
    until([&] { return view<ArchiveView>() && app().session && app().session->model; }, 5);
    r.check(view<ArchiveView>() && !app().ui.modal(), L"the right one opens it");
    app().open_archive(L"D:\\Backups\\locked.zip");
    until([&] { return app().ui.modal(); }, 5);
    type(L"furl"), key(VK_RETURN);
    until([&] { return app().session && app().session->path.extension() == L".zip" && app().session->model; },
          5);
    r.check(view<ArchiveView>() && !app().ui.modal() && app().session->model->info().encrypted,
            L"so does the one of a ZIP archive");
    app().open_archive(L"D:\\Backups\\broken.furl");
    until([&] { return app().ui.modal(); }, 5);
    r.check(app().ui.modal() && view<ArchiveView>(),
            L"a broken archive gives an error and leaves the open one alone");
    key(VK_RETURN);
    r.check(!app().ui.modal(), L"Enter closes the message");
    app().open_archive(L"D:\\Backups\\empty.furl");
    until(
        [&] {
            return app().session && app().session->path.filename() == L"empty.furl" && app().session->model;
        },
        5);
    pause(0.3);
    r.check(view<ArchiveView>() && view<ArchiveView>()->list().count() == 0 &&
                !app().ui.find("extract")->enabled(),
            L"an empty archive opens, with nothing to extract");
}

void Test::dragging() {
    r.section(L"Drag and drop");
    app().show_home();
    pause(0.3);
    std::vector<fs::path> dropped;
    int left = 0;
    DropTarget::Calls calls;
    calls.enter = [&](std::vector<fs::path> f) { return app().drag_over(std::move(f)); };
    calls.leave = [&] { ++left, app().drag_leave(); };
    calls.drop = [&](std::vector<fs::path> f) { dropped = f, app().drop(std::move(f)); };
    ComPtr<DropTarget> target;
    target.Attach(new DropTarget(hwnd(), std::move(calls)));
    ComPtr<IDataObject> files;
    files.Attach(new PretendFiles({L"D:\\x\\Harbour.furl"}));
    DWORD effect = DROPEFFECT_COPY;
    target->DragEnter(files.Get(), 0, {0, 0}, &effect);
    pause(0.3);
    r.check(effect == DROPEFFECT_COPY, L"files may be dropped on the start page");
    target->DragLeave();
    r.check(left == 1, L"and taken away again");
    target->DragEnter(files.Get(), 0, {0, 0}, &effect);
    target->Drop(files.Get(), 0, {0, 0}, &effect);
    until([&] { return view<ArchiveView>() && app().session && app().session->model; }, 5);
    r.check(dropped.size() == 1 && view<ArchiveView>(), L"dropping an archive opens it");

    // Onto an archive that can only be read: the pointer says no, and nothing happens.
    if (open(L"D:\\Backups\\Harbour.rar")) {
        dropped.clear(), effect = DROPEFFECT_COPY;
        target->DragEnter(files.Get(), 0, {0, 0}, &effect);
        const auto over = effect;
        effect = DROPEFFECT_COPY;
        target->Drop(files.Get(), 0, {0, 0}, &effect);
        pause(0.2);
        r.check(over == DROPEFFECT_NONE && effect == DROPEFFECT_NONE && dropped.empty() && !app().job(),
                L"nothing can be dropped on an archive that can only be read");
    }

    // Onto a folder in the list: the files go in there, not into the folder on screen.
    if (auto* archive = open(L"D:\\Backups\\quick drops.furl")) {
        const auto had = app().session->model->info().files;
        app().drag_over({L"D:\\x\\Dropped.txt"});
        std::size_t folder = 0;
        while (folder + 1 < archive->list().count() && name_at(folder) != L"docs") ++folder;
        app().drag_move(row(folder));
        app().drop({L"D:\\x\\Dropped.txt"});
        until(
            [&] {
                return !app().job() && app().session->model->attached() &&
                       app().session->model->info().files == had + 1;
            },
            8);
        const auto& model = *app().session->model;
        const auto in_docs = model.children(model.find_folder(L"docs"));
        r.check(
            std::ranges::any_of(in_docs, [&](NodeId id) { return model.node(id).name() == L"Dropped.txt"; }),
            L"files dropped on a folder go into that folder");
        pause(0.3);
    }

    // Out again: the files must not exist before the button is released, and must be extracted after.
    std::error_code ignored;
    const auto out =
        fs::temp_directory_path(ignored) / std::format(L"furl-selftest-{}", GetCurrentProcessId());
    int extracted = 0;
    ComPtr<DragData> data;
    DragOut drag;
    drag.names = {L"docs", L"damaged.txt", L"README.md"};
    drag.extract = [&]() -> std::optional<fs::path> {
        fs::create_directories(out / L"docs", ignored), std::ofstream(out / L"README.md") << "x";
        return ++extracted, out;
    };
    data.Attach(new DragData(std::move(drag)));
    FORMATETC format{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    const auto early = dropped_files(data.Get());
    r.check(data->QueryGetData(&format) == S_OK && early.size() == 3 && extracted == 0,
            L"dragging out offers names without extracting anything");
    data->released();
    const auto late = dropped_files(data.Get());
    (void)dropped_files(data.Get());
    r.check(extracted == 1 && late.size() == 2 && late[1] == out / L"README.md",
            L"after the drop the files are extracted, once, and what could not be read is left out");
    data.Reset(), fs::remove_all(out, ignored);

    auto* archive = view<ArchiveView>();
    const auto entries = app().session->model->entries_of(std::vector<NodeId>{archive->list().rows().back()});
    r.check(entries.size() == 1, L"a file stands for one entry");
}

void Test::resizing() {
    r.section(L"Resizing");
    open(L"D:\\Backups\\Harbour.furl");
    const auto before = window.frames();
    std::mt19937 random(3);
    longest = 0;
    const auto start = Clock::now();
    SendMessageW(hwnd(), WM_ENTERSIZEMOVE, 0, 0);
    constexpr int kSteps = 200;
    for (int i = 0; i < kSteps; ++i) {
        const int w = 776 + static_cast<int>(random() % 1600), h = 530 + static_cast<int>(random() % 900);
        SetWindowPos(hwnd(), nullptr, 0, 0, w, h, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        window.pump();
    }
    SendMessageW(hwnd(), WM_EXITSIZEMOVE, 0, 0);
    const double each = std::chrono::duration<double>(Clock::now() - start).count() / kSteps;
    r.check(window.frames() - before >= kSteps,
            std::format(L"200 sizes in a row all draw, {:.1f} ms each", each * 1000));
    r.check(each < 0.05, L"quickly enough to follow the mouse");
    SetWindowPos(hwnd(), nullptr, 0, 0, 200, 100, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    window.pump();
    r.check(app().ui.size().w >= 759 && app().ui.size().h >= 519,
            std::format(L"smaller than the minimum is refused ({:.0f} x {:.0f})", app().ui.size().w,
                        app().ui.size().h));
    // Every view at the smallest and a very large size.
    for (const auto [w, h] : {std::pair{780, 532}, std::pair{3000, 1700}}) {
        SetWindowPos(hwnd(), nullptr, 0, 0, w, h, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        app().show_home(), pause(0.1);
        app().show_create(), pause(0.1);
        app().show_settings(), pause(0.1);
        app().ui.close(app().ui.top());
    }
    app().show_home();
    SetWindowPos(hwnd(), nullptr, 0, 0, 1096, 728, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    pause(0.3);
    r.check(true, L"every view survives the smallest and a very large size");
}

void Test::themes() {
    r.section(L"Themes");
    app().settings.theme = ThemeChoice::system;
    app().system_theme(true, false), pause(0.05);
    const bool dark = app().theme().dark;
    app().system_theme(false, false), pause(0.05);
    r.check(dark && !app().theme().dark, L"it follows the system");
    app().settings.theme = ThemeChoice::dark;
    app().apply_theme();
    r.check(app().theme().dark, L"unless told otherwise");
    app().system_theme(false, true), pause(0.05);
    r.check(app().theme().high_contrast, L"high contrast uses the system colours");
    app().settings.theme = ThemeChoice::system;
    SendMessageW(hwnd(), WM_SETTINGCHANGE, 0, reinterpret_cast<LPARAM>(L"ImmersiveColorSet"));
    pause(0.05);
    r.check(!app().theme().high_contrast || GetSystemMetrics(SM_REMOTESESSION),
            L"a settings message reads the real ones again");
}

void Test::device_loss() {
    r.section(L"Losing the graphics device");
    for (int i = 0; i < 3; ++i) {
        const auto generation = window.device_generation();
        const auto frames = window.frames();
        window.lose_device();
        until([&] { return window.frames() > frames; }, 5);
        r.check(window.device_generation() > generation && window.frames() > frames,
                std::format(L"loss {} is repaired and drawing goes on", i + 1));
    }
}

void Test::scales() {
    r.section(L"Scaling");
    RECT original{};
    GetWindowRect(hwnd(), &original);
    for (const int dpi : {144, 192, 120, 96}) {
        const RECT want{original.left, original.top, original.left + MulDiv(1096, dpi, 96),
                        original.top + MulDiv(728, dpi, 96)};
        SendMessageW(hwnd(), WM_DPICHANGED, MAKEWPARAM(dpi, dpi), reinterpret_cast<LPARAM>(&want));
        pause(0.1);
        r.check(std::abs(app().ui.scale() - static_cast<float>(dpi) / 96) < 0.01f &&
                    std::abs(app().ui.size().w - 1080) < 14,
                std::format(L"{} % keeps the layout ({:.0f} DIPs wide)", dpi * 100 / 96, app().ui.size().w));
    }
}

void Test::idling() {
    r.section(L"Doing nothing");
    app().show_home();
    pause(8);  // the ribbon coasts to a stop
    // Windows counts in steps of 16 ms, and while other programs are busy it may count too much. What goes on
    // all the time is there each time.
    auto frames = window.frames();
    double used = 1;
    for (int i = 0; i < 3 && used >= 0.05; ++i) {
        frames = window.frames();
        const double cpu = cpu_seconds();
        pause(2);
        used = cpu_seconds() - cpu;
    }
    r.check(window.frames() == frames,
            std::format(L"at home no frame is drawn in two seconds ({})", window.frames() - frames));
    r.check(used < 0.05, std::format(L"and no processor time is used ({:.0f} ms)", used * 1000));
    open(L"D:\\Backups\\Harbour.furl");
    pause(1.5);
    const auto then = window.frames();
    pause(1);
    r.check(window.frames() == then, L"nor in an open archive");
    view<ArchiveView>()->shortcut({.vk = 'F', .mods = {.ctrl = true}});
    pause(7);
    const auto caret = window.frames();
    pause(1.5);
    r.check(window.frames() == caret, L"nor with a text cursor, once it has stopped blinking");
    app().show_home();
    pause(0.3);
}

void Test::million() {
    r.section(L"A million entries");
    auto start = Clock::now();
    const auto lap = [&] {
        const auto now = Clock::now();
        return std::chrono::duration<double>(now - std::exchange(start, now)).count();
    };
    {
        // How much of the wait is ours: the engine's part is made up here anyway.
        auto entries = Archive::open(L"D:\\Backups\\huge.furl");
        lap();
        const auto model = ArchiveModel::build(std::move(*entries));
        r.note(std::format(L"tree, totals and name order of {} entries take {:.2f} s",
                           format_count(model->size()), lap()));
        const auto copy = model->detached();
        r.note(std::format(L"a copy without the archive takes {:.2f} s", lap()));
    }
    longest = 0, lap();
    auto* archive = open(L"D:\\Backups\\huge.furl", 120);
    if (!r.check(archive && app().session->model->size() >= 1'000'000, L"it opens")) return;
    r.note(std::format(L"opened in {:.2f} s, longest pause {:.0f} ms (message {:x})", lap() - 0.35,
                       longest * 1000, longest_message));
    const double limit = 0.12;  // generous: other programs keep this machine busy
    const auto ready = [&] { until([&] { return !archive->working(); }, 60); };
    longest = 0, lap();
    archive->browse(L"frames");
    ready();
    r.check(archive->list().count() == 500'000,
            std::format(L"a folder with 500,000 files is listed in {:.2f} s", lap()));
    for (const auto column : {Column::size, Column::modified, Column::type, Column::name}) {
        lap();
        archive->list().on_sort({column, true});
        ready();
        r.note(std::format(L"sorted by column {} in {:.2f} s", static_cast<int>(column), lap()));
    }
    bool sorted = true;
    for (std::size_t i = 1; i < archive->list().count(); i += 997)
        sorted &= compare_names(name_at(i - 1), name_at(i)) > 0;
    r.check(sorted, L"sorting is right");
    for (const auto* text :
         {L"f", L"fr", L"fra", L"fram", L"frame_4", L"frame_49", L"lantern", L"*.json", L"e"}) {
        lap();
        archive->search(text);
        const double call = lap();
        ready();
        r.note(std::format(L"\"{}\": {} found in {:.2f} s", text, format_count(archive->list().count()),
                           call + lap()));
    }
    r.check(archive->list().count() > 700'000, L"searching a million names works");
    r.check(longest < limit,
            std::format(L"the window was never deaf for longer than {:.0f} ms (message {:x})", longest * 1000,
                        longest_message));

    longest = 0;
    archive->search(L"");
    archive->browse(L"frames");
    ready();
    double worst = 0, sum = 0;
    int frames = 0;
    for (int i = 0; i < 120; ++i) {
        archive->list().scroll_to(archive->list().scroll_offset() + 90'000, true);
        const auto drawn = window.frames();
        until([&] { return window.frames() > drawn; }, 1);
        worst = std::max(worst, window.last_frame_seconds()), sum += window.last_frame_seconds(), ++frames;
    }
    r.check(sum / frames < 0.016, std::format(L"scrolling costs {:.1f} ms a frame, {:.1f} ms at worst",
                                              sum / frames * 1000, worst * 1000));
    lap();
    archive->list().select_all();
    const auto totals = archive->list().selection_totals();
    r.check(totals.files == 500'000,
            std::format(L"selecting all of them and adding up takes {:.0f} ms", lap() * 1000));
    archive->list().select_none();
    lap();
    app().show_home();
    pause(0.4);
    r.note(std::format(L"closed in {:.0f} ms", (lap() - 0.4) * 1000));
}

// Maximising and real activation would show on the user's screen, so they happen on a desktop nobody looks
// at.
[[maybe_unused]] void test_other_desktop(Report& r, HINSTANCE instance, bool software) {
    r.section(L"On a desktop of its own");
    const HDESK desktop = CreateDesktopW(L"FurlSelfTest", nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!desktop) return r.note(L"skipped, Windows allows no second desktop here");
    std::thread([&] {
        if (!SetThreadDesktop(desktop) || FAILED(OleInitialize(nullptr))) return r.note(L"skipped");
        {
            Window window({.software = software, .settings = {}});
            bool closed = false;
            const auto wait = [&](const std::function<bool()>& done, double at_most = 5) {
                const auto end = Clock::now() + std::chrono::duration<double>(at_most);
                while (!done() && Clock::now() < end) window.pump(), Sleep(2);
                return done();
            };
            if (r.check(window.create(instance), L"the window opens there")) {
                window.app().run_command_line({});
                window.show(SW_SHOWNORMAL);
                wait([&] { return window.frames() > 3; });
                const HWND hwnd = window.handle();
                const auto client_on_screen = [&] {
                    RECT c{};
                    GetClientRect(hwnd, &c);
                    MapWindowPoints(hwnd, nullptr, reinterpret_cast<POINT*>(&c), 2);
                    return c;
                };
                r.check(GetFocus() == hwnd, L"a new window has the keyboard");
                RECT before{};
                GetWindowRect(hwnd, &before);
                MONITORINFO monitor{};
                monitor.cbSize = sizeof monitor;
                GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &monitor);
                r.check(before.left >= monitor.rcWork.left && before.bottom <= monitor.rcWork.bottom &&
                            std::abs((before.left + before.right) / 2 -
                                     (monitor.rcWork.left + monitor.rcWork.right) / 2) < 4,
                        L"it starts in the middle of the screen");
                const auto press = [&](std::string_view tag, WPARAM code) {
                    const Point p = window.app().ui.find(tag)->rect().centre();
                    const float s = window.app().ui.scale();
                    POINT at{static_cast<int>(p.x * s), static_cast<int>(p.y * s)};
                    const LPARAM inside = MAKELPARAM(at.x, at.y);
                    ClientToScreen(hwnd, &at);
                    PostMessageW(hwnd, WM_NCLBUTTONDOWN, code, MAKELPARAM(at.x, at.y));
                    PostMessageW(hwnd, WM_LBUTTONUP, 0, inside);
                };
                press("maximize", HTMAXBUTTON);
                r.check(wait([&] { return IsZoomed(hwnd) != FALSE; }), L"the maximise button maximises");
                wait([] { return false; }, 0.3);
                const RECT full = client_on_screen();
                const RECT& work = monitor.rcWork;
                r.check(std::abs(full.left - work.left) <= 1 && std::abs(full.top - work.top) <= 1 &&
                            std::abs(full.right - work.right) <= 1 &&
                            std::abs(full.bottom - work.bottom) <= 1,
                        std::format(L"and the window fills the work area exactly ({}, {}, {}, {})",
                                    full.left - work.left, full.top - work.top, full.right - work.right,
                                    full.bottom - work.bottom));
                const auto at_top =
                    SendMessageW(hwnd, WM_NCHITTEST, 0, MAKELPARAM(full.left + 400, full.top + 1));
                r.check(at_top == HTCAPTION, L"its top edge drags instead of resizing");
                press("maximize", HTMAXBUTTON);
                r.check(wait([&] { return !IsZoomed(hwnd); }), L"the same button restores it");
                wait([] { return false; }, 0.3);
                RECT after{};
                GetWindowRect(hwnd, &after);
                r.check(EqualRect(&before, &after) != FALSE, L"to where it was");
                press("close", HTCLOSE);
                closed = wait([&] { return window.handle() == nullptr; });
                r.check(closed, L"the close button closes it");
            }
        }
        OleUninitialize();
    }).join();
    CloseDesktop(desktop);
}

// The file pickers, also on a desktop of their own: do they come up, and does Cancel mean nothing was picked?
// Only on request (--pickers), because Windows keeps notes about its file dialogs.
[[maybe_unused]] void test_pickers(Report& r, HINSTANCE instance) {
    r.section(L"File pickers");
    const HDESK desktop = CreateDesktopW(L"FurlSelfTest", nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!desktop) return r.note(L"skipped");
    std::thread([&] {
        if (!SetThreadDesktop(desktop) || FAILED(OleInitialize(nullptr))) return r.note(L"skipped");
        {
            Window window({.settings = {}});
            if (r.check(window.create(instance), L"the window opens there")) {
                window.app().run_command_line({});
                window.show(SW_SHOWNORMAL);
                std::atomic<int> cancelled = 0;
                std::jthread canceller([&](std::stop_token stop) {
                    while (!stop.stop_requested()) {
                        EnumDesktopWindows(
                            desktop,
                            [](HWND w, LPARAM count) -> BOOL {
                                std::array<wchar_t, 32> name{};
                                GetClassNameW(w, name.data(), static_cast<int>(name.size()));
                                if (std::wstring_view(name.data()) == L"#32770" && IsWindowVisible(w)) {
                                    PostMessageW(w, WM_COMMAND, IDCANCEL, 0);
                                    ++*reinterpret_cast<std::atomic<int>*>(count);
                                }
                                return TRUE;
                            },
                            reinterpret_cast<LPARAM>(&cancelled));
                        std::this_thread::sleep_for(std::chrono::milliseconds(700));
                    }
                });
                r.check(window.pick_files().empty() && cancelled > 0, L"files");
                const int first = cancelled;
                r.check(window.pick_folders().empty() && cancelled > first, L"folders");
                const int second = cancelled;
                r.check(window.pick_folder(L"Extract here", L"C:\\Windows").empty() && cancelled > second,
                        L"one folder");
                const int third = cancelled;
                r.check(window.pick_archive().empty() && cancelled > third, L"an archive");
                window.close_window();
                window.pump();
            }
        }
        OleUninitialize();
    }).join();
    CloseDesktop(desktop);
}

// Looks at the window the way a screen reader does, from another thread.
void Test::accessibility() {
    r.section(L"Screen readers");
    struct Seen {
        std::wstring name, help;
        CONTROLTYPEID type = 0;
        bool enabled = false, focused = false;
        RECT rect{};
    };
    const auto look = [this](const std::function<void(IUIAutomation*, IUIAutomationElement*)>& with) {
        std::atomic<bool> done = false;
        std::jthread client([&] {
            if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return void(done = true);
            {
                ComPtr<IUIAutomation> automation;
                ComPtr<IUIAutomationElement> window_element;
                if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                               IID_PPV_ARGS(&automation))) &&
                    SUCCEEDED(automation->ElementFromHandle(hwnd(), &window_element)) && window_element)
                    with(automation.Get(), window_element.Get());
            }
            CoUninitialize();
            done = true;
        });
        return until([&] { return done.load(); }, 20);
    };
    const auto everything = [&](std::vector<Seen>& out) {
        return look([&](IUIAutomation* automation, IUIAutomationElement* element) {
            ComPtr<IUIAutomationCondition> all;
            ComPtr<IUIAutomationElementArray> found;
            automation->CreateTrueCondition(&all);
            if (FAILED(element->FindAll(TreeScope_Descendants, all.Get(), &found)) || !found) return;
            int count = 0;
            found->get_Length(&count);
            for (int i = 0; i < count; ++i) {
                ComPtr<IUIAutomationElement> e;
                found->GetElement(i, &e);
                Seen seen;
                BSTR name = nullptr;
                BOOL flag = FALSE;
                e->get_CurrentName(&name), seen.name = name ? name : L"", SysFreeString(name);
                BSTR help = nullptr;
                e->get_CurrentHelpText(&help), seen.help = help ? help : L"", SysFreeString(help);
                e->get_CurrentControlType(&seen.type);
                e->get_CurrentIsEnabled(&flag), seen.enabled = flag != FALSE;
                e->get_CurrentHasKeyboardFocus(&flag), seen.focused = flag != FALSE;
                e->get_CurrentBoundingRectangle(&seen.rect);
                out.push_back(std::move(seen));
            }
        });
    };
    const auto has = [](const std::vector<Seen>& all, std::wstring_view name, CONTROLTYPEID type) {
        return std::ranges::any_of(all, [&](const Seen& s) {
            return s.name.starts_with(name) && s.type == type && s.rect.right > s.rect.left;
        });
    };

    app().show_home();
    pause(0.4);
    std::vector<Seen> home;
    r.check(everything(home), L"the start page answers");
    r.check(has(home, L"Furl files", UIA_ButtonControlTypeId) &&
                has(home, L"Settings", UIA_ButtonControlTypeId) &&
                has(home, L"Close", UIA_ButtonControlTypeId) &&
                has(home, L"Recent archives", UIA_ListControlTypeId) &&
                has(home, L"Harbour", UIA_ListItemControlTypeId),
            std::format(L"buttons, list and rows have names and roles ({} elements)", home.size()));
    const auto explained = [](const std::vector<Seen>& all, std::wstring_view name, std::wstring_view help) {
        return std::ranges::any_of(all, [&](const Seen& s) { return s.name == name && s.help == help; });
    };
    r.check(explained(home, L"Furl files", L"Create a new archive"), L"Furl is explained in plain words");
    HRESULT pressed = E_FAIL;
    look([&](IUIAutomation* automation, IUIAutomationElement* element) {
        ComPtr<IUIAutomationCondition> named;
        VARIANT name{};
        name.vt = VT_BSTR, name.bstrVal = SysAllocString(L"Furl files");
        automation->CreatePropertyCondition(UIA_NamePropertyId, name, &named);
        VariantClear(&name);
        ComPtr<IUIAutomationElement> button;
        ComPtr<IUIAutomationInvokePattern> invoke;
        if (SUCCEEDED(element->FindFirst(TreeScope_Descendants, named.Get(), &button)) && button &&
            SUCCEEDED(button->GetCurrentPatternAs(UIA_InvokePatternId, IID_PPV_ARGS(&invoke))) && invoke)
            pressed = invoke->Invoke();
    });
    pause(0.4);
    r.check(SUCCEEDED(pressed) && view<CreateView>(), L"a button can be pressed");
    std::vector<Seen> form;
    everything(form);
    r.check(has(form, L"Name", UIA_EditControlTypeId) && has(form, L"Save in", UIA_EditControlTypeId) &&
                has(form, L"Protect with a password", UIA_ButtonControlTypeId) &&
                has(form, L"Balanced", UIA_RadioButtonControlTypeId) &&
                std::ranges::any_of(form, [](const Seen& s) { return s.name == L"Furl" && !s.enabled; }) &&
                explained(form, L"Furl", L"Create the archive"),
            L"fields, switches, choices and disabled buttons are told apart");
    HRESULT written = E_FAIL;
    look([&](IUIAutomation* automation, IUIAutomationElement* element) {
        ComPtr<IUIAutomationCondition> named;
        VARIANT id{};
        id.vt = VT_BSTR, id.bstrVal = SysAllocString(L"name");
        automation->CreatePropertyCondition(UIA_AutomationIdPropertyId, id, &named);
        VariantClear(&id);
        ComPtr<IUIAutomationElement> field;
        ComPtr<IUIAutomationValuePattern> value;
        if (SUCCEEDED(element->FindFirst(TreeScope_Descendants, named.Get(), &field)) && field &&
            SUCCEEDED(field->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(&value))) && value) {
            const BSTR words = SysAllocString(L"Written by a robot");
            written = value->SetValue(words);
            SysFreeString(words);
        }
    });
    r.check(SUCCEEDED(written) && app().draft && app().draft->name == L"Written by a robot",
            L"a field can be filled in");
    // The kind of archive: a button with a name, a menu whose entries explain themselves, and reasons.
    r.check(has(form, L"Format: ", UIA_ButtonControlTypeId), L"the kind of archive is a button with a name");
    app().ui.focus(app().ui.find("format"), true), key(VK_DOWN), pause(0.2);
    std::vector<Seen> kinds;
    everything(kinds);
    r.check(has(kinds, L"ZIP, Opens everywhere", UIA_MenuItemControlTypeId) &&
                has(kinds, L"TAR.GZ, Usual on Linux", UIA_MenuItemControlTypeId) &&
                std::ranges::count(kinds, UIA_MenuItemControlTypeId, &Seen::type) ==
                    std::ssize(creatable_formats()) &&
                std::ranges::any_of(
                    kinds, [](const Seen& s) { return s.focused && s.type == UIA_MenuItemControlTypeId; }),
            L"with a menu that explains each of them and has the focus");
    type(L"t"), key(VK_RETURN), pause(0.2);
    std::vector<Seen> tar;
    everything(tar);
    r.check(has(tar, L"Format: TAR.GZ", UIA_ButtonControlTypeId) &&
                std::ranges::any_of(
                    tar,
                    [](const Seen& s) {
                        return s.name.starts_with(L"Protect with a password. Not with TAR.GZ") && !s.enabled;
                    }),
            L"and what a kind cannot do is said together with the reason");
    if (open(L"D:\\Backups\\Harbour.rar")) {
        std::vector<Seen> rar;
        everything(rar);
        const auto refused = [&](std::wstring_view name) {
            return std::ranges::any_of(rar, [&](const Seen& s) {
                return s.name == name && !s.enabled && s.help == L"RAR 5 archives can only be read";
            });
        };
        r.check(refused(L"Add") && refused(L"Delete"), L"buttons that are off for a reason tell it");
        const Rect button = app().ui.find("extract")->rect();
        click({button.right() - 12, button.centre().y}), pause(0.2);
        std::vector<Seen> menu;
        everything(menu);
        r.check(explained(rar, L"Unfurl", L"Extract to a folder  (Ctrl+E)") &&
                    explained(menu, L"Unfurl here", L"Extract to the folder of the archive"),
                L"and so are Unfurl and what is in its menu");
        key(VK_ESCAPE), pause(0.2);
        click("info"), pause(0.3);
        std::vector<Seen> info;
        everything(info);
        r.check(std::ranges::any_of(
                    info, [](const Seen& s) { return s.name.contains(L"Format: RAR 5, can only be read"); }),
                L"the info dialog can be read out");
        key(VK_ESCAPE), pause(0.2);
    }
    auto* archive = open(L"D:\\Backups\\Harbour.furl");
    if (!archive) return;
    chord('A', {.ctrl = true});
    std::vector<Seen> rows;
    everything(rows);
    const auto items = std::ranges::count(rows, UIA_ListItemControlTypeId, &Seen::type);
    r.check(items >= 14 && items < 40,
            std::format(L"of a long list only what is on screen is reported ({} rows)", items));
    archive->list().select_none();
    app().show_settings();
    pause(0.4);
    std::vector<Seen> sheet;
    everything(sheet);
    r.check(has(sheet, L"Settings", UIA_WindowControlTypeId) &&
                has(sheet, L"Processor cores to use", UIA_SliderControlTypeId) &&
                !has(sheet, L"Files in the archive", UIA_ListControlTypeId),
            L"an open sheet hides what is behind it");
    r.check(std::ranges::any_of(sheet, &Seen::focused), L"and something in it has the focus");
    updates->tell(UpdateStatus::Stage::current), pause(0.2);
    std::vector<Seen> about;
    everything(about);
    r.check(has(about, L"Check for updates", UIA_ButtonControlTypeId) &&
                has(about, L"Furl is up to date", UIA_TextControlTypeId) &&
                std::ranges::any_of(about,
                                    [](const Seen& s) {
                                        return s.name.starts_with(L"Look for updates when Furl starts") &&
                                               s.type == UIA_ButtonControlTypeId;
                                    }),
            L"the settings tell whether Furl is up to date");
    key(VK_ESCAPE);
    pause(0.3);

    updates->tell(PretendUpdates::news()), pause(0.2);
    std::vector<Seen> bar;
    everything(bar);
    r.check(explained(bar, L"Update", L"Furl 1.1.0 is available"), L"the update button says what it is for");
    click("update"), pause(0.3);
    std::vector<Seen> news;
    everything(news);
    r.check(has(news, L"Furl 1.1.0 is available", UIA_WindowControlTypeId) &&
                has(news, L"What is new", UIA_ListControlTypeId) &&
                has(news, L"Files can be renamed inside an archive.", UIA_TextControlTypeId) &&
                has(news, L"Furl closes for a moment and opens again.", UIA_TextControlTypeId) &&
                std::ranges::any_of(news, [](const Seen& s) { return s.name == L"Update now" && s.focused; }),
            L"what is new can be read out, and what will happen");
    click("update-now"), updates->tell(UpdateStatus::Stage::downloading, 0.42), pause(0.2);
    std::vector<Seen> loading;
    everything(loading);
    r.check(
        has(loading, L"Downloading", UIA_ProgressBarControlTypeId) &&
            std::ranges::any_of(loading, [](const Seen& s) { return s.name == L"Cancel" && s.focused; }) &&
            !has(loading, L"Update now", UIA_ButtonControlTypeId),
        L"the download is a progress bar, and Cancel has the focus");
    key(VK_ESCAPE), pause(0.2), key(VK_ESCAPE), pause(0.3);
    r.check(!app().ui.modal() && updates->cancels == 1 && updates->installs == 0,
            L"Escape stops the download, and once more closes the sheet");
}

void Test::opening_files() {
    r.section(L"Opening a file from an archive");
    auto* archive = open(L"D:\\Backups\\Harbour.furl");
    if (!archive) return;
    std::error_code ignored;
    const auto base = fs::temp_directory_path(ignored) / L"Furl";
    const bool had = fs::exists(base, ignored);
    const auto& rows = archive->list().rows();
    const auto file =
        std::ranges::find_if(rows, [&](NodeId id) { return !app().session->model->node(id).folder; });
    app().open_entry(*file);
    r.check(app().job() && view<ArchiveView>(), L"it is extracted without leaving the archive");
    r.check(until([&] { return !app().job(); }, 5) && view<ArchiveView>() && !app().ui.modal(),
            L"and the archive is still there afterwards");
    if (!had) fs::remove_all(base, ignored);
    r.check(had || !fs::exists(base, ignored), L"the temporary folder is cleaned up");
    pause(0.2);
}

void Test::closing() {
    r.section(L"Closing");
    open(L"D:\\Backups\\Harbour clean.furl");
    app().extract_into({}, {}, L"D:\\Nowhere", L"Harbour.furl");
    pause(0.2);
    press_caption("close", HTCLOSE);
    pause(0.3);
    r.check(window.handle() && app().ui.modal() && app().job(), L"the close button during a job asks first");
    key(VK_ESCAPE);
    pause(0.3);
    r.check(window.handle() && app().job() && !app().ui.modal(), L"Escape keeps the job going");
    PostMessageW(hwnd(), WM_CLOSE, 0, 0);
    pause(0.4);
    click("yes");
    r.check(until([&] { return window.handle() == nullptr; }, 5),
            L"the other answer stops it and closes the window");
    pause(0.1);
    r.check(ended, L"and the program ends");
}

// On the real engine: what the app says it did has to be there on the disk. Works in a folder of its own
// below the folder for temporary files.
void Test::real_work() {
    r.section(L"Real files");
    std::error_code e;
    const fs::path base =
        fs::temp_directory_path(e) / std::format(L"furl-app-test-{}", GetCurrentProcessId());
    const fs::path in = base / L"Things", out = base / L"out", archive_file = base / L"Things.furl";
    std::mt19937 random(5);
    const auto write = [&](const fs::path& p, std::size_t size, bool text) {
        fs::create_directories(p.parent_path(), e);
        std::string data;
        while (data.size() < size)
            data += text ? std::format("Line {} of a letter to {}\r\n", random() % 90, random() % 50)
                         : std::string(1, static_cast<char>(random()));
        data.resize(size);
        std::ofstream(p, std::ios::binary).write(data.data(), static_cast<std::streamsize>(size));
    };
    const auto load = [](const fs::path& p) {
        std::ifstream f(p, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(f), {});
    };
    const auto same = [&](const fs::path& a, const fs::path& b) {
        std::size_t files = 0;
        for (const auto& f : fs::recursive_directory_iterator(a, e)) {
            const fs::path other = b / fs::relative(f.path(), a, e);
            if (f.is_directory() ? !fs::is_directory(other, e)
                                 : !fs::is_regular_file(other, e) || load(f.path()) != load(other))
                return false;
            files += f.is_regular_file();
        }
        return files > 0;
    };
    const auto finished = [&](double at_most = 30) {
        until([&] { return view<JobView>() && view<JobView>()->finished(); }, at_most);
        return view<JobView>() ? view<JobView>()->headline() : std::wstring(L"no job");
    };
    write(in / L"docs" / L"Letter.txt", 60'000, true);
    write(in / L"docs" / L"Größe und Gewicht.md", 9'000, true);
    write(in / L"noise.bin", 2'000'000, false);
    write(in / L"nothing", 0, true);
    fs::create_directories(in / L"an empty folder", e);
    write(base / L"Extra.txt", 5'000, true);

    const auto pack = [&](std::wstring name, std::wstring password) {
        app().show_home(), pause(0.2);
        app().show_create();
        if (!r.check(view<CreateView>() != nullptr, L"New archive opens")) return;
        view<CreateView>()->add_paths({in});
        until([&] { return app().draft->items.size() == 1 && app().draft->items[0].counted; }, 20);
        app().draft->name = std::move(name), app().draft->name_typed = true, app().draft->folder = base;
        app().draft->protect = !password.empty(),
        app().draft->password = app().draft->repeated = std::move(password);
        view<CreateView>()->create();
    };
    pack(L"Things", {});
    if (!r.check(finished().starts_with(L"Furled in") && fs::file_size(archive_file, e) > 2'000'000,
                 L"an archive is created"))
        return;
    pause(0.8), click("done");

    auto* archive = open(archive_file.c_str());
    if (!r.check(archive && app().session->model->info().files == 4, L"and opens with everything in it"))
        return;
    app().extract_into({}, {}, out, L"Things.furl");
    r.check(finished().starts_with(L"Unfurled in") && same(in, out / L"Things"),
            L"what comes out is what went in");
    pause(0.8), click("done");
    app().extract_into({}, {}, out, L"Things.furl");
    r.check(until([&] { return app().ui.modal(); }, 10),
            L"extracting again asks about the files that are there");
    click("rest"), click("both");
    r.check(finished().starts_with(L"Unfurled in") &&
                load(out / L"Things" / L"docs" / L"Letter (2).txt") == load(in / L"docs" / L"Letter.txt") &&
                same(in, out / L"Things"),
            L"both versions are kept if so wished");
    pause(0.8), click("done");
    app().test_archive();
    r.check(finished() == L"No problems found", L"the archive passes its test");
    pause(0.3), click("done"), pause(0.3);

    app().add_to_archive({base / L"Extra.txt"});
    const auto count = [&](unsigned files) {
        const bool done = until(
            [&] {
                return !app().job() && app().session && app().session->model &&
                       app().session->model->attached() && app().session->model->info().files == files;
            },
            20);
        if (!done)
            r.note(
                std::format(L"job {}, headline \"{}\", dialog {}, session {}, model {}, files {}",
                            app().job() != nullptr, view<JobView>() ? view<JobView>()->headline() : L"none",
                            app().ui.modal(), app().session != nullptr, app().session && app().session->model,
                            app().session && app().session->model ? app().session->model->info().files : 0u));
        return done;
    };
    r.check(count(5), L"a file is added");
    if (auto a = Archive::open(archive_file); a) {
        const auto entries = (*a)->entries();
        const auto at = std::ranges::find(entries, std::wstring(L"Extra.txt"), &Entry::path);
        const auto data = at != entries.end() ? (*a)->read(static_cast<std::uint32_t>(at - entries.begin()))
                                              : Result<std::vector<std::byte>>{};
        const std::string want = load(base / L"Extra.txt");
        r.check(data && data->size() == want.size() && !std::memcmp(data->data(), want.data(), want.size()),
                L"and really is in the archive");
    }
    pause(0.3), key(VK_DELETE);
    if (r.check(app().ui.modal(), L"Delete asks first")) pause(0.3), key(VK_RETURN);
    r.check(count(4), L"then deletes it again");
    pause(0.3);

    pack(L"Secret", L"Slack water");
    finished(), pause(0.8), click("done");
    app().open_archive(base / L"Secret.furl");
    until([&] { return app().ui.modal(); }, 10);
    type(L"wrong"), key(VK_RETURN);
    until(
        [&] {
            return app().ui.modal() && app().ui.find("password") &&
                   static_cast<TextField*>(app().ui.find("password"))->text().empty();
        },
        10);
    r.check(app().ui.modal(), L"a protected archive refuses a wrong password");
    type(L"Slack water"), key(VK_RETURN);
    r.check(until(
                [&] {
                    return view<ArchiveView>() && app().session &&
                           app().session->path.filename() == L"Secret.furl" && app().session->model;
                },
                10),
            L"and opens with the right one");
    pause(0.3);

    std::string broken = load(archive_file);
    broken[broken.size() / 2] = static_cast<char>(~broken[broken.size() / 2]);
    std::ofstream(base / L"Damaged.furl", std::ios::binary)
        .write(broken.data(), static_cast<std::streamsize>(broken.size()));
    open((base / L"Damaged.furl").c_str());
    app().test_archive();
    r.check(finished() == L"This archive is damaged", L"a damaged archive fails its test");
    pause(0.3), app().show_home(), pause(0.3);

    // The same with archives of other kinds.
    for (const Format kind : {Format::zip, Format::seven_zip, Format::tar_gz, Format::tar_zst, Format::tar}) {
        const auto& info = *find_format(kind);
        const auto file = base / (L"Other" + std::wstring(info.extension));
        const auto to = base / (L"out of " + std::wstring(info.name));
        app().settings.format = kind;
        pack(L"Other", {});
        const bool made = finished().starts_with(L"Furled in");
        pause(0.8), click("done");
        const auto name = [&](std::wstring_view what) { return std::format(L"{} {}", info.name, what); };
        if (!r.check(made && open(file.c_str()) && app().session->model->info().format == kind &&
                         app().session->model->info().files == 4,
                     name(L"is created and opens")))
            continue;
        app().extract_into({}, {}, to, file.filename().wstring());
        r.check(finished().starts_with(L"Unfurled in") && same(in, to / L"Things"),
                name(L"gives back what went in"));
        pause(0.8), click("done");
        app().test_archive();
        r.check(finished() == (kind == Format::tar ? L"Everything could be read" : L"No problems found"),
                name(L"passes its test"));
        pause(0.3), click("done"), pause(0.3);
        app().add_to_archive({base / L"Extra.txt"});
        const bool added = count(5);
        pause(0.3), key(VK_DELETE), pause(0.3), key(VK_RETURN);
        r.check(added && count(4), name(L"takes a file and lets go of it"));
        pause(0.3);
    }
    // The list at the end of one is missing: what is there comes out, and the app says that this may not be
    // all.
    const std::string whole = load(base / L"Other.zip");
    std::ofstream(base / L"Cut.zip", std::ios::binary)
        .write(whole.data(), static_cast<std::streamsize>(whole.find("PK\1\2")));
    if (r.check(open((base / L"Cut.zip").c_str()) != nullptr, L"an archive without its end opens")) {
        app().extract_into({}, {}, base / L"rest", L"Cut.zip");
        const bool warned = finished() == L"Not everything was extracted";
        r.check(warned && view<JobView>()->label().contains(L"What could be read is in rest"),
                L"the result says that something may be missing");
        r.check(
            load(base / L"rest" / L"Things" / L"docs" / L"Letter.txt") == load(in / L"docs" / L"Letter.txt"),
            L"and what could be read is there");
        pause(0.3), click("done"), pause(0.3);
    }
    app().settings.format = Format::furl;
    pack(L"Secret.zip", L"Slack water");
    finished(), pause(0.8), click("done");
    app().open_archive(base / L"Secret.zip");
    until([&] { return app().ui.modal(); }, 10);
    type(L"Slack water"), key(VK_RETURN);
    r.check(until(
                [&] {
                    return view<ArchiveView>() && app().session &&
                           app().session->path.filename() == L"Secret.zip" && app().session->model;
                },
                10) &&
                app().session->model->info().encrypted,
            L"a ZIP archive is protected with its password");
    pause(0.3), app().show_home(), pause(0.3);

    write(in / L"more noise.bin", 60'000'000, false);
    pack(L"Stopped", {});
    if (app().job()) app().job()->cancel();
    until([&] { return !app().job(); }, 10), pause(0.2);
    std::size_t leftovers = 0;
    for (const auto& f : fs::directory_iterator(base, e)) leftovers += f.path().native().contains(L"Stopped");
    r.check(leftovers == 0 && view<CreateView>(), L"a cancelled archive leaves nothing behind");
    app().show_home(), pause(0.3);
    fs::remove_all(base, e);
}

// The live window as the compositor sees it, saved as a picture. For looking at, not for judging.
bool photograph(HWND hwnd, const fs::path& out) {
    RECT r{};
    GetWindowRect(hwnd, &r);
    const int w = r.right - r.left, h = r.bottom - r.top;
    const HDC screen = GetDC(nullptr), dc = CreateCompatibleDC(screen);
    BITMAPINFO info{};
    info.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
    void* bits = nullptr;
    const HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    const auto old = SelectObject(dc, bitmap);
    const BOOL ok = PrintWindow(hwnd, dc, 2 /* PW_RENDERFULLCONTENT */);
    GdiFlush();
    Image image{static_cast<UINT>(w), static_cast<UINT>(h), {}};
    image.pixels.assign(
        static_cast<const std::uint32_t*>(bits),
        static_cast<const std::uint32_t*>(bits) + static_cast<std::size_t>(w) * static_cast<std::size_t>(h));
    for (auto& p : image.pixels) p |= 0xFF000000u;
    SelectObject(dc, old);
    DeleteObject(bitmap), DeleteDC(dc), ReleaseDC(nullptr, screen);
    return ok && SUCCEEDED(save_png(image, out));
}

}  // namespace

// --photo <out.png> [--mica]: opens the window off screen, takes its picture, closes it.
int run_photo(HINSTANCE instance, const std::vector<std::wstring>& arguments) {
    if (arguments.empty()) return 2;
    Window window({.test = true,
                   .force_mica = std::ranges::contains(arguments, std::wstring(L"--mica")),
                   .settings = {}});
    if (!window.create(instance)) return 1;
    window.app().run_command_line({});
    window.show(SW_SHOWNOACTIVATE);
    const auto end = Clock::now() + std::chrono::milliseconds(1500);
    while (Clock::now() < end) window.pump(), Sleep(5);
    return photograph(window.handle(), arguments[0]) ? 0 : 1;
}

int run_selftest(HINSTANCE instance, const std::vector<std::wstring>& arguments) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);  // as in the real program
    const bool software = std::ranges::contains(arguments, std::wstring(L"--warp"));
    [[maybe_unused]] const bool brief =
        std::ranges::contains(arguments, std::wstring(L"--brief"));  // without the slow parts
    Report r;
    const auto start = Clock::now();
    test_parts(r);
#ifndef FURL_MOCK_ENGINE
    // The long run needs the fake engine: its archives with a million entries, its slow jobs, its failures.
    {
        Test t(instance, software, r);
        if (r.check(t.started, L"the window opens"))
            t.basics(), t.real_work(), t.themes(), t.device_loss(), t.scales();
    }
    say(std::format(L"\r\n{} passed, {} failed, {:.0f} s", r.passed, r.failed,
                    std::chrono::duration<double>(Clock::now() - start).count()));
    return r.failed ? 1 : 0;
#else
    test_command_line(r);
    test_formats(r);
    test_other_archives(r);
    test_explorer_switches(r);
    test_updates(r);
    test_labels(r);
    test_two_windows(r, instance, software);
    test_other_desktop(r, instance, software);
    if (std::ranges::contains(arguments, std::wstring(L"--pickers"))) test_pickers(r, instance);
    {
        Test t(instance, software, r);
        if (r.check(t.started, L"the window opens")) {
            t.basics();
            t.navigation();
            t.sorting();
            t.searching();
            t.selecting();
            t.creating();
            t.extracting();
            // The last one takes long enough for the job view to come up in between.
            for (const auto* path : {L"D:\\Backups\\quick changes.furl", L"D:\\Backups\\quick changes.zip",
                                     L"D:\\Backups\\changes.tar.gz"})
                t.changing(path);
            t.passwords();
            t.opening_files();
            t.dragging();
            t.resizing();
            t.themes();
            t.device_loss();
            t.scales();
            t.accessibility();
            if (!brief) t.million(), t.idling();
            t.closing();
        }
    }
    say(std::format(L"\r\n{} passed, {} failed, {:.0f} s", r.passed, r.failed,
                    std::chrono::duration<double>(Clock::now() - start).count()));
    return r.failed ? 1 : 0;
#endif
}

}  // namespace furl::app
