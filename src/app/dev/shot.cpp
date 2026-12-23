// FurlApp.exe --shot <scene|all> <out.png|folder> [--theme dark|light] [--scale 1.5] [--size 1080x720]
//             [--state hover:tag,press:tag,focus:tag,...] [--warp] [--open file.furl]
// The scene "file" shows the archive given with --open, whichever engine is linked. Most others need the fake
// one.
#include <cmath>
#include <format>
#include <map>

#include "app/base/format.hpp"
#include "app/base/json.hpp"
#include "app/dev/stage.hpp"
#include "app/gfx/app_icon.hpp"
#include "app/views/archive_view.hpp"
#include "app/views/create_view.hpp"
#include "app/views/dialogs.hpp"
#include "app/views/home_view.hpp"
#include "app/views/job_view.hpp"

namespace furl::app {
namespace {

using Scene = std::function<void(Stage&)>;

// ---------------------------------------------------------------------------------------------
// Props
// ---------------------------------------------------------------------------------------------

constexpr std::uint64_t kDay = 864'000'000'000ull;

Stripes mix(std::initializer_list<Stripe> s) {
    return s;
}
const Stripes kProject = mix({{Kind::picture, .10f},
                              {Kind::media, .09f},
                              {Kind::program, .17f},
                              {Kind::text, .05f},
                              {Kind::code, .16f},
                              {Kind::picture, .13f},
                              {Kind::other, .04f},
                              {Kind::code, .09f},
                              {Kind::media, .11f},
                              {Kind::text, .06f}});

void add_recent(Stage& s) {
    const auto now = now_filetime();
    auto& list = s.app->settings.recent;
    const auto item = [&](const wchar_t* path, double mb, double percent, std::uint64_t days,
                          Stripes stripes) {
        const auto size = static_cast<std::uint64_t>(mb * 1048576);
        list.push_back({path, size,
                        static_cast<std::uint64_t>(static_cast<double>(size) * (100 - percent) / 100),
                        now - days * kDay, std::move(stripes)});
    };
    item(L"D:\\Backups\\Harbour.furl", 105.6, 87, 0, kProject);
    item(L"C:\\Users\\Mara\\Pictures\\Norway 2025.furl", 2410, 4, 0,
         mix({{Kind::picture, .82f}, {Kind::media, .16f}, {Kind::text, .02f}}));
    item(L"C:\\Users\\Mara\\Documents\\Thesis\\Thesis, final version.furl", 48.2, 71, 1,
         mix({{Kind::text, .6f}, {Kind::picture, .25f}, {Kind::code, .15f}}));
    item(L"\\\\atlas\\projects\\releases\\2025\\Q4\\engine-nightly-2025-12-18.furl", 612, 64, 3,
         mix({{Kind::program, .55f}, {Kind::code, .2f}, {Kind::other, .25f}}));
    item(L"D:\\Music\\Field recordings.furl", 1290, 38, 5, mix({{Kind::media, .97f}, {Kind::text, .03f}}));
    item(L"C:\\Users\\Mara\\Downloads\\資料_2025年度.furl", 17.9, 58, 12,
         mix({{Kind::text, .7f}, {Kind::other, .3f}}));
    item(L"D:\\Backups\\Old\\website.furl", 8.4, 79, 61,
         mix({{Kind::code, .5f}, {Kind::picture, .4f}, {Kind::text, .1f}}));
}

void open(Stage& s, const wchar_t* path) {
    s.app->open_archive(path);
    s.wait_for([&] {
        const auto& session = s.app->session;
        return s.app->ui.modal() || (session && session->model && dynamic_cast<ArchiveView*>(s.app->view()));
    });
    s.advance(1.2);
}

ArchiveView& archive(Stage& s) {
    return dynamic_cast<ArchiveView&>(*s.app->view());
}
Point row(Stage& s, std::size_t i, float x = 60) {
    s.app->ui.layout_now();
    const Rect r = archive(s).list().row_rect(i);
    return {r.x + x, r.centre().y};
}

ScanTotals totals(std::uint64_t mb, std::uint32_t files, std::uint32_t folders, Stripes stripes) {
    ScanTotals t;
    t.bytes = mb << 20, t.files = files, t.folders = folders;
    for (const auto& x : stripes)
        t.kinds[static_cast<std::size_t>(x.kind)] +=
            static_cast<std::uint64_t>(static_cast<double>(t.bytes) * static_cast<double>(x.share));
    t.stripes = std::move(stripes);
    return t;
}

void fill_create(Stage& s) {
    s.app->show_create();
    auto& view = dynamic_cast<CreateView&>(*s.app->view());
    view.add_ready(L"D:\\Projects\\Harbour\\assets", true,
                   totals(96, 612, 18, mix({{Kind::picture, .6f}, {Kind::media, .34f}, {Kind::text, .06f}})));
    view.add_ready(L"D:\\Projects\\Harbour\\bin", true, totals(38, 24, 3, mix({{Kind::program, 1}})));
    view.add_ready(L"D:\\Projects\\Harbour\\src", true,
                   totals(61, 598, 71, mix({{Kind::code, .95f}, {Kind::text, .05f}})));
    view.add_ready(L"D:\\Projects\\Harbour\\docs", true,
                   totals(9, 48, 4, mix({{Kind::text, .9f}, {Kind::picture, .1f}})));
    view.add_ready(L"D:\\Projects\\Harbour\\Contract - final (signed).pdf", false,
                   totals(4, 1, 0, mix({{Kind::text, 1}})));
    view.add_ready(L"D:\\Projects\\Harbour\\trailer.mp4", false, totals(4, 1, 0, mix({{Kind::media, 1}})));
    s.advance(0.8);
}

// Picks a kind of archive in the menu at the end of the name field, with the keyboard.
void choose(Stage& s, std::wstring_view letter) {
    s.focus("format"), s.key(VK_SPACE), s.type(letter), s.key(VK_RETURN), s.advance(0.3);
    s.app->ui.focus(nullptr, false), s.advance(0.3);
}

// The Explorer switches, on a registry that is not the real one.
void explorer_switches(Stage& s, const ExplorerWish& wish) {
    static PretendRegistry registry;
    registry = {};
    s.host.registry = &registry;
    s.host.set_explorer(wish, s.app->settings.explorer);
}

void home(Stage& s);

// A new version of Furl is there.
void offer(Stage& s, bool several = false) {
    auto news = PretendUpdates::news();
    if (several) {
        const auto first = news.notes.front();
        news.latest = Version{{1, 2, 0, 0}};
        news.notes = {{news.latest,
                       {L"Archives can be cut into parts of any size, and put together again.",
                        L"The roll of an archive can be saved as a picture.",
                        L"Searching finds text inside of files."}},
                      first,
                      {Version{{1, 0, 2, 0}},
                       {L"Dragging files out of a very large archive starts at once.",
                        L"Names with accents in old ZIP archives are shown correctly.",
                        L"Fixed: the window came back on the wrong screen."}},
                      {Version{{1, 0, 1, 0}}, {L"Fixed: the level in the settings was not used."}}};
    }
    s.updates->tell(std::move(news)), s.advance(0.2);
}
void open_update(Stage& s, bool several = false) {
    home(s), offer(s, several), s.click("update"), s.advance(0.6);
}

// Plays a made-up job up to `fraction` of its way.
JobView& play(Stage& s, JobKind kind, double fraction, double length = 12) {
    JobPlan plan;
    plan.kind = kind;
    plan.archive = L"D:\\Backups\\Harbour.furl";
    plan.subject = L"Harbour.furl";
    plan.destination = L"D:\\Backups\\Harbour";
    plan.stripes = kProject;
    auto view = std::make_unique<JobView>(*s.app, plan);
    auto& job = *view;
    s.app->put_view(std::move(view));
    const std::uint64_t total = 212ull << 20;
    constexpr double step = 1.0 / 15;
    for (double t = 0; t < fraction * length; t += step) {
        const double p = t / length;
        JobNews n;
        n.phase = kind == JobKind::create ? Phase::compressing : Phase::extracting;
        n.bytes_total = total;
        n.bytes_done =
            static_cast<std::uint64_t>(static_cast<double>(total) * (p + 0.018 * std::sin(p * 21) * (1 - p) +
                                                                     0.008 * std::sin(p * 57) * (1 - p)));
        n.bytes_packed = n.bytes_done / 5 + 20000;
        n.files_total = 1284, n.files_done = static_cast<std::uint32_t>(1284 * p);
        n.seconds = t;
        n.current = L"assets/textures/harbour/lighthouse_lantern_room_window_frame_07_albedo.png";
        job.news(n);
        s.advance(step);
    }
    s.advance(0.3);
    return job;
}

Stats stats(double seconds, bool skipped) {
    Stats st;
    // the Silesia corpus at the default level, so that pictures do not promise too much
    st.bytes_in = 211'948'032, st.bytes_packed = 45'185'691, st.files = 1284, st.folders = 96,
    st.seconds = seconds;
    if (skipped) {
        st.skipped.push_back({L"C:\\Users\\Mara\\AppData\\Outlook.pst",
                              {Errc::access_denied, L"", L"C:\\Users\\Mara\\AppData\\Outlook.pst", 32}});
        st.skipped.push_back({L"D:\\Projects\\Harbour\\cache\\index.lock",
                              {Errc::access_denied, L"", L"D:\\Projects\\Harbour\\cache\\index.lock", 5}});
        st.skipped.push_back({L"D:\\Projects\\Harbour\\Temp\\~WRL2714.tmp",
                              {Errc::not_found, L"", L"D:\\Projects\\Harbour\\Temp\\~WRL2714.tmp", 2}});
    }
    return st;
}

void home(Stage& s) {
    add_recent(s);
    s.app->show_home();
    s.advance(7);
}

JobQuestion question() {
    const auto day = now_filetime();
    return {L"D:\\Backups\\Harbour\\docs\\Release checklist.md", 48'211, day - 41 * kDay, 51'020,
            day - 3 * kDay};
}

// Every control in every state.
class ControlsView final : public View {
  public:
    explicit ControlsView(App& app) : View(app) {
        const auto row = [this](auto make) {
            for (int state = 0; state < 5; ++state) {
                Control* w = make();
                if (state == 4) {
                    w->enable(false);
                } else {
                    w->pose(state == 1 || state == 2 ? 1.f : 0.f, state == 2 ? 1.f : 0.f,
                            state == 3 ? 1.f : 0.f);
                }
                cells_.push_back(w);
            }
        };
        row([&] { return add<Button>(L"Furl files", Icon::add, Button::Look::accent); });
        row([&] { return add<Button>(L"Open archive", Icon::open_file); });
        row([&] { return add<Button>(L"Add", Icon::add, Button::Look::ghost); });
        row([&] { return add<Button>(L"Delete", Icon::none, Button::Look::danger); });
        row([&] { return add<Button>(L"", Icon::settings, Button::Look::ghost); });
        row([&] {
            auto* s = add<Switch>(L"Off");
            return s;
        });
        row([&] {
            auto* s = add<Switch>(L"On");
            s->set_on(true, false);
            return s;
        });
        row([&] { return add<Checkbox>(L"Do the same"); });
        row([&] {
            auto* c = add<Checkbox>(L"Do the same");
            c->set_on(true);
            return c;
        });
        row([&] {
            auto* s = add<Segmented>(L"x", std::vector<std::wstring>{L"One", L"Two"});
            return s;
        });
        row([&] {
            auto* s = add<Slider>(L"x", 1, 32);
            s->set(12);
            return s;
        });
    }
    void layout() override {
        const Rect r = rect().inset(24, 40);
        for (std::size_t i = 0; i < cells_.size(); ++i) {
            const float x = r.x + static_cast<float>(i % 5) * 206, y = r.y + static_cast<float>(i / 5) * 54;
            const auto size = cells_[i]->measure(150);
            cells_[i]->place({x, y, std::min(size.w, 180.f), size.h});
        }
    }
    void paint(Canvas& c) override {
        static constexpr const wchar_t* names[] = {L"rest", L"hover", L"pressed", L"focus", L"off"};
        for (int i = 0; i < 5; ++i)
            c.text({rect().x + 24 + static_cast<float>(i) * 206, rect().y + 6, 180, 24}, names[i],
                   {.type = Type::caption}, c[Tok::text2]);
        draw_drag_label(c, {rect().x + 880, rect().bottom() - 56, 150, kDragLabelHeight}, L"12 items");
        paint_children(c);
    }

