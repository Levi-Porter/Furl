#include "app/ui/dialog.hpp"

namespace furl::app {
namespace {
constexpr TextStyle kTitle{.type = Type::heading, .wrap = true};
constexpr TextStyle kMessage{.type = Type::body, .wrap = true};
constexpr float kButtons = 32;
}  // namespace

Dialog::Dialog(std::wstring title, std::wstring message, float width)
    : title_(std::move(title)), message_(std::move(message)), width_(width) {}

void Dialog::set_message(std::wstring message) {
    message_ = std::move(message);
    relayout();
}

Button* Dialog::add_button(std::wstring text, Button::Look look, std::function<void()> action, bool stay) {
    auto* button = add<Button>(std::move(text), Icon::none, look);
    button->on_click = [this, action = std::move(action), stay] {
        const auto run = action;  // closing may drop this closure
        if (!stay) close();
        if (run) run();
    };
    buttons_.push_back(button);
    return button;
}

Button* Dialog::main_button() const {
    const auto it = std::ranges::find_if(buttons_, [](const Button* b) { return b->visible(); });
    return it == buttons_.end() ? nullptr : *it;
}

Widget* Dialog::first_focus() {
    return first_focus_ ? first_focus_ : main_button();
}

bool Dialog::dismiss() {
    if (on_cancel) {
        const auto run = on_cancel;
        ui()->close(this);
        run();
        return false;
    }
    return true;
}

bool Dialog::key_down(const KeyEvent& e) {
    if (auto* main = main_button(); main && e.vk == VK_RETURN && !e.mods.ctrl && !e.mods.alt) {
        if (!e.repeat) main->invoke();
        return true;
    }
    // Left and right walk along the buttons, as in a message box.
    if (e.vk == VK_LEFT || e.vk == VK_RIGHT) {
        const auto it = std::ranges::find(buttons_, static_cast<const Widget*>(ui()->focused()),
                                          [](const Button* b) { return static_cast<const Widget*>(b); });
        if (it != buttons_.end()) {
            const auto i = it - buttons_.begin(), n = static_cast<std::ptrdiff_t>(buttons_.size());
            ui()->focus(buttons_[static_cast<std::size_t>((i + (e.vk == VK_LEFT ? n - 1 : 1)) % n)], true);
            return true;
        }
    }
    return false;
}

void Dialog::layout() {
    const Rect all = rect();
    const float width = std::min(width_, all.w - 32), inner = width - 2 * kPad;
    auto& text = ui()->text();
    const float text_width = inner - (icon_ != Icon::none ? 32.f : 0.f);
    const float title = std::ceil(text.shape(title_, kTitle, text_width).height);
    const float message = message_.empty() ? 0.f : text.measure(message_, kMessage, text_width).h + 8;
    const float fixed = kPad + title + message + (buttons_.empty() ? 0.f : 24 + kButtons) + kPad;
    const float top_limit = ui()->frame_height() + 8, room = all.h - top_limit - 16;
    float body = 0;
    if (body_ && body_->visible()) body = std::min(body_->measure(inner).h, room - fixed - 16);
    const float height = fixed + (body > 0 ? body + 16 : 0);
    card_ = {(all.w - width) / 2, std::max(top_limit, (all.h - height) / 2), width, height};
    // Whole pixels keep the hairlines crisp.
    card_.x = std::round(card_.x), card_.y = std::round(card_.y);

    Rect r = card_.inset(kPad);
    r.cut_top(title + message);
    if (!buttons_.empty()) {
        Rect row = r.cut_bottom(kButtons, 24);
        for (auto it = buttons_.rbegin(); it != buttons_.rend(); ++it) {
            if (!(*it)->visible()) continue;
            const float w = std::max(88.f, (*it)->measure(row.w).w);
            (*it)->place(row.cut_right(w, 8));
        }
        if (corner_) {
            const auto size = corner_->measure(row.w);
            corner_->place({row.x, row.y + (row.h - size.h) / 2, std::min(size.w, row.w), size.h});
        }
    }
    if (body_) r.cut_top(16), body_->place({r.x, r.y, r.w, body});
}

void Dialog::paint(Canvas& c) {
    const float in = shown(c);
    const bool dark = c.theme().dark;
    c.fill(rect(), Color{0, 0, 0, (dark ? 0.50f : 0.32f) * in});
    const auto rise = c.transform(
        D2D1::Matrix3x2F::Translation(0, closing() ? 0 : (1 - in) * static_cast<float>(Motion::kRise)));
    const auto fade = c.layer(in, card_.inset(-70));
    c.shadow(card_, 10, 44, 14, dark ? 0.60f : 0.24f);
    c.fill(card_, dark ? c[Tok::surface1] : c[Tok::bg], 10);
    c.stroke(card_, dark ? c[Tok::line_strong] : c[Tok::line], 10);

    Rect r = card_.inset(kPad);
    if (icon_ != Icon::none) {
        const Rect icon = r.cut_left(20, 12);
        c.icon({icon.x, icon.y + 2, 20, 20}, icon_, c[icon_color_], 20);
    }
    const auto& title = ui()->text().shape(title_, kTitle, r.w);
    c.text_top(r, title_, kTitle, c[Tok::text1]);
    r.cut_top(std::ceil(title.height), 8);
    if (!message_.empty()) c.text_top(r, message_, kMessage, c[Tok::text2]);
    paint_children(c);
}

}  // namespace furl::app
