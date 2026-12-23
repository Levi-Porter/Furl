#include "app/ui/scroll.hpp"

#include "app/ui/ui.hpp"

namespace furl::app {

ScrollView::ScrollView() {
    bar_ = add<ScrollBar>();
    bar_->on_scroll = [this](double v) { scroll_.snap(v), relayout(); };
    bar_->on_page = [this](int dir) {
        scroll_.to(std::clamp(scroll_.target() + dir * rect().h * 0.9, 0.0,
                              std::max(0.0, static_cast<double>(height_ - rect().h))));
        repaint();
    };
}

void ScrollView::put_content(std::unique_ptr<Widget> content) {
    if (content_) remove(content_);
    content_ = content.get();
    // Below the bar in z-order.
    content->attach(ui(), this);
    children_.insert(children_.begin(), std::move(content));
    relayout();
}

Size ScrollView::measure(float max_width) {
    return content_ ? Size{max_width, content_->measure(max_width - gutter_).h} : Size{};
}

void ScrollView::place_content() {
    if (!content_) return;
    const Rect r = rect();
    content_->place({r.x, r.y - static_cast<float>(scroll_.value()), r.w - gutter_, std::max(height_, r.h)});
}

void ScrollView::layout() {
    if (!content_) return;
    const Rect r = rect();
    height_ = content_->measure(r.w - gutter_).h;
    const double range = std::max(0.0, static_cast<double>(height_ - r.h));
    scroll_.to(std::clamp(scroll_.target(), 0.0, range));
    if (scroll_.value() > range) scroll_.snap(range);
    place_content();
    bar_->place({r.right() + bleed_ - ScrollBar::kWidth, r.y, ScrollBar::kWidth, r.h});
    bar_->set(height_, r.h, scroll_.value());
}

void ScrollView::paint(Canvas& c) {
    const double before = scroll_.value();
    if (scroll_.step(c.now(), 0.3)) c.request_frame();
    if (scroll_.value() != before) place_content(), bar_->set(height_, rect().h, scroll_.value());
    const Rect r = rect();
    {
        const auto clip = c.clip({r.x - bleed_, r.y - 1, r.w + 2 * bleed_, r.h + 2});
        content_->paint(c);
    }
    // A hairline where the content goes on.
    if (scroll_.value() > 1) c.hline(r.x - bleed_ / 2, r.right() + bleed_ / 2, r.y - 1, c[Tok::line_strong]);
    if (height_ - r.h - scroll_.value() > 1)
        c.hline(r.x - bleed_ / 2, r.right() + bleed_ / 2, r.bottom(), c[Tok::line_strong]);
    bar_->paint(c);
}

Widget* ScrollView::hit(Point p) {
    const Rect r = rect();
    if (!visible() || p.y < r.y || p.y >= r.bottom()) return nullptr;
    if (auto* found = bar_->hit(p)) return found;
    return content_ ? content_->hit(p) : nullptr;
}

bool ScrollView::wheel(const WheelEvent& e) {
    const double range = height_ - rect().h;
    if (range <= 0 || e.dy == 0) return false;
    const double to = std::clamp(scroll_.target() + e.dy, 0.0, range);
    if (e.precise) {
        scroll_.snap(to);
        place_content();
        bar_->set(height_, rect().h, to);
    } else {
        scroll_.to(to);
    }
    repaint();
    return true;
}

void ScrollView::reveal(const Rect& r) {
    const Rect mine = rect();
    // `r` is where the widget is now; undo the current offset to find where it sits in the content.
    const double top = r.y - mine.y + scroll_.value(), bottom = top + r.h, margin = 12;
    double to = scroll_.target();
    if (bottom + margin > to + mine.h) to = bottom + margin - mine.h;
    if (top - margin < to) to = top - margin;
    scroll_.to(std::clamp(to, 0.0, std::max(0.0, static_cast<double>(height_ - mine.h))));
    repaint();
}

}  // namespace furl::app
