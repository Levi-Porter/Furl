#include "app/views/update_sheet.hpp"

#include <format>

#include "app/ui/scroll.hpp"

namespace furl::app {
namespace {

using Stage = UpdateStatus::Stage;

// The sentences from the release, each with a dot in front. Versions are small headings when there are
// several.
class Notes : public Widget {
  public:
    explicit Notes(const std::vector<VersionNotes>& notes) {
        for (const auto& version : notes) {
            if (version.items.empty()) continue;
            if (notes.size() > 1) lines_.push_back({version.version.text(), true});
            for (const auto& text : version.items) lines_.push_back({text, false});
        }
    }
    [[nodiscard]] bool empty() const { return lines_.empty(); }

    [[nodiscard]] Size measure(float max_width) override {
        return {max_width, arrange({0, 0, max_width, 0})};
    }
    void layout() override { arrange(rect()); }
    void paint(Canvas& c) override {
        for (const auto& line : lines_) {
            if (line.heading) {
                c.text_top(line.place, line.text, kHeading, c[Tok::text2]);
                continue;
            }
            c.circle({line.place.x - 11, line.place.y + 9}, 2, c[Tok::accent]);
            c.text_top(line.place, line.text, kSentence, c[Tok::text1]);
        }
    }

    [[nodiscard]] Role role() const override { return Role::list; }
    [[nodiscard]] std::wstring label() const override { return L"What is new"; }
    [[nodiscard]] std::pair<std::size_t, std::size_t> items() const override { return {0, lines_.size()}; }
    [[nodiscard]] Item item(std::size_t i) const override {
        return {.name = lines_[i].text, .rect = lines_[i].place, .role = Role::text};
    }

  private:
    static constexpr TextStyle kHeading{.type = Type::row_strong}, kSentence{.type = Type::row, .wrap = true};
    struct Line {
        std::wstring text;
        bool heading;
        Rect place{};
    };
    // Returns the height of all lines.
    float arrange(const Rect& r) {
        float y = r.y;
        for (auto& line : lines_) {
            if (line.heading && y > r.y) y += 8;
            const float x = line.heading ? 0.f : 18.f;
            const auto size = ui()->text().measure(line.text, line.heading ? kHeading : kSentence, r.w - x);
            line.place = {r.x + x, y, r.w - x, size.h};
            y += size.h + 6;
        }
        return std::max(0.f, y - r.y - 6);
    }
    std::vector<Line> lines_;
};

// Under the notes: what will happen, what is going on, or what went wrong.
class Progress : public Widget {
  public:
    void say(std::wstring text, Tok ink) { text_ = std::move(text), ink_ = ink, share_ = -1, relayout(); }
    void percent(double share) {
        if (share_ < 0) relayout();
        text_ = std::format(L"Downloading... {:.0f}%", std::floor(share * 100));
        ink_ = Tok::text2, share_ = static_cast<float>(std::clamp(share, 0.0, 1.0));
        repaint();
    }
    [[nodiscard]] const std::wstring& text() const { return text_; }

    [[nodiscard]] Size measure(float max_width) override {
        return {max_width, std::max(36.f, ui()->text().measure(text_, kStyle, max_width).h)};
    }
    void paint(Canvas& c) override {
        Rect r = rect();
        if (share_ < 0) return void(c.text_top(r, text_, kStyle, c[ink_]));
        c.text(r.cut_top(20, 6), text_, kStyle, c[ink_]);
        const Rect bar = r.cut_top(6);
        c.fill(bar, c[Tok::text3].alpha(0.28f), 3);
        if (share_ > 0) c.fill({bar.x, bar.y, std::max(6.f, bar.w * share_), bar.h}, c[Tok::accent], 3);
    }
    [[nodiscard]] Role role() const override { return share_ < 0 ? Role::text : Role::progress; }
    [[nodiscard]] std::wstring label() const override {
        return share_ < 0 ? text_ : std::wstring(L"Downloading");
    }
    [[nodiscard]] std::wstring value() const override {
        return share_ < 0 ? std::wstring() : std::format(L"{:.0f}%", std::floor(share_ * 100));
    }

  private:
    static constexpr TextStyle kStyle{.type = Type::row, .wrap = true, .tabular = true};
    std::wstring text_;
    Tok ink_ = Tok::text2;
    float share_ = -1;  // of the download; negative when there is none
};

class Body : public Widget {
  public:
    explicit Body(const std::vector<VersionNotes>& notes) {
        scroll = add<ScrollView>();
        scroll->set_bleed(16);  // the bar lives in the sheet's margin
        notes_ = scroll->set_content<Notes>(notes);
        progress = add<Progress>();
        progress->tagged("update-progress");
    }
    [[nodiscard]] Size measure(float max_width) override {
        const float notes = notes_->empty() ? 0.f : std::min(kMostNotes, notes_->measure(max_width).h) + kGap;
        return {max_width, notes + progress->measure(max_width).h};
    }
    void layout() override {
        Rect r = rect();
        progress->place(r.cut_bottom(progress->measure(r.w).h, kGap));
        scroll->show(!notes_->empty());
        scroll->place(r);
    }
    ScrollView* scroll;
    Progress* progress;

