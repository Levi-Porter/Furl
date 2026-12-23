#include "app/views/settings_sheet.hpp"

#include <format>
#include <thread>

#include "app/ui/scroll.hpp"
#include "app/ui/text_field.hpp"
#include "app/views/update_sheet.hpp"

namespace furl::app {
namespace {

constexpr float kRow = 40, kTallRow = 52, kAbout = 48, kGap = 12, kTitle = 24, kIndent = 20;
constexpr TextStyle kSmallPrint{.type = Type::caption, .wrap = true};

// What came of looking for a new version, under the version that is there.
class UpdateState : public Widget {
  public:
    void set(std::wstring text) {
        if (text == text_) return;
        text_ = std::move(text);
        if (ui()) ui()->announce(text_);
        relayout();
    }
    [[nodiscard]] Size measure(float max_width) override {
        return {max_width, text_.empty() ? 0.f : ui()->text().measure(text_, kSmallPrint, max_width).h};
    }
    void paint(Canvas& c) override { c.text_top(rect(), text_, kSmallPrint, c[Tok::text2]); }
    [[nodiscard]] Role role() const override { return text_.empty() ? Role::none : Role::text; }
    [[nodiscard]] std::wstring label() const override { return text_; }

  private:
    std::wstring text_;
};

// Beside the button that closes the sheet.
class Credit : public Widget {
  public:
    [[nodiscard]] Size measure(float max_width) override {
        return {max_width - 16, ui()->text().measure(kText, kSmallPrint, max_width - 16).h};
    }
    void paint(Canvas& c) override { c.text_top(rect(), kText, kSmallPrint, c[Tok::text2]); }
    [[nodiscard]] Role role() const override { return Role::text; }
    [[nodiscard]] std::wstring label() const override { return std::wstring(kText); }

  private:
    static constexpr std::wstring_view kText =
        L"Opens RAR, 7z and others with the library of 7-Zip (GNU LGPL, 7-zip.org).";
};

class SettingsBody : public Widget, public UpdateWatcher {
  public:
    explicit SettingsBody(App& app)
        : app_(app), cores_(static_cast<int>(std::max(1u, std::thread::hardware_concurrency()))) {
        tagged("settings-body");
        auto& s = app_.settings;
        theme_ = add<Segmented>(L"Theme", std::vector<std::wstring>{L"System", L"Light", L"Dark"});
        theme_->tagged("theme");
        theme_->select(static_cast<int>(s.theme), false);
        theme_->on_change = [this](int i) {
            app_.settings.theme = static_cast<ThemeChoice>(i), app_.apply_theme(), app_.save_settings();
        };

        level_ = add<Segmented>(L"Level for new archives",
                                std::vector<std::wstring>{L"Fast", L"Balanced", L"Maximum"});
        level_->tagged("default-level");
        level_->select(std::clamp(static_cast<int>(s.level) - 1, 0, 2), false);
        level_->on_change = [this](int i) {
            app_.settings.level = static_cast<Level>(i + 1), app_.save_settings();
        };

        place_ = add<Segmented>(L"New archives go",
                                std::vector<std::wstring>{L"Next to the files", L"In a folder"});
        place_->tagged("place");
        place_->select(s.beside ? 0 : 1, false);
        place_->on_change = [this](int i) {
            app_.settings.beside = i == 0;
            app_.save_settings();
            relayout();
        };
        folder_ = add<TextField>(L"Folder for new archives", L"Choose a folder");
        folder_->tagged("default-folder");
        folder_->set_text(s.folder.wstring());
        folder_->on_change = [this](const std::wstring& text) {
            app_.settings.folder = text, app_.save_settings();
        };
        browse_ = add<Button>(L"Browse");
        browse_->on_click = [this] {
            const auto picked = app_.host.pick_folder(L"Put new archives in", app_.settings.folder);
            if (!picked.empty())
                folder_->set_text(picked.wstring()), app_.settings.folder = picked, app_.save_settings();
        };

        threads_ = add<Slider>(L"Processor cores to use", 1, cores_);
        threads_->tagged("cores");
        threads_->set(s.threads ? static_cast<int>(s.threads) : cores_);
        threads_->on_change = [this](int n) {
            app_.settings.threads = n >= cores_ ? 0 : static_cast<unsigned>(n), app_.save_settings();
        };

        open_ = add<Switch>(L"Open .furl files with Furl");
        open_->tagged("explorer-open");
        menu_ = add<Switch>(L"Show Furl in the right-click menu");
        menu_->tagged("explorer-menu");
        others_ = add<Switch>(L"Also for ZIP, 7z, RAR, TAR and others",
                              L"Adds Furl to their menus. The program that opens them stays the same.");
        others_->tagged("explorer-others");
        for (auto* control : {open_, menu_, others_})
            control->on_change = [this](bool) { explorer_changed(); };
        show_explorer(false);

        state_ = add<UpdateState>();
        state_->tagged("update-state");
        check_ = add<Button>(L"Check for updates");
        check_->tagged("check-updates");
        check_->on_click = [this] { app_.check_for_updates(); };
        get_ = add<Button>(L"Update", Icon::none, Button::Look::accent);
        get_->tagged("get-update");
        get_->on_click = [this] { app_.show_update(); };
        look_for_ = add<Switch>(L"Look for updates when Furl starts");
        look_for_->tagged("look-for-updates");
        look_for_->set_on(s.look_for_updates, false);
        look_for_->on_change = [this](bool on) { app_.settings.look_for_updates = on, app_.save_settings(); };
        updates_changed();
    }

