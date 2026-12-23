// A virtual list: only rows on screen are ever touched, so a million of them cost the same as twenty.
// Derived classes say how many rows there are, how to paint one, and keep the selection.
#pragma once

#include "app/ui/controls.hpp"

namespace furl::app {

struct RowLook {
    bool hot = false;  // pointer over it
    bool selected = false;
    bool ring = false;   // keyboard focus
    bool active = true;  // the list has focus; an unfocused selection is quieter
};

class ListBase : public Widget {
  public:
    static constexpr std::size_t kNone = ~std::size_t{0};

    ListBase();

    // ---- To implement
    [[nodiscard]] virtual std::size_t count() const = 0;
    virtual void paint_row(Canvas& c, std::size_t row, const Rect& r, const RowLook& look) = 0;
    [[nodiscard]] virtual std::wstring row_label(std::size_t row) const = 0;  // for screen readers
    [[nodiscard]] virtual std::size_t find_prefix(std::wstring_view, std::size_t) const { return kNone; }
    virtual void activate(std::size_t) {}         // double click, Enter
    virtual void row_menu(std::size_t, Point) {}  // row may be kNone
    // True where a press on the row starts dragging it out instead of a rubber band.
    [[nodiscard]] virtual bool draggable_at(std::size_t, Point) const { return false; }
    virtual void begin_drag() {}

    // ---- Selection. The defaults keep one row at most.
    [[nodiscard]] virtual bool selected(std::size_t row) const { return row == single_; }
    virtual void select_only(std::size_t row) { single_ = row; }
    virtual void toggle(std::size_t row) { single_ = single_ == row ? kNone : row; }
    virtual void select_range(std::size_t, std::size_t to, bool) { single_ = to; }
    virtual void select_none() { single_ = kNone; }
    virtual void select_all() {}
    virtual void band_begin(bool) {}
    virtual void band_to(std::size_t, std::size_t) {}  // rows [from, to) lie in the rubber band
    std::function<void()> on_selection;

    void rows_changed(bool keep_scroll);  // after the model changed
    void set_focus_row(std::size_t row, bool reveal_it = true);
    [[nodiscard]] std::size_t focus_row() const { return focus_row_; }
    void reveal_row(std::size_t row, bool at_once = false);
    [[nodiscard]] std::size_t row_at(Point p) const;
    [[nodiscard]] Rect row_rect(std::size_t row) const;
    [[nodiscard]] std::pair<std::size_t, std::size_t> visible_rows() const;  // [first, last)
    [[nodiscard]] double scroll_offset() const { return scroll_.value(); }
    void scroll_to(double offset, bool at_once);
    void set_highlight_on_hover(bool on) { hover_rows_ = on; }

    // ---- Widget
    void layout() override;
    void paint(Canvas& c) override;
    [[nodiscard]] bool takes_mouse() const override { return true; }
    [[nodiscard]] bool focusable() const override { return count() > 0; }
    void mouse_leave() override;
    void mouse_move(const MouseEvent& e) override;
    bool mouse_down(const MouseEvent& e) override;
    void mouse_up(const MouseEvent& e) override;
    void mouse_lost() override;
    bool wheel(const WheelEvent& e) override;
    bool key_down(const KeyEvent& e) override;
    bool character(wchar_t ch) override;
    bool context_menu(Point p) override;
    void focus_changed(bool on) override;
    [[nodiscard]] Role role() const override { return Role::list; }
    [[nodiscard]] std::pair<std::size_t, std::size_t> items() const override { return visible_rows(); }
    [[nodiscard]] Item item(std::size_t row) const override;
    [[nodiscard]] std::size_t focused_item() const override { return focus_row_; }
    void select_item(std::size_t row) override;
    void invoke_item(std::size_t row) override {
        if (row < count()) activate(row);
    }

  protected:
    [[nodiscard]] virtual float header_height() const { return 0; }
    [[nodiscard]] Rect body() const;  // where rows are drawn
    [[nodiscard]] std::size_t hot_row() const { return hot_; }
    void notify() {
        if (on_selection) on_selection();
        repaint();
    }

    float row_height_ = 32;
    bool multi_ = false;        // Ctrl, Shift and rubber band
    bool click_opens_ = false;  // rows act like links

  private:
    [[nodiscard]] double range() const;
    void update_bar();
    void band_update(Point p);
    void auto_scroll();
    void move_to(std::size_t row, const Mods& mods);

    ScrollBar* bar_ = nullptr;
    Glide scroll_{20};
    std::size_t hot_ = kNone, focus_row_ = kNone, anchor_ = kNone, single_ = kNone;
    std::size_t press_row_ = kNone;
    enum class Press { none, waiting, band } press_ = Press::none;
    bool select_on_up_ = false, may_drag_ = false, hover_rows_ = true;
    Point press_at_{}, band_at_{};
    double band_origin_ = 0;  // where the band started, in list coordinates
    std::wstring typed_;
    double typed_at_ = 0;
};

}  // namespace furl::app
