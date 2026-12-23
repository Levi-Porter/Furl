// The table of files inside an archive: sortable, resizable columns, any number of rows, multiple selection.
#pragma once

#include <memory>

#include "app/core/archive_model.hpp"
#include "app/ui/list.hpp"

namespace furl::app {

class ArchiveList : public ListBase {
  public:
    ArchiveList();

    // ---- Contents
    void set_model(std::shared_ptr<ArchiveModel> model);
    void swap_model(std::shared_ptr<ArchiveModel> same) {
        model_ = std::move(same);
    }  // same nodes, other owner
    void set_rows(std::vector<NodeId> rows, bool searching, Query query, bool keep_scroll);
    [[nodiscard]] const std::vector<NodeId>& rows() const { return rows_; }
    [[nodiscard]] std::size_t row_of(NodeId id) const;

    // ---- Columns
    void set_sort(Sort sort) { sort_ = sort, repaint(); }
    [[nodiscard]] Sort sort() const { return sort_; }
    std::function<void(Sort)> on_sort;
    void set_widths(const std::vector<float>& widths);
    [[nodiscard]] std::vector<float> widths() const;
    std::function<void()> on_widths;

    // ---- Selection
    [[nodiscard]] std::size_t selected_count() const { return selected_count_; }
    [[nodiscard]] std::vector<NodeId> selection() const;  // in row order
    struct Totals {
        std::uint64_t size = 0;
        std::uint64_t files = 0;
    };
    [[nodiscard]] Totals selection_totals() const;

    void set_drop_row(std::size_t row) {  // outlined: a drop would go in there
        if (drop_row_ != row) drop_row_ = row, repaint();
    }

    // ---- What happens next
    std::function<void(NodeId)> on_activate;
    std::function<void(NodeId, Point)> on_menu;  // kRoot: the empty area
    std::function<void()> on_drag;

    // ---- ListBase
    [[nodiscard]] std::size_t count() const override { return rows_.size(); }
    void paint_row(Canvas& c, std::size_t row, const Rect& r, const RowLook& look) override;
    [[nodiscard]] std::wstring row_label(std::size_t row) const override;
    [[nodiscard]] std::size_t find_prefix(std::wstring_view prefix, std::size_t from) const override;
    void activate(std::size_t row) override;
    void row_menu(std::size_t row, Point at) override;
    [[nodiscard]] bool draggable_at(std::size_t row, Point p) const override;
    void begin_drag() override;
    [[nodiscard]] bool selected(std::size_t row) const override { return has(rows_[row]); }
    void select_only(std::size_t row) override;
    void toggle(std::size_t row) override;
    void select_range(std::size_t from, std::size_t to, bool additive) override;
    void select_none() override;
    void select_all() override;
    void band_begin(bool additive) override;
    void band_to(std::size_t from, std::size_t to) override;

    // ---- Widget
    void layout() override;
    void paint(Canvas& c) override;
    void mouse_move(const MouseEvent& e) override;
    void mouse_leave() override;
    bool mouse_down(const MouseEvent& e) override;
    void mouse_up(const MouseEvent& e) override;
    bool context_menu(Point p) override;
    [[nodiscard]] Cursor cursor(Point p) const override;
    [[nodiscard]] std::wstring label() const override { return L"Files in the archive"; }

    static constexpr float kHeader = 30;

  protected:
    [[nodiscard]] float header_height() const override { return kHeader; }

  private:
    struct Col {
        Column id;
        std::wstring_view title;
        float width, least;
        bool number = false;
        bool shown = true;
        float x = 0;
    };
    void place_columns();
    [[nodiscard]] int column_at(Point p) const;
    [[nodiscard]] int edge_at(Point p) const;  // the column whose left edge is here
    [[nodiscard]] bool has(NodeId id) const { return bits_[id / 64] >> (id % 64) & 1; }
    void set(NodeId id, bool on);

    std::shared_ptr<ArchiveModel> model_;
    std::vector<NodeId> rows_;
    bool searching_ = false;
    Query query_{L""};
    std::vector<Col> columns_;
    Sort sort_;
    std::size_t drop_row_ = kNone;
    int hot_column_ = -1, down_column_ = -1, resizing_ = -1;
    float resize_from_ = 0, resize_width_ = 0, resize_left_ = 0;
    float widest_name_ = 860;  // on a very wide window the rest stays empty, as in Explorer
    bool name_limited_ = false, resizes_name_ = false;

    std::vector<std::uint64_t> bits_, band_base_;  // one bit per node
    std::size_t selected_count_ = 0, band_base_count_ = 0;
};

}  // namespace furl::app
