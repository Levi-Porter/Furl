#include "app/ui/ui.hpp"

#include <algorithm>
#include <cmath>

namespace furl::app {
namespace {
constexpr double kNever = std::numeric_limits<double>::infinity();
constexpr double kTooltipDelay = 0.55, kToastSeconds = 4;
}  // namespace

class Ui::Dispatch {
  public:
    explicit Dispatch(Ui& ui) : ui_(ui) { ++ui_.dispatching_; }
    Dispatch(const Dispatch&) = delete;
    Dispatch& operator=(const Dispatch&) = delete;
    ~Dispatch() {
        if (--ui_.dispatching_ == 0) {
            auto trash = std::move(ui_.trash_);
            ui_.trash_.clear();
        }
    }

  private:
    Ui& ui_;
};

Ui::Ui(Host& host, TextEngine& text) : host_(host), text_(text) {}

Ui::~Ui() {
    // Children first, while the pointers they clear still exist.
    trash_.clear();
    overlays_.clear();
    leaving_.reset();
    view_.reset();
    frame_.reset();
}

// ---------------------------------------------------------------------------------------------
// Tree
// ---------------------------------------------------------------------------------------------

void Ui::set_frame(std::unique_ptr<Frame> title_bar, float height) {
    frame_ = std::move(title_bar);
    frame_height_ = height;
    frame_->attach(this, nullptr);
    relayout();
}

void Ui::set_view(std::unique_ptr<Widget> view) {
    const Dispatch keep(*this);
    if (leaving_) discard(std::move(leaving_));
    leaving_ = std::move(view_);
    view_ = std::move(view);
    view_->attach(this, nullptr);
    if (leaving_) {
        hidden(leaving_.get());
        view_out_.snap(1);
        view_out_.go(0, now(), Motion::kHover);
        view_in_.snap(0);
        view_in_.go(1, now(), Motion::kView);
    }
    focus_visible_ = false;
    relayout();
    host_.invalidate();
    if (on_structure) on_structure();
}

void Ui::open_overlay(std::unique_ptr<Overlay> overlay) {
    const Dispatch keep(*this);
    overlay->attach(this, nullptr);
    overlay->focus_before_ = focus_;
    overlay->ring_before_ = focus_visible_;
    overlay->fade_.snap(0);
    overlay->fade_.go(1, now(), overlay->kind() == Overlay::Kind::menu ? Motion::kMenu : Motion::kView);
    if (capture_) {
        capture_->mouse_lost();
        release();
    }
    auto* raw = overlay.get();
    overlays_.push_back(std::move(overlay));
    set_hover(nullptr);
    dirty_layout_ = true;
    layout_now();
    focus(raw->first_focus(), focus_visible_);
    host_.invalidate();
    if (on_structure) on_structure();
}

void Ui::close(Overlay* overlay) {
    if (!overlay || overlay->closing_) return;
    const Dispatch keep(*this);
    // Anything opened on top of it goes too.
    const auto it = std::ranges::find(overlays_, overlay, &std::unique_ptr<Overlay>::get);
    if (it == overlays_.end()) return;
    Widget* back = overlay->focus_before_;
    const bool ring = overlay->ring_before_ || focus_visible_;
    for (auto i = it; i != overlays_.end(); ++i) {
        (*i)->closing_ = true;
        (*i)->fade_.go(0, now(), Motion::kHover);
        hidden(i->get());
    }
    // The view may have changed while the overlay was open; only go back to something still on screen.
    const auto alive = [&](const Widget* w) {
        if (!w || !w->visible() || !w->enabled()) return false;
        if (w->within(view_.get()) || w->within(frame_.get())) return true;
        return std::ranges::any_of(overlays_,
                                   [&](const auto& o) { return !o->closing_ && w->within(o.get()); });
    };
    focus(alive(back) ? back : nullptr, ring && focus_visible_);
    update_hover();
    host_.invalidate();
    if (on_structure) on_structure();
}

void Ui::close_menus() {
    for (auto& o : overlays_) {
        if (!o->closing_ && o->kind() == Overlay::Kind::menu) {
            close(o.get());
            return;
        }
    }
}

Overlay* Ui::top() const {
    for (auto it = overlays_.rbegin(); it != overlays_.rend(); ++it)
        if (!(*it)->closing_) return it->get();
    return nullptr;
}

Widget* Ui::find(std::string_view tag) const {
    for (auto it = overlays_.rbegin(); it != overlays_.rend(); ++it)
        if (!(*it)->closing_)
            if (auto* w = (*it)->find(tag)) return w;
    if (view_)
        if (auto* w = view_->find(tag)) return w;
    return frame_ ? frame_->find(tag) : nullptr;
}

Widget* Ui::by_id(unsigned id) const {
    const std::function<Widget*(Widget*)> look = [&](Widget* w) -> Widget* {
        if (w->id() == id) return w;
        for (const auto& child : w->children())
            if (auto* found = look(child.get())) return found;
        return nullptr;
    };
    for (const auto& o : overlays_)
        if (!o->closing_)
            if (auto* w = look(o.get())) return w;
    if (view_)
        if (auto* w = look(view_.get())) return w;
    return frame_ ? look(frame_.get()) : nullptr;
}

void Ui::discard(std::unique_ptr<Widget> widget) {
    if (!widget) return;
    hidden(widget.get());
    if (dispatching_) trash_.push_back(std::move(widget));
}

void Ui::forget(Widget* widget) {
    if (hover_ == widget) hover_ = nullptr;
    if (focus_ == widget) focus_ = nullptr;
    if (tooltip_for_ == widget) tooltip_for_ = nullptr;
    if (capture_ == widget) capture_ = nullptr, host_.capture_mouse(false);
    for (auto& o : overlays_)
        if (o && o->focus_before_ == widget) o->focus_before_ = nullptr;
    cancel_timers(widget);
}

void Ui::hidden(Widget* widget) {
    if (hover_ && hover_->within(widget)) set_hover(nullptr);
    if (capture_ && capture_->within(widget)) capture_->mouse_lost(), release();
    if (focus_ && focus_->within(widget)) {
        auto* had = std::exchange(focus_, nullptr);
        had->focus_changed(false);
    }
    if (tooltip_for_ && tooltip_for_->within(widget)) tooltip_for_ = nullptr;
}

// ---------------------------------------------------------------------------------------------
// Frame
// ---------------------------------------------------------------------------------------------

void Ui::resize(Size size, float scale) {
    if (size_ == size && scale_ == scale) return;
    size_ = size, scale_ = scale;
    relayout();
}

void Ui::relayout() {
    dirty_layout_ = true;
    host_.invalidate();
}

void Ui::layout_now() {
    if (!dirty_layout_) return;
    // A widget may show or hide others while it is being placed; settle in a few rounds.
    for (int round = 0; dirty_layout_ && round < 4; ++round) {
        dirty_layout_ = false;
        const Rect all{0, 0, size_.w, size_.h};
        Rect rest = all;
        const Rect bar = rest.cut_top(frame_height_);
        if (frame_) frame_->place(bar);
        if (view_) view_->place(rest);
        if (leaving_) leaving_->place(rest);
        for (auto& o : overlays_) o->place(all);
    }
    dirty_layout_ = false;
    update_hover();
}

void Ui::paint(Canvas& c) {
    const Dispatch keep(*this);
    layout_now();
    const Rect all{0, 0, size_.w, size_.h};

    if (leaving_) {
        const float out = c.follow(view_out_);
        if (out > 0) {
            const auto fading = c.layer(out, all);
            leaving_->paint(c);
        } else {
            discard(std::move(leaving_));
        }
    }
    if (view_) {
        const float in = c.follow(view_in_);
        if (in < 1) {
            const auto rising =
                c.transform(D2D1::Matrix3x2F::Translation(0, (1 - in) * static_cast<float>(Motion::kRise)));
            const auto fading = c.layer(in, all.inset(-20));
            view_->paint(c);
        } else {
            view_->paint(c);
        }
    }
    if (paint_above_view) paint_above_view(c);
    if (frame_) frame_->paint(c);

    std::erase_if(overlays_, [&](std::unique_ptr<Overlay>& o) {
        if (!o->closing_ || o->fade_.moving(c.now())) return false;
        discard(std::move(o));
        return true;
    });
    for (auto& o : overlays_) o->paint(c);
    if (frame_ && !overlays_.empty()) frame_->paint_caption(c);
    paint_toast(c);
    paint_tooltip(c);
    text_.end_frame();
}

// ---------------------------------------------------------------------------------------------
// Mouse
// ---------------------------------------------------------------------------------------------

Widget* Ui::hit(Point p) const {
    if (auto* overlay = top()) {
        if (auto* caption = frame_ ? frame_->caption_hit(p) : nullptr) return caption;
        return overlay->hit(p);
    }
    if (frame_)
        if (auto* w = frame_->hit(p)) return w;
    return view_ ? view_->hit(p) : nullptr;
}

void Ui::set_hover(Widget* w) {
    if (hover_ == w) return;
    if (auto* old = std::exchange(hover_, w)) old->mouse_leave();
    if (hover_) hover_->mouse_enter();
    arm_tooltip();
}

void Ui::update_hover() {
    if (capture_) return;
    set_hover(mouse_inside_ ? hit(mouse_) : nullptr);
}

void Ui::mouse_move(const MouseEvent& e) {
    const Dispatch keep(*this);
    layout_now();
    mouse_ = e.at, mouse_inside_ = true;
    if (capture_) {
        capture_->mouse_move(e);
        return;
    }
    update_hover();
    if (hover_) hover_->mouse_move(e);
}

void Ui::mouse_leave() {
    const Dispatch keep(*this);
    mouse_inside_ = false;
    if (!capture_) set_hover(nullptr);
}

void Ui::mouse_down(const MouseEvent& e) {
    const Dispatch keep(*this);
    layout_now();
    mouse_ = e.at, mouse_inside_ = true;
    if (!capture_) update_hover();
    tooltip_for_ = nullptr;
    tooltip_in_.snap(0);
    cancel_timers(&tooltip_timer_);
    if (focus_visible_) {
        focus_visible_ = false;
        if (focus_) focus_->focus_changed(true);  // the ring goes away once the mouse is used
    }
    for (auto* w = capture_ ? capture_ : hit(e.at); w; w = w->parent())
        if (w->mouse_down(e)) return;
}

void Ui::mouse_up(const MouseEvent& e) {
    const Dispatch keep(*this);
    mouse_ = e.at;
    auto* target = capture_ ? capture_ : hit(e.at);
    if (target) target->mouse_up(e);
    if (e.right && !capture_) {
        for (auto* w = hit(e.at); w; w = w->parent())
            if (w->context_menu(e.at)) break;
    }
    if (!capture_) update_hover();
}

void Ui::mouse_capture_lost() {
    const Dispatch keep(*this);
    if (auto* had = std::exchange(capture_, nullptr)) had->mouse_lost();
    update_hover();
}

void Ui::wheel(const WheelEvent& event) {
    const Dispatch keep(*this);
    layout_now();
    WheelEvent e = event;
    // Windows can be set to send the wheel to the active window wherever the pointer is; then the focus
    // decides.
    if (!Rect{0, 0, size_.w, size_.h}.contains(e.at) && focus_) e.at = focus_->rect().centre();
    for (auto* w = hit(e.at); w; w = w->parent())
        if (w->wheel(e)) return;
    // Nothing under the pointer takes the mouse there, but its container may still scroll.
    Widget* root = top() ? static_cast<Widget*>(top()) : view_.get();
    const std::function<bool(Widget*)> offer = [&](Widget* w) {
        if (!w->visible() || !w->rect().contains(e.at)) return false;
        for (const auto& child : w->children())
            if (offer(child.get())) return true;
        return w->wheel(e);
    };
    if (root) offer(root);
}

Cursor Ui::cursor() const {
    const auto* w = capture_ ? capture_ : hover_;
    return w && w->enabled() ? w->cursor(mouse_) : Cursor::arrow;
}

void Ui::capture(Widget* w) {
    if (capture_ == w) return;
    capture_ = w;
    host_.capture_mouse(true);
}

void Ui::release() {
    if (!capture_) return;
    capture_ = nullptr;
    host_.capture_mouse(false);
}

// ---------------------------------------------------------------------------------------------
// Keyboard
// ---------------------------------------------------------------------------------------------

Widget* Ui::scope() const {
    if (auto* overlay = top()) return overlay;
    return view_.get();
}

void Ui::focus(Widget* w, bool from_keyboard) {
    const bool ring_changed = focus_visible_ != from_keyboard;
    focus_visible_ = from_keyboard;
    if (focus_ == w) {
        if (w && ring_changed) w->focus_changed(true);
        return;
    }
    if (auto* old = std::exchange(focus_, w)) old->focus_changed(false);
    if (focus_) {
        focus_->focus_changed(true);
        if (from_keyboard) focus_->reveal(focus_->rect());
    }
    host_.invalidate();
    focus_item_changed();
}

std::vector<Widget*> Ui::tab_order() const {
    std::vector<Widget*> order;
    const std::function<void(Widget*)> collect = [&](Widget* w) {
        if (!w->visible() || !w->enabled()) return;
        if (w->focusable() && !w->rect().empty()) order.push_back(w);
        for (const auto& child : w->children()) collect(child.get());
    };
    if (auto* overlay = top()) {
        collect(overlay);
    } else {
        if (view_) collect(view_.get());
        if (frame_) collect(frame_.get());
    }
    return order;
}

void Ui::move_focus(bool backwards) {
    layout_now();
    const auto order = tab_order();
    if (order.empty()) return;
    const auto it = std::ranges::find(order, focus_);
    std::size_t next = 0;
    if (it != order.end()) {
        const auto i = static_cast<std::size_t>(it - order.begin());
        next = backwards ? (i + order.size() - 1) % order.size() : (i + 1) % order.size();
    } else if (backwards) {
        next = order.size() - 1;
    }
    focus(order[next], true);
}

bool Ui::key_down(const KeyEvent& e) {
    const Dispatch keep(*this);
    layout_now();
    switch (e.vk) {
        case VK_UP:
        case VK_DOWN:
        case VK_LEFT:
        case VK_RIGHT:
        case VK_HOME:
        case VK_END:
        case VK_PRIOR:
        case VK_NEXT:
            if (!e.mods.alt && focus_ && !focus_visible_) focus_visible_ = true, focus_->focus_changed(true);
            break;
        default:
            break;
    }
    auto* root = scope();
    for (auto* w = focus_ && root && focus_->within(root) ? focus_ : (focus_ && !top() ? focus_ : root); w;
         w = w->parent())
        if (w->key_down(e)) return true;
    if (e.vk == VK_TAB && !e.mods.ctrl && !e.mods.alt) {
        move_focus(e.mods.shift);
        return true;
    }
    if (auto* overlay = top()) {
        if (e.vk == VK_ESCAPE && overlay->dismiss()) close(overlay);
        return e.vk == VK_ESCAPE;
    }
    if (e.vk == VK_APPS || (e.vk == VK_F10 && e.mods.shift)) {
        for (auto* w = focus_; w; w = w->parent())
            if (w->context_menu({-1, -1})) return true;
    }
    return accelerator && accelerator(e);
}

void Ui::character(wchar_t c) {
    const Dispatch keep(*this);
    for (auto* w = focus_ ? focus_ : scope(); w; w = w->parent())
        if (w->character(c)) return;
}

void Ui::window_active(bool on) {
    if (active_ == on) return;
    active_ = on;
    if (!on) close_menus();
    if (focus_) focus_->focus_changed(on);
    host_.invalidate();
}

// ---------------------------------------------------------------------------------------------
// Timers
// ---------------------------------------------------------------------------------------------

void Ui::after(double seconds, Widget* owner, std::function<void()> fn) {
    timers_.push_back({now() + seconds, owner, std::move(fn)});
    schedule();
}

void Ui::cancel_timers(Widget* owner) {
    if (std::erase_if(timers_, [&](const Timer& t) { return t.owner == owner; })) schedule();
}

void Ui::schedule() {
    double first = kNever;
    for (const auto& t : timers_) first = std::min(first, t.when);
    host_.wake_at(first);
}

void Ui::on_wake() {
    const Dispatch keep(*this);
    const double at = now() + 0.001;
    std::vector<Timer> due;
    std::erase_if(timers_, [&](Timer& t) {
        if (t.when > at) return false;
        due.push_back(std::move(t));
        return true;
    });
    for (auto& t : due) t.fn();
    schedule();
}

// ---------------------------------------------------------------------------------------------
// Tooltip and toast
// ---------------------------------------------------------------------------------------------

void Ui::arm_tooltip() {
    cancel_timers(&tooltip_timer_);
    if (tooltip_for_) tooltip_for_ = nullptr, tooltip_in_.go(0, now(), Motion::kHover), host_.invalidate();
    if (!hover_ || hover_->tooltip().empty()) return;
    after(kTooltipDelay, &tooltip_timer_, [this] {
        if (!hover_ || capture_) return;
        tooltip_for_ = hover_;
        tooltip_at_ = mouse_;
        tooltip_in_.snap(0);
        tooltip_in_.go(1, now(), Motion::kMenu);
        host_.invalidate();
    });
}

void Ui::paint_tooltip(Canvas& c) {
    if (!tooltip_for_) return;
    const float in = c.follow(tooltip_in_);
    const auto text = tooltip_for_->tooltip();
    if (in <= 0 || text.empty()) return;
    const TextStyle style{.type = Type::caption, .wrap = true};
    const auto size = c.measure(text, style, 320);
    const Rect& over = tooltip_for_->rect();
    // Small controls get it centred below; big ones (rows) next to the pointer.
    const bool small_target = over.w <= 260 && over.h <= 60;
    Rect box{small_target ? over.centre().x - size.w / 2 - 9 : tooltip_at_.x + 10,
             small_target ? over.bottom() + 6 : tooltip_at_.y + 20, size.w + 18, size.h + 11};
    if (box.bottom() > size_.h - 6) box.y = (small_target ? over.y : tooltip_at_.y) - box.h - 6;
    box.x = std::clamp(box.x, 6.f, std::max(6.f, size_.w - box.w - 6));
    const auto fading = c.layer(in, box.inset(-24));
    c.shadow(box, 6, 14, 3, c.theme().dark ? 0.5f : 0.16f);
    c.fill(box, c.theme().dark ? c[Tok::surface3] : c[Tok::surface1], 6);
    c.stroke(box, c[Tok::line_strong], 6);
    c.text(box.inset(9, 0), text, style, c[Tok::text1]);
}

void Ui::toast(std::wstring text, Icon icon) {
    announce(text);
    toast_text_ = std::move(text);
    toast_icon_ = icon;
    if (toast_in_.target() < 1) toast_in_.go(1, now(), Motion::kView);
    cancel_timers(&toast_timer_);
    after(kToastSeconds, &toast_timer_, [this] {
        toast_in_.go(0, now(), Motion::kView);
        host_.invalidate();
    });
    host_.invalidate();
}

void Ui::paint_toast(Canvas& c) {
    const float in = c.follow(toast_in_);
    if (in <= 0 || toast_text_.empty()) return;
    const TextStyle style{.type = Type::row};
    const float icon_width = toast_icon_ == Icon::none ? 0.f : 26.f;
    const float width = std::min(c.measure(toast_text_, style).w + icon_width + 32, size_.w - 48);
    Rect box{(size_.w - width) / 2, size_.h - 60 + (1 - in) * static_cast<float>(Motion::kRise), width, 38};
    const auto fading = c.layer(in, box.inset(-30));
    c.shadow(box, 10, 20, 5, c.theme().dark ? 0.5f : 0.18f);
    c.fill(box, c.theme().dark ? c[Tok::surface3] : c[Tok::surface1], 10);
    c.stroke(box, c[Tok::line_strong], 10);
    Rect inner = box.inset(16, 0);
    const Tok tint = toast_icon_ == Icon::check     ? Tok::good
                     : toast_icon_ == Icon::warning ? Tok::warn
                                                    : Tok::text2;
    if (toast_icon_ != Icon::none) c.icon(inner.cut_left(16, 10), toast_icon_, c[tint]);
    c.text(inner, toast_text_, style, c[Tok::text1]);
}

}  // namespace furl::app
