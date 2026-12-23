// Drop-down and context menus, drawn inside the window like everything else.
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "app/ui/ui.hpp"

namespace furl::app {

struct MenuItem {
    std::wstring text{};
    std::wstring note{};  // quieter, in a column of its own
    std::wstring help{};  // what a screen reader adds
    Icon icon = Icon::none;
    std::wstring shortcut{};
    bool enabled = true;
    bool danger = false;
    bool separator = false;
    std::function<void()> action{};

    static MenuItem line() {
        MenuItem item;
        item.separator = true;
        return item;
    }
};

class Menu : public Overlay {
  public:
    Menu(std::vector<MenuItem> items, Rect anchor, bool below);

    [[nodiscard]] Kind kind() const override { return Kind::menu; }
    void layout() override;
    void paint(Canvas& c) override;
    [[nodiscard]] Widget* hit(Point) override { return this; }
    [[nodiscard]] bool takes_mouse() const override { return true; }
    void mouse_move(const MouseEvent& e) override;
    void mouse_leave() override;
    bool mouse_down(const MouseEvent& e) override;
    void mouse_up(const MouseEvent& e) override;
    bool key_down(const KeyEvent& e) override;
    bool character(wchar_t ch) override;
    [[nodiscard]] Role role() const override { return Role::menu; }

    [[nodiscard]] std::pair<std::size_t, std::size_t> items() const override { return {0, items_.size()}; }
    [[nodiscard]] Item item(std::size_t i) const override {
        const auto& m = items_[i];
        return {.name = m.note.empty() ? m.text : m.text + L", " + m.note,
                .help = m.help,
                .rect = item_rect(i),
                .role = m.separator ? Role::none : Role::menu_item,
                .enabled = m.enabled};
    }
    [[nodiscard]] std::size_t focused_item() const override {
        return hot_ < 0 ? kNoItem : static_cast<std::size_t>(hot_);
    }
    void invoke_item(std::size_t i) override { run(static_cast<int>(i)); }
    [[nodiscard]] Rect item_rect(std::size_t i) const;
    [[nodiscard]] int hot() const { return hot_; }
    void set_hot(int i) { hot_ = i, repaint(); }

  private:
    [[nodiscard]] int index_at(Point p) const;
    void run(int index);
    void step(int by);

    std::vector<MenuItem> items_;
    Rect anchor_;
    bool below_;
    Rect box_;
    float notes_ = 0;  // where the second column starts
    int hot_ = -1, down_ = -1;
};

// At a point (context menus) or under a button, aligned with its left edge. The keyboard starts on the first
// entry, or on the one given.
Menu* open_menu(Ui& ui, Point at, std::vector<MenuItem> items);
Menu* open_menu_under(Ui& ui, const Rect& button, std::vector<MenuItem> items, int start = -1);

}  // namespace furl::app
