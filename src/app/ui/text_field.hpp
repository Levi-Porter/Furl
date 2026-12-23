// One-line text input: selection, clipboard, undo, word movement, passwords, input methods.
#pragma once

#include "app/ui/widget.hpp"

namespace furl::app {

class TextField : public Widget {
  public:
    explicit TextField(std::wstring name, std::wstring placeholder = {})
        : name_(std::move(name)), placeholder_(std::move(placeholder)) {}

    void set_text(std::wstring text);
    [[nodiscard]] const std::wstring& text() const { return text_; }
    void select_all();
    void select(std::size_t from, std::size_t to);
    void set_icon(Icon icon) { icon_ = icon; }
    void set_password(bool on) { password_ = on; }    // dots, with an eye to show them
    void set_clearable(bool on) { clearable_ = on; }  // a cross while there is text
    // The owner puts a small control of its own over the right end; the text stops before it.
    void set_end_room(float width) { end_room_ = width; }
    void set_error(bool on) { error_ = on, repaint(); }
    void set_read_only(bool on) { read_only_ = on; }

    std::function<void(const std::wstring&)> on_change;
    std::function<void()> on_enter;               // when empty, Enter goes to the dialog
    std::function<bool(const KeyEvent&)> on_key;  // first look at every key

    [[nodiscard]] Size measure(float max_width) override { return {max_width, 32}; }
    void paint(Canvas& c) override;
    [[nodiscard]] bool takes_mouse() const override { return true; }
    [[nodiscard]] bool focusable() const override { return true; }
    [[nodiscard]] Cursor cursor(Point p) const override;
    void mouse_enter() override { hover_.go(1, now(), Motion::kHover), repaint(); }
    void mouse_leave() override { hover_.go(0, now(), Motion::kHover), hot_button_ = false, repaint(); }
    void mouse_move(const MouseEvent& e) override;
    bool mouse_down(const MouseEvent& e) override;
    void mouse_up(const MouseEvent& e) override;
    void mouse_lost() override { dragging_ = false; }
    bool key_down(const KeyEvent& e) override;
    bool character(wchar_t c) override;
    bool context_menu(Point p) override;
    void focus_changed(bool on) override;

    [[nodiscard]] Role role() const override { return Role::edit; }
    [[nodiscard]] std::wstring label() const override { return name_; }
    [[nodiscard]] std::wstring value() const override { return password_ ? std::wstring() : text_; }
    void set_value(std::wstring_view v) override;

  private:
    struct State {
        std::wstring text;
        std::size_t caret, anchor;
    };
    [[nodiscard]] std::wstring shown() const;  // what is drawn: the text or dots
    [[nodiscard]] Rect text_rect() const;
    [[nodiscard]] Rect button_rect() const;  // the eye or the cross, empty when absent
    [[nodiscard]] std::size_t hit_text(Point p) const;
    [[nodiscard]] float x_of(std::size_t index) const;
    [[nodiscard]] std::size_t step(std::size_t from, bool forward) const;  // one visible character
    [[nodiscard]] std::size_t word(std::size_t from, bool forward) const;
    void move(std::size_t to, bool extend);
    void replace_selection(std::wstring_view with);
    void remember();
    void changed();
    void touch();  // caret solid again, keep it in view
    void blink();

    std::wstring name_, placeholder_, text_;
    Icon icon_ = Icon::none;
    bool password_ = false, revealed_ = false, clearable_ = false, error_ = false, read_only_ = false;
    bool dragging_ = false, hot_button_ = false, caret_on_ = true;
    std::size_t caret_ = 0, anchor_ = 0;
    float scroll_ = 0, end_room_ = 0;
    int blinks_ = 0;
    Fade hover_, focus_;
    std::vector<State> undo_, redo_;
    bool typing_ = false;  // consecutive typing is one undo step
};

}  // namespace furl::app
