// A card in the middle of a dimmed window: a title, a sentence, an optional body, buttons.
#pragma once

#include "app/ui/controls.hpp"
#include "app/ui/ui.hpp"

namespace furl::app {

class Dialog : public Overlay {
  public:
    explicit Dialog(std::wstring title, std::wstring message = {}, float width = 440);

    void set_message(std::wstring message);
    void set_icon(Icon icon, Tok color) { icon_ = icon, icon_color_ = color; }
    // The body sits between the message and the buttons, as high as it measures, or what fits.
    template <class T, class... Args>
    T* set_body(Args&&... args) {
        T* raw = add<T>(std::forward<Args>(args)...);
        body_ = raw;
        return raw;
    }
    // Enter presses the first visible button. Every button closes the dialog unless `stay` is set.
    Button* add_button(std::wstring text, Button::Look look, std::function<void()> action = {},
                       bool stay = false);
    void set_corner(Widget* w) { corner_ = w; }  // a child shown left of the buttons
    void set_first_focus(Widget* w) { first_focus_ = w; }
    std::function<void()> on_cancel;  // Escape
    void close() { ui()->close(this); }

    [[nodiscard]] Kind kind() const override { return Kind::sheet; }
    [[nodiscard]] bool takes_mouse() const override { return true; }
    [[nodiscard]] Widget* first_focus() override;
    bool dismiss() override;
    void layout() override;
    void paint(Canvas& c) override;
    bool mouse_down(const MouseEvent&) override { return true; }
    bool key_down(const KeyEvent& e) override;
    [[nodiscard]] Role role() const override { return Role::dialog; }
    [[nodiscard]] std::wstring label() const override { return title_; }
    [[nodiscard]] std::wstring value() const override { return message_; }
    [[nodiscard]] const Rect& card() const { return card_; }

  private:
    [[nodiscard]] Button* main_button() const;  // the first one that is there
    static constexpr float kPad = 24;
    std::wstring title_, message_;
    float width_;
    Icon icon_ = Icon::none;
    Tok icon_color_ = Tok::text1;
    Widget* body_ = nullptr;
    Widget* corner_ = nullptr;
    Widget* first_focus_ = nullptr;
    std::vector<Button*> buttons_;
    Rect card_;
};

}  // namespace furl::app