  private:
    static constexpr float kGap = 16, kMostNotes = 264;
    Notes* notes_;
};

class UpdateSheet : public Dialog, public UpdateWatcher {
  public:
    UpdateSheet(App& app, const UpdateStatus& s)
        : Dialog(available_text(s.latest), std::format(L"You have {}.", Version::current().text()), 460.f),
          app_(app),
          installed_(app.updates()->installed()) {
        tagged("update-sheet");
        body_ = set_body<Body>(s.notes);
        main_ = add_button(L"Update now", Button::Look::accent, [this] { go(); }, true);
        main_->tagged("update-now");
        other_ = add_button(L"Later", Button::Look::plain, [this] { leave(); }, true);
        other_->tagged("update-later");
        updates_changed();
    }

    void updates_changed() override {
        const auto s = app_.update_status();
        const Show before = std::exchange(show_, what_to_show());
        const bool loading = show_ == Show::loading;
        // What keeps us from starting. A download that was cancelled may need a moment to notice.
        std::wstring wait;
        if (show_ == Show::offer || show_ == Show::failed) {
            if (app_.job()) {
                wait = L"Wait until Furl has finished what it is doing.";
            } else if (s.stage == Stage::downloading) {
                wait = L"Stopping the download...";
            }
        }
        main_->show(!loading);
        main_->set_text(show_ == Show::page     ? L"Open download page"
                        : show_ == Show::failed ? L"Try again"
                                                : L"Update now");
        main_->enable(wait.empty());
        main_->set_tooltip(wait);
        other_->set_text(loading ? L"Cancel" : L"Later");

        auto& line = *body_->progress;
        const auto had = line.text();
        if (loading) {
            line.percent(s.progress);
        } else if (!wait.empty()) {
            line.say(wait, Tok::text2);
        } else if (show_ == Show::failed) {
            line.say(app_.update_failure(), Tok::bad);
        } else if (show_ == Show::page) {
            line.say(L"This copy was not put here by the installer, so it cannot replace itself.",
                     Tok::text2);
        } else {
            line.say(L"Furl closes for a moment and opens again.", Tok::text2);
        }
        if (!ui() || closing()) return;
        // Percentages are there to be asked for; everything else is said once.
        if (loading ? before != show_ : line.text() != had)
            ui()->announce(loading ? std::wstring(L"Downloading") : line.text());
        if (ui()->top() != this) return;
        if (!ui()->focused() || (show_ == Show::failed && before != show_))
            ui()->focus(main_->visible() && main_->enabled() ? main_ : other_, ui()->focus_visible());
    }

    [[nodiscard]] Widget* first_focus() override { return main_->enabled() ? main_ : other_; }
    // Escape stops the download first, like the button. Once more, and the sheet is gone.
    bool dismiss() override {
        if (show_ != Show::loading) return true;
        app_.cancel_update();
        return false;
    }
    bool key_down(const KeyEvent& e) override {
        const float by = e.vk == VK_DOWN    ? 48.f
                         : e.vk == VK_UP    ? -48.f
                         : e.vk == VK_NEXT  ? 220.f
                         : e.vk == VK_PRIOR ? -220.f
                                            : 0.f;
        if (by != 0) return body_->scroll->wheel({.dy = by}), true;
        return Dialog::key_down(e);
    }

  private:
    enum class Show { offer, page, loading, failed };
    [[nodiscard]] Show what_to_show() const {
        if (!installed_) return Show::page;
        if (app_.updating()) return Show::loading;
        return app_.update_failure().empty() ? Show::offer : Show::failed;
    }
    void go() {
        if (show_ != Show::page) return app_.update_now();
        app_.host.open_page(app_.updates()->page());
        close();
    }
    void leave() { show_ == Show::loading ? app_.cancel_update() : close(); }

    App& app_;
    const bool installed_;
    Body* body_;
    Button* main_;
    Button* other_;
    Show show_ = Show::offer;
};

}  // namespace

std::wstring available_text(const Version& version) {
    return std::format(L"Furl {} is available", version.text());
}

std::unique_ptr<Dialog> make_update_sheet(App& app) {
    return std::make_unique<UpdateSheet>(app, app.update_status());
}

}  // namespace furl::app
