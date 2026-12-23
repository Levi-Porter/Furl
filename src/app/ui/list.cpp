#include "app/ui/list.hpp"

#include <cmath>

#include "app/ui/ui.hpp"

namespace furl::app {
namespace {
constexpr float kDragDistance = 5;
constexpr double kTypeSeconds = 1.0;
}  // namespace

ListBase::ListBase() {
    bar_ = add<ScrollBar>();
    bar_->on_scroll = [this](double v) { scroll_to(v, true); };
    bar_->on_page = [this](int dir) { scroll_to(scroll_.target() + dir * body().h * 0.9, false); };
}

Rect ListBase::body() const {
    Rect r = rect();
    r.cut_top(header_height());
    return r;
}

double ListBase::range() const {
    return std::max(0.0, static_cast<double>(count()) * row_height_ - body().h);
}

void ListBase::update_bar() {
    const Rect b = body();
    bar_->place({b.right() - ScrollBar::kWidth, b.y, ScrollBar::kWidth, b.h});
    bar_->set(static_cast<double>(count()) * row_height_, b.h, scroll_.value());
}

void ListBase::layout() {
    scroll_to(scroll_.target(), scroll_.value() > range());
    update_bar();
}

void ListBase::scroll_to(double offset, bool at_once) {
    offset = std::clamp(offset, 0.0, range());
    if (at_once) {
        scroll_.snap(offset);
    } else {
        scroll_.to(offset);
    }
    update_bar();
    repaint();
}

void ListBase::rows_changed(bool keep_scroll) {
    const auto n = count();
    if (!keep_scroll) scroll_.snap(0);
    if (focus_row_ != kNone && focus_row_ >= n) focus_row_ = kNone;
    if (anchor_ != kNone && anchor_ >= n) anchor_ = kNone;
    if (single_ != kNone && single_ >= n) single_ = kNone;
    hot_ = kNone;
    relayout();
}

Rect ListBase::row_rect(std::size_t row) const {
    const Rect b = body();
    return {b.x, b.y + static_cast<float>(static_cast<double>(row) * row_height_ - scroll_.value()), b.w,
            row_height_};
}

std::pair<std::size_t, std::size_t> ListBase::visible_rows() const {
    const double top = scroll_.value(), bottom = top + body().h;
    const auto first = static_cast<std::size_t>(std::max(0.0, std::floor(top / row_height_)));
    const auto last = static_cast<std::size_t>(std::max(0.0, std::ceil(bottom / row_height_)));
    return {std::min(first, count()), std::min(last, count())};
}

std::size_t ListBase::row_at(Point p) const {
    if (!body().contains(p)) return kNone;
    const auto row = static_cast<std::size_t>((p.y - body().y + scroll_.value()) / row_height_);
    return row < count() ? row : kNone;
}

void ListBase::reveal_row(std::size_t row, bool at_once) {
    const double top = static_cast<double>(row) * row_height_, view = body().h;
    double to = scroll_.target();
    if (top < to) to = top;
    if (top + row_height_ > to + view) to = top + row_height_ - view;
    scroll_to(to, at_once);
}

void ListBase::set_focus_row(std::size_t row, bool reveal_it) {
    focus_row_ = row;
    if (anchor_ == kNone) anchor_ = row;
    if (reveal_it && row != kNone) reveal_row(row);
    repaint();
}

Widget::Item ListBase::item(std::size_t row) const {
    if (row >= count()) return {};
    return {.name = row_label(row),
            .rect = row_rect(row).intersected(body()),
            .selected = selected(row),
            .position = row + 1,
            .count = count()};
}

void ListBase::select_item(std::size_t row) {
    if (row >= count()) return;
    select_only(row);
    anchor_ = row;
    set_focus_row(row);
    notify();
}

// ---------------------------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------------------------

void ListBase::paint(Canvas& c) {
    const double before = scroll_.value();
    if (scroll_.step(c.now(), 0.25)) c.request_frame();
    if (scroll_.value() != before) {
        update_bar();
        if (press_ == Press::band) band_update(band_at_);
    }
    if (press_ == Press::band) auto_scroll();

    const Rect b = body();
    {
        const auto clip = c.clip(b);
        const auto [first, last] = visible_rows();
        // A menu or dialog on top borrows the focus; what it is about should still look selected.
        const bool active = (ui()->focused() == this || ui()->modal()) && ui()->active();
        const bool ring = ui()->focused() == this && ui()->active() && ui()->focus_visible();
        for (auto row = first; row < last; ++row) {
            Rect r = row_rect(row);
            r.y = c.snap(r.y);
            paint_row(c, row, r,
                      {.hot = hover_rows_ && row == hot_ && press_ != Press::band,
                       .selected = selected(row),
                       .ring = ring && row == focus_row_,
                       .active = active});
        }
        if (press_ == Press::band) {
            const float y0 = b.y + static_cast<float>(band_origin_ - scroll_.value());
            const Rect band{std::min(press_at_.x, band_at_.x), std::min(y0, band_at_.y),
                            std::abs(press_at_.x - band_at_.x), std::abs(y0 - band_at_.y)};
            c.fill(band, c[Tok::accent].alpha(0.14f), 3);
            c.stroke(band, c[Tok::accent].alpha(0.8f), 3);
        }
    }
    if (bar_->visible()) bar_->paint(c);
}

// ---------------------------------------------------------------------------------------------
// Mouse
// ---------------------------------------------------------------------------------------------

void ListBase::mouse_leave() {
    if (hot_ != kNone) hot_ = kNone, repaint();
}

void ListBase::mouse_move(const MouseEvent& e) {
    if (press_ == Press::waiting && std::hypot(e.at.x - press_at_.x, e.at.y - press_at_.y) > kDragDistance) {
        if (may_drag_ && press_row_ != kNone) {
            press_ = Press::none;
            ui()->release();
            begin_drag();
            return;
        }
        if (multi_) {
            press_ = Press::band;
            select_on_up_ = false;
            band_origin_ = press_at_.y - body().y + scroll_.value();
            band_begin(e.mods.ctrl || e.mods.shift);
        }
    }
    if (press_ == Press::band) {
        band_update(e.at);
        return;
    }
    if (const auto row = row_at(e.at); row != hot_) hot_ = row, repaint();
}

void ListBase::band_update(Point p) {
    const Rect b = body();
    band_at_ = {std::clamp(p.x, b.x, b.right()), std::clamp(p.y, b.y - 40, b.bottom() + 40)};
    const double here = band_at_.y - b.y + scroll_.value();
    const double low = std::max(0.0, std::min(band_origin_, here)), high = std::max(band_origin_, here);
    const auto from = std::min(count(), static_cast<std::size_t>(low / row_height_));
    const auto to = std::min(count(), static_cast<std::size_t>(std::max(0.0, high) / row_height_) + 1);
    band_to(from, std::max(from, to));
    if (to > from) focus_row_ = here < band_origin_ ? from : to - 1;
    notify();
}

void ListBase::auto_scroll() {
    const Rect b = body();
    const float above = b.y - band_at_.y, below = band_at_.y - b.bottom();
    const float by = above > 0 ? -above : std::max(0.f, below);
    if (by != 0) scroll_to(scroll_.target() + by * 0.5, false);
}

bool ListBase::mouse_down(const MouseEvent& e) {
    ui()->focus(this, false);
    const auto row = row_at(e.at);
    press_row_ = row, press_at_ = e.at;
    if (e.right) {
        if (row == kNone) {
            select_none(), notify();
        } else if (!selected(row)) {
            select_only(row), focus_row_ = anchor_ = row, notify();
        }
        return true;
    }
    select_on_up_ = false;
    if (row == kNone) {
        if (!e.mods.ctrl && !e.mods.shift) select_none(), notify();
    } else if (e.clicks == 2 && !click_opens_ && !e.mods.ctrl && !e.mods.shift) {
        press_ = Press::none;
        activate(row);
        return true;
    } else if (e.mods.shift && multi_ && anchor_ != kNone) {
        select_range(anchor_, row, e.mods.ctrl);
        focus_row_ = row, notify();
    } else if (e.mods.ctrl && multi_) {
        toggle(row);
        focus_row_ = anchor_ = row, notify();
    } else {
        // On a selected row wait for the button to come up: this may be the start of a drag of all of them.
        if (selected(row) && !click_opens_) {
            select_on_up_ = true;
        } else {
            select_only(row);
        }
        focus_row_ = anchor_ = row, notify();
    }
    press_ = Press::waiting;
    may_drag_ = row != kNone && draggable_at(row, e.at);
    ui()->capture(this);
    return true;
}

void ListBase::mouse_up(const MouseEvent& e) {
    if (e.right) return;
    const auto was = std::exchange(press_, Press::none);
    if (ui()->captured() == this) ui()->release();
    if (was == Press::waiting && press_row_ != kNone && row_at(e.at) == press_row_) {
        if (select_on_up_) select_only(press_row_), notify();
        if (click_opens_) activate(press_row_);
    }
    repaint();
}

void ListBase::mouse_lost() {
    press_ = Press::none;
    repaint();
}

bool ListBase::wheel(const WheelEvent& e) {
    if (range() <= 0 || e.dy == 0) return false;
    scroll_to(scroll_.target() + e.dy, e.precise);
    return true;
}

bool ListBase::context_menu(Point p) {
    if (p.x >= 0) {
        if (!body().contains(p)) return false;
        row_menu(row_at(p), p);
        return true;
    }
    // From the keyboard: at the focused row, or for the list as a whole.
    if (focus_row_ == kNone || !selected(focus_row_)) {
        row_menu(kNone, {body().x + 48, body().y + 24});
        return true;
    }
    reveal_row(focus_row_, true);
    const Rect r = row_rect(focus_row_);
    row_menu(focus_row_, {r.x + 48, r.bottom() - 6});
    return true;
}

// ---------------------------------------------------------------------------------------------
// Keyboard
// ---------------------------------------------------------------------------------------------

void ListBase::focus_changed(bool on) {
    if (on && focus_row_ == kNone && count() > 0 && ui()->focus_visible()) focus_row_ = visible_rows().first;
    if (on && focus_row_ != kNone && ui()->focus_visible()) reveal_row(focus_row_);
    repaint();
}

void ListBase::move_to(std::size_t row, const Mods& mods) {
    if (mods.shift && multi_) {
        if (anchor_ == kNone) anchor_ = focus_row_ == kNone ? row : focus_row_;
        select_range(anchor_, row, mods.ctrl);
    } else if (!mods.ctrl || !multi_) {
        select_only(row);
        anchor_ = row;
    }
    focus_row_ = row;
    reveal_row(row);
    notify();
    ui()->focus_item_changed();
}

bool ListBase::key_down(const KeyEvent& e) {
    const auto n = count();
    if (e.mods.alt || n == 0) return false;
    const auto page = std::max<std::size_t>(1, static_cast<std::size_t>(body().h / row_height_) - 1);
    const auto at = focus_row_ == kNone ? kNone : focus_row_;
    switch (e.vk) {
        case VK_DOWN:
            move_to(at == kNone ? 0 : std::min(at + 1, n - 1), e.mods);
            return true;
        case VK_UP:
            move_to(at == kNone ? 0 : at - (at > 0), e.mods);
            return true;
        case VK_NEXT:
            move_to(at == kNone ? 0 : std::min(at + page, n - 1), e.mods);
            return true;
        case VK_PRIOR:
            move_to(at == kNone ? 0 : at - std::min(at, page), e.mods);
            return true;
        case VK_HOME:
            move_to(0, e.mods);
            return true;
        case VK_END:
            move_to(n - 1, e.mods);
            return true;
        case VK_RETURN:
            if (at == kNone || e.mods.ctrl || e.repeat) return false;
            activate(at);
            return true;
        case VK_SPACE:
            if (at == kNone || (!typed_.empty() && now() - typed_at_ < kTypeSeconds)) return false;
            if (e.mods.ctrl && multi_) {
                toggle(at);
            } else {
                select_only(at);
            }
            anchor_ = at, notify();
            return true;
        case 'A':
            if (!e.mods.ctrl || !multi_) return false;
            select_all(), notify();
            return true;
        default:
            return false;
    }
}

bool ListBase::character(wchar_t ch) {
    if (ch < 32 || ch == 127 || count() == 0) return false;
    const bool fresh = now() - typed_at_ > kTypeSeconds;
    if (fresh && ch == L' ') return false;
    if (fresh) typed_.clear();
    typed_at_ = now();
    // The same letter again steps through everything that starts with it.
    const bool again = typed_.size() == 1 && typed_[0] == ch;
    if (!again) typed_ += ch;
    const auto from = focus_row_ == kNone ? 0 : focus_row_ + (typed_.size() == 1 ? 1 : 0);
    if (const auto row = find_prefix(typed_, from); row != kNone) move_to(row, {});
    return true;
}

}  // namespace furl::app
