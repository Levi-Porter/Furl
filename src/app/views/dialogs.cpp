#include "app/views/dialogs.hpp"

#include <format>

#include "app/base/format.hpp"
#include "app/ui/scroll.hpp"
#include "app/ui/text_field.hpp"

namespace furl::app {
namespace {
constexpr TextStyle kSmallPrint{.type = Type::caption, .wrap = true};

// Password -------------------------------------------------------------------------------------

class PasswordBody : public Widget {
  public:
    explicit PasswordBody(bool wrong) : wrong_(wrong) {
        field = add<TextField>(L"Password", L"Password");
        field->tagged("password");
        field->set_password(true);
        field->set_error(wrong);
        field->on_change = [this](const std::wstring&) {
            field->set_error(false), wrong_ = false, repaint();
        };
    }
    [[nodiscard]] Size measure(float max_width) override { return {max_width, 52}; }
    void layout() override {
        Rect r = rect();
        field->place(r.cut_top(32, 4));
        note_ = r;
    }
    void paint(Canvas& c) override {
        paint_children(c);
        if (wrong_)
            c.text(note_, L"That password does not open this archive.", {.type = Type::caption}, c[Tok::bad]);
    }
    TextField* field;

  private:
    bool wrong_;
    Rect note_;
};

// File exists ----------------------------------------------------------------------------------

class ConflictBody : public Widget {
  public:
    explicit ConflictBody(const JobQuestion& q) : q_(q) {
        rest = add<Checkbox>(L"Do the same for the rest");
        rest->tagged("rest");
    }
    [[nodiscard]] Size measure(float max_width) override { return {max_width, 2 * 52 + 8 + 16 + 24}; }
    void layout() override {
        Rect r = rect();
        there_ = r.cut_top(52, 8);
        new_ = r.cut_top(52, 16);
        rest->place(r.cut_top(24));
    }
    void paint(Canvas& c) override {
        card(c, there_, L"Already there", q_.existing_size, q_.existing_modified,
             q_.existing_modified > q_.incoming_modified);
        card(c, new_, L"In the archive", q_.incoming_size, q_.incoming_modified,
             q_.incoming_modified > q_.existing_modified);
        paint_children(c);
    }
    Checkbox* rest;

