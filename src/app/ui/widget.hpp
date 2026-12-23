// The retained widget tree. Every widget has a rectangle in window DIPs, paints itself and its children, and
// may handle input. Containers place their children in layout(). Ui (ui.hpp) owns the root and routes events.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "app/base/geom.hpp"
#include "app/gfx/canvas.hpp"
#include "app/ui/anim.hpp"

namespace furl::app {

class Ui;

enum class Role : std::uint8_t {
    none,
    group,
    text,
    button,
    menu_button,
    toggle,
    checkbox,
    radio,
    edit,
    slider,
    list,
    list_item,
    header,
    link,
    menu,
    menu_item,
    dialog,
    progress,
    image,
    title_bar
};

enum class Cursor : std::uint8_t { arrow, hand, text, size_we };

struct Mods {
    bool ctrl = false, shift = false, alt = false;
    friend bool operator==(const Mods&, const Mods&) = default;
};

struct MouseEvent {
    Point at{};
    Mods mods{};
    int clicks = 1;
    bool right = false;
};

struct KeyEvent {
    int vk = 0;
    Mods mods{};
    bool repeat = false;
};

struct WheelEvent {
    Point at{};
    float dx = 0, dy = 0;  // DIPs to scroll, positive towards the end
    bool precise = false;  // from a touchpad: apply at once, it is smooth already
    Mods mods{};
};

class Widget {
  public:
    Widget() = default;
    Widget(const Widget&) = delete;
    Widget& operator=(const Widget&) = delete;
    virtual ~Widget();

    // ---- Tree
    template <class T, class... Args>
    T* add(Args&&... args) {
        auto child = std::make_unique<T>(std::forward<Args>(args)...);
        T* raw = child.get();
        adopt(std::move(child));
        return raw;
    }
    void adopt(std::unique_ptr<Widget> child);
    void clear();  // removes all children
    void remove(Widget* child);
    [[nodiscard]] const std::vector<std::unique_ptr<Widget>>& children() const { return children_; }
    [[nodiscard]] Widget* parent() const { return parent_; }
    [[nodiscard]] Ui* ui() const { return ui_; }
    void attach(Ui* ui, Widget* parent);
    [[nodiscard]] bool within(const Widget* ancestor) const;
    [[nodiscard]] Widget* find(std::string_view tag);

    // ---- Geometry
    [[nodiscard]] const Rect& rect() const { return rect_; }
    void place(const Rect& r);
    [[nodiscard]] virtual Size measure(float max_width);
    virtual void layout() {}
    [[nodiscard]] virtual Widget* hit(Point p);  // deepest widget that takes the mouse here
    // Scrolls ancestors so that `r` is on screen.
    virtual void reveal(const Rect& r) {
        if (parent_) parent_->reveal(r);
    }

    // ---- State
    [[nodiscard]] bool visible() const { return visible_; }
    void show(bool on);
    [[nodiscard]] bool enabled() const { return enabled_; }
    void enable(bool on);
    Widget& tagged(std::string_view tag) { return tag_ = tag, *this; }
    [[nodiscard]] std::string_view tag() const { return tag_; }
    [[nodiscard]] unsigned id() const { return id_; }

    // ---- Painting
    virtual void paint(Canvas& c) { paint_children(c); }
    void paint_children(Canvas& c);

    // ---- Input. Handlers return true when they used the event; otherwise the parent gets it.
    [[nodiscard]] virtual bool takes_mouse() const { return false; }
    [[nodiscard]] virtual bool focusable() const { return false; }
    [[nodiscard]] virtual Cursor cursor(Point) const { return Cursor::arrow; }
    [[nodiscard]] virtual std::wstring tooltip() const { return tooltip_; }
    void set_tooltip(std::wstring text) { tooltip_ = std::move(text); }
    virtual void mouse_enter() {}
    virtual void mouse_leave() {}
    virtual void mouse_move(const MouseEvent&) {}
    virtual bool mouse_down(const MouseEvent&) { return false; }
    virtual void mouse_up(const MouseEvent&) {}
    virtual void mouse_lost() {}  // capture was taken away: forget the press
    virtual bool wheel(const WheelEvent&) { return false; }
    virtual bool key_down(const KeyEvent&) { return false; }
    virtual bool character(wchar_t) { return false; }
    virtual bool context_menu(Point) { return false; }  // right click, or the menu key at the focused place
    virtual void focus_changed(bool) {}

    // ---- Accessibility
    [[nodiscard]] virtual Role role() const { return Role::none; }
    [[nodiscard]] virtual std::wstring label() const { return {}; }
    [[nodiscard]] virtual std::wstring value() const { return {}; }
    virtual void set_value(std::wstring_view) {}
    [[nodiscard]] virtual int checked() const { return -1; }  // -1: not something that can be checked
    virtual void invoke() {}

    // Parts that are painted instead of being widgets of their own: rows, menu entries, choices.
    struct Item {
        std::wstring name{}, help{};
        Rect rect{};
        Role role = Role::list_item;
        bool selected = false, enabled = true;
        std::size_t position = 0, count = 0;  // "3 of 12"
    };
    static constexpr std::size_t kNoItem = ~std::size_t{0};
    [[nodiscard]] virtual std::pair<std::size_t, std::size_t> items() const {
        return {0, 0};
    }  // [first, last) on screen
    [[nodiscard]] virtual Item item(std::size_t) const { return {}; }
    [[nodiscard]] virtual std::size_t focused_item() const { return kNoItem; }
    virtual void select_item(std::size_t) {}
    virtual void invoke_item(std::size_t) {}

  protected:
    void repaint() const;
    void relayout() const;
    [[nodiscard]] double now() const;

    std::vector<std::unique_ptr<Widget>> children_;

  private:
    friend class Ui;
    Ui* ui_ = nullptr;
    Widget* parent_ = nullptr;
    Rect rect_{};
    std::wstring tooltip_;
    std::string_view tag_;
    unsigned id_ = 0;
    bool visible_ = true, enabled_ = true;
};

// Something that can be hovered, pressed, focused and clicked.
class Control : public Widget {
  public:
    std::function<void()> on_click;

    [[nodiscard]] bool takes_mouse() const override { return true; }
    [[nodiscard]] bool focusable() const override { return true; }
    void mouse_enter() override;
    void mouse_leave() override;
    void mouse_move(const MouseEvent& e) override;
    bool mouse_down(const MouseEvent& e) override;
    void mouse_up(const MouseEvent& e) override;
    void mouse_lost() override;
    bool key_down(const KeyEvent& e) override;
    void focus_changed(bool on) override;
    void invoke() override { click(); }
    // For pictures of every state side by side.
    void pose(float hover, float press, float focus) {
        hover_.snap(hover), press_.snap(press), focus_.snap(focus), pressed_ = press > 0;
    }

  protected:
    virtual void click();
    [[nodiscard]] bool pressed() const { return pressed_; }
    [[nodiscard]] bool hovered() const { return hovered_; }
    // Focus ring strength; 0 unless focused from the keyboard.
    float ring(Canvas& c);
    void set_pressed(bool on);

    Fade hover_, press_, focus_;

  private:
    bool pressed_ = false, hovered_ = false;
};

}  // namespace furl::app
