// Buttons, switches, sliders and friends.
#pragma once

#include <string>
#include <vector>

#include "app/ui/widget.hpp"

namespace furl::app {

class Button : public Control {
  public:
    enum class Look : std::uint8_t {
        plain,   // filled quietly, hairline border
        accent,  // the one main action of a view
        ghost,   // no box until hovered: toolbars
        danger,  // destructive, in dialogs
    };
    explicit Button(std::wstring text, Icon icon = Icon::none, Look look = Look::plain)
        : text_(std::move(text)), icon_(icon), look_(look) {}

    void set_text(std::wstring text);
    void set_icon(Icon icon);
    [[nodiscard]] const std::wstring& text() const { return text_; }
    void set_label(std::wstring label) { label_ = std::move(label); }  // spoken name of an icon-only button
    void set_quiet(bool on) { quiet_ = on, repaint(); }                // secondary text until hovered
    void set_drop_down(bool on) { drop_down_ = on; }                   // a small arrow: a click opens a menu

    // A second part with an arrow that opens a menu.
    std::function<void()> on_menu;

    [[nodiscard]] Size measure(float) override;
    void paint(Canvas& c) override;
    bool mouse_down(const MouseEvent& e) override;
    bool key_down(const KeyEvent& e) override;
    [[nodiscard]] Role role() const override { return on_menu ? Role::menu_button : Role::button; }
    [[nodiscard]] std::wstring label() const override { return label_.empty() ? text_ : label_; }

  private:
    static constexpr float kArrow = 30, kSmallArrow = 16;
    std::wstring text_, label_;
    Icon icon_;
    Look look_;
    bool quiet_ = false, drop_down_ = false;
};

// A line of text with a switch at its right end; the whole line is clickable.
class Switch : public Control {
  public:
    explicit Switch(std::wstring title, std::wstring note = {})
        : title_(std::move(title)), note_(std::move(note)) {}
    void set_on(bool on, bool animate = true);
    [[nodiscard]] bool on() const { return on_; }
    void set_note(std::wstring note);  // small print under the title
    std::function<void(bool)> on_change;

    bool key_down(const KeyEvent& e) override {
        return e.vk != VK_RETURN && Control::key_down(e);
    }  // Enter is for the main button
    [[nodiscard]] Size measure(float max_width) override;
    void paint(Canvas& c) override;
    [[nodiscard]] Role role() const override { return Role::toggle; }
    [[nodiscard]] std::wstring label() const override {
        return note_.empty() ? title_ : title_ + L". " + note_;
    }
    [[nodiscard]] int checked() const override { return on_; }

  protected:
    void click() override;

  private:
    std::wstring title_, note_;
    bool on_ = false;
    Fade knob_;
};

class Checkbox : public Control {
  public:
    explicit Checkbox(std::wstring text) : text_(std::move(text)) {}
    void set_on(bool on) { on_ = on, mark_.snap(on ? 1.f : 0.f), repaint(); }
    [[nodiscard]] bool on() const { return on_; }
    std::function<void(bool)> on_change;

    bool key_down(const KeyEvent& e) override { return e.vk != VK_RETURN && Control::key_down(e); }

    [[nodiscard]] Size measure(float) override;
    void paint(Canvas& c) override;
    [[nodiscard]] Role role() const override { return Role::checkbox; }
    [[nodiscard]] std::wstring label() const override { return text_; }
    [[nodiscard]] int checked() const override { return on_; }

  protected:
    void click() override;

  private:
    std::wstring text_;
    bool on_ = false;
    Fade mark_;
};

// A few choices side by side, one of them picked.
class Segmented : public Control {
  public:
    explicit Segmented(std::wstring name, std::vector<std::wstring> options)
        : name_(std::move(name)), options_(std::move(options)) {}
    void select(int index, bool animate = true);
    [[nodiscard]] int selected() const { return selected_; }
    std::function<void(int)> on_change;

