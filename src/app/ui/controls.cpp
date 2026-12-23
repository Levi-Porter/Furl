#include "app/ui/controls.hpp"

#include <format>
#include <numeric>

#include "app/base/format.hpp"
#include "app/ui/ui.hpp"

namespace furl::app {
namespace {

constexpr float kRadius = 6;

struct ButtonColors {
    Color fill, border, text;
};

ButtonColors button_colors(const Canvas& c, Button::Look look, float hover, float press, bool enabled) {
    using enum Tok;
    const bool dark = c.theme().dark;
    if (!enabled) {
        if (look == Button::Look::ghost) return {{0, 0, 0, 0}, {0, 0, 0, 0}, c[text3].alpha(0.75f)};
        return {c[surface2].alpha(0.6f), c[line], c[text3].alpha(0.85f)};
    }
    switch (look) {
        case Button::Look::accent:
            return {c[accent].mix(c[accent_hover], hover).mix(c[accent_pressed], press),
                    c[on_accent].alpha(0.35f * hover * (1 - press)), c[on_accent]};
        case Button::Look::danger:
            return {c[danger].mix(c[on_danger], 0.14f * hover).mix(c.theme().under(c[danger]), press),
                    c[on_danger].alpha(0.4f * hover * (1 - press)), c[on_danger]};
        case Button::Look::ghost:
            return {c[surface2].alpha(0).mix(c[surface2], hover).mix(c[surface3], press),
                    c[line].alpha(0).mix(c[line_strong], std::max(hover * 0.6f, press)), c[text1]};
        case Button::Look::plain:
            break;
    }
    const Color rest = dark ? c[surface2] : c[surface1], hot = dark ? c[surface3] : c[surface2],
                down = dark ? c[surface1] : c[surface3];
    return {rest.mix(hot, hover).mix(down, press), c[line].mix(c[line_strong], std::max(hover, press)),
            c[text1]};
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Button
// ---------------------------------------------------------------------------------------------

void Button::set_text(std::wstring text) {
    if (text_ == text) return;
    text_ = std::move(text);
    relayout();
}

void Button::set_icon(Icon icon) {
    icon_ = icon;
    repaint();
}

Size Button::measure(float) {
    if (text_.empty()) return {32, 32};
    const TextStyle style{.type =
                              look_ == Look::accent || look_ == Look::danger ? Type::row_strong : Type::row};
    const float text = ui()->text().measure(text_, style).w;
    return {text + (icon_ != Icon::none ? 24.f : 0.f) + (look_ == Look::ghost ? 20.f : 28.f) +
                (on_menu ? kArrow : 0.f) + (drop_down_ ? kSmallArrow : 0.f),
            32};
}

void Button::paint(Canvas& c) {
    const float hover = c.follow(hover_), press = c.follow(press_);
    auto [fill, border, ink] = button_colors(c, look_, hover, press, enabled());
    if (quiet_ && enabled()) ink = c[Tok::text2].mix(ink, hover);
    const Rect r = rect();
    c.fill(r, fill, kRadius);
    c.stroke(r, border, kRadius);

    Rect inner = r.moved(0, press > 0.5f ? 1.f : 0.f);
    if (on_menu) {
        const Rect arrow = inner.cut_right(kArrow);
        c.vline(arrow.x, r.y + 8, r.bottom() - 8, ink.alpha(0.28f));
        c.icon(arrow.moved(-1, 0.5f), Icon::chevron_down, ink, 10);
    }
    const TextStyle style{.type =
                              look_ == Look::accent || look_ == Look::danger ? Type::row_strong : Type::row};
    if (text_.empty()) {
        c.icon(inner, icon_, ink);
    } else {
        const float text = c.measure(text_, style).w;
        const float icon = icon_ != Icon::none ? 24.f : 0.f, arrow = drop_down_ ? kSmallArrow : 0.f;
        Rect line = inner.middle(std::min(text + icon + arrow, inner.w - 12), inner.h);
        if (icon > 0) c.icon(line.cut_left(16, 8), icon_, ink);
        if (arrow > 0) c.icon(line.cut_right(10).moved(0, 0.5f), Icon::chevron_down, ink, 10);
        c.text(line, text_, style, ink);
    }
    if (const float f = ring(c); f > 0) c.focus_ring(r, kRadius, f);
}

bool Button::mouse_down(const MouseEvent& e) {
    if (on_menu && enabled() && !e.right && e.at.x >= rect().right() - kArrow) {
        ui()->focus(this, false);
        on_menu();
        return true;
    }
    return Control::mouse_down(e);
}

bool Button::key_down(const KeyEvent& e) {
    if (on_menu && enabled() && e.vk == VK_DOWN) {
        on_menu();
        return true;
    }
    if (drop_down_ && e.vk == VK_DOWN) return click(), true;
    return Control::key_down(e);
}

// ---------------------------------------------------------------------------------------------
// Switch
// ---------------------------------------------------------------------------------------------

void Switch::set_on(bool on, bool animate) {
    on_ = on;
    if (animate) {
        knob_.go(on ? 1.f : 0.f, now(), Motion::kMenu);
    } else {
        knob_.snap(on ? 1.f : 0.f);
    }
    repaint();
}

void Switch::set_note(std::wstring note) {
    if (note_ == note) return;
    note_ = std::move(note);
    relayout();
}

void Switch::click() {
    if (!enabled()) return;
    set_on(!on_);
    if (on_change) on_change(on_);
}

Size Switch::measure(float max_width) {
    if (note_.empty()) return {max_width, 36};
    const auto note = ui()->text().measure(note_, {.type = Type::caption, .wrap = true}, max_width - 60);
    return {max_width, 30 + note.h};
}

void Switch::paint(Canvas& c) {
    const float hover = c.follow(hover_), press = c.follow(press_), on = c.follow(knob_);
    Rect r = rect();
    const Rect box = r.cut_right(40, 20).middle(40, 20);
    const float dim = enabled() ? 1.f : 0.5f;
    const Color track = c[Tok::surface2]
                            .mix(c[Tok::surface3], hover)
                            .mix(c[Tok::accent].mix(c[Tok::accent_hover], hover), on);
    c.fill(box, track.alpha(dim), 10);
    c.stroke(box, c[Tok::text3].mix(c[Tok::text1], hover).mix(c[Tok::accent].alpha(0), on).alpha(dim), 10);
    // The knob grows under the pointer and stretches towards the other side while it is held.
    const float size = 12 + 2 * hover + 1 * on, wide = size + 4 * press;
    const float x = box.x + 10 + 20 * on + 2 * press * (1 - 2 * on);
    c.fill_exact({x - wide / 2, box.centre().y - size / 2, wide, size},
                 c[Tok::text2].mix(c[Tok::on_accent], on).alpha(dim), size / 2);

    if (note_.empty()) {
        c.text(r, title_, {.type = Type::body}, c[enabled() ? Tok::text1 : Tok::text3]);
    } else {
        c.text(r.cut_top(20, 2), title_, {.type = Type::body}, c[enabled() ? Tok::text1 : Tok::text3]);
        c.text_top(r, note_, {.type = Type::caption, .wrap = true}, c[Tok::text2]);
    }
    if (const float f = ring(c); f > 0) c.focus_ring(box, 10, f);
}

// ---------------------------------------------------------------------------------------------
// Checkbox
// ---------------------------------------------------------------------------------------------

Size Checkbox::measure(float) {
    return {ui()->text().measure(text_, {.type = Type::row}).w + 28, 24};
}

void Checkbox::click() {
    if (!enabled()) return;
    on_ = !on_;
    mark_.go(on_ ? 1.f : 0.f, now(), Motion::kMenu);
    repaint();
    if (on_change) on_change(on_);
}

void Checkbox::paint(Canvas& c) {
    const float hover = c.follow(hover_), press = c.follow(press_), on = c.follow(mark_);
    const auto dim = c.layer(enabled() ? 1.f : 0.5f, rect().inset(-6));
    Rect r = rect();
    const Rect box = r.cut_left(18, 10).middle(18, 18);
    const Color off_fill = c[Tok::surface1].mix(c[Tok::surface3], hover).mix(c[Tok::text3], 0.55f * press);
    c.fill(
        box,
        off_fill.mix(c[Tok::accent].mix(c[Tok::accent_hover], hover).mix(c[Tok::accent_pressed], press), on),
        4);
    c.stroke(box, c[Tok::text3].mix(c[Tok::text1], hover).mix(c[Tok::accent], on), 4);
    if (on > 0) c.icon(box, Icon::check, c[Tok::on_accent].alpha(on), 12);
    c.text(r, text_, {.type = Type::row}, c[Tok::text1]);
    if (const float f = ring(c); f > 0) c.focus_ring(box, 4, f);
}

// ---------------------------------------------------------------------------------------------
// Segmented
// ---------------------------------------------------------------------------------------------

void Segmented::select(int index, bool animate) {
    selected_ = index;
    if (animate) {
        slide_.go(static_cast<float>(index), now(), Motion::kMenu);
    } else {
        slide_.snap(static_cast<float>(index));
    }
    repaint();
}

void Segmented::pick(int index) {
    if (index < 0 || index >= static_cast<int>(options_.size()) || index == selected_) return;
    select(index);
    if (on_change) on_change(index);
}

Size Segmented::measure(float) {
    float widest = 0;
    for (const auto& o : options_)
        widest = std::max(widest, ui()->text().measure(o, {.type = Type::row_strong}).w);
    return {(widest + 28) * static_cast<float>(options_.size()) + 6, 32};
}

Rect Segmented::segment(float index) const {
    const Rect r = rect().inset(3);
    const float w = r.w / static_cast<float>(options_.size());
    return {r.x + w * index, r.y, w, r.h};
}

int Segmented::index_at(Point p) const {
    if (!rect().contains(p)) return -1;
    const Rect r = rect().inset(3);
    return std::clamp(static_cast<int>((p.x - r.x) / r.w * static_cast<float>(options_.size())), 0,
                      static_cast<int>(options_.size()) - 1);
}

void Segmented::mouse_move(const MouseEvent& e) {
    Control::mouse_move(e);
    if (const int i = index_at(e.at); i != hot_) hot_ = i, repaint();
}

void Segmented::mouse_leave() {
    Control::mouse_leave();
    hot_ = -1;
}

void Segmented::mouse_up(const MouseEvent& e) {
    Control::mouse_up(e);
    pick(index_at(e.at));
}

bool Segmented::key_down(const KeyEvent& e) {
    if (e.vk == VK_LEFT || e.vk == VK_UP) return pick(selected_ - 1), true;
    if (e.vk == VK_RIGHT || e.vk == VK_DOWN) return pick(selected_ + 1), true;
    return false;
}

void Segmented::paint(Canvas& c) {
    const float press = c.follow(press_);
    const bool dark = c.theme().dark;
    const auto dim = c.layer(enabled() ? 1.f : 0.5f, rect().inset(-6));
    c.fill(rect(), dark ? c[Tok::bg] : c[Tok::surface2], kRadius + 1);
    c.stroke(rect(), c[Tok::line], kRadius + 1);
    if (hot_ >= 0 && hot_ != selected_) {
        c.fill(segment(static_cast<float>(hot_)),
               (dark ? c[Tok::surface2] : c[Tok::surface3]).mix(c[Tok::surface3], press), 4);
    }
    const Rect on = segment(c.follow(slide_));
    c.fill(on, dark ? c[Tok::surface3] : c[Tok::surface1], 4);
    c.stroke(on, c[Tok::line_strong], 4);
    c.fill({on.centre().x - 8, on.bottom() - 3, 16, 2}, c[Tok::accent], 1);
    for (std::size_t i = 0; i < options_.size(); ++i) {
        const bool chosen = static_cast<int>(i) == selected_;
        c.text(segment(static_cast<float>(i)), options_[i],
               {.type = chosen ? Type::row_strong : Type::row, .align = Align::centre},
               c[chosen || static_cast<int>(i) == hot_ ? Tok::text1 : Tok::text2]);
    }
    if (const float f = ring(c); f > 0) c.focus_ring(rect(), kRadius + 1, f);
}

// ---------------------------------------------------------------------------------------------
// Slider
// ---------------------------------------------------------------------------------------------

void Slider::change(int value) {
    value = std::clamp(value, low_, high_);
    if (value == value_) return;
    value_ = value;
    repaint();
    if (on_change) on_change(value_);
}

bool Slider::mouse_down(const MouseEvent& e) {
    if (!Control::mouse_down(e)) return false;
    mouse_move(e);
    return true;
}

void Slider::mouse_move(const MouseEvent& e) {
    if (ui()->captured() != this) return;
    const Rect r = rect().inset(9, 0);
    change(low_ + static_cast<int>(std::lround((e.at.x - r.x) / r.w * static_cast<float>(high_ - low_))));
}

void Slider::mouse_up(const MouseEvent&) {
    if (ui()->captured() == this) ui()->release();
    set_pressed(false);
}

bool Slider::key_down(const KeyEvent& e) {
    switch (e.vk) {
        case VK_LEFT:
        case VK_DOWN:
            change(value_ - 1);
            return true;
        case VK_RIGHT:
        case VK_UP:
            change(value_ + 1);
            return true;
        case VK_HOME:
            change(low_);
            return true;
        case VK_END:
            change(high_);
            return true;
        case VK_PRIOR:
            change(value_ + 4);
            return true;
        case VK_NEXT:
            change(value_ - 4);
            return true;
        default:
            return false;
    }
}

bool Slider::wheel(const WheelEvent&) {
    return false;
}

void Slider::paint(Canvas& c) {
    const float hover = c.follow(hover_), press = c.follow(press_);
    const auto dim = c.layer(enabled() ? 1.f : 0.5f, rect().inset(-6));
    const Rect r = rect().inset(9, 0);
    const float at =
        high_ > low_ ? static_cast<float>(value_ - low_) / static_cast<float>(high_ - low_) : 1.f;
    const float y = r.centre().y, x = r.x + r.w * at;
    c.fill({r.x, y - 2, r.w, 4}, c[Tok::surface3].mix(c[Tok::text3], 0.35f * hover), 2);
    c.fill({r.x, y - 2, x - r.x, 4}, c[Tok::accent], 2);
    c.circle({x, y}, 9, c.theme().dark ? c[Tok::surface3] : c[Tok::surface1]);
    c.ring({x, y}, 9, c[Tok::line_strong], c.hairline());
    c.circle({x, y}, 5 + 1.5f * hover - 2.5f * press,
             c[Tok::accent].mix(c[Tok::accent_hover], hover).mix(c[Tok::accent_pressed], press));
    if (const float f = ring(c); f > 0) c.focus_ring({x - 9, y - 9, 18, 18}, 9, f);
}

// ---------------------------------------------------------------------------------------------
// ScrollBar
// ---------------------------------------------------------------------------------------------

void ScrollBar::set(double total, double page, double offset) {
    total_ = total, page_ = page, offset_ = offset;
}

Rect ScrollBar::thumb() const {
    const Rect track = rect().inset(0, 2);
    const double size = std::max(28.0, track.h * page_ / std::max(total_, 1.0));
    const double room = track.h - size, range = std::max(1.0, total_ - page_);
    return {track.x, track.y + static_cast<float>(room * std::clamp(offset_ / range, 0.0, 1.0)), track.w,
            static_cast<float>(size)};
}

void ScrollBar::paint(Canvas& c) {
    if (!takes_mouse()) return;
    const float wide = grab_ >= 0 ? 1.f : c.follow(near_);
    const Rect t = thumb();
    const float w = 3 + 5 * wide;
    c.fill({t.right() - w - 3, t.y, w, t.h}, c[Tok::text3].alpha(0.55f + 0.35f * wide), w / 2);
}

bool ScrollBar::mouse_down(const MouseEvent& e) {
    if (e.right) return false;
    const Rect t = thumb();
    if (e.at.y < t.y || e.at.y > t.bottom()) {
        if (on_page) on_page(e.at.y < t.y ? -1 : 1);
        return true;
    }
    grab_ = e.at.y - t.y;
    ui()->capture(this);
    repaint();
    return true;
}

void ScrollBar::mouse_move(const MouseEvent& e) {
    if (grab_ < 0) return;
    const Rect track = rect().inset(0, 2);
    const double room = std::max(1.0, static_cast<double>(track.h) - thumb().h);
    if (on_scroll) on_scroll(std::clamp((e.at.y - grab_ - track.y) / room, 0.0, 1.0) * (total_ - page_));
}

void ScrollBar::mouse_up(const MouseEvent&) {
    if (grab_ < 0) return;
    grab_ = -1;
    ui()->release();
    repaint();
}

// ---------------------------------------------------------------------------------------------
// Composition
// ---------------------------------------------------------------------------------------------

void CompositionBar::set(const KindTotals& totals) {
    totals_ = totals;
    repaint();
}

std::wstring CompositionBar::label() const {
    const auto sum = std::accumulate(totals_.begin(), totals_.end(), std::uint64_t{0});
    std::wstring out = L"Contents:";
    for (std::size_t i = 0; i < kKinds; ++i) {
        if (!totals_[i]) continue;
        out += std::format(L" {} {}%", kind_name(static_cast<Kind>(i)), (totals_[i] * 100 + sum / 2) / sum);
    }
    return out;
}

void draw_drag_label(Canvas& c, const Rect& r, std::wstring_view text) {
    c.fill(r, c.theme().dark ? c[Tok::surface3] : c[Tok::surface1], 8);
    c.stroke(r, c[Tok::accent], 8, 2);
    Rect line = r.inset(12, 0);
    c.icon(line.cut_left(16, 10), Icon::extract, c[Tok::accent]);
    c.text(line, text, {.type = Type::row_strong}, c[Tok::text1]);
}

void draw_composition(Canvas& c, const Rect& r, const KindTotals& totals) {
    const auto sum = static_cast<double>(std::accumulate(totals.begin(), totals.end(), std::uint64_t{0}));
    const float radius = r.h / 2;
    if (sum <= 0) {
        c.fill(r, c[Tok::surface3], radius);
        return;
    }
    // Every kind that is present gets at least a few pixels; the rest is shared by size.
    const float least = 4, gap = 2;
    int present = 0;
    for (const auto t : totals) present += t > 0;
    const float room = r.w - static_cast<float>(present) * least - static_cast<float>(present - 1) * gap;
    ComPtr<ID2D1RoundedRectangleGeometry> mask;
    const Rect s = c.snap(r);
    c.gfx().factory()->CreateRoundedRectangleGeometry(
        D2D1::RoundedRect({s.x, s.y, s.right(), s.bottom()}, radius, radius), &mask);
    auto params = D2D1::LayerParameters1(D2D1::InfiniteRect(), mask.Get());
    c.dc()->PushLayer(params, nullptr);
    float x = r.x;
    for (std::size_t i = 0; i < kKinds; ++i) {
        if (!totals[i]) continue;
        const float w = least + static_cast<float>(static_cast<double>(totals[i]) / sum) * room;
        c.fill({x, r.y, w, r.h}, c.theme().ribbon(static_cast<Kind>(i)));
        x += w + gap;
    }
    c.dc()->PopLayer();
}

void CompositionBar::paint(Canvas& c) {
    const float hover = c.follow(hover_);
    // Hit area is taller than the bar; the bar itself grows a little under the pointer.
    const float h = 6 + 2 * hover;
    draw_composition(c, {rect().x, rect().centre().y - h / 2, rect().w, h}, totals_);
}

void CompositionBar::paint_legend(Canvas& c) {
    const float in = c.follow(hover_);
    const auto sum = std::accumulate(totals_.begin(), totals_.end(), std::uint64_t{0});
    if (in <= 0 || !sum) return;
    const int rows = static_cast<int>(std::ranges::count_if(totals_, [](auto t) { return t > 0; }));
    const float w = 268, h = static_cast<float>(rows) * 26 + 16;
    Rect box{std::min(rect().x, ui()->size().w - w - 12), rect().bottom() + 4, w, h};
    if (box.bottom() > ui()->size().h - 8) box.y = rect().y - h - 4;
    const auto fading = c.layer(in, box.inset(-40));
    c.shadow(box, 10, 24, 6, c.theme().dark ? 0.55f : 0.18f);
    c.fill(box, c.theme().dark ? c[Tok::surface2] : c[Tok::surface1], 10);
    c.stroke(box, c[Tok::line_strong], 10);
    Rect inner = box.inset(14, 8);
    std::array<std::size_t, kKinds> order{};
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::ranges::stable_sort(order, std::greater{}, [&](std::size_t i) { return totals_[i]; });
    for (const auto i : order) {
        if (!totals_[i]) continue;
        Rect line = inner.cut_top(26);
        const auto kind = static_cast<Kind>(i);
        const Rect dot = line.cut_left(10, 10);
        c.fill(dot.middle(10, 10), c.theme().ribbon(kind), 3);
        const double share = 100.0 * static_cast<double>(totals_[i]) / static_cast<double>(sum);
        const auto percent = share < 0.95 ? std::wstring(L"<1%") : std::format(L"{:.0f}%", share);
        c.text(line.cut_right(40), percent,
               {.type = Type::caption_strong, .align = Align::end, .tabular = true}, c[Tok::text1]);
        c.text(line.cut_right(74), format_size(totals_[i]),
               {.type = Type::caption, .align = Align::end, .tabular = true}, c[Tok::text2]);
        c.text(line, kind_name(kind), {.type = Type::caption}, c[Tok::text1]);
    }
}

}  // namespace furl::app
