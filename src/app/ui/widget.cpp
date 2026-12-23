#include "app/ui/widget.hpp"

#include <algorithm>
#include <atomic>

#include "app/ui/ui.hpp"

namespace furl::app {
namespace {
unsigned next_id() {
    static unsigned last = 0;  // UI thread only
    return ++last;
}
}  // namespace

Widget::~Widget() {
    children_.clear();
    if (ui_) ui_->forget(this);
}

void Widget::adopt(std::unique_ptr<Widget> child) {
    child->attach(ui_, this);
    children_.push_back(std::move(child));
    relayout();
}

void Widget::clear() {
    if (children_.empty()) return;
    if (ui_) {
        for (auto& child : children_) ui_->discard(std::move(child));
    }
    children_.clear();
    relayout();
}

void Widget::remove(Widget* child) {
    const auto it = std::ranges::find(children_, child, &std::unique_ptr<Widget>::get);
    if (it == children_.end()) return;
    if (ui_) ui_->discard(std::move(*it));
    children_.erase(it);
    relayout();
}

void Widget::attach(Ui* ui, Widget* parent) {
    ui_ = ui, parent_ = parent;
    if (!id_) id_ = next_id();
    for (auto& child : children_) child->attach(ui, this);
}

bool Widget::within(const Widget* ancestor) const {
    for (const auto* w = this; w; w = w->parent_)
        if (w == ancestor) return true;
    return false;
}

Widget* Widget::find(std::string_view tag) {
    if (tag_ == tag) return this;
    for (auto& child : children_)
        if (auto* found = child->find(tag)) return found;
    return nullptr;
}

void Widget::place(const Rect& r) {
    rect_ = r;
    layout();
}

Size Widget::measure(float) {
    return {rect_.w, rect_.h};
}

Widget* Widget::hit(Point p) {
    if (!visible_ || !rect_.contains(p)) return nullptr;
    for (auto it = children_.rbegin(); it != children_.rend(); ++it)
        if (auto* found = (*it)->hit(p)) return found;
    return takes_mouse() ? this : nullptr;
}

void Widget::show(bool on) {
    if (visible_ == on) return;
    visible_ = on;
    if (!on && ui_) ui_->hidden(this);
    relayout();
}

void Widget::enable(bool on) {
    if (enabled_ == on) return;
    enabled_ = on;
    if (!on && ui_) ui_->hidden(this);
    repaint();
}

void Widget::paint_children(Canvas& c) {
    for (auto& child : children_)
        if (child->visible_) child->paint(c);
}

void Widget::repaint() const {
    if (ui_) ui_->invalidate();
}
void Widget::relayout() const {
    if (ui_) ui_->relayout();
}
double Widget::now() const {
    return ui_ ? ui_->now() : 0;
}

// ---------------------------------------------------------------------------------------------
// Control
// ---------------------------------------------------------------------------------------------

void Control::mouse_enter() {
    hovered_ = true;
    hover_.go(1, now(), Motion::kHover);
    repaint();
}

void Control::mouse_leave() {
    hovered_ = false;
    hover_.go(0, now(), Motion::kHover);
    repaint();
}

void Control::set_pressed(bool on) {
    if (pressed_ == on) return;
    pressed_ = on;
    // Down at once, so even a quick click is seen; back up gently.
    if (on) {
        press_.snap(1);
    } else {
        press_.go(0, now(), Motion::kHover * 1.6);
    }
    repaint();
}

void Control::mouse_move(const MouseEvent& e) {
    if (ui()->captured() == this) set_pressed(rect().contains(e.at));
}

bool Control::mouse_down(const MouseEvent& e) {
    if (e.right || !enabled()) return false;
    ui()->focus(this, false);
    ui()->capture(this);
    set_pressed(true);
    return true;
}

void Control::mouse_up(const MouseEvent& e) {
    if (ui()->captured() != this) return;
    ui()->release();
    const bool hit = pressed_ && rect().contains(e.at);
    set_pressed(false);
    if (hit) click();
}

void Control::mouse_lost() {
    set_pressed(false);
}

bool Control::key_down(const KeyEvent& e) {
    if ((e.vk != VK_SPACE && e.vk != VK_RETURN) || e.mods.ctrl || e.mods.alt || !enabled()) return false;
    if (e.repeat) return true;
    set_pressed(true), set_pressed(false);
    click();
    return true;
}

void Control::focus_changed(bool on) {
    focus_.go(on && ui()->focus_visible() ? 1.f : 0.f, now(), Motion::kHover);
    repaint();
}

void Control::click() {
    if (enabled() && on_click) on_click();
}

float Control::ring(Canvas& c) {
    return c.follow(focus_);
}

}  // namespace furl::app