    void updates_changed() override {
        using enum UpdateStatus::Stage;
        const auto s = app_.update_status();
        const bool there = app_.update_offered();
        // One button takes the place of the other, together with the focus.
        const bool had = ui() && ui()->focused() == (there ? check_ : get_);
        state_->set(there                 ? available_text(s.latest)
                    : s.stage == checking ? std::wstring(L"Checking...")
                    : s.stage == current  ? std::wstring(L"Furl is up to date")
                                          : app_.update_failure());
        check_->show(!there), get_->show(there);
        check_->enable(app_.updates() != nullptr);  // also while checking, or the focus would get lost
        if (had) ui()->focus(there ? get_ : check_, ui()->focus_visible());
    }

    [[nodiscard]] Size measure(float max_width) override {
        const float folder = app_.settings.beside ? 0.f : 44.f;
        return {max_width, 3 * kTitle + 3 * kGap + 7 * kRow + kTallRow + folder + about_height(max_width)};
    }

    void layout() override {
        Rect r = rect();
        const auto control = [](Rect row, Widget* w, float width) {
            w->place(row.inset(16, 0).cut_right(width).middle(width, 32));
        };
        // Right under the title of the sheet, which says it all.
        look_ = r.cut_top(kRow, kGap);
        control(look_, theme_, theme_->measure(0).w);

        titles_[0] = r.cut_top(kTitle);
        const bool folder = !app_.settings.beside;
        packing_ = r.cut_top(3 * kRow + (folder ? 44.f : 0.f), kGap);
        Rect inner = packing_;
        control(inner.cut_top(kRow), level_, level_->measure(0).w);
        control(inner.cut_top(kRow), place_, place_->measure(0).w);
        folder_->show(folder), browse_->show(folder);
        if (folder) {
            Rect line = inner.cut_top(44).inset(16, 0);
            browse_->place(line.cut_right(browse_->measure(0).w, 8).middle(browse_->measure(0).w, 32));
            folder_->place(line.middle(line.w, 32));
        }
        control(inner, threads_, std::min(220.f, inner.w * 0.42f));

        titles_[1] = r.cut_top(kTitle);
        explorer_ = r.cut_top(2 * kRow + kTallRow, kGap);
        inner = explorer_;
        open_->place(inner.cut_top(kRow).inset(16, 4));
        menu_->place(inner.cut_top(kRow).inset(16, 4));
        // Set in, because it depends on the two above.
        Rect sub = inner.cut_top(kTallRow).inset(16, 0);
        sub.cut_left(kIndent);
        others_->place(sub.middle(sub.w, others_->measure(sub.w).h));

        titles_[2] = r.cut_top(kTitle);
        const float height = about_height(r.w);
        about_ = r.cut_top(height + kRow);
        inner = about_;
        Rect line = inner.cut_top(height).inset(16, 0);
        const float w = std::max(get_->measure(0).w, check_->measure(0).w);
        const Rect place = line.cut_right(w, kButtonGap).middle(w, 32);
        const float own = std::max(88.f, get_->measure(0).w);
        check_->place(place), get_->place({place.right() - own, place.y, own, place.h});
        roll_ = line.cut_left(kRoll, kRollGap);
        const float below = state_->measure(line.w).h;
        Rect words = line.middle(line.w, 20 + below);
        version_ = words.cut_top(20);
        state_->place(words);
        look_for_->place(inner.inset(16, 4));
    }

