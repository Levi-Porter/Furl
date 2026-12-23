#include "app/views/archive_view.hpp"

#include <format>

#include "app/base/format.hpp"
#include "app/ui/menu.hpp"
#include "app/views/dialogs.hpp"

namespace furl::app {
namespace {
// Listings up to this size are sorted between two frames; anything bigger goes to the worker.
constexpr std::size_t kSyncLimit = 30'000;
constexpr double kPatience = 0.15;  // before anything says "please wait"
}  // namespace

// ---------------------------------------------------------------------------------------------
// Breadcrumb
// ---------------------------------------------------------------------------------------------

void Breadcrumb::set(std::wstring archive, std::wstring_view folder) {
    clear();
    parts_.clear();
    parts_.push_back({std::move(archive), L""});
    for (std::size_t from = 0; from < folder.size();) {
        const auto end = std::min(folder.find(L'/', from), folder.size());
        parts_.push_back(
            {std::wstring(folder.substr(from, end - from)), std::wstring(folder.substr(0, end))});
        from = end + 1;
    }
    more_ = add<Button>(L"...", Icon::none, Button::Look::ghost);
    more_->set_label(L"More folders");
    more_->on_click = [this] {
        std::vector<MenuItem> items;
        for (std::size_t i = 0; i < hidden_; ++i)
            items.push_back({.text = parts_[i].name,
                             .icon = i ? Icon::folder : Icon::archive,
                             .action = [this, path = parts_[i].path] { on_go(path); }});
        open_menu_under(*ui(), more_->rect(), std::move(items));
    };
    for (auto& part : parts_) {
        // The archive itself is an icon: its name is already in large letters right above.
        const bool top = &part == &parts_.front();
        part.button =
            add<Button>(top ? L"" : part.name, top ? Icon::archive : Icon::none, Button::Look::ghost);
        if (top) part.button->set_label(part.name), part.button->set_tooltip(L"Top of " + part.name);
        part.button->set_quiet(&part != &parts_.back());
        part.button->on_click = [this, path = part.path] { on_go(path); };
    }
}

void Breadcrumb::layout() {
    constexpr float gap = 14;
    if (parts_.empty()) return;
    // The last folder always shows; earlier ones fold into "..." from the left when space runs out.
    std::vector<float> widths;
    float total = 0;
    for (const auto& part : parts_)
        widths.push_back(std::min(part.button->measure(0).w, 260.f)), total += widths.back() + gap;
    total -= gap;
    hidden_ = 0;
    while (total > rect().w && hidden_ + 1 < parts_.size()) {
        if (hidden_ == 0) total += 36 + gap;
        total -= widths[hidden_++] + gap;
    }
    more_->show(hidden_ > 0);
    Rect r = rect();
    if (hidden_) more_->place(r.cut_left(36, gap).middle(36, 28));
    for (std::size_t i = 0; i < parts_.size(); ++i) {
        parts_[i].button->show(i >= hidden_);
        if (i >= hidden_) parts_[i].button->place(r.cut_left(widths[i], gap).middle(widths[i], 28));
    }
}

void Breadcrumb::paint(Canvas& c) {
    paint_children(c);
    for (std::size_t i = hidden_ ? hidden_ : 1; i < parts_.size(); ++i) {
        const Rect b = parts_[i].button->rect();
        c.icon({b.x - 14, b.y, 14, b.h}, Icon::chevron_right, c[Tok::text3], 8);
    }
}

// ---------------------------------------------------------------------------------------------
// View
// ---------------------------------------------------------------------------------------------

ArchiveView::ArchiveView(App& app) : View(app), session_(app.session), worker_(app.host) {
    bar_ = add<CompositionBar>();
    extract_ = add<Button>(L"Unfurl", Icon::extract, Button::Look::accent);
    extract_->tagged("extract");
    extract_->set_tooltip(L"Extract to a folder  (Ctrl+E)");
    extract_->on_click = [this] {
        auto [entries, prefix, what] = choice();
        app_.extract_to(std::move(entries), std::move(prefix), std::move(what));
    };
    extract_->on_menu = [this] { open_menu_under(*ui(), extract_->rect(), extract_items()); };

    add_ = add<Button>(L"Add", Icon::add, Button::Look::ghost);
    add_->tagged("add");
    add_->on_click = [this] {
        std::vector<MenuItem> items;
        items.push_back({.text = L"Add files...", .icon = Icon::page, .action = [this] {
                             app_.add_to_archive(app_.host.pick_files());
                         }});
        items.push_back({.text = L"Add folder...", .icon = Icon::folder, .action = [this] {
                             app_.add_to_archive(app_.host.pick_folders());
                         }});
        open_menu_under(*ui(), add_->rect(), std::move(items));
    };
    delete_ = add<Button>(L"Delete", Icon::del, Button::Look::ghost);
    delete_->tagged("delete");
    delete_->set_tooltip(L"Delete from the archive  (Del)");
    delete_->on_click = [this] { delete_selection(); };
    test_ = add<Button>(L"Test", Icon::test, Button::Look::ghost);
    test_->tagged("test");
    test_->set_tooltip(L"Read everything and check it  (F5)");
    test_->on_click = [this] { app_.test_archive(); };
    info_ = add<Button>(L"Info", Icon::info, Button::Look::ghost);
    info_->tagged("info");
    info_->on_click = [this] { show_info(); };

    search_ = add<TextField>(L"Search", L"Search the archive");
    search_->tagged("search");
    search_->set_icon(Icon::search);
    search_->set_clearable(true);
    search_->on_change = [this](const std::wstring& text) { search(text); };
    search_->on_enter = [this] {
        if (list_->count())
            ui()->focus(list_, true), list_->set_focus_row(0), list_->select_only(0), selection_changed();
    };
    search_->on_key = [this](const KeyEvent& e) {
        if (e.vk == VK_DOWN && list_->count()) return search_->on_enter(), true;
        return false;
    };

    up_ = add<Button>(L"", Icon::up, Button::Look::ghost);
    up_->tagged("up");
    up_->set_label(L"Up one folder"), up_->set_tooltip(L"Up one folder  (Backspace)");
    up_->on_click = [this] { go_up(); };
    crumbs_ = add<Breadcrumb>();
    crumbs_->on_go = [this](std::wstring folder) {
        if (searching_) search_->set_text(L""), session().query.clear();
        browse(std::move(folder));
    };

    list_ = add<ArchiveList>();
    list_->set_widths(app_.settings.columns);
    list_->set_sort(
        {static_cast<Column>(std::clamp(app_.settings.sort_column, 0, 5)), app_.settings.sort_descending});
    list_->on_sort = [this](Sort sort) {
        list_->set_sort(sort);
        app_.settings.sort_column = static_cast<int>(sort.column),
        app_.settings.sort_descending = sort.descending;
        refresh(true);
    };
    list_->on_widths = [this] { app_.settings.columns = list_->widths(); };
    list_->on_activate = [this](NodeId id) { open_node(id); };
    list_->on_menu = [this](NodeId id, Point at) { row_menu(id, at); };
    list_->on_drag = [this] { app_.drag_out(list_->selection()); };
    list_->on_selection = [this] { selection_changed(); };
}

ArchiveView::~ArchiveView() = default;

std::wstring ArchiveView::title() const {
    return session().path.filename().wstring();
}

void ArchiveView::shown() {
    loading_since_ = now();
    if (session().model) {
        model_ready();
    } else {
        for (auto* b : {extract_, add_, delete_, test_, info_, up_}) b->enable(false);
        search_->enable(false);
    }
    if (!ready()) ui()->after(kPatience, this, [this] { wait_.go(1, now(), Motion::kView), repaint(); });
}

// After a change the old contents are shown until the new ones are there. That can take a while: 7z and TAR
// archives have to be read from end to end.
bool ArchiveView::ready() const {
    return session().model && session().model->attached();
}

void ArchiveView::model_ready() {
    auto& s = session();
    const auto& info = s.model->info();
    list_->set_model(s.model);
    bar_->set(s.model->kinds());
    bands_.clear();
    const bool something = s.model->size() > 1;
    for (auto* b : {extract_, test_}) b->enable(something && ready());
    search_->enable(something);
    add_->enable(info.can_change && ready()), info_->enable(true);
    add_->set_tooltip(info.can_change ? std::wstring() : only_read());
    delete_->set_tooltip(info.can_change ? L"Delete from the archive  (Del)" : only_read());
    // What kind of archive it is goes without saying for Furl's own.
    facts_text_ = info.format == Format::furl ? std::wstring() : info.format_name + L": ";
    if (something) {
        facts_text_ += std::format(L"{}, {}, packed to {}", plural(info.files, L"file", L"files"),
                                   format_size(info.bytes_unpacked), format_size(info.bytes_packed));
        if (const auto saved = saved_text(info.bytes_unpacked, info.bytes_packed); !saved.empty())
            facts_text_ += L", " + saved;
    } else {
        facts_text_ += facts_text_.empty() ? L"No files yet"
                       : info.can_change   ? L"no files yet"
                                           : L"no files";
    }
    if (info.encrypted) facts_text_ += L", protected";
    if (info.damaged) facts_text_ += L". Damaged, something may be missing";
    // The roll settles by a few degrees, once.
    turn_.snap(1);
    turn_.go(0, now(), 0.7);
    search_->set_text(s.query);
    // Where to go is kept for the new contents.
    const double scroll = s.scroll;
    if (ready()) s.scroll = 0;
    browse(std::exchange(s.folder, {}), false);
    if (scroll > 0) list_->layout(), list_->scroll_to(scroll, true);
    if (ui()->focused() == nullptr) ui()->focus(list_, false);
}

void ArchiveView::model_detached() {
    worker_.cancel();
    auto& s = session();
    s.scroll = list_->scroll_offset();
    list_->swap_model(s.model);
    // Looking around stays possible; everything that needs the file waits for model_ready().
    for (auto* b : {extract_, add_, delete_, test_}) b->enable(false);
}

// ---------------------------------------------------------------------------------------------
// Where we are
// ---------------------------------------------------------------------------------------------

void ArchiveView::browse(std::wstring folder, bool remember) {
    auto& s = session();
    if (!s.model) return;
    const NodeId node = s.model->find_folder(folder);
    std::wstring found(s.model->node(node).path);
    if (remember && found != s.folder) {
        s.back.push_back(s.folder);
        s.forward.clear();
    }
    // Coming up again, the folder we were in is the one to stand on.
    if (s.folder.size() > found.size()) {
        const auto rest = found.empty() ? std::wstring_view(s.folder)
                                        : std::wstring_view(s.folder).substr(found.size() + 1);
        s.focus_name = rest.substr(0, rest.find(L'/'));
    }
    s.folder = std::move(found);
    crumbs_->set(s.path.filename().wstring(), s.folder);
    up_->enable(!s.folder.empty());
    list_->select_none();
    list_->set_focus_row(ListBase::kNone, false);
    refresh(false);
}

void ArchiveView::search(const std::wstring& text) {
    session().query = text;
    list_->select_none();
    refresh(false);
}

void ArchiveView::refresh(bool keep_scroll) {
    auto& s = session();
    if (!s.model) return;
    const auto model = s.model;
    const NodeId folder = model->find_folder(s.folder);
    const Sort sort = list_->sort();
    Query query(s.query);
    const bool searching = !query.empty();
    if ((searching ? model->size() : model->children(folder).size()) <= kSyncLimit) {
        worker_.cancel();
        auto rows = searching ? model->search(query, sort) : model->list(folder, sort);
        rows_ready(std::move(rows), searching, std::move(query), keep_scroll);
        return;
    }
    // Too much for one frame. The old rows stay until the new ones are there.
    worker_.run([this, model, folder, sort, query, searching,
                 keep_scroll](std::stop_token stop) -> std::function<void()> {
        auto rows = std::make_shared<std::vector<NodeId>>(searching ? model->search(query, sort, stop)
                                                                    : model->list(folder, sort, stop));
        if (stop.stop_requested()) return {};
        return [this, rows, query, searching, keep_scroll] {
            rows_ready(std::move(*rows), searching, query, keep_scroll);
        };
    });
    wait_.snap(0);
    ui()->cancel_timers(this);
    ui()->after(kPatience, this, [this] {
        if (worker_.busy()) wait_.go(1, now(), Motion::kMenu), repaint();
    });
}

void ArchiveView::rows_ready(std::vector<NodeId> rows, bool searching, Query query, bool keep_scroll) {
    auto& s = session();
    wait_.snap(0);
    searching_ = searching;
    list_->set_rows(std::move(rows), searching, std::move(query), keep_scroll);
    if (!s.focus_name.empty()) {
        const auto& ids = list_->rows();
        const auto it =
            std::ranges::find_if(ids, [&](NodeId id) { return s.model->node(id).name() == s.focus_name; });
        if (it != ids.end()) {
            const auto row = static_cast<std::size_t>(it - ids.begin());
            list_->layout();
            list_->select_only(row);
            list_->set_focus_row(row);
        }
        if (ready()) s.focus_name.clear();
    }
    std::size_t folders = 0;
    for (const NodeId id : list_->rows()) folders += s.model->node(id).folder;
    const auto files = list_->rows().size() - folders;
    if (searching) {
        status_text_ = plural(list_->rows().size(), L"match", L"matches");
    } else {
        status_text_.clear();
        if (folders) status_text_ = plural(folders, L"folder", L"folders");
        if (files || !folders) status_text_ += (folders ? L", " : L"") + plural(files, L"file", L"files");
    }
    crumbs_->show(!searching);
    up_->show(!searching);
    selection_changed();
    relayout();
}

void ArchiveView::step_history(bool forward) {
    auto& s = session();
    auto& from = forward ? s.forward : s.back;
    auto& to = forward ? s.back : s.forward;
    if (from.empty()) return;
    to.push_back(s.folder);
    auto folder = std::move(from.back());
    from.pop_back();
    browse(std::move(folder), false);
}

void ArchiveView::forward() {
    step_history(true);
}

void ArchiveView::go_up() {
    const auto& folder = session().folder;
    if (folder.empty()) return;
    const auto slash = folder.rfind(L'/');
    browse(slash == folder.npos ? std::wstring() : folder.substr(0, slash));
}

void ArchiveView::back() {
    // One step at a time: the search, the selection, then the archive itself.
    if (!search_->text().empty()) {
        search_->set_text(L"");
        search(L"");
        ui()->focus(list_, ui()->focus_visible());
        return;
    }
    if (list_->selected_count()) {
        list_->select_none();
        selection_changed();
        return;
    }
    app_.show_home();
}

bool ArchiveView::shortcut(const KeyEvent& e) {
    const auto& m = e.mods;
    if (!session().model) return false;
    if (m.ctrl && !m.alt && !m.shift && e.vk == 'F') {
        ui()->focus(search_, true);
        search_->select_all();
        return true;
    }
    if (m.ctrl && !m.alt && e.vk == 'E') return extract_->invoke(), true;
    if (m.ctrl && !m.alt && e.vk == 'A') return list_->select_all(), selection_changed(), true;
    if (e.vk == VK_F5 && !m.ctrl) return test_->invoke(), true;
    if (e.vk == VK_DELETE && !m.ctrl && !m.alt) return delete_selection(), true;
    if ((e.vk == VK_BACK && !m.ctrl) || (m.alt && e.vk == VK_UP)) return go_up(), true;
    if (m.alt && e.vk == VK_LEFT) return step_history(false), true;
    if (m.alt && e.vk == VK_RIGHT) return step_history(true), true;
    if (m.alt && e.vk == VK_RETURN) return show_info(), true;
    if (m.ctrl && !m.alt && !m.shift) {
        for (const auto& [vk, column] : {std::pair{VK_F3, Column::name}, std::pair{VK_F4, Column::type},
                                         std::pair{VK_F5, Column::modified}, std::pair{VK_F6, Column::size}})
            if (e.vk == vk) return sort_by(column), true;
    }
    return false;
}

// ---------------------------------------------------------------------------------------------
// What can be done
// ---------------------------------------------------------------------------------------------

void ArchiveView::selection_changed() {
    const auto n = list_->selected_count();
    delete_->enable(n > 0 && ready() && can_change());
    selection_text_.clear();
    if (n)
        selection_text_ =
            std::format(L"{} selected, {}", format_count(n), format_size(list_->selection_totals().size));
    repaint();
}

ArchiveView::Choice ArchiveView::choice() const {
    const auto& model = *session().model;
    const auto picked = list_->selection();
    if (picked.empty()) return {{}, L"", session().path.filename().wstring()};
    const std::wstring what = picked.size() == 1 ? std::wstring(model.node(picked[0]).name())
                                                 : plural(picked.size(), L"item", L"items");
    std::wstring prefix = session().folder;
    if (searching_) {
        // Results come from everywhere: keep their folders, except for a single one.
        const auto& n = model.node(picked[0]);
        prefix =
            picked.size() == 1 && n.name_at ? std::wstring(n.path.substr(0, n.name_at - 1)) : std::wstring();
    }
    return {model.entries_of(picked), std::move(prefix), what};
}

std::vector<MenuItem> ArchiveView::extract_items() const {
    const auto archive = session().path;
    const auto name = folder_name(archive.filename().native());
    const auto n = list_->selected_count();
    const auto lead = n == 0   ? std::wstring(L"Unfurl")
                      : n == 1 ? std::wstring(L"Unfurl selected")
                               : std::format(L"Unfurl {} selected", format_count(n));
    const auto into = [this](fs::path folder) {
        return [this, folder = std::move(folder)] {
            auto [entries, prefix, what] = choice();
            app_.extract_into(std::move(entries), std::move(prefix), folder, std::move(what));
        };
    };
    std::vector<MenuItem> items;
    items.push_back({.text = lead + L" to...",
                     .help = L"Extract to a folder",
                     .icon = Icon::extract,
                     .shortcut = L"Ctrl+E",
                     .action = [this] { extract_->on_click(); }});
    items.push_back({.text = lead + L" here",
                     .help = L"Extract to the folder of the archive",
                     .icon = Icon::folder_open,
                     .action = into(archive.parent_path())});
    items.push_back({.text = std::format(L"{} to \"{}\\\"", lead, name),
                     .help = L"Extract to a new folder beside the archive",
                     .icon = Icon::folder_add,
                     .action = into(archive.parent_path() / name)});
    return items;
}

void ArchiveView::sort_by(Column column) {
    const Sort now_sorted = list_->sort();
    const bool largest_first = column == Column::size || column == Column::modified;
    list_->on_sort({column, now_sorted.column == column ? !now_sorted.descending : largest_first});
}

void ArchiveView::row_menu(NodeId id, Point at) {
    std::vector<MenuItem> items;
    const bool changes = can_change() && ready();
    if (id == kRoot) {
        items.push_back({.text = L"Add files...", .icon = Icon::add, .enabled = changes, .action = [this] {
                             app_.add_to_archive(app_.host.pick_files());
                         }});
        items.push_back(
            {.text = L"Add folder...", .icon = Icon::folder_add, .enabled = changes, .action = [this] {
                 app_.add_to_archive(app_.host.pick_folders());
             }});
        items.push_back(MenuItem::line());
        items.push_back(
            {.text = L"Select all", .shortcut = L"Ctrl+A", .enabled = list_->count() > 0, .action = [this] {
                 list_->select_all(), selection_changed();
             }});
        items.push_back(MenuItem::line());
        const auto sorting = [&](const wchar_t* text, const wchar_t* keys, Column column) {
            items.push_back({.text = text,
                             .icon = list_->sort().column == column ? Icon::check : Icon::none,
                             .shortcut = keys,
                             .action = [this, column] { sort_by(column); }});
        };
        sorting(L"Sort by name", L"Ctrl+F3", Column::name);
        sorting(L"Sort by type", L"Ctrl+F4", Column::type);
        sorting(L"Sort by date", L"Ctrl+F5", Column::modified);
        sorting(L"Sort by size", L"Ctrl+F6", Column::size);
    } else {
        const auto& n = session().model->node(id);
        items.push_back({.text = L"Open",
                         .icon = n.folder ? Icon::folder_open : Icon::open_file,
                         .shortcut = L"Enter",
                         .action = [this, id] { open_node(id); }});
        if (searching_)
            items.push_back(
                {.text = L"Show in its folder",
                 .icon = Icon::folder,
                 .action = [this, path = std::wstring(n.path.substr(0, n.name_at ? n.name_at - 1 : 0)),
                            name = std::wstring(n.name())] {
                     search_->set_text(L""), session().query.clear();
                     session().focus_name = name;
                     browse(path);
                 }});
        items.push_back(MenuItem::line());
        for (auto& item : extract_items()) items.push_back(std::move(item));
        items.push_back(MenuItem::line());
        items.push_back({.text = L"Copy name",
                         .icon = Icon::copy,
                         .action = [this, name = std::wstring(n.name())] { app_.host.set_clipboard(name); }});
        items.push_back({.text = L"Delete",
                         .icon = Icon::del,
                         .shortcut = L"Del",
                         .enabled = changes,
                         .danger = true,
                         .action = [this] { delete_selection(); }});
    }
    open_menu(*ui(), at, std::move(items));
}

void ArchiveView::open_node(NodeId id) {
    const auto& n = session().model->node(id);
    if (!n.folder) return app_.open_entry(id);
    if (searching_) search_->set_text(L""), session().query.clear();
    browse(std::wstring(n.path));
}

void ArchiveView::delete_selection() {
    const auto picked = list_->selection();
    if (picked.empty() || !ready()) return;
    if (!can_change()) return say_only_read();
    const auto& model = *session().model;
    std::vector<std::wstring> paths;
    for (const NodeId id : picked) paths.emplace_back(model.node(id).path);
    const auto totals = list_->selection_totals();
    const auto& first = model.node(picked[0]);
    const auto what =
        picked.size() == 1 ? std::format(L"\"{}\"", first.name()) : plural(picked.size(), L"item", L"items");
    auto note = picked.size() == 1 && !first.folder
                    ? std::format(L"It takes up {} unpacked.", format_size(totals.size))
                    : std::format(L"That is {}, {} unpacked.", plural(totals.files, L"file", L"files"),
                                  format_size(totals.size));
    note += L" Files outside the archive are not touched. This cannot be undone.";
    confirm(*ui(), std::format(L"Delete {} from this archive?", what), note, L"Delete", Button::Look::danger,
            [this, paths] { app_.delete_from_archive(paths); });
}

void ArchiveView::show_info() {
    if (session().model) ui()->open(make_info_dialog(*session().model, session().path));
}

bool ArchiveView::can_change() const {
    return session().model && session().model->info().can_change;
}

std::wstring ArchiveView::only_read() const {
    const auto& info = session().model->info();
    if (info.format == Format::other) return std::format(L"{} archives can only be read", info.format_name);
    // Others of its kind can be changed. This one has something in it that would get lost.
    return std::format(L"This {} archive can only be read", info.format_name);
}

void ArchiveView::say_only_read() {
    ui()->toast(only_read(), Icon::info);
}

bool ArchiveView::takes_drop() const {
    return can_change() && ready();
}

void ArchiveView::refuse_drop() {
    if (ready()) say_only_read();
}

void ArchiveView::say_drop() {
    const auto& folder = drop_folder_ ? *drop_folder_ : session().folder;
    drag_text_ = std::format(L"Release to add {} to {}", held_,
                             folder.empty() ? title() : folder.substr(folder.rfind(L'/') + 1));
    repaint();
}

void ArchiveView::drag(const DragFiles* files) {
    if (files) {
        held_ = files->paths.size() == 1 ? files->paths[0].filename().wstring()
                                         : plural(files->paths.size(), L"item", L"items");
        drop_folder_.reset();
        say_drop();
    } else {
        list_->set_drop_row(ListBase::kNone);
    }
    drag_.go(files ? 1.f : 0.f, now(), Motion::kMenu);
    repaint();
}

void ArchiveView::drag_move(Point p) {
    // Near the ends of the list it scrolls along, so that every folder can be reached.
    const Rect l = list_->rect();
    const float above = l.y + ArchiveList::kHeader + 20 - p.y, below = p.y - l.bottom() + 20;
    if (l.contains(p) && (above > 0 || below > 0))
        list_->scroll_to(list_->scroll_offset() + (above > 0 ? -12 : 12), true);
    const auto row = list_->row_at(p);
    const bool folder = row != ListBase::kNone && session().model->node(list_->rows()[row]).folder;
    list_->set_drop_row(folder ? row : ListBase::kNone);
    auto target =
        folder ? std::optional(std::wstring(session().model->node(list_->rows()[row]).path)) : std::nullopt;
    if (target != drop_folder_) drop_folder_ = std::move(target), say_drop();
}

void ArchiveView::drop(std::vector<fs::path> paths) {
    app_.add_to_archive(std::move(paths), std::exchange(drop_folder_, {}));
}

// ---------------------------------------------------------------------------------------------
// Layout and drawing
// ---------------------------------------------------------------------------------------------

void ArchiveView::layout() {
    Rect r = rect().inset(24, 0);
    r.cut_top(2);
    Rect head = r.cut_top(60, 10);
    roll_ = head.cut_left(76, 14);
    name_ = head.cut_top(26);
    facts_ = head.cut_top(18, 2);
    bar_->place(head.cut_top(14));

    Rect tools = r.cut_top(32, 6);
    extract_->place(tools.cut_left(extract_->measure(0).w, 10));
    // On a narrow window the search field gives way first, then the labels stay and it stops at a usable
    // width.
    const float wide = std::clamp(tools.w * 0.36f, 170.f, 300.f);
    search_->place(tools.cut_right(wide, 12));
    for (auto* b : {add_, delete_, test_, info_}) b->place(tools.cut_left(b->measure(0).w, 2));

    Rect path = r.cut_top(32, 2);
    results_ = path;
    // Hung out by its padding, so that the arrow itself lines up with the text below.
    up_->place(path.cut_left(22, 6).middle(22, 28).moved(-6, 0).widened(6));
    crumbs_->place(path);

    Rect bottom = r.cut_bottom(32).inset(0, 0);
    status_ = bottom;
    // The table reaches a little into the margin so its text lines up with everything above.
    list_->place({r.x - 14, r.y, r.w + 28, r.h});
    message_ = list_->rect();
}

void ArchiveView::paint(Canvas& c) {
    const auto& s = session();
    const float wait = c.follow(wait_);

    // Header
    if (s.model) {
        if (bands_.empty() || bands_dark_ != c.theme().dark || c.theme().high_contrast)
            bands_ = bands_of(c.theme(), s.model->stripes()), bands_dark_ = c.theme().dark;
        Roll::fitted(56, c.scale()).draw_still(c, roll_, bands_, c.follow(turn_) * 26, true);
        c.text(facts_, facts_text_, {.type = Type::row, .tabular = true}, c[Tok::text2]);
    } else {
        const std::vector<Band> blank = {{c[Tok::surface3], 1}};
        Roll::fitted(56, c.scale()).draw_still(c, roll_, blank, 0, true);
        c.text(facts_, L"Opening...", {.type = Type::row}, c[Tok::text2].alpha(wait));
    }
    Rect name = name_;
    const auto file = c.text_engine().fit_middle(s.path.filename().wstring(), Type::heading, name.w - 28);
    if (s.model && s.model->info().encrypted) {
        const float w = c.measure(file, {.type = Type::heading}).w;
        c.icon({name.x + w + 6, name.y + 1, 16, name.h}, Icon::lock, c[Tok::text2], 14);
    }
    c.text(name, file, {.type = Type::heading}, c[Tok::text1]);

    // While searching, the path line says so instead.
    if (searching_ && s.model) {
        c.text(results_, std::format(L"Results for \"{}\"", s.query), {.type = Type::row_strong},
               c[Tok::text1]);
    }
    paint_children(c);

    // An empty table explains itself.
    if (s.model && list_->count() == 0 && !worker_.busy()) {
        const bool blank = s.model->size() <= 1;
        const auto title = searching_ ? L"Nothing found"
                           : blank    ? L"This archive is empty"
                                      : L"This folder is empty";
        const auto note = searching_     ? L"Try fewer letters, or a pattern like *.png"
                          : can_change() ? L"Drop files here to add them"
                                         : L"";
        Rect box = message_;
        box.cut_top(ArchiveList::kHeader);
        box = box.middle(box.w, 50);
        c.text(box.cut_top(24, 2), title, {.type = Type::body_strong, .align = Align::centre}, c[Tok::text1]);
        c.text(box.cut_top(20), note, {.type = Type::row, .align = Align::centre}, c[Tok::text2]);
    }

    // Status line
    c.hline(list_->rect().x, list_->rect().right(), status_.y, c[Tok::line]);
    const TextStyle small_text{.type = Type::caption, .tabular = true};
    c.text(status_, status_text_, small_text, c[Tok::text2]);
    if (!selection_text_.empty())
        c.text(status_, selection_text_, {.type = Type::caption_strong, .align = Align::end, .tabular = true},
               c[Tok::text1]);

    // Working on something that takes longer than a blink: a thin line runs under the table header.
    if ((!ready() || worker_.busy()) && wait > 0) {
        const Rect l = list_->rect();
        const float y = l.y + ArchiveList::kHeader - 2, w = l.w * 0.22f;
        const auto t = static_cast<float>(std::fmod(c.now() - loading_since_, 1.4) / 1.4);
        const auto clip = c.clip({l.x, y, l.w, 2});
        if (Motion::enabled) {
            c.fill({l.x - w + (l.w + w) * ease(Ease::in_out, t), y, w, 2}, c[Tok::accent].alpha(wait), 1);
            c.request_frame();
        } else {
            c.fill({l.x, y, l.w, 2}, c[Tok::accent].alpha(0.6f * wait));
        }
    }
    if (const float drag = c.follow(drag_); drag > 0) {
        const TextStyle style{.type = Type::row_strong, .align = Align::centre};
        const float w = std::min(c.measure(drag_text_, style).w + 40, message_.w - 40);
        const Rect pill{message_.centre().x - w / 2, message_.bottom() - 54 + 8 * (1 - drag), w, 38};
        const auto fade = c.layer(drag, pill.inset(-30));
        c.shadow(pill, 10, 20, 5, c.theme().dark ? 0.5f : 0.2f);
        c.fill(pill, c[Tok::accent], 10);
        c.text(pill.inset(14, 0), drag_text_, style, c[Tok::on_accent]);
    }
    bar_->paint_legend(c);
}

}  // namespace furl::app
