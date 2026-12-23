#include "app/ui/text_field.hpp"

#include <cwctype>

#include "app/ui/menu.hpp"
#include "app/ui/ui.hpp"

namespace furl::app {
namespace {
constexpr float kRadius = 6, kPad = 10;
constexpr TextStyle kStyle{.type = Type::row, .clip = true};
bool is_word(wchar_t ch) {
    return std::iswalnum(ch) || ch == L'_';
}
}  // namespace

std::wstring TextField::shown() const {
    return password_ && !revealed_ ? std::wstring(text_.size(), L'\x25CF') : text_;
}

Rect TextField::button_rect() const {
    const bool wanted = password_ ? !text_.empty() : clearable_ && !text_.empty();
    if (!wanted) return {};
    Rect r = rect();
    return r.cut_right(32);
}

Rect TextField::text_rect() const {
    Rect r = rect().inset(kPad, 0);
    if (icon_ != Icon::none) r.cut_left(16, 8);
    if (password_ || clearable_) r.cut_right(24);
    r.cut_right(end_room_);
    return r;
}

float TextField::x_of(std::size_t index) const {
    const auto& shaped = ui()->text().shape(shown(), kStyle);
    if (!shaped.layout) return 0;
    float x = 0, y = 0;
    DWRITE_HIT_TEST_METRICS m{};
    shaped.layout->HitTestTextPosition(static_cast<UINT32>(index), FALSE, &x, &y, &m);
    return x;
}

std::size_t TextField::hit_text(Point p) const {
    const auto& shaped = ui()->text().shape(shown(), kStyle);
    if (!shaped.layout) return 0;
    BOOL trailing = FALSE, inside = FALSE;
    DWRITE_HIT_TEST_METRICS m{};
    shaped.layout->HitTestPoint(p.x - text_rect().x + scroll_, shaped.height / 2, &trailing, &inside, &m);
    return std::min(text_.size(), static_cast<std::size_t>(m.textPosition) + (trailing ? m.length : 0));
}

std::size_t TextField::step(std::size_t from, bool forward) const {
    if (forward ? from >= text_.size() : from == 0) return from;
    const auto text = shown();
    const auto& shaped = ui()->text().shape(text, kStyle);
    std::vector<DWRITE_CLUSTER_METRICS> clusters(text.size());
    UINT32 count = 0;
    if (!shaped.layout || FAILED(shaped.layout->GetClusterMetrics(
                              clusters.data(), static_cast<UINT32>(clusters.size()), &count)))
        return forward ? from + 1 : from - 1;
    std::size_t at = 0;
    for (UINT32 i = 0; i < count; ++i) {
        const std::size_t next = at + clusters[i].length;
        if (forward ? next > from : next >= from) return forward ? next : at;
        at = next;
    }
    return text.size();
}

std::size_t TextField::word(std::size_t at, bool forward) const {
    if (password_ && !revealed_) return forward ? text_.size() : 0;
    if (forward) {
        while (at < text_.size() && is_word(text_[at])) ++at;
        while (at < text_.size() && !is_word(text_[at])) ++at;
    } else {
        while (at > 0 && !is_word(text_[at - 1])) --at;
        while (at > 0 && is_word(text_[at - 1])) --at;
    }
    return at;
}

// ---------------------------------------------------------------------------------------------
// Editing
// ---------------------------------------------------------------------------------------------

void TextField::set_text(std::wstring text) {
    if (text == text_) return;
    text_ = std::move(text);
    caret_ = anchor_ = text_.size();
    scroll_ = 0;
    undo_.clear(), redo_.clear();
    typing_ = false;
    repaint();
}

void TextField::set_value(std::wstring_view v) {
    if (read_only_) return;
    select_all();
    replace_selection(v);
}

void TextField::select_all() {
    select(0, text_.size());
}

void TextField::select(std::size_t from, std::size_t to) {
    anchor_ = std::min(from, text_.size()), caret_ = std::min(to, text_.size());
    if (ui()) touch();
}

void TextField::remember() {
    undo_.push_back({text_, caret_, anchor_});
    if (undo_.size() > 200) undo_.erase(undo_.begin());
    redo_.clear();
}

void TextField::replace_selection(std::wstring_view with) {
    if (read_only_) return;
    const auto from = std::min(caret_, anchor_), to = std::max(caret_, anchor_);
    std::wstring clean;
    for (const wchar_t ch : with) {
        if (ch == L'\r' || ch == L'\n') break;  // one line only
        if (ch >= 32 && ch != 127) clean += ch;
    }
    if (from == to && clean.empty()) return;
    text_.replace(from, to - from, clean);
    caret_ = anchor_ = from + clean.size();
    changed();
}

void TextField::changed() {
    touch();
    if (on_change) on_change(text_);
}

void TextField::move(std::size_t to, bool extend) {
    caret_ = to;
    if (!extend) anchor_ = to;
    typing_ = false;
    touch();
}

void TextField::touch() {
    caret_on_ = true, blinks_ = 0;
    // Keep the caret inside the visible part.
    const float room = std::max(10.f, text_rect().w - 2), x = x_of(caret_);
    const float full = ui()->text().shape(shown(), kStyle).width;
    if (x - scroll_ > room) scroll_ = x - room;
    if (x < scroll_) scroll_ = x;
    scroll_ = std::clamp(scroll_, 0.f, std::max(0.f, full - room));
    ui()->host().caret_at({text_rect().x + x - scroll_, rect().y + 7, 1, 18});
    if (ui()->focused() == this) {
        ui()->cancel_timers(this);
        ui()->after(ui()->host().blink_seconds(), this, [this] { blink(); });
    }
    repaint();
}

void TextField::blink() {
    // Like Windows itself: after a few seconds without typing the caret stays put and nothing wakes up any
    // more.
    if (++blinks_ >= 10) {
        caret_on_ = true;
    } else {
        caret_on_ = !caret_on_;
        ui()->after(ui()->host().blink_seconds(), this, [this] { blink(); });
    }
    repaint();
}

void TextField::focus_changed(bool on) {
    focus_.go(on ? 1.f : 0.f, now(), Motion::kHover);
    if (on) {
        touch();
        if (ui()->focus_visible() && !dragging_) select_all();
    } else {
        ui()->cancel_timers(this);
        typing_ = false;
    }
    repaint();
}

bool TextField::character(wchar_t ch) {
    if (ch < 32 || ch == 127 || !enabled() || read_only_) return ch >= 32;
    if (!typing_ || caret_ != anchor_) remember();
    typing_ = true;
    replace_selection({&ch, 1});
    typing_ = ch != L' ';
    return true;
}

bool TextField::key_down(const KeyEvent& e) {
    if (on_key && on_key(e)) return true;
    const bool ctrl = e.mods.ctrl, shift = e.mods.shift;
    if (e.mods.alt) return false;
    const bool has = caret_ != anchor_;
    const auto low = std::min(caret_, anchor_), high = std::max(caret_, anchor_);
    const auto erase = [&](std::size_t to) {
        if (read_only_) return;
        remember();
        if (!has) anchor_ = to;
        typing_ = false;
        replace_selection({});
    };
    const auto swap = [&](std::vector<State>& from, std::vector<State>& to) {
        if (from.empty()) return;
        to.push_back({text_, caret_, anchor_});
        auto s = std::move(from.back());
        from.pop_back();
        text_ = std::move(s.text), caret_ = s.caret, anchor_ = s.anchor;
        typing_ = false;
        changed();
    };
    switch (e.vk) {
        case VK_LEFT:
            move(has && !shift ? low : ctrl ? word(caret_, false) : step(caret_, false), shift);
            return true;
        case VK_RIGHT:
            move(has && !shift ? high : ctrl ? word(caret_, true) : step(caret_, true), shift);
            return true;
        case VK_HOME:
            move(0, shift);
            return true;
        case VK_END:
            move(text_.size(), shift);
            return true;
        case VK_BACK:
            erase(ctrl ? word(caret_, false) : caret_ > 0 ? step(caret_, false) : 0);
            return true;
        case VK_DELETE:
            if (shift && has) break;
            erase(ctrl ? word(caret_, true) : step(caret_, true));
            return true;
        case VK_RETURN:
            if (!on_enter) return false;
            on_enter();
            return true;
        case VK_SPACE:
            return true;  // arrives again as a character
        default:
            break;
    }
    if (!ctrl) return false;
    switch (e.vk) {
        case 'A':
            select_all();
            return true;
        case 'C':
        case 'X':
            if (has && !password_) {
                ui()->host().set_clipboard(std::wstring_view(text_).substr(low, high - low));
                if (e.vk == 'X') erase(low);
            }
            return true;
        case 'V':
            remember();
            typing_ = false;
            replace_selection(ui()->host().clipboard());
            return true;
        case 'Z':
            if (shift) {
                swap(redo_, undo_);
            } else {
                swap(undo_, redo_);
            }
            return true;
        case 'Y':
            swap(redo_, undo_);
            return true;
        default:
            return false;
    }
}

// ---------------------------------------------------------------------------------------------
// Mouse
// ---------------------------------------------------------------------------------------------

Cursor TextField::cursor(Point p) const {
    return button_rect().contains(p) || !enabled() ? Cursor::arrow : Cursor::text;
}

void TextField::mouse_move(const MouseEvent& e) {
    if (dragging_) {
        caret_ = hit_text(e.at);
        touch();
        return;
    }
    if (const bool hot = button_rect().contains(e.at); hot != hot_button_) hot_button_ = hot, repaint();
}

bool TextField::mouse_down(const MouseEvent& e) {
    if (!enabled()) return false;
    if (!e.right && button_rect().contains(e.at)) {
        if (password_) {
            revealed_ = !revealed_;
        } else {
            remember();
            select_all();
            replace_selection({});
        }
        ui()->focus(this, false);
        repaint();
        return true;
    }
    const auto at = hit_text(e.at);
    if (e.right) {
        ui()->focus(this, false);
        if (caret_ == anchor_) move(at, false);
        return true;
    }
    dragging_ = true;
    ui()->focus(this, false);
    ui()->capture(this);
    if (e.clicks == 2 && !(password_ && !revealed_)) {
        anchor_ = at;
        while (anchor_ > 0 && is_word(text_[anchor_ - 1])) --anchor_;
        caret_ = at;
        while (caret_ < text_.size() && is_word(text_[caret_])) ++caret_;
        touch();
    } else if (e.clicks >= 2) {
        select_all();
    } else {
        move(at, e.mods.shift);
    }
    return true;
}

void TextField::mouse_up(const MouseEvent&) {
    if (!dragging_) return;
    dragging_ = false;
    ui()->release();
}

bool TextField::context_menu(Point p) {
    if (!enabled()) return false;
    const bool has = caret_ != anchor_;
    const auto key = [this](int vk) { return [this, vk] { key_down({.vk = vk, .mods = {.ctrl = true}}); }; };
    std::vector<MenuItem> items;
    items.push_back({.text = L"Cut",
                     .icon = Icon::cut,
                     .shortcut = L"Ctrl+X",
                     .enabled = has && !password_ && !read_only_,
                     .action = key('X')});
    items.push_back({.text = L"Copy",
                     .icon = Icon::copy,
                     .shortcut = L"Ctrl+C",
                     .enabled = has && !password_,
                     .action = key('C')});
    items.push_back({.text = L"Paste",
                     .icon = Icon::paste,
                     .shortcut = L"Ctrl+V",
                     .enabled = !read_only_ && !ui()->host().clipboard().empty(),
                     .action = key('V')});
    items.push_back(MenuItem::line());
    items.push_back(
        {.text = L"Select all", .shortcut = L"Ctrl+A", .enabled = !text_.empty(), .action = key('A')});
    if (p.x < 0) p = {text_rect().x + x_of(caret_) - scroll_, rect().bottom()};
    open_menu(*ui(), p, std::move(items));
    return true;
}

// ---------------------------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------------------------

void TextField::paint(Canvas& c) {
    const float hover = c.follow(hover_), focus = c.follow(focus_);
    const bool dark = c.theme().dark;
    const Rect r = rect();
    const float dim = enabled() ? 1.f : 0.55f;
    c.fill(r, (dark ? c[Tok::surface1] : c[Tok::surface1]).alpha(dim), kRadius);
    const Color rest = c[Tok::line_strong].mix(c[Tok::text3], hover);
    c.stroke(r, error_ ? c[Tok::bad] : rest.alpha(dim), kRadius);
    if (focus > 0) c.stroke(r, (error_ ? c[Tok::bad] : c[Tok::accent]).alpha(focus), kRadius, 2);

    Rect inner = r.inset(kPad, 0);
    if (icon_ != Icon::none)
        c.icon(inner.cut_left(16, 8), icon_, c[focus > 0.5f ? Tok::text1 : Tok::text2], 14);
    if (const Rect b = button_rect(); !b.empty()) {
        if (hot_button_) c.fill(b.inset(4), c[Tok::surface3], 4);
        const Icon icon = password_ ? (revealed_ ? Icon::eye_off : Icon::eye) : Icon::clear;
        c.icon(b, icon, c[hot_button_ ? Tok::text1 : Tok::text2], password_ ? 16.f : 12.f);
    }

    const Rect area = text_rect();
    const auto clip = c.clip({area.x - 1, r.y, area.w + 3, r.h});
    const auto text = shown();
    if (text.empty()) {
        c.text(area, placeholder_, {.type = Type::row}, c[Tok::text3]);
    } else {
        const float x = area.x - scroll_;
        if (caret_ != anchor_) {
            const float a = x + x_of(std::min(caret_, anchor_)), b = x + x_of(std::max(caret_, anchor_));
            c.fill({a, r.y + 6, b - a, r.h - 12},
                   c[Tok::accent].alpha(focus > 0 ? (dark ? 0.42f : 0.26f) : 0.18f), 2);
        }
        c.text({x, r.y, TextEngine::kUnlimited, r.h}, text, kStyle, c[enabled() ? Tok::text1 : Tok::text3]);
    }
    if (ui()->focused() == this && ui()->active() && caret_on_ && !read_only_) {
        const float x = c.snap(area.x - scroll_ + x_of(caret_));
        c.fill({x, r.y + 7, std::max(1.f, std::round(c.scale())) / c.scale(), r.h - 14}, c[Tok::text1]);
    }
}

}  // namespace furl::app
