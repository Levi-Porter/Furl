// The start page: one ribbon, one sentence, two buttons, and what was open recently.
#pragma once

#include "app/core/app.hpp"
#include "app/ui/list.hpp"

namespace furl::app {

class RecentList : public ListBase {
  public:
    explicit RecentList(App& app);
    [[nodiscard]] std::size_t count() const override;
    void paint_row(Canvas& c, std::size_t row, const Rect& r, const RowLook& look) override;
    [[nodiscard]] std::wstring row_label(std::size_t row) const override;
    void activate(std::size_t row) override;
    void row_menu(std::size_t row, Point at) override;
    bool key_down(const KeyEvent& e) override;
    [[nodiscard]] std::wstring label() const override { return L"Recent archives"; }
    [[nodiscard]] Cursor cursor(Point) const override {
        return hot_row() == kNone ? Cursor::arrow : Cursor::hand;
    }

  private:
    void forget(std::size_t row);
    App& app_;
};

class HomeView : public View {
  public:
    explicit HomeView(App& app);
    [[nodiscard]] bool has_back() const override { return false; }
    [[nodiscard]] std::wstring label() const override {
        return L"Drop files here to create an archive, or open one to look inside";
    }
    void shown() override;
    void back() override {}
    [[nodiscard]] bool takes_drop() const override { return true; }
    void drag(const DragFiles* files) override;
    void drop(std::vector<fs::path> paths) override;

    void layout() override;
    void paint(Canvas& c) override;
    [[nodiscard]] bool takes_mouse() const override { return true; }
    void mouse_move(const MouseEvent& e) override;

  private:
    void stir(double energy);

    Button* create_;
    Button* open_;
    RecentList* recent_;
    float ribbon_y_ = 0;
    Rect headline_, hint_, recent_title_;

    // The ribbon coasts to a stop by itself: energy decays, and with none left nothing asks for frames.
    double energy_ = 0, phase_ = 0.6, last_ = 0;
    Fade lift_, tint_;
    bool dragging_ = false, single_ = false;
    Stripes held_;  // what is being dragged, as stripes
    std::wstring held_name_;
    Point last_mouse_{-1, -1};
};

}  // namespace furl::app
