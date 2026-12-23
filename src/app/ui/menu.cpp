#include "app/ui/menu.hpp"

#include <algorithm>
#include <cwctype>

namespace furl::app {
namespace {
constexpr float kPad = 5, kRow = 32, kLine = 9;
}

Menu::Menu(std::vector<MenuItem> items, Rect anchor, bool below)
    : items_(std::move(items)), anchor_(anchor), below_(below) {}

void Menu::layout() {
    float width = 180, height = 2 * kPad;
    const TextStyle style{.type = Type::row}, small_print{.type = Type::caption};
    notes_ = 0;
    for (const auto& item : items_)
        if (!item.note.empty()) notes_ = std::max(notes_, ui()->text().measure(item.text, style).w + 20);
    for (const auto& item : items_) {
        height += item.separator ? kLine : kRow;
        if (item.separator) continue;
        float w = 46 + 18 +
                  (item.note.empty() ? ui()->text().measure(item.text, style).w
                                     : notes_ + ui()->text().measure(item.note, small_print).w);
        if (!item.shortcut.empty()) w += ui()->text().measure(item.shortcut, {.type = Type::caption}).w + 28;
        width = std::max(width, w + 2 * kPad);
    }
    const Rect all = rect().inset(6);
    float x = anchor_.x, y = below_ ? anchor_.bottom() + 4 : anchor_.y;
    if (x + width > all.right()) x = below_ ? std::max(all.x, anchor_.right() - width) : anchor_.x - width;
    if (y + height > all.bottom()) y = below_ ? anchor_.y - height - 4 : anchor_.y - height;
    box_ = {std::clamp(x, all.x, std::max(all.x, all.right() - width)),
            std::clamp(y, all.y, std::max(all.y, all.bottom() - height)), width, height};
}

Rect Menu::item_rect(std::size_t index) const {
    float y = box_.y + kPad;
    for (std::size_t i = 0; i < index; ++i) y += items_[i].separator ? kLine : kRow;
    return {box_.x + kPad, y, box_.w - 2 * kPad, items_[index].separator ? kLine : kRow};
}

int Menu::index_at(Point p) const {
    if (!box_.contains(p)) return -1;
    for (std::size_t i = 0; i < items_.size(); ++i)
        if (!items_[i].separator && item_rect(i).contains(p)) return static_cast<int>(i);
    return -1;
}

void Menu::paint(Canvas& c) {
    const float in = shown(c);
    const bool dark = c.theme().dark;
    const auto slide = c.transform(D2D1::Matrix3x2F::Translation(0, closing() ? 0 : (in - 1) * 6));
    const auto fade = c.layer(in, box_.inset(-48));
    c.shadow(box_, 10, 26, 8, dark ? 0.55f : 0.20f);
    c.fill(box_, dark ? c[Tok::surface2] : c[Tok::surface1], 10);
    c.stroke(box_, c[Tok::line_strong], 10);
    for (std::size_t i = 0; i < items_.size(); ++i) {
        const auto& item = items_[i];
        const Rect row = item_rect(i);
        if (item.separator) {
            c.hline(row.x + 6, row.right() - 6, row.centre().y, c[Tok::line]);
            continue;
        }
        const bool hot = static_cast<int>(i) == hot_ && item.enabled;
        if (hot) {
            c.fill(row,
                   dark ? c[Tok::surface3] : c[static_cast<int>(i) == down_ ? Tok::surface3 : Tok::surface2],
                   6);
            c.stroke(row, c[Tok::line], 6);
        }
        const Color ink = !item.enabled ? c[Tok::text3].alpha(0.8f)
                          : item.danger ? c[Tok::bad]
                                        : c[Tok::text1];
        Rect line = row.inset(10, 0);
        const Rect icon = line.cut_left(16, 12);
        if (item.icon != Icon::none) c.icon(icon, item.icon, ink);
        if (!item.shortcut.empty())
            c.text(line, item.shortcut, {.type = Type::caption, .align = Align::end},
                   c[item.enabled ? Tok::text2 : Tok::text3]);
        if (!item.note.empty()) {
            Rect note = line;
            line = note.cut_left(notes_);
            c.text(note, item.note, {.type = Type::caption}, c[item.enabled ? Tok::text2 : Tok::text3]);
        }
        c.text(line, item.text, {.type = Type::row}, ink);
    }
}

void Menu::mouse_move(const MouseEvent& e) {
    if (const int i = index_at(e.at); i != hot_) hot_ = i, repaint();
}

void Menu::mouse_leave() {
    hot_ = -1, repaint();
}

bool Menu::mouse_down(const MouseEvent& e) {
    if (!box_.contains(e.at)) {
        ui()->close(this);
        return true;
    }
    down_ = index_at(e.at);
    repaint();
    return true;
}

void Menu::mouse_up(const MouseEvent& e) {
    const int i = index_at(e.at);
    down_ = -1;
    if (i >= 0) run(i);
}

void Menu::run(int index) {
    const auto& item = items_[static_cast<std::size_t>(index)];
    if (!item.enabled) return;
    const auto action = item.action;
    ui()->close(this);
    if (action) action();
}

void Menu::step(int by) {
    const int n = static_cast<int>(items_.size());
    int i = hot_;
    for (int tries = 0; tries < n; ++tries) {
        i = i < 0 ? (by > 0 ? 0 : n - 1) : (i + by + n) % n;
        const auto& item = items_[static_cast<std::size_t>(i)];
        if (!item.separator && item.enabled) break;
    }
    hot_ = i;
    repaint();
    ui()->focus_item_changed();
}

bool Menu::key_down(const KeyEvent& e) {
    switch (e.vk) {
        case VK_DOWN:
            step(1);
            return true;
        case VK_UP:
            step(-1);
            return true;
        case VK_HOME:
            hot_ = -1, step(1);
            return true;
        case VK_END:
            hot_ = -1, step(-1);
            return true;
        case VK_TAB:
            return true;
        case VK_RETURN:
        case VK_SPACE:
            if (hot_ >= 0) run(hot_);
            return true;
        case VK_LEFT:
        case VK_RIGHT:
            return true;
        default:
            return false;
    }
}

bool Menu::character(wchar_t ch) {
    const int n = static_cast<int>(items_.size());
    for (int k = 1; k <= n; ++k) {
        const int i = (hot_ + k + n) % n;
        const auto& item = items_[static_cast<std::size_t>(i)];
        if (item.enabled && !item.text.empty() && std::towlower(item.text[0]) == std::towlower(ch)) {
            hot_ = i;
            repaint();
            break;
        }
    }
    return true;
}

Menu* open_menu(Ui& ui, Point at, std::vector<MenuItem> items) {
    ui.close_menus();
    auto* menu = ui.open(std::make_unique<Menu>(std::move(items), Rect{at.x, at.y, 0, 0}, false));
    if (ui.focus_visible()) menu->key_down({.vk = VK_DOWN});
    return menu;
}

Menu* open_menu_under(Ui& ui, const Rect& button, std::vector<MenuItem> items, int start) {
    ui.close_menus();
    auto* menu = ui.open(std::make_unique<Menu>(std::move(items), button, true));
    if (!ui.focus_visible()) return menu;
    menu->set_hot(std::max(start, 0) - 1);
    menu->key_down({.vk = VK_DOWN});
    return menu;
}

}  // namespace furl::app
