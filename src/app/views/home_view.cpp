#include "app/views/home_view.hpp"

#include <format>

#include "app/base/format.hpp"
#include "app/ui/menu.hpp"

namespace furl::app {
namespace {
constexpr float kRibbon = 18, kMaxWidth = 960;
constexpr float kFolderFrom = 640;  // narrower lists leave the folder column out
}  // namespace

// ---------------------------------------------------------------------------------------------
// Recent
// ---------------------------------------------------------------------------------------------

RecentList::RecentList(App& app) : app_(app) {
    click_opens_ = true;
    tagged("recent");
}

std::size_t RecentList::count() const {
    return app_.settings.recent.size();
}

void RecentList::paint_row(Canvas& c, std::size_t row, const Rect& r, const RowLook& look) {
    const auto& item = app_.settings.recent[row];
    if (look.hot) {
        c.fill(r, c[Tok::surface2], 6);
        c.stroke(r, c[Tok::line], 6);
    }
    if (look.ring) c.stroke(r.inset(1), c[Tok::focus], 6, 2);
    Rect line = r.inset(10, 0);
    const auto stripes = simplify(item.stripes, 5);
    Roll::fitted(22, c.scale()).draw_still(c, line.cut_left(30, 10), bands_of(c.theme(), stripes));
    const TextStyle number{.type = Type::row, .align = Align::end, .tabular = true};
    c.text(line.cut_right(96), format_day(item.opened), {.type = Type::row, .align = Align::end},
           c[Tok::text2]);
    c.text(line.cut_right(96), saved_text(item.size, item.packed), number, c[Tok::text2]);
    c.text(line.cut_right(84, 16), format_size(item.packed), number, c[Tok::text2]);
    if (r.w >= kFolderFrom) {
        auto folder = item.path.parent_path().wstring();
        const Rect box = line.cut_right(line.w * 0.52f);
        c.text(box, ui()->text().fit_middle(folder, Type::row, box.w), {.type = Type::row}, c[Tok::text2]);
        line.cut_right(16);
    }
    c.text(line, item.path.filename().wstring(), {.type = Type::row_strong}, c[Tok::text1]);
}

std::wstring RecentList::row_label(std::size_t row) const {
    const auto& item = app_.settings.recent[row];
    return std::format(L"{}, {}, {}", item.path.filename().wstring(), item.path.parent_path().wstring(),
                       format_size(item.packed));
}

void RecentList::activate(std::size_t row) {
    const auto path = app_.settings.recent[row].path;
    app_.open_archive(path);
}

void RecentList::forget(std::size_t row) {
    const auto path = app_.settings.recent[row].path;
    app_.settings.forget(path);
    app_.save_settings();
    rows_changed(true);
}

bool RecentList::key_down(const KeyEvent& e) {
    if (e.vk == VK_DELETE && focus_row() != kNone) return forget(focus_row()), true;
    return ListBase::key_down(e);
}

void RecentList::row_menu(std::size_t row, Point at) {
    if (row == kNone) return;
    const auto path = app_.settings.recent[row].path;
    std::vector<MenuItem> items;
    items.push_back(
        {.text = L"Open", .icon = Icon::open_file, .action = [this, path] { app_.open_archive(path); }});
    items.push_back({.text = L"Unfurl to...",
                     .help = L"Extract to a folder",
                     .icon = Icon::extract,
                     .action = [this, path] { app_.run_command_line({L"--extract", path.wstring()}); }});
    items.push_back({.text = L"Show in folder", .icon = Icon::folder_open, .action = [this, path] {
                         app_.host.reveal(path);
                     }});
    items.push_back(MenuItem::line());
    items.push_back(
        {.text = L"Remove from list", .icon = Icon::remove, .shortcut = L"Del", .action = [this, row] {
             forget(row);
         }});
    open_menu(*ui(), at, std::move(items));
}

// ---------------------------------------------------------------------------------------------
// Home
// ---------------------------------------------------------------------------------------------

HomeView::HomeView(App& app) : View(app) {
    create_ = add<Button>(L"Furl files", Icon::add, Button::Look::accent);
    create_->tagged("create");
    create_->set_tooltip(L"Create a new archive");
    create_->on_click = [this] { app_.show_create(); };
    open_ = add<Button>(L"Open archive", Icon::open_file);
    open_->tagged("open");
    open_->on_click = [this] {
        if (const auto path = app_.host.pick_archive(); !path.empty()) app_.open_archive(path);
    };
    recent_ = add<RecentList>(app);
}

void HomeView::shown() {
    stir(1);
}

void HomeView::stir(double energy) {
    if (!Motion::enabled) return;
    if (energy_ <= 0) last_ = now();
    energy_ = std::max(energy_, energy);
    repaint();
}

void HomeView::mouse_move(const MouseEvent& e) {
    // A hand brushing past the ribbon sets it going.
    if (last_mouse_.x >= 0 && std::abs(e.at.y - ribbon_y_) < 34) {
        const double speed = std::abs(e.at.x - last_mouse_.x) + std::abs(e.at.y - last_mouse_.y);
        stir(std::min(1.0, energy_ + speed / 160));
    }
    last_mouse_ = e.at;
}

void HomeView::layout() {
    Rect r = rect();
    const bool list = recent_->count() > 0;
    // The ribbon has the upper third to itself; without a list everything moves towards the middle.
    const float above = std::clamp(r.h * (list ? 0.235f : 0.42f), 92.f, 380.f);
    ribbon_y_ = std::round(r.y + above * (list ? 0.50f : 0.60f));
    r.cut_top(above);
    headline_ = r.cut_top(38, 4);
    hint_ = r.cut_top(20, 20);
    Rect buttons = r.cut_top(32, 32);
    const float a = std::max(148.f, create_->measure(0).w), b = std::max(148.f, open_->measure(0).w);
    buttons = buttons.middle(a + b + 10, 32);
    create_->place(buttons.cut_left(a, 10));
    open_->place(buttons);

    recent_->show(list);
    Rect box = r.inset(24, 0);
    if (box.w > kMaxWidth) box = box.middle(kMaxWidth, box.h);
    recent_title_ = box.cut_top(24, 4).inset(10, 0);
    box.cut_bottom(12);
    // Only whole rows; what does not fit is a taller window away.
    const float rows = std::min(static_cast<float>(recent_->count()), std::floor(box.h / 32));
    recent_->place(box.cut_top(rows * 32));
}

void HomeView::drag(const DragFiles* files) {
    dragging_ = files != nullptr;
    lift_.go(dragging_ ? 1.f : 0.f, now(), 0.28);
    if (files) {
        single_ = files->single_archive();
        held_ = single_ ? Stripes{} : glance(files->paths);
        held_name_ = files->paths.size() == 1 ? files->paths[0].filename().wstring()
                                              : plural(files->paths.size(), L"item", L"items");
        tint_.snap(0);
        tint_.go(1, now(), 0.42, Ease::in_out);
        stir(1);
    } else {
        tint_.go(0, now(), 0.24);
    }
    repaint();
}

void HomeView::drop(std::vector<fs::path> paths) {
    if (DragFiles{paths}.single_archive()) {
        app_.open_archive(paths.front());
    } else {
        app_.show_create(std::move(paths));
    }
}

void HomeView::paint(Canvas& c) {
    if (energy_ > 0) {
        const double dt = std::clamp(c.now() - last_, 0.0, 0.05);
        last_ = c.now();
        phase_ += dt * (0.25 + 1.5 * energy_) * std::min(1.0, energy_ * 4);
        energy_ = dragging_ ? std::max(0.35, energy_ - dt * 0.25) : energy_ - dt * 0.24;
        if (energy_ > 0) c.request_frame();
    }
    const float lift = c.follow(lift_), tint = c.follow(tint_);
    const float energy = static_cast<float>(std::max(0.0, energy_));

    // At rest the ribbon is coral with one stripe of each content colour. Held files bring their own stripes:
    // they come in from the right, where new ribbon always enters.
    const Color coral = c.theme().roll_coral;
    std::vector<Band> bands = {{coral, 0.56f}};
    for (const Kind kind : {Kind::picture, Kind::media, Kind::program, Kind::code, Kind::text})
        bands.push_back({c.theme().ribbon(kind), 0.044f});
    bands.push_back({coral, 0.22f});
    if (tint > 0 && !held_.empty()) {
        const float seam = 1 - tint;
        float kept = 0;
        std::vector<Band> left;
        for (const auto& b : bands) {
            if (kept < seam) left.push_back({b.color, std::min(b.share, seam - kept)});
            kept += b.share;
        }
        bands = std::move(left);
        float at = 0;
        for (const auto& s : held_) {
            const float from = std::max(at, seam), to = at + s.share;
            if (to > from) bands.push_back({c.theme().ribbon(s.kind), to - from});
            at = to;
        }
    }
    const Rect& r = rect();
    // Inside the outline that shows while something is held over the window, the ribbon ends at its edges.
    auto clip = std::make_unique<Canvas::Scope>(c.clip(r.inset(9 * lift, 0)));
    draw_ribbon(c, r.x - 20, r.right() + 20, ribbon_y_ - 8 * lift, kRibbon + 2 * lift,
                {.amplitude = 6.5f + 2.5f * energy,
                 .length = std::max(420.f, r.w * 0.52f),
                 .phase = static_cast<float>(phase_),
                 .lift = 26 * lift},
                bands);
    clip.reset();

    const auto headline = !dragging_ ? L"Drop files here to furl them"
                          : single_  ? L"Release to open"
                                     : L"Release to create an archive";
    c.text(headline_, headline, {.type = Type::title, .align = Align::centre}, c[Tok::text1]);
    const TextStyle hint{.type = Type::body, .align = Align::centre};
    c.text(hint_, L"or open an archive to look inside", hint, c[Tok::text2].alpha(1 - lift));
    if (lift > 0) c.text(hint_, held_name_, hint, c[Tok::text2].alpha(lift));
    if (recent_->visible()) c.text(recent_title_, L"Recent", {.type = Type::row_strong}, c[Tok::text2]);
    paint_children(c);
}

}  // namespace furl::app