    void paint(Canvas& c) override {
        static constexpr std::array<std::wstring_view, 3> titles = {L"New archives", L"Explorer", L"About"};
        for (std::size_t i = 0; i < titles.size(); ++i)
            c.text_top(titles_[i], titles[i], {.type = Type::row_strong}, c[Tok::text2]);
        const auto card = [&](const Rect& r) {
            c.fill(r, c.theme().dark ? c[Tok::surface2] : c[Tok::surface1], 10);
            c.stroke(r, c[Tok::line], 10);
        };
        const auto name = [&](const Rect& row, std::wstring_view text) {
            c.text(row.inset(16, 0), text, {.type = Type::body}, c[Tok::text1]);
        };
        const auto rule = [&](const Rect& r, float y) { c.hline(r.x + 16, r.right() - 16, y, c[Tok::line]); };

        card(look_), name(look_, L"Theme");
        card(packing_);
        Rect r = packing_;
        name(r.cut_top(kRow), L"Level");
        rule(packing_, r.y);
        name(r.cut_top(kRow), L"Save in");
        if (!app_.settings.beside) r.cut_top(44);
        rule(packing_, r.y);
        const int used = threads_->get();
        const auto label = L"Processor use";
        const float w = c.text(r.inset(16, 0), label, {.type = Type::body}, c[Tok::text1]);
        c.text({r.x + 16 + w + 10, r.y, 160, r.h},
               used >= cores_ ? std::format(L"all {} threads", cores_)
                              : std::format(L"{} of {} threads", used, cores_),
               {.type = Type::row, .tabular = true}, c[Tok::text2]);
        card(explorer_);
        rule(explorer_, explorer_.y + kRow);
        c.hline(explorer_.x + 16 + kIndent, explorer_.right() - 16, explorer_.y + 2 * kRow, c[Tok::line]);
        card(about_);
        rule(about_, about_.bottom() - kRow);
        Roll::fitted(32, c.scale()).draw_still(c, roll_, brand_bands(c.theme()));
        c.text(version_, std::format(L"Furl {}", kVersion), {.type = Type::body_strong}, c[Tok::text1]);
        paint_children(c);
    }

  private:
    static constexpr float kRoll = 42, kRollGap = 12, kButtonGap = 16;
    // Of its first part. What went wrong can take a second line.
    [[nodiscard]] float about_height(float width) const {
        const float words =
            width - 32 - kRoll - kRollGap - kButtonGap - std::max(get_->measure(0).w, check_->measure(0).w);
        return std::max(kAbout, 20 + state_->measure(words).h + 12);
    }

    void explorer_changed() {
        const ExplorerWish wish{.open = open_->on(), .menu = menu_->on(), .others = others_->on()};
        if (!app_.host.set_explorer(wish, app_.settings.explorer))
            ui()->toast(L"Windows did not allow that change.", Icon::warning);
        show_explorer(true);
        app_.save_settings();
    }
    // The switches say what is in the registry, which other programs can change as well.
    void show_explorer(bool animate) {
        const auto& s = app_.settings.explorer;
        const auto& host = app_.host;
        const bool open = host.explorer_on(s.open), menu = host.explorer_on(s.menu);
        const bool others = s.others && (!open || host.explorer_on(s.open_others)) &&
                            (!menu || host.explorer_on(s.menu_others));
        const auto set = [&](Switch* control, bool on) {
            if (control->on() != on || !animate) control->set_on(on, animate);
        };
        set(open_, open), set(menu_, menu), set(others_, others);
        others_->enable(open || menu);
        others_->set_tooltip(others_->enabled() ? L"" : L"Turn on one of the two above first");
    }

    App& app_;
    int cores_;
    Segmented* theme_;
    Segmented* level_;
    Segmented* place_;
    TextField* folder_;
    Button* browse_;
    Slider* threads_;
    Switch* open_;
    Switch* menu_;
    Switch* others_;
    UpdateState* state_;
    Button* check_;
    Button* get_;
    Switch* look_for_;
    Rect look_, packing_, explorer_, about_, roll_, version_;
    std::array<Rect, 3> titles_;
};

}  // namespace

std::unique_ptr<Dialog> make_settings_sheet(App& app) {
    auto sheet = std::make_unique<Dialog>(L"Settings", std::wstring{}, 580.f);
    auto* scroll = sheet->set_body<ScrollView>();
    scroll->set_bleed(16);  // the bar lives in the sheet's margin
    scroll->set_content<SettingsBody>(app);
    sheet->add_button(L"Done", Button::Look::accent)->tagged("ok");
    sheet->set_corner(sheet->add<Credit>());
    return sheet;
}

}  // namespace furl::app