    [[nodiscard]] Size measure(float) override;
    void paint(Canvas& c) override;
    void mouse_move(const MouseEvent& e) override;
    void mouse_leave() override;
    void mouse_up(const MouseEvent& e) override;
    bool key_down(const KeyEvent& e) override;
    [[nodiscard]] Role role() const override { return Role::radio; }
    [[nodiscard]] std::wstring label() const override { return name_; }
    [[nodiscard]] std::wstring value() const override {
        return options_[static_cast<std::size_t>(selected_)];
    }
    [[nodiscard]] std::pair<std::size_t, std::size_t> items() const override { return {0, options_.size()}; }
    [[nodiscard]] Item item(std::size_t i) const override {
        return {.name = options_[i],
                .rect = segment(static_cast<float>(i)),
                .role = Role::radio,
                .selected = static_cast<int>(i) == selected_,
                .position = i + 1,
                .count = options_.size()};
    }
    void select_item(std::size_t i) override { pick(static_cast<int>(i)); }
    void invoke_item(std::size_t i) override { pick(static_cast<int>(i)); }

  private:
    [[nodiscard]] Rect segment(float index) const;
    [[nodiscard]] int index_at(Point p) const;
    void pick(int index);

    std::wstring name_;
    std::vector<std::wstring> options_;
    int selected_ = 0, hot_ = -1;
    Fade slide_;
};

class Slider : public Control {
  public:
    Slider(std::wstring name, int low, int high)
        : name_(std::move(name)), low_(low), high_(high), value_(low) {}
    void set(int value) { value_ = std::clamp(value, low_, high_), repaint(); }
    [[nodiscard]] int get() const { return value_; }
    [[nodiscard]] int low() const { return low_; }
    [[nodiscard]] int high() const { return high_; }
    std::function<void(int)> on_change;
    void change(int value);

    [[nodiscard]] Size measure(float max_width) override { return {max_width, 32}; }
    void paint(Canvas& c) override;
    bool mouse_down(const MouseEvent& e) override;
    void mouse_move(const MouseEvent& e) override;
    void mouse_up(const MouseEvent& e) override;
    bool key_down(const KeyEvent& e) override;
    bool wheel(const WheelEvent& e) override;
    [[nodiscard]] Role role() const override { return Role::slider; }
    [[nodiscard]] std::wstring label() const override { return name_; }
    [[nodiscard]] std::wstring value() const override { return std::to_wstring(value_); }

  private:
    std::wstring name_;
    int low_, high_, value_;
};

// Vertical scroll bar: thin until the pointer comes near. The owner sets the numbers and listens.
class ScrollBar : public Widget {
  public:
    void set(double total, double page, double offset);
    std::function<void(double)> on_scroll;  // while dragging the thumb
    std::function<void(int)> on_page;       // click beside it: -1 or +1

    [[nodiscard]] bool takes_mouse() const override { return total_ > page_ + 0.5; }
    void paint(Canvas& c) override;
    void mouse_enter() override { near_.go(1, now(), Motion::kHover), repaint(); }
    void mouse_leave() override { near_.go(0, now(), Motion::kView), repaint(); }
    bool mouse_down(const MouseEvent& e) override;
    void mouse_move(const MouseEvent& e) override;
    void mouse_up(const MouseEvent& e) override;

    static constexpr float kWidth = 14;

  private:
    [[nodiscard]] Rect thumb() const;
    double total_ = 0, page_ = 0, offset_ = 0;
    double grab_ = -1;
    Fade near_;
};

// A thin bar divided by kind of content, with a legend when hovered.
class CompositionBar : public Control {
  public:
    void set(const KindTotals& totals);
    [[nodiscard]] const KindTotals& totals() const { return totals_; }
    void paint(Canvas& c) override;
    [[nodiscard]] bool focusable() const override { return false; }
    [[nodiscard]] Role role() const override { return Role::image; }
    [[nodiscard]] std::wstring label() const override;
    // Draws the legend as a small floating card; the owner calls this last so it lies on top.
    void paint_legend(Canvas& c);

  private:
    KindTotals totals_{};
};

// What hangs on the pointer while files are dragged out of an archive.
void draw_drag_label(Canvas& c, const Rect& r, std::wstring_view text);
inline constexpr float kDragLabelRoom = 52, kDragLabelHeight = 36;  // around the text

// Draws a bar divided into kinds, sharing `r` in proportion, tiny shares still visible.
void draw_composition(Canvas& c, const Rect& r, const KindTotals& totals);

}  // namespace furl::app
