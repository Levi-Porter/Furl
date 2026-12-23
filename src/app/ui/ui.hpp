// The root of the widget tree: routes input, keeps focus, hover and capture, stacks overlays (menus,
// dialogs), runs timers, and animates the change from one view to the next.
#pragma once

#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <vector>

#include "app/ui/host.hpp"
#include "app/ui/widget.hpp"

namespace furl::app {

// Something above the view: a menu, a dialog, a sheet.
class Overlay : public Widget {
  public:
    enum class Kind { menu, sheet };
    [[nodiscard]] virtual Kind kind() const = 0;
    // Escape, or a click outside. Return false to stay open.
    virtual bool dismiss() { return true; }
    // Opening or closing progress, 0 to 1.
    [[nodiscard]] float shown(Canvas& c) { return c.follow(fade_); }
    [[nodiscard]] bool closing() const { return closing_; }
    [[nodiscard]] virtual Widget* first_focus() { return nullptr; }

  private:
    friend class Ui;
    Fade fade_;
    bool closing_ = false;
    Widget* focus_before_ = nullptr;
    bool ring_before_ = false;
};

// The title bar. Its caption buttons stay usable, and undimmed, while a dialog is open.
class Frame : public Widget {
  public:
    virtual void paint_caption(Canvas& c) = 0;
    [[nodiscard]] virtual Widget* caption_hit(Point p) = 0;
};

class Ui {
  public:
    Ui(Host& host, TextEngine& text);
    ~Ui();
    Ui(const Ui&) = delete;
    Ui& operator=(const Ui&) = delete;

    [[nodiscard]] Host& host() const { return host_; }
    [[nodiscard]] TextEngine& text() const { return text_; }
    [[nodiscard]] double now() const { return host_.now(); }

    // ---- Tree
    void set_frame(std::unique_ptr<Frame> title_bar, float height);
    [[nodiscard]] Frame* frame() const { return frame_.get(); }
    [[nodiscard]] float frame_height() const { return frame_height_; }
    void set_view(std::unique_ptr<Widget> view);  // cross-fades, the new view rises into place
    [[nodiscard]] Widget* view() const { return view_.get(); }
    template <class T>
    T* open(std::unique_ptr<T> overlay) {
        T* raw = overlay.get();
        open_overlay(std::move(overlay));
        return raw;
    }
    void close(Overlay* overlay);
    void close_menus();
    [[nodiscard]] Overlay* top() const;  // topmost overlay that is not closing
    [[nodiscard]] bool modal() const { return top() != nullptr; }
    [[nodiscard]] Widget* find(std::string_view tag) const;  // topmost first, nothing that is closing
    // Deletes a widget once no handler of it can be on the stack any more.
    void discard(std::unique_ptr<Widget> widget);
    void forget(Widget* widget);  // called by ~Widget
    void hidden(Widget* widget);  // called when a widget stops being visible or enabled

    // ---- Frame
    void resize(Size size, float scale);
    [[nodiscard]] Size size() const { return size_; }
    [[nodiscard]] float scale() const { return scale_; }
    void relayout();
    void invalidate() { host_.invalidate(); }
    void paint(Canvas& c);
    void layout_now();
    // Drawn above views and below overlays: the outline while files are dragged over the window.
    std::function<void(Canvas&)> paint_above_view;

    // ---- Input
    void mouse_move(const MouseEvent& e);
    void mouse_leave();
    void mouse_down(const MouseEvent& e);
    void mouse_up(const MouseEvent& e);
    void mouse_capture_lost();
    void wheel(const WheelEvent& e);
    bool key_down(const KeyEvent& e);
    void character(wchar_t c);
    std::function<bool(const KeyEvent&)> accelerator;  // keys no widget wanted
    [[nodiscard]] Cursor cursor() const;

    void capture(Widget* w);
    void release();
    [[nodiscard]] Widget* captured() const { return capture_; }
    [[nodiscard]] Widget* hovered() const { return hover_; }

    void focus(Widget* w, bool from_keyboard);
    [[nodiscard]] Widget* focused() const { return focus_; }
    [[nodiscard]] bool focus_visible() const { return focus_visible_; }
    void window_active(bool on);
    [[nodiscard]] bool active() const { return active_; }
    [[nodiscard]] std::vector<Widget*> tab_order() const;

    // ---- Timers. A timer goes away with its owner.
    void after(double seconds, Widget* owner, std::function<void()> fn);
    void cancel_timers(Widget* owner);
    void on_wake();

    // ---- A short message at the bottom of the window that goes away by itself.
    void toast(std::wstring text, Icon icon = Icon::none);

    // ---- For assistive technology, which listens here when there is any.
    std::function<void()> on_focus, on_structure;
    std::function<void(const std::wstring&)> on_message;
    void focus_item_changed() const {
        if (on_focus) on_focus();
    }
    void announce(const std::wstring& text) const {
        if (on_message) on_message(text);
    }
    [[nodiscard]] Widget* by_id(unsigned id) const;

  private:
    struct Timer {
        double when;
        Widget* owner;
        std::function<void()> fn;
    };
    class Dispatch;  // keeps discarded widgets alive while handlers run

    void open_overlay(std::unique_ptr<Overlay> overlay);
    void set_hover(Widget* w);
    void update_hover();
    void move_focus(bool backwards);
    [[nodiscard]] Widget* scope() const;  // where keyboard focus may go right now
    [[nodiscard]] Widget* hit(Point p) const;
    void schedule();
    void paint_tooltip(Canvas& c);
    void paint_toast(Canvas& c);
    void arm_tooltip();

    Host& host_;
    TextEngine& text_;
    Size size_{1080, 720};
    float scale_ = 1;
    float frame_height_ = 0;
    bool dirty_layout_ = true, active_ = true;

    std::unique_ptr<Frame> frame_;
    std::unique_ptr<Widget> view_, leaving_;
    Fade view_in_{1}, view_out_{0};
    std::vector<std::unique_ptr<Overlay>> overlays_;
    std::vector<std::unique_ptr<Widget>> trash_;
    int dispatching_ = 0;

    Widget* hover_ = nullptr;
    Widget* capture_ = nullptr;
    Widget* focus_ = nullptr;
    bool focus_visible_ = false;
    Point mouse_{-1, -1};
    bool mouse_inside_ = false;

    std::vector<Timer> timers_;
    Widget tooltip_timer_, toast_timer_;  // never shown, only owners of timers
    Widget* tooltip_for_ = nullptr;
    Point tooltip_at_;
    Fade tooltip_in_;
    std::wstring toast_text_;
    Icon toast_icon_ = Icon::none;
    Fade toast_in_;
};

}  // namespace furl::app
