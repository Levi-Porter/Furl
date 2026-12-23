#include "app/views/archive_list.hpp"

#include <bit>
#include <format>

#include "app/base/format.hpp"
#include "app/ui/ui.hpp"

namespace furl::app {
namespace {
constexpr float kIcon = 16, kLeft = 14, kGap = 10, kLeastName = 210, kRight = 16;
}

ArchiveList::ArchiveList() {
    multi_ = true;
    tagged("files");
    columns_ = {
        {Column::name, L"Name", 0, kLeastName},    {Column::size, L"Size", 92, 64, true},
        {Column::packed, L"Packed", 92, 64, true}, {Column::saved, L"Saved", 112, 92, true},
        {Column::modified, L"Modified", 148, 80},  {Column::type, L"Type", 132, 70},
    };
}

// ---------------------------------------------------------------------------------------------
// Contents
// ---------------------------------------------------------------------------------------------

void ArchiveList::set_model(std::shared_ptr<ArchiveModel> model) {
    model_ = std::move(model);
    rows_.clear();
    bits_.assign(model_ ? model_->size() / 64 + 1 : 0, 0);
    selected_count_ = 0;
    rows_changed(false);
}

void ArchiveList::set_rows(std::vector<NodeId> rows, bool searching, Query query, bool keep_scroll) {
    // Follow the focused file to its new place when only the order changed.
    const auto focused = focus_row() < rows_.size() ? rows_[focus_row()] : kRoot;
    rows_ = std::move(rows);
    drop_row_ = kNone;
    searching_ = searching;
    query_ = std::move(query);
    rows_changed(keep_scroll);
    if (keep_scroll && focused != kRoot) {
        if (const auto row = row_of(focused); row != kNone) set_focus_row(row, true);
    }
}

std::size_t ArchiveList::row_of(NodeId id) const {
    const auto it = std::ranges::find(rows_, id);
    return it == rows_.end() ? kNone : static_cast<std::size_t>(it - rows_.begin());
}

std::wstring ArchiveList::row_label(std::size_t row) const {
    const auto& n = model_->node(rows_[row]);
    const auto name = visible_name(n.name());
    return n.folder ? std::format(L"{}, folder, {}", name, plural(n.files, L"file", L"files"))
                    : std::format(L"{}, {}, {}", name, type_name(n.name()), format_size(n.size));
}

std::size_t ArchiveList::find_prefix(std::wstring_view prefix, std::size_t from) const {
    const auto n = rows_.size();
    std::wstring want(prefix);
    for (auto& ch : want) ch = fold(ch);
    for (std::size_t i = 0; i < n; ++i) {
        const auto row = (from + i) % n;
        const auto name = model_->node(rows_[row]).name();
        if (name.size() < want.size()) continue;
        std::size_t k = 0;
        while (k < want.size() && fold(name[k]) == want[k]) ++k;
        if (k == want.size()) return row;
    }
    return kNone;
}

void ArchiveList::activate(std::size_t row) {
    if (on_activate) on_activate(rows_[row]);
}

void ArchiveList::row_menu(std::size_t row, Point at) {
    if (on_menu) on_menu(row == kNone ? kRoot : rows_[row], at);
}

// ---------------------------------------------------------------------------------------------
// Selection
// ---------------------------------------------------------------------------------------------

void ArchiveList::set(NodeId id, bool on) {
    auto& word = bits_[id / 64];
    const auto bit = std::uint64_t{1} << (id % 64);
    if (((word & bit) != 0) == on) return;
    word ^= bit;
    selected_count_ += on ? 1 : ~std::size_t{0};
}

void ArchiveList::select_none() {
    std::ranges::fill(bits_, 0);
    selected_count_ = 0;
}

void ArchiveList::select_only(std::size_t row) {
    select_none();
    set(rows_[row], true);
}

void ArchiveList::toggle(std::size_t row) {
    set(rows_[row], !has(rows_[row]));
}

void ArchiveList::select_range(std::size_t from, std::size_t to, bool additive) {
    if (!additive) select_none();
    for (auto row = std::min(from, to); row <= std::max(from, to) && row < rows_.size(); ++row)
        set(rows_[row], true);
}

void ArchiveList::select_all() {
    for (const NodeId id : rows_) set(id, true);
}

void ArchiveList::band_begin(bool additive) {
    if (!additive) select_none();
    band_base_ = bits_, band_base_count_ = selected_count_;
}

void ArchiveList::band_to(std::size_t from, std::size_t to) {
    bits_ = band_base_, selected_count_ = band_base_count_;
    for (auto row = from; row < to; ++row) set(rows_[row], true);
}

std::vector<NodeId> ArchiveList::selection() const {
    std::vector<NodeId> out;
    out.reserve(selected_count_);
    for (const NodeId id : rows_)
        if (has(id)) out.push_back(id);
    return out;
}

ArchiveList::Totals ArchiveList::selection_totals() const {
    Totals t;
    for (std::size_t w = 0; w < bits_.size(); ++w) {
        for (auto word = bits_[w]; word; word &= word - 1) {
            const auto& n =
                model_->node(static_cast<NodeId>(w * 64 + static_cast<std::size_t>(std::countr_zero(word))));
            t.size += n.size, t.files += n.folder ? n.files : 1;
        }
    }
    return t;
}

bool ArchiveList::draggable_at(std::size_t row, Point p) const {
    // On the icon or the name itself. The empty rest of the row starts a rubber band, as in Explorer.
    const float room = columns_[0].width - kLeft - kIcon - kGap;
    const float name = ui()->text().measure(model_->node(rows_[row]).name(), {.type = Type::row}).w;
    const float x = p.x - rect().x;
    return x >= kLeft && x <= kLeft + kIcon + kGap + std::min(name, room);
}

void ArchiveList::begin_drag() {
    if (on_drag) on_drag();
}

// ---------------------------------------------------------------------------------------------
// Columns
// ---------------------------------------------------------------------------------------------

void ArchiveList::set_widths(const std::vector<float>& widths) {
    for (std::size_t i = 1; i < columns_.size() && i - 1 < widths.size(); ++i)
        columns_[i].width = std::max(columns_[i].least, widths[i - 1]);
    if (widths.size() >= columns_.size()) widest_name_ = std::max(kLeastName, widths[columns_.size() - 1]);
    relayout();
}

std::vector<float> ArchiveList::widths() const {
    std::vector<float> out;
    for (std::size_t i = 1; i < columns_.size(); ++i) out.push_back(columns_[i].width);
    out.push_back(widest_name_);
    return out;
}

void ArchiveList::place_columns() {
    const float total = rect().w - kRight;
    float rest = total;
    for (auto& col : columns_) col.shown = true;
    for (std::size_t i = 1; i < columns_.size(); ++i) rest -= columns_[i].width;
    // Not enough room for the name (and its path, in search results): give up the least useful columns first.
    const float wanted = searching_ ? kLeastName + 130 : kLeastName;
    for (const int i : {5, 4, 2, 3}) {
        if (rest >= wanted) break;
        auto& col = columns_[static_cast<std::size_t>(i)];
        col.shown = false;
        rest += col.width;
    }
    name_limited_ = rest > widest_name_;
    columns_[0].width = std::clamp(rest, kLeastName, std::max(kLeastName, widest_name_));
    float x = 0;
    for (auto& col : columns_) {
        if (!col.shown) continue;
        col.x = x;
        x += col.width;
    }
}

void ArchiveList::layout() {
    place_columns();
    ListBase::layout();
}

int ArchiveList::column_at(Point p) const {
    const Rect r = rect();
    if (p.y < r.y || p.y >= r.y + kHeader) return -1;
    for (std::size_t i = 0; i < columns_.size(); ++i) {
        const auto& col = columns_[i];
        if (col.shown && p.x >= r.x + col.x && p.x < r.x + col.x + col.width) return static_cast<int>(i);
    }
    return -1;
}

int ArchiveList::edge_at(Point p) const {
    const Rect r = rect();
    if (p.y < r.y || p.y >= r.y + kHeader) return -1;
    for (std::size_t i = 1; i < columns_.size(); ++i)
        if (columns_[i].shown && std::abs(p.x - (r.x + columns_[i].x)) <= 5) return static_cast<int>(i);
    return -1;
}

Cursor ArchiveList::cursor(Point p) const {
    return resizing_ >= 0 || edge_at(p) >= 0 ? Cursor::size_we : Cursor::arrow;
}

void ArchiveList::mouse_move(const MouseEvent& e) {
    if (resizing_ >= 0) {
        auto& col = columns_[static_cast<std::size_t>(resizing_)];
        // The edge belongs to both neighbours: what one gains the other gives. The name takes what is left.
        int before = resizing_ - 1;
        while (before > 0 && !columns_[static_cast<std::size_t>(before)].shown) --before;
        auto& left = columns_[static_cast<std::size_t>(before)];
        if (resizes_name_) {
            // With room to spare the name has a width of its own.
            widest_name_ = std::max(kLeastName, resize_left_ + e.at.x - resize_from_);
            return relayout();
        }
        const float by = std::clamp(e.at.x - resize_from_, -std::max(0.f, resize_left_ - left.least),
                                    std::max(0.f, resize_width_ - col.least));
        col.width = resize_width_ - by;
        if (before > 0) left.width = resize_left_ + by;
        relayout();
        return;
    }
    const int hot = down_column_ < 0 ? column_at(e.at) : hot_column_;
    if (hot != hot_column_) hot_column_ = hot, repaint();
    ListBase::mouse_move(e);
}

void ArchiveList::mouse_leave() {
    hot_column_ = -1;
    ListBase::mouse_leave();
}

bool ArchiveList::mouse_down(const MouseEvent& e) {
    if (e.at.y >= rect().y + kHeader) return ListBase::mouse_down(e);
    if (e.right) return true;
    if (const int edge = edge_at(e.at); edge >= 0) {
        resizing_ = edge;
        int before = edge - 1;
        while (before > 0 && !columns_[static_cast<std::size_t>(before)].shown) --before;
        resize_from_ = e.at.x, resize_width_ = columns_[static_cast<std::size_t>(edge)].width;
        resizes_name_ = before == 0 && name_limited_;
        resize_left_ = columns_[static_cast<std::size_t>(before)].width;
    } else {
        down_column_ = column_at(e.at);
    }
    ui()->capture(this);
    repaint();
    return true;
}

void ArchiveList::mouse_up(const MouseEvent& e) {
    if (resizing_ >= 0) {
        resizing_ = -1;
        ui()->release();
        if (on_widths) on_widths();
        return;
    }
    if (down_column_ >= 0) {
        const int column = std::exchange(down_column_, -1);
        ui()->release();
        repaint();
        if (column_at(e.at) == column && on_sort) {
            const auto id = columns_[static_cast<std::size_t>(column)].id;
            // First click on a number: biggest first, which is what one looks for.
            const bool numeric =
                id == Column::size || id == Column::packed || id == Column::saved || id == Column::modified;
            on_sort({id, sort_.column == id ? !sort_.descending : numeric});
        }
        return;
    }
    ListBase::mouse_up(e);
}

bool ArchiveList::context_menu(Point p) {
    if (p.x >= 0 && p.y < rect().y + kHeader) return true;
    return ListBase::context_menu(p);
}

// ---------------------------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------------------------

void ArchiveList::paint(Canvas& c) {
    const Rect r = rect();
    for (std::size_t i = 0; i < columns_.size(); ++i) {
        const auto& col = columns_[i];
        if (!col.shown) continue;
        Rect cell{r.x + col.x, r.y, col.width, kHeader};
        const bool hot = static_cast<int>(i) == hot_column_, down = static_cast<int>(i) == down_column_;
        if (hot || down) c.fill(cell.inset(1, 2), c[down ? Tok::surface3 : Tok::surface2], 5);
        if (i > 0) c.vline(cell.x, cell.y + 9, cell.bottom() - 9, c[Tok::line_strong]);
        Rect text = cell;
        text.cut_left(i == 0 ? kLeft : 10.f);
        text.cut_right(col.number ? 12.f : 6.f);
        const bool sorted = sort_.column == col.id;
        const TextStyle style{.type = sorted ? Type::caption_strong : Type::caption,
                              .align = col.number ? Align::end : Align::start};
        const float w = c.measure(col.title, style).w;
        c.text(text, col.title, style, c[sorted || hot ? Tok::text1 : Tok::text2]);
        if (sorted) {
            const float x = col.number ? text.right() - w - 16 : text.x + w + 4;
            c.icon({x, cell.y, 12, cell.h}, sort_.descending ? Icon::sort_down : Icon::sort_up, c[Tok::text1],
                   8);
        }
    }
    c.hline(r.x, r.right(), r.y + kHeader - 1, c[Tok::line]);
    ListBase::paint(c);
}

void ArchiveList::paint_row(Canvas& c, std::size_t row, const Rect& r, const RowLook& look) {
    const auto& n = model_->node(rows_[row]);
    const Rect box = r.inset(4, 0);
    if (look.selected) {
        c.fill({box.x, box.y + 1, box.w, box.h - 2}, look.active ? c[Tok::surface3] : c[Tok::surface2], 6);
        if (look.hot) c.stroke({box.x, box.y + 1, box.w, box.h - 2}, c[Tok::line_strong], 6);
        c.fill({box.x, box.y + 8, 3, box.h - 16}, look.active ? c[Tok::accent] : c[Tok::text3], 1.5f);
    } else if (look.hot) {
        c.fill({box.x, box.y + 1, box.w, box.h - 2}, c[Tok::surface2], 6);
    }
    if (look.ring) c.stroke({box.x, box.y + 1, box.w, box.h - 2}, c[Tok::focus], 6, 2);

    if (row == drop_row_) {
        const Rect frame{box.x, box.y + 1, box.w, box.h - 2};
        c.fill(frame, c[Tok::accent].alpha(0.16f), 6);
        c.stroke(frame, c[Tok::accent], 6, 2);
    }

    const Color quiet = c[Tok::text2];
    for (std::size_t i = 0; i < columns_.size(); ++i) {
        const auto& col = columns_[i];
        if (!col.shown) continue;
        Rect cell{r.x + col.x, r.y, col.width, r.h};
        const TextStyle number{.type = Type::row, .align = Align::end, .tabular = true};
        const Rect right = [&] {
            Rect t = cell;
            t.cut_right(12);
            return t;
        }();
        switch (col.id) {
            case Column::name: {
                cell.cut_left(kLeft);
                c.icon(cell.cut_left(kIcon, kGap), n.folder ? Icon::folder_fill : icon_of(n.kind),
                       n.folder ? c[Tok::text2] : c[n.kind]);
                cell.cut_right(12);
                const auto name = visible_name(n.name());
                Rect text = cell;
                std::wstring path;
                if (searching_) {
                    // Found files also say where they are: the name first, then its folder in what is left.
                    const float want = std::ceil(c.measure(name, {.type = Type::row}).w);
                    text = cell.cut_left(std::min(want, std::max(cell.w * 0.55f, cell.w - 160)), 14);
                    path = n.name_at ? std::wstring(n.path.substr(0, n.name_at - 1))
                                     : std::wstring(L"top folder");
                }
                // Long names lose their middle, not their extension.
                const bool fits = c.measure(name, {.type = Type::row}).w <= text.w;
                const auto words = fits ? name : c.text_engine().fit_middle(name, Type::row, text.w);
                if (const auto [at, size] =
                        searching_ ? query_.highlight(words) : std::pair<std::size_t, std::size_t>{};
                    size) {
                    const auto& shaped = c.text_engine().shape(words, {.type = Type::row}, text.w);
                    DWRITE_HIT_TEST_METRICS hits[4]{};
                    UINT32 count = 0;
                    if (shaped.layout &&
                        SUCCEEDED(shaped.layout->HitTestTextRange(
                            static_cast<UINT32>(at), static_cast<UINT32>(size), 0, 0, hits, 4, &count)))
                        for (UINT32 k = 0; k < count; ++k)
                            c.fill(Rect{text.x + hits[k].left - 1, r.y + 7, hits[k].width + 2, r.h - 14}
                                       .intersected(text),
                                   c[Tok::accent].alpha(c.theme().dark ? 0.38f : 0.24f), 3);
                }
                c.text(text, words, {.type = Type::row}, c[Tok::text1]);
                if (!path.empty() && cell.w > 40)
                    c.text(cell, c.text_engine().fit_middle(path, Type::caption, cell.w),
                           {.type = Type::caption}, quiet);
                break;
            }
            case Column::size:
                c.text(right, n.folder && !n.size ? L"" : format_size(n.size), number, quiet);
                break;
            case Column::packed:
                c.text(right, n.folder && !n.size ? L"" : format_size(n.packed), number, quiet);
                break;
            case Column::saved: {
                if (!n.size) break;
                const int percent = saved_percent(n.size, n.packed);
                Rect t = right;
                c.text(t.cut_right(34), std::format(L"{}%", percent), number, quiet);
                t.cut_left(12);
                const Rect track = t.middle(std::min(t.w, 60.f), 4);
                c.fill(track, c[Tok::text3].alpha(0.28f), 2);
                c.fill({track.x, track.y,
                        std::max(percent ? 3.f : 0.f, track.w * static_cast<float>(percent) / 100), track.h},
                       c[Tok::good], 2);
                break;
            }
            case Column::modified: {
                cell.cut_left(10);
                c.text(cell, format_date(n.modified), {.type = Type::row, .tabular = true}, quiet);
                break;
            }
            case Column::type: {
                cell.cut_left(10);
                c.text(cell, n.folder ? L"Folder" : type_name(n.name()), {.type = Type::row}, quiet);
                break;
            }
        }
    }
}

}  // namespace furl::app