  private:
    void card(Canvas& c, Rect r, std::wstring_view title, std::uint64_t size, std::uint64_t modified,
              bool newer) {
        c.fill(r, c.theme().dark ? c[Tok::surface2] : c[Tok::surface1], 10);
        c.stroke(r, c[Tok::line], 10);
        const Kind kind = kind_of(q_.destination.filename().wstring());
        r = r.inset(14, 0);
        c.icon(r.cut_left(20, 12), icon_of(kind), c[kind], 20);
        Rect words = r.middle(r.w, 38);
        const Rect first = words.cut_top(19);
        const float used = c.text(first, title, {.type = Type::row_strong}, c[Tok::text1]);
        if (newer) {
            const Rect chip{first.x + used + 8, first.centre().y - 9,
                            c.measure(L"Newer", {.type = Type::caption}).w + 14, 18};
            c.stroke(chip, c[Tok::good], 9);
            c.text(chip, L"Newer", {.type = Type::caption, .align = Align::centre}, c[Tok::good]);
        }
        c.text(words, std::format(L"{}, {}", format_size(size), format_date(modified)),
               {.type = Type::caption, .tabular = true}, c[Tok::text2]);
    }
    JobQuestion q_;
    Rect there_, new_;
};

// Info -----------------------------------------------------------------------------------------

class InfoBody : public Widget {
  public:
    InfoBody(const ArchiveModel& model, const fs::path& path) {
        const auto& info = model.info();
        const auto fact = [&](std::wstring name, std::wstring value) {
            facts_.push_back({std::move(name), std::move(value)});
        };
        const bool own = info.format == Format::furl;
        fact(L"Location", path.parent_path().wstring());
        if (info.created) fact(L"Created", format_date(info.created));
        fact(L"Contents", std::format(L"{}, {}", plural(info.files, L"file", L"files"),
                                      plural(info.folders, L"folder", L"folders")));
        fact(L"Size", std::format(L"{}, packed to {}", format_size(info.bytes_unpacked),
                                  format_size(info.bytes_packed)));
        if (info.bytes_deduplicated)
            fact(L"Duplicates", std::format(L"{} stored only once", format_size(info.bytes_deduplicated)));
        static constexpr std::array<std::wstring_view, 4> levels = {L"None, only packaged", L"Fast",
                                                                    L"Balanced", L"Maximum"};
        // Other programs do not write down how they packed.
        if (own)
            fact(L"Level",
                 std::wstring(levels[std::min<std::size_t>(static_cast<std::size_t>(info.level), 3)]));
        fact(L"Protection", !info.encrypted              ? L"None"
                            : own                        ? L"Password, file names included"
                            : info.format == Format::zip ? L"Password, but not for file names"
                                                         : L"Password");
        fact(L"Format", own ? std::format(L"{}, version {}, {}", info.format_name, info.format_version,
                                          plural(info.blocks, L"block", L"blocks"))
                        : info.can_change ? info.format_name
                                          : info.format_name + L", can only be read");
        if (!info.comment.empty()) fact(L"Comment", info.comment);
        // Many kinds have only one method, and that says no more than the lines above.
        if (own || info.methods.size() > 1) methods_ = info.methods;
    }
    // A screen reader gets the whole table as one text.
    [[nodiscard]] Role role() const override { return Role::text; }
    [[nodiscard]] std::wstring label() const override {
        std::wstring out;
        for (const auto& f : facts_) out += std::format(L"{}: {}\n", f.name, f.value);
        if (!methods_.empty()) out += std::format(L"{}\n", kPacked);
        for (const auto& m : methods_) out += std::format(L"{}: {}\n", m.name, sizes(m));
        return out;
    }
    [[nodiscard]] Size measure(float max_width) override {
        float h = 0;
        for (const auto& f : facts_) h += row_height(f, max_width);
        if (!methods_.empty()) h += 22 + 24 + static_cast<float>(methods_.size()) * 26;
        return {max_width, h};
    }
    void paint(Canvas& c) override {
        Rect r = rect();
        for (const auto& f : facts_) {
            Rect line = r.cut_top(row_height(f, r.w)).inset(0, 3);
            c.text_top(line.cut_left(kName), f.name, {.type = Type::row}, c[Tok::text2]);
            c.text_top(line, f.value, {.type = Type::row, .wrap = true, .tabular = true}, c[Tok::text1]);
        }
        if (methods_.empty()) return;
        r.cut_top(11);
        c.hline(r.x, r.right(), r.y, c[Tok::line]);
        r.cut_top(11);
        c.text(r.cut_top(24), kPacked, {.type = Type::row_strong}, c[Tok::text1]);
        std::uint64_t most = 1;
        for (const auto& m : methods_) most = std::max(most, m.bytes_in);
        const TextStyle number{.type = Type::row, .align = Align::end, .tabular = true};
        for (const auto& m : methods_) {
            Rect line = r.cut_top(26);
            c.text(line.cut_left(kName + 24), m.name, {.type = Type::row}, c[Tok::text2]);
            c.text(line.cut_right(148), sizes(m), number, c[Tok::text2]);
            line.cut_right(16);
            // The long bar is what went in, the solid part what came out.
            const auto share = [&](std::uint64_t v) {
                return std::max(
                    2.f, line.w * static_cast<float>(static_cast<double>(v) / static_cast<double>(most)));
            };
            const Rect bar = line.middle(line.w, 6);
            c.fill({bar.x, bar.y, share(m.bytes_in), bar.h}, c[Tok::accent].alpha(0.28f), 3);
            c.fill({bar.x, bar.y, share(m.bytes_packed), bar.h}, c[Tok::accent], 3);
        }
    }