  private:
    std::vector<Control*> cells_;
};

const std::vector<std::pair<std::string, Scene>>& scenes() {
    static const std::vector<std::pair<std::string, Scene>> all = {
        {"home", home},
        {"home-first-run", [](Stage& s) { s.app->show_home(), s.advance(7); }},
        {"home-hover", [](Stage& s) { home(s), s.hover("create"), s.advance(0.3); }},
        {"home-row-hover",
         [](Stage& s) { home(s), s.hover_at({400, s.find("recent")->rect().y + 80}), s.advance(0.3); }},
        {"home-focus", [](Stage& s) { home(s), s.key(VK_TAB), s.advance(0.3); }},
        {"home-row-focus", [](Stage& s) { home(s), s.focus("recent"), s.key(VK_DOWN), s.advance(0.3); }},
        {"home-row-menu",
         [](Stage& s) {
             home(s), s.right_click_at({460, s.find("recent")->rect().y + 80}), s.advance(0.3),
                 s.key(VK_DOWN), s.advance(0.2);
         }},
        {"home-drag",
         [](Stage& s) {
             home(s);
             s.app->set_dragging(true, {L"D:\\x\\a.png", L"D:\\x\\b.cpp", L"D:\\x\\c.mp3", L"D:\\x\\d.pdf",
                                        L"D:\\x\\e.exe", L"D:\\x\\f.jpg", L"D:\\x\\g.png", L"D:\\x\\h.hpp"});
             s.advance(0.8);
         }},
        {"home-drag-archive",
         [](Stage& s) { home(s), s.app->set_dragging(true, {L"D:\\x\\Harbour.furl"}), s.advance(0.8); }},
        {"create", fill_create},
        {"create-empty", [](Stage& s) { s.app->show_create(), s.advance(0.8); }},
        {"create-drag",
         [](Stage& s) {
             s.app->show_create(), s.advance(0.5), s.app->set_dragging(true, {L"D:\\x\\a.png"}),
                 s.advance(0.5);
         }},
        {"create-password",
         [](Stage& s) {
             fill_create(s), s.click("protect"), s.advance(0.4);
             s.type(L"Slack water 42"), s.key(VK_TAB), s.type(L"Slack wat"), s.advance(0.4);
         }},
        {"create-mismatch",
         [](Stage& s) {
             fill_create(s), s.click("protect"), s.advance(0.4);
             s.type(L"lantern"), s.key(VK_TAB), s.type(L"lamtern"), s.advance(0.4);
         }},
        {"create-formats", [](Stage& s) { fill_create(s), s.click("format"), s.advance(0.3); }},
        {"create-formats-keys",
         [](Stage& s) {
             fill_create(s), choose(s, L"z"), s.focus("format"), s.key(VK_DOWN), s.advance(0.3),
                 s.key(VK_DOWN), s.advance(0.2);
         }},
        {"create-format-hover", [](Stage& s) { fill_create(s), s.hover("format"), s.advance(1.2); }},
        {"create-format-press", [](Stage& s) { fill_create(s), s.press("format"), s.advance(0.2); }},
        {"create-format-focus", [](Stage& s) { fill_create(s), s.focus("format"), s.advance(0.3); }},
        {"create-zip-password",
         [](Stage& s) {
             fill_create(s), choose(s, L"z"), s.click("protect"), s.advance(0.4);
             s.type(L"Slack water"), s.key(VK_TAB), s.type(L"Slack water"), s.advance(0.4);
         }},
        {"create-7z", [](Stage& s) { fill_create(s), choose(s, L"7"); }},
        {"create-tar",
         [](Stage& s) {
             fill_create(s), s.focus("format"), s.key(VK_SPACE), s.key(VK_END), s.key(VK_RETURN),
                 s.app->ui.focus(nullptr, false), s.advance(0.6);
         }},
        {"create-typed-format",
         [](Stage& s) {
             fill_create(s), s.focus("name"), s.type(L"Harbour, 19 December.tar.gz"), s.advance(0.4);
         }},
        {"create-hover",
         [](Stage& s) {
             fill_create(s);
             const Rect r = s.find("level")->rect();
             s.hover_at({r.x + 60, r.y + 20}), s.advance(0.3);
         }},
        {"create-row-hover",
         [](Stage& s) {
             fill_create(s);
             const Rect r = s.find("inputs")->rect();
             s.hover_at({r.right() - 26, r.y + 54}), s.advance(0.3);
         }},
        {"archive", [](Stage& s) { open(s, L"D:\\Backups\\Harbour.furl"); }},
        {"archive-folder",
         [](Stage& s) {
             open(s, L"D:\\Backups\\Harbour.furl"), archive(s).browse(L"assets/audio/effects"),
                 s.advance(0.6);
         }},
        {"archive-deep",
         [](Stage& s) {
             open(s, L"D:\\Backups\\Harbour.furl");
             archive(s).browse(
                 L"tools/asset-pipeline/plugins/texture-compression/vendor/third-party/bc7enc/test-data/"
                 L"expected-output"),
                 s.advance(0.6);
         }},
        {"archive-names",
         [](Stage& s) {
             open(s, L"D:\\Backups\\Harbour.furl"), archive(s).browse(L"localisation"), s.advance(0.6);
         }},
        {"archive-selected",
         [](Stage& s) {
             open(s, L"D:\\Backups\\Harbour.furl");
             s.click_at(row(s, 2)), s.click_at(row(s, 5), 1, {.shift = true}),
                 s.click_at(row(s, 8), 1, {.ctrl = true});
             s.hover_at(row(s, 10)), s.advance(0.4);
         }},
        {"archive-focus",
         [](Stage& s) {
             open(s, L"D:\\Backups\\Harbour.furl"), s.focus("files"), s.key(VK_DOWN), s.key(VK_DOWN),
                 s.key(VK_DOWN), s.key(VK_DOWN, {.ctrl = true}), s.advance(0.4);
         }},
        {"archive-search",
         [](Stage& s) {
             open(s, L"D:\\Backups\\Harbour.furl"), s.key('F', {.ctrl = true}), s.type(L"light"),
                 s.advance(0.6);
         }},
        {"archive-nothing",
         [](Stage& s) {
             open(s, L"D:\\Backups\\Harbour.furl"), s.key('F', {.ctrl = true}), s.type(L"zeppelin"),
                 s.advance(0.6);
         }},
        {"archive-empty", [](Stage& s) { open(s, L"D:\\Backups\\empty.furl"); }},
        {"archive-huge",
         [](Stage& s) {
             open(s, L"D:\\Backups\\huge.furl"), archive(s).browse(L"frames");
             s.wait_for([&] { return !archive(s).working(); });
             archive(s).list().scroll_to(7.2e6, true), s.advance(0.6);
         }},
        {"archive-loading",
         [](Stage& s) {
             s.app->session = std::make_shared<Session>();
             s.app->session->path = L"D:\\Backups\\huge.furl";
             s.app->show_archive(), s.advance(1.1);
         }},
        {"archive-menu",
         [](Stage& s) {
             open(s, L"D:\\Backups\\Harbour.furl"), s.right_click_at(row(s, 4, 150)), s.advance(0.3),
                 s.key(VK_DOWN), s.key(VK_DOWN), s.advance(0.2);
         }},
        {"archive-extract-menu",
         [](Stage& s) {
             open(s, L"D:\\Backups\\Harbour.furl");
             const Rect r = s.find("extract")->rect();
             s.click_at({r.right() - 12, r.centre().y}), s.advance(0.3),
                 s.hover_at({r.x + 60, r.bottom() + 58}), s.advance(0.2);
         }},
        {"archive-legend",
         [](Stage& s) {
             open(s, L"D:\\Backups\\Harbour.furl");
             s.hover_at({240, 100}), s.advance(0.4);
         }},
        {"archive-info",
         [](Stage& s) { open(s, L"D:\\Backups\\Harbour.furl"), s.click("info"), s.advance(0.6); }},
        {"archive-delete",
         [](Stage& s) {
             open(s, L"D:\\Backups\\Harbour.furl"), s.click_at(row(s, 3)), s.key(VK_DELETE), s.advance(0.6);
         }},
        {"archive-drag",
         [](Stage& s) {
             open(s, L"D:\\Backups\\Harbour.furl"), s.app->set_dragging(true, {L"D:\\x\\Notes.txt"});
             s.app->drag_move(row(s, 2, 200)), s.advance(0.5);
         }},
        {"archive-band",
         [](Stage& s) {
             open(s, L"D:\\Backups\\Harbour.furl"), archive(s).browse(L"assets/audio/effects"),
                 s.advance(0.5);
             const Point a = row(s, 2, 640), b = row(s, 7, 300);
             s.hover_at(a), s.app->ui.mouse_down({.at = a}), s.hover_at({a.x - 20, a.y + 20}), s.hover_at(b),
                 s.advance(0.2);
         }},
        {"archive-tooltip",
         [](Stage& s) { open(s, L"D:\\Backups\\Harbour.furl"), s.hover("test"), s.advance(1.2); }},
        {"archive-zip", [](Stage& s) { open(s, L"D:\\Backups\\Harbour.zip"); }},
        {"archive-zip-info",
         [](Stage& s) { open(s, L"D:\\Backups\\Harbour.zip"), s.click("info"), s.advance(0.6); }},
        {"archive-tar-gz-menu",
         [](Stage& s) {
             open(s, L"D:\\Backups\\Harbour.tar.gz");
             const Rect r = s.find("extract")->rect();
             s.click_at({r.right() - 12, r.centre().y}), s.advance(0.3);
         }},
        {"archive-rar",
         [](Stage& s) {
             open(s, L"D:\\Backups\\Harbour.rar"), s.click_at(row(s, 3)), s.hover("add"), s.advance(1.2);
         }},
        {"archive-rar-menu",
         [](Stage& s) {
             open(s, L"D:\\Backups\\Harbour.rar"), s.right_click_at(row(s, 4, 150)), s.advance(0.3);
         }},
        {"archive-rar-space-menu",
         [](Stage& s) {
             open(s, L"D:\\Backups\\Harbour.rar"), archive(s).browse(L"docs"), s.advance(0.6);
             s.right_click_at({400, 500}), s.advance(0.3);
         }},
        {"archive-rar-drop",
         [](Stage& s) {
             open(s, L"D:\\Backups\\Harbour.rar"), s.app->drag_over({L"D:\\x\\Notes.txt"}), s.advance(0.6);
         }},
        {"archive-rar-info",
         [](Stage& s) { open(s, L"D:\\Backups\\Harbour.rar"), s.click("info"), s.advance(0.6); }},
        {"archive-rar-empty", [](Stage& s) { open(s, L"D:\\Backups\\empty.rar"); }},
        {"job-0", [](Stage& s) { play(s, JobKind::create, 0.004); }},
        {"job-35", [](Stage& s) { play(s, JobKind::create, 0.35); }},
        {"job-80", [](Stage& s) { play(s, JobKind::create, 0.80); }},
        {"job-long", [](Stage& s) { play(s, JobKind::create, 0.62, 90); }},
        {"job-done", [](Stage& s) { play(s, JobKind::create, 1).done(stats(0.47, false)), s.advance(1); }},
        {"job-winding",
         [](Stage& s) { play(s, JobKind::create, 0.5, 0.3).done(stats(0.47, false)), s.advance(0.1); }},
        {"job-skipped", [](Stage& s) { play(s, JobKind::create, 1).done(stats(12.2, true)), s.advance(1); }},
        {"job-extract-35", [](Stage& s) { play(s, JobKind::extract, 0.35); }},
        {"job-extract-80", [](Stage& s) { play(s, JobKind::extract, 0.80); }},
        {"job-extract-done",
         [](Stage& s) { play(s, JobKind::extract, 1).done(stats(1.27, false)), s.advance(1.2); }},
        {"job-extract-settling",
         [](Stage& s) { play(s, JobKind::extract, 1).done(stats(1.27, false)), s.advance(0.28); }},
        {"job-test-60", [](Stage& s) { play(s, JobKind::test, 0.6); }},
        {"job-test-done", [](Stage& s) { play(s, JobKind::test, 1).done(stats(0.42, false)), s.advance(1); }},
        {"job-test-no-checksums",
         [](Stage& s) {
             open(s, L"D:\\Backups\\quick.tar"), s.click("test");
             s.wait_for([&] {
                 const auto* view = dynamic_cast<JobView*>(s.app->view());
                 return view && view->finished();
             });
             s.advance(1);
         }},
        {"job-extract-damaged",
         [](Stage& s) {
             play(s, JobKind::extract, 0.7)
                 .done(std::unexpected(Error{Errc::corrupt, L"", L"D:\\Backups\\Harbour.zip", 0})),
                 s.advance(1);
         }},
        {"job-failed",
         [](Stage& s) {
             play(s, JobKind::create, 0.46)
                 .done(std::unexpected(Error{Errc::disk_full, L"There is not enough space on the disk.",
                                             L"D:\\Backups\\Harbour.furl", 112})),
                 s.advance(1);
         }},
        {"job-failed-details",
         [](Stage& s) {
             play(s, JobKind::test, 0.46)
                 .done(std::unexpected(Error{Errc::corrupt, L"Block 17 of 26 does not match its checksum.",
                                             L"D:\\Backups\\Harbour.furl", 0}));
             s.advance(0.6), s.click("toggle-details"), s.advance(0.5);
         }},
        {"job-conflict",
         [](Stage& s) {
             play(s, JobKind::extract, 0.35),
                 s.app->ui.open(make_conflict_dialog(question(), [](Conflict, bool) {})), s.advance(0.6);
         }},
        {"job-stop",
         [](Stage& s) {
             play(s, JobKind::create, 0.35);
             confirm(s.app->ui, L"Stop creating Harbour.furl?", L"The unfinished archive will be removed.",
                     L"Stop and close", Button::Look::danger, [] {});
             s.advance(0.6);
         }},
        {"settings", [](Stage& s) { home(s), s.app->show_settings(), s.advance(0.6); }},
        {"settings-folder",
         [](Stage& s) {
             s.app->settings.beside = false, s.app->settings.folder = L"D:\\Backups",
             s.app->settings.threads = 12;
             home(s), s.app->show_settings(), s.advance(0.6), s.focus("default-level"), s.advance(0.3);
         }},
        {"settings-explorer",
         [](Stage& s) {
             explorer_switches(s, {.open = true, .menu = true, .others = true});
             home(s), s.app->show_settings(), s.advance(0.6);
         }},
        {"settings-explorer-focus",
         [](Stage& s) {
             explorer_switches(s, {.open = false, .menu = true, .others = false});
             home(s), s.app->show_settings(), s.advance(0.6), s.focus("explorer-others"), s.advance(0.3);
         }},
        {"settings-checking",
         [](Stage& s) {
             home(s), s.app->show_settings(), s.advance(0.6), s.click("check-updates"), s.advance(0.3);
         }},
        {"settings-current",
         [](Stage& s) {
             home(s), s.app->show_settings(), s.updates->tell(UpdateStatus::Stage::current), s.advance(0.6);
         }},
        {"settings-update", [](Stage& s) { home(s), offer(s), s.app->show_settings(), s.advance(0.6); }},
        {"settings-update-failed",
         [](Stage& s) {
             home(s), s.app->show_settings();
             s.updates->tell(UpdateStatus::Stage::failed, 0,
                             L"GitHub did not answer. Check the connection to the internet and try again.");
             s.advance(0.6);
         }},
        {"update-button", [](Stage& s) { home(s), offer(s), s.hover("update"), s.advance(1.2); }},
        {"update-button-archive",
         [](Stage& s) {
             open(s, L"D:\\Backups\\Harbour.furl"), offer(s), s.focus("update"), s.advance(0.4);
         }},
        {"update", [](Stage& s) { open_update(s); }},
        {"update-several", [](Stage& s) { open_update(s, true); }},
        {"update-without-notes",
         [](Stage& s) {
             auto news = PretendUpdates::news();
             news.notes.clear();
             home(s), s.updates->tell(std::move(news)), s.advance(0.2), s.click("update"), s.advance(0.6);
         }},
        {"update-from-settings",
         [](Stage& s) {
             home(s), offer(s), s.app->show_settings(), s.advance(0.4), s.click("get-update"), s.advance(0.6);
         }},
        {"update-loading",
         [](Stage& s) {
             open_update(s), s.click("update-now");
             s.updates->tell(UpdateStatus::Stage::downloading, 0.42), s.advance(0.4);
         }},
        {"update-failed",
         [](Stage& s) {
             open_update(s), s.click("update-now"), s.advance(0.3);
             s.updates->tell(UpdateStatus::Stage::failed, 0,
                             L"The download stopped halfway. Check the connection and try again.");
             s.advance(0.4);
         }},
        {"update-other-window",
         [](Stage& s) {
             s.host.others = true, open_update(s), s.click("update-now");
             s.updates->tell(UpdateStatus::Stage::ready, 1), s.advance(0.6);
         }},
        {"update-by-hand", [](Stage& s) { s.updates->from_installer = false, open_update(s); }},
        {"update-while-busy",
         [](Stage& s) {
             offer(s), s.app->show_create();
             dynamic_cast<CreateView&>(*s.app->view()).add_ready(L"D:\\x\\Harbour", true, {});
             s.app->draft->folder = L"C:\\", dynamic_cast<CreateView&>(*s.app->view()).create();
             s.advance(0.4), s.click("update"), s.advance(0.6);
         }},
        {"updated", [](Stage& s) { s.app->run_command_line({L"--updated"}), s.advance(1); }},
        {"error-strange",
         [](Stage& s) {
             home(s), s.app->open_archive(L"D:\\Backups\\strange.rar"),
                 s.wait_for([&] { return s.app->ui.modal(); }), s.advance(0.6);
         }},
        {"password",
         [](Stage& s) {
             home(s), s.app->open_archive(L"D:\\Backups\\locked.furl"),
                 s.wait_for([&] { return s.app->ui.modal(); }), s.advance(0.6);
         }},
        {"password-wrong",
         [](Stage& s) {
             home(s), s.app->open_archive(L"D:\\Backups\\locked.furl"),
                 s.wait_for([&] { return s.app->ui.modal(); }), s.advance(0.6);
             s.type(L"harbour"), s.key(VK_RETURN), s.wait_for([&] { return s.app->ui.modal(); }),
                 s.advance(0.6), s.type(L"har"), s.key(VK_LEFT), s.advance(0.1);
             s.app->ui.close(s.app->ui.top()), s.advance(0.3);
             s.app->ui.open(make_password_dialog(L"locked.furl", true, {}, {})), s.advance(0.6);
         }},
        {"error",
         [](Stage& s) {
             home(s), s.app->open_archive(L"D:\\Backups\\broken.furl"),
                 s.wait_for([&] { return s.app->ui.modal(); }), s.advance(0.6);
         }},
        {"error-details",
         [](Stage& s) {
             home(s), s.app->open_archive(L"D:\\Backups\\broken.furl"),
                 s.wait_for([&] { return s.app->ui.modal(); }), s.advance(0.6), s.click("toggle-details"),
                 s.advance(0.4);
         }},
        {"controls",
         [](Stage& s) { s.app->put_view(std::make_unique<ControlsView>(*s.app)), s.advance(0.4); }},
        {"moving-view", [](Stage& s) { home(s), s.click("create"), s.advance(0.07); }},
        {"moving-sheet", [](Stage& s) { home(s), s.app->show_settings(), s.advance(0.07); }},
        {"moving-ribbon",
         [](Stage& s) {
             home(s);
             s.app->set_dragging(true, {L"D:\\x\\a.png", L"D:\\x\\b.cpp", L"D:\\x\\c.mp3", L"D:\\x\\d.pdf"});
             s.advance(0.2);
         }},
        {"toast",
         [](Stage& s) {
             open(s, L"D:\\Backups\\Harbour.furl"), s.app->ui.toast(L"Added 12 items", Icon::check),
                 s.advance(0.6);
         }},
    };
    return all;
}

// Rolls and icons on their own, at every size they are used.
void draw_lab(Canvas& c) {
    const auto brand = brand_bands(c.theme());
    const auto bands = bands_of(c.theme(), kProject);
    float x = 24;
    for (const float p : {0.f, 0.35f, 0.8f, 1.f}) {
        const Roll roll(110, 6.5f, 1.1f, 0.19f);
        roll.draw(c, {x + 110, 260}, roll.start() + (roll.rest() - roll.start()) * p, bands, x + 250);
        x += 264;
    }
    x = 24;
    for (const float size : {16.f, 20.f, 22.f, 24.f, 28.f, 32.f, 40.f, 48.f, 56.f, 72.f, 96.f}) {
        Roll::fitted(size, c.scale())
            .draw_still(c, {x, 290, size * 1.4f, 100},
                        bands_of(c.theme(), size < 34 ? simplify(kProject, 5) : kProject));
        Roll::fitted(size, c.scale()).draw_still(c, {x, 390, size * 1.4f, 100}, brand);
        x += size * 1.4f + 24;
    }
    // Ribbons for the start page
    const Color coral = c.theme().roll_coral, cream = c.theme().roll_cream;
    const auto k = [&](Kind kind) { return c[kind]; };
    using enum Kind;
    const std::vector<std::vector<Band>> ribbons = {
        {{coral, 1}},
        {{coral, .56f},
         {cream, .022f},
         {coral, .022f},
         {cream, .09f},
         {coral, .022f},
         {cream, .022f},
         {coral, .262f}},
        {{k(picture), .13f},
         {k(code), .22f},
         {k(text), .07f},
         {k(program), .15f},
         {k(media), .10f},
         {k(picture), .06f},
         {k(code), .09f},
         {k(other), .03f},
         {k(text), .15f}},
        {{coral, .50f},
         {k(picture), .05f},
         {k(media), .07f},
         {k(program), .05f},
         {k(code), .08f},
         {k(text), .05f},
         {coral, .20f}},
    };
    float y = 700;
    for (const auto& r : ribbons)
        draw_ribbon(c, -10, 1090, y, 20, {.amplitude = 9, .length = 560, .phase = 0.6f}, r), y += 52;

    x = 24;
    for (const float size : {16.f, 20.f, 24.f, 32.f, 40.f, 48.f, 64.f, 128.f}) {
        const auto icon = [&](float left, void (*draw)(Canvas&, float)) {
            const auto t = c.transform(D2D1::Matrix3x2F::Translation(left, 520));
            draw(c, size);
        };
        icon(x, draw_app_icon), icon(x + 530, draw_document_icon);
        x += size + 18;
    }
}

struct Options {
    Stage::Setup setup;
    std::wstring state, file;
    bool both = true;
};

void apply_state(Stage& s, const std::wstring& state) {
    for (std::size_t at = 0; at < state.size();) {
        const auto end = std::min(state.find(L',', at), state.size());
        const auto one = to_utf8(std::wstring_view(state).substr(at, end - at));
        at = end + 1;
        const auto colon = one.find(':');
        const auto verb = one.substr(0, colon),
                   what = colon == one.npos ? std::string() : one.substr(colon + 1);
        if (verb == "hover") s.hover(what);
        if (verb == "press") s.press(what);
        if (verb == "focus") s.focus(what);
        if (verb == "click") s.click(what);
        if (verb == "key") s.key(std::stoi(what));
        if (verb == "wait") s.advance(std::stod(what));
        if (verb == "type") s.type(from_utf8(what));
        s.advance(0.3);
    }
}

bool shoot(const Scene& scene, const Options& options, const fs::path& out) {
    Stage stage(options.setup);
    if (!stage.ready()) return false;
    try {
        scene(stage);
        apply_state(stage, options.state);
    } catch (const std::exception& e) {
        say(L"the scene did not come together: " + from_utf8(e.what()));
        return false;
    }
    Image image;
    const HRESULT hr = stage.render(&image);
    return SUCCEEDED(hr) && SUCCEEDED(save_png(image, out));
}

bool shoot_lab(const Options& options, const fs::path& out) {
    Gfx gfx(options.setup.software);
    TextEngine text;
    if (FAILED(text.init())) return false;
    Image image;
    const float scale = options.setup.scale;
    const Theme& theme = options.setup.dark ? dark_theme() : light_theme();
    const HRESULT hr = render_offscreen(gfx, static_cast<UINT>(1080 * scale), static_cast<UINT>(900 * scale),
                                        96 * scale, image, [&] {
                                            Canvas c(gfx, text, theme, scale, 0);
                                            c.dc()->Clear(c[Tok::bg].d2d());
                                            draw_lab(c);
                                        });
    return SUCCEEDED(hr) && SUCCEEDED(save_png(image, out));
}

}  // namespace

int run_shot(const std::vector<std::wstring>& arguments) {
    if (arguments.size() < 2) {
        for (const auto& [name, scene] : scenes()) say(from_utf8(name));
        return 2;
    }
    Options options;
    for (std::size_t i = 2; i < arguments.size(); ++i) {
        const auto& a = arguments[i];
        const auto next = i + 1 < arguments.size() ? arguments[i + 1] : std::wstring();
        if (a == L"--theme")
            options.setup.dark = next != L"light", options.setup.contrast = next == L"contrast",
            options.both = false, ++i;
        if (a == L"--scale") options.setup.scale = std::wcstof(next.c_str(), nullptr), ++i;
        if (a == L"--state") options.state = next, ++i;
        if (a == L"--open") options.file = next, ++i;
        if (a == L"--warp") options.setup.software = true;
        if (a == L"--size") {
            wchar_t* end = nullptr;
            options.setup.size.w = std::wcstof(next.c_str(), &end);
            if (end && *end) options.setup.size.h = std::wcstof(end + 1, nullptr);
            ++i;
        }
    }
    const auto wanted = to_utf8(arguments[0]);
    const fs::path out = arguments[1];
    int failed = 0, done = 0;
    if (wanted == "lab") return shoot_lab(options, out) ? 0 : 1;
    if (wanted == "file")
        return shoot([&](Stage& s) { open(s, options.file.c_str()); }, options, out) ? 0 : 1;
    if (out.has_extension()) {
        for (const auto& [name, scene] : scenes())
            if (name == wanted) return shoot(scene, options, out) ? 0 : 1;
        say(L"There is no such scene.");
        return 2;
    }
    // A folder: every scene whose name starts with what was asked for, in one or both themes.
    std::error_code ignored;
    fs::create_directories(out, ignored);
    for (const auto& [name, scene] : scenes()) {
        if (wanted != "all" && !name.starts_with(wanted)) continue;
        for (const bool dark : {true, false}) {
            if (!options.both && dark != options.setup.dark) continue;
            auto one = options;
            one.setup.dark = dark;
            const auto suffix =
                options.setup.scale == 1 ? std::wstring() : std::format(L"@{:g}", options.setup.scale);
            failed +=
                !shoot(scene, one,
                       out / std::format(L"{}-{}{}.png", from_utf8(name), dark ? L"dark" : L"light", suffix));
            ++done;
        }
    }
    say(std::format(L"{} pictures, {} failed", done, failed));
    return failed ? 1 : 0;
}

int run_icons(const std::vector<std::wstring>& arguments) {
    if (arguments.empty()) return 2;
    const fs::path folder = arguments[0];
    Gfx gfx;
    TextEngine text;
    if (FAILED(text.init())) return 1;
    const auto write = [&](void (*draw)(Canvas&, float), const wchar_t* name) {
        std::vector<Image> images;
        for (const UINT size : {16u, 20u, 24u, 32u, 40u, 48u, 64u, 128u, 256u}) {
            Image image;
            const HRESULT hr = render_offscreen(gfx, size, size, 96, image, [&] {
                Canvas c(gfx, text, dark_theme(), 1, 0);
                c.dc()->Clear(D2D1::ColorF(0, 0));
                draw(c, static_cast<float>(size));
            });
            if (FAILED(hr)) return false;
            images.push_back(std::move(image));
        }
        return SUCCEEDED(save_ico(images, folder / name)) &&
               SUCCEEDED(save_png(images.back(), (folder / name).replace_extension(L".png")));
    };
    return write(draw_app_icon, L"furl.ico") && write(draw_document_icon, L"furl-file.ico") ? 0 : 1;
}

}  // namespace furl::app