  private:
    static constexpr float kName = 96;
    static constexpr std::wstring_view kPacked = L"How it was packed";
    struct Fact {
        std::wstring name, value;
    };
    [[nodiscard]] static std::wstring sizes(const MethodShare& m) {
        return std::format(L"{} to {}", format_size(m.bytes_in), format_size(m.bytes_packed));
    }
    [[nodiscard]] float row_height(const Fact& f, float width) const {
        return ui()->text()
                   .measure(f.value, {.type = Type::row, .wrap = true, .tabular = true}, width - kName)
                   .h +
               8;
    }
    std::vector<Fact> facts_;
    std::vector<MethodShare> methods_;
};

}  // namespace

unsigned confirm(Ui& ui, std::wstring title, std::wstring note, std::wstring yes, Button::Look look,
                 std::function<void()> action, std::wstring no) {
    auto dialog = std::make_unique<Dialog>(std::move(title), std::move(note));
    dialog->add_button(std::move(yes), look, std::move(action))->tagged("yes");
    dialog->add_button(std::move(no), Button::Look::plain)->tagged("cancel");
    return ui.open(std::move(dialog))->id();
}

std::unique_ptr<Dialog> make_password_dialog(const std::wstring& archive, bool wrong,
                                             std::function<void(std::wstring)> ok,
                                             std::function<void()> cancel) {
    auto dialog = std::make_unique<Dialog>(L"Password needed",
                                           std::format(L"Type the password for {}.", archive), 420.f);
    dialog->set_icon(Icon::lock, Tok::accent);
    auto* body = dialog->set_body<PasswordBody>(wrong);
    dialog->set_first_focus(body->field);
    dialog
        ->add_button(L"Open", Button::Look::accent,
                     [field = body->field, ok = std::move(ok)] { ok(field->text()); })
        ->tagged("ok");
    dialog->add_button(L"Cancel", Button::Look::plain, cancel)->tagged("cancel");
    dialog->on_cancel = cancel;
    return dialog;
}

std::unique_ptr<Dialog> make_conflict_dialog(const JobQuestion& q,
                                             std::function<void(Conflict, bool)> answer) {
    auto dialog =
        std::make_unique<Dialog>(std::format(L"{} already exists", q.destination.filename().wstring()),
                                 std::format(L"In {}", q.destination.parent_path().wstring()), 460.f);
    dialog->set_icon(Icon::warning, Tok::warn);
    auto* rest = dialog->set_body<ConflictBody>(q)->rest;
    const auto choose = [rest, answer](Conflict choice) {
        return [rest, answer, choice] { answer(choice, rest->on()); };
    };
    dialog->add_button(L"Replace", Button::Look::accent, choose(Conflict::replace))->tagged("replace");
    dialog->add_button(L"Skip", Button::Look::plain, choose(Conflict::skip))->tagged("skip");
    dialog->add_button(L"Keep both", Button::Look::plain, choose(Conflict::rename))->tagged("both");
    dialog->add_button(L"Cancel", Button::Look::plain, [answer] { answer(Conflict::abort, false); })
        ->tagged("cancel");
    dialog->on_cancel = [answer] { answer(Conflict::abort, false); };
    return dialog;
}

std::wstring error_details(const Error& error) {
    static constexpr std::array<std::wstring_view, 15> names = {L"ok",
                                                                L"cancelled",
                                                                L"not found",
                                                                L"access denied",
                                                                L"already exists",
                                                                L"disk full",
                                                                L"input/output error",
                                                                L"not an archive",
                                                                L"unsupported version",
                                                                L"damaged data",
                                                                L"password required",
                                                                L"wrong password",
                                                                L"out of memory",
                                                                L"invalid argument",
                                                                L"not supported"};
    std::wstring out;
    if (!error.detail.empty()) out += error.detail + L"\n";
    if (!error.path.empty()) out += error.path.wstring() + L"\n";
    out += std::format(L"Kind: {}",
                       names[std::min<std::size_t>(static_cast<std::size_t>(error.code), names.size() - 1)]);
    if (error.os_code) {
        std::array<wchar_t, 512> text{};
        FormatMessageW(
            FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS | FORMAT_MESSAGE_MAX_WIDTH_MASK,
            nullptr, error.os_code, 0, text.data(), static_cast<DWORD>(text.size()), nullptr);
        std::wstring words = text.data();
        while (!words.empty() && words.back() == L' ') words.pop_back();
        out += std::format(L"\nWindows error {}: {}", error.os_code, words);
    }
    return out;
}

std::unique_ptr<Dialog> make_error_dialog(const Error& error, std::wstring title) {
    auto dialog = std::make_unique<Dialog>(std::move(title), describe(error), 440.f);
    dialog->set_icon(Icon::error, Tok::bad);
    dialog->set_body<Details>(error_details(error))->tagged("details");
    dialog->add_button(L"Close", Button::Look::plain)->tagged("ok");
    return dialog;
}

std::unique_ptr<Dialog> make_info_dialog(const ArchiveModel& model, const fs::path& path) {
    auto dialog = std::make_unique<Dialog>(path.filename().wstring(), std::wstring{}, 520.f);
    auto* scroll = dialog->set_body<ScrollView>();
    scroll->set_bleed(16);  // the bar lives in the dialog's margin
    scroll->set_content<InfoBody>(model, path)->tagged("facts");
    dialog->add_button(L"Close", Button::Look::plain)->tagged("ok");
    return dialog;
}

// ---------------------------------------------------------------------------------------------
// Details
// ---------------------------------------------------------------------------------------------

Details::Details(std::wstring text) : text_(std::move(text)) {
    toggle_ = add<Button>(L"Details", Icon::chevron_down, Button::Look::ghost);
    toggle_->tagged("toggle-details");
    toggle_->on_click = [this] { open(!open_); };
    copy_ = add<Button>(L"Copy", Icon::copy, Button::Look::ghost);
    copy_->on_click = [this] {
        ui()->host().set_clipboard(text_);
        ui()->toast(L"Copied", Icon::check);
    };
    copy_->show(false);
}

void Details::open(bool on) {
    open_ = on;
    toggle_->set_icon(on ? Icon::chevron_up : Icon::chevron_down);
    copy_->show(on);
    relayout();
}

Size Details::measure(float max_width) {
    if (!open_) return {max_width, 32};
    return {max_width, 32 + 8 + ui()->text().measure(text_, kSmallPrint, max_width - 24).h + 20};
}

void Details::layout() {
    Rect r = rect();
    Rect top = r.cut_top(32);
    const float w = toggle_->measure(0).w;
    toggle_->place(centred_ && !open_ ? top.middle(w, 32) : top.cut_left(w));
    copy_->place(top.cut_right(copy_->measure(0).w));
}

void Details::paint(Canvas& c) {
    paint_children(c);
    if (!open_) return;
    Rect r = rect();
    r.cut_top(40);
    c.fill(r, c.theme().dark ? c[Tok::bg] : c[Tok::surface1], 6);
    c.stroke(r, c[Tok::line], 6);
    c.text_top(r.inset(12, 10), text_, kSmallPrint, c[Tok::text2]);
}

}  // namespace furl::app
