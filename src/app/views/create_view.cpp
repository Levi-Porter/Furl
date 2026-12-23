#include "app/views/create_view.hpp"

#include <cmath>
#include <cwctype>
#include <format>

#include "app/base/format.hpp"
#include "app/ui/dialog.hpp"
#include "app/ui/menu.hpp"
#include "app/views/dialogs.hpp"

namespace furl::app {
namespace {

constexpr float kFormWidth = 352, kLabel = 20;
constexpr float kPageWidth = 1320;  // wider than this, names and sizes would lose sight of each other

unsigned next_item_id() {
    static unsigned last = 0;
    return ++last;
}

struct LevelText {
    std::wstring_view name, note;
};
constexpr std::array<LevelText, 3> kLevels = {{
    {L"Fast", L"Quickest"},
    {L"Balanced", L"Best for almost everything"},
    {L"Maximum", L"Smallest file"},
}};

// How the levels compare, also between formats, measured with 200 MB of all kinds of files. Speed: 500, 120,
// 30 and 8 MB a second and less. Saving: from 79 % down to 64 %.
struct Merits {
    int speed, saving;
};
constexpr std::array<Merits, 3> merits_of(Format format) {
    switch (format) {
        case Format::zip:
            return {{{5, 1}, {4, 2}, {3, 2}}};
        case Format::seven_zip:
        case Format::tar_xz:
            return {{{3, 3}, {2, 3}, {1, 4}}};
        case Format::tar_gz:
            return {{{4, 1}, {4, 2}, {3, 2}}};
        case Format::tar_bz2:
            return {{{4, 3}, {3, 3}, {3, 3}}};
        case Format::tar_zst:
            return {{{5, 2}, {4, 3}, {2, 3}}};
        default:
            return {{{5, 3}, {4, 4}, {3, 5}}};
    }
}

std::wstring documents() {
    PWSTR path = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &path))) out = path;
    CoTaskMemFree(path);
    return out;
}

// "Furl, ZIP and 7z"
std::wstring formats_with_passwords() {
    std::vector<std::wstring_view> names;
    for (const auto& f : creatable_formats())
        if (f.passwords) names.push_back(f.name);
    std::wstring out;
    for (std::size_t i = 0; i < names.size(); ++i)
        out += (i == 0 ? L"" : i + 1 == names.size() ? L" and " : L", ") + std::wstring(names[i]);
    return out;
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Input list
// ---------------------------------------------------------------------------------------------

InputList::InputList(App& app) : app_(app) {
    row_height_ = 36;
    tagged("inputs");
}

std::size_t InputList::count() const {
    return app_.draft ? app_.draft->items.size() : 0;
}

Rect InputList::remove_rect(const Rect& row) const {
    return Rect{row.right() - 40, row.y, 28, row.h}.middle(24, 24);
}

void InputList::paint_row(Canvas& c, std::size_t row, const Rect& r, const RowLook& look) {
    const auto& item = app_.draft->items[row];
    const Rect box = r.inset(6, 1);
    if (look.selected && look.active) {
        c.fill(box, c[Tok::surface3], 6);
        c.fill({box.x, box.y + 9, 3, box.h - 18}, c[Tok::accent], 1.5f);
    } else if (look.hot || look.selected) {
        c.fill(box, c[Tok::surface2], 6);
    }
    if (look.ring) c.stroke(box, c[Tok::focus], 6, 2);

    Rect line = r;
    const Rect cross = remove_rect(r);
    line.cut_right(48);
    line.cut_left(18);
    const auto name = item.path.filename().empty() ? item.path.wstring() : item.path.filename().wstring();
    const Kind kind = kind_of(name);
    c.icon(line.cut_left(16, 12), item.folder ? Icon::folder_fill : icon_of(kind),
           item.folder ? c[Tok::text2] : c[kind]);
    const TextStyle number{.type = Type::row, .align = Align::end, .tabular = true};
    const bool busy = !item.counted && item.totals.files == 0;
    c.text(line.cut_right(84, 12), busy ? L"..." : format_size(item.totals.bytes), number, c[Tok::text2]);
    if (item.folder && r.w > 430)
        c.text(line.cut_right(104, 12), busy ? L"" : plural(item.totals.files, L"file", L"files"), number,
               c[Tok::text2]);
    c.text(line, name, {.type = Type::row}, c[Tok::text1]);

    const bool hot = look.hot && on_cross_;
    if (hot)
        c.fill(cross, c[Tok::surface3].mix(c[Tok::line_strong], 0.3f), 4),
            c.stroke(cross, c[Tok::line_strong], 4);
    c.icon(cross, Icon::remove, c[hot || look.hot ? Tok::text1 : Tok::text3], 12);
}

std::wstring InputList::row_label(std::size_t row) const {
    const auto& item = app_.draft->items[row];
    return std::format(L"{}, {}", item.path.filename().wstring(), format_size(item.totals.bytes));
}

bool InputList::mouse_down(const MouseEvent& e) {
    if (const auto row = row_at(e.at);
        !e.right && row != kNone && remove_rect(row_rect(row)).contains(e.at)) {
        if (on_remove) on_remove(row);
        return true;
    }
    return ListBase::mouse_down(e);
}

void InputList::mouse_move(const MouseEvent& e) {
    const auto row = row_at(e.at);
    const bool on = row != kNone && remove_rect(row_rect(row)).contains(e.at);
    if (on != on_cross_) on_cross_ = on, repaint();
    ListBase::mouse_move(e);
}

void InputList::mouse_leave() {
    on_cross_ = false;
    ListBase::mouse_leave();
}

bool InputList::key_down(const KeyEvent& e) {
    if (e.vk == VK_DELETE && focus_row() != kNone) {
        if (on_remove) on_remove(focus_row());
        return true;
    }
    return ListBase::key_down(e);
}

void InputList::row_menu(std::size_t row, Point at) {
    if (row == kNone) return;
    const auto path = app_.draft->items[row].path;
    std::vector<MenuItem> items;
    items.push_back({.text = L"Show in folder", .icon = Icon::folder_open, .action = [this, path] {
                         app_.host.reveal(path);
                     }});
    items.push_back({.text = L"Remove", .icon = Icon::remove, .shortcut = L"Del", .action = [this, row] {
                         if (on_remove) on_remove(row);
                     }});
    open_menu(*ui(), at, std::move(items));
}

// ---------------------------------------------------------------------------------------------
// Level
// ---------------------------------------------------------------------------------------------

std::wstring LevelCards::value() const {
    const auto i = static_cast<std::size_t>(level_);
    return i >= 1 && i <= 3 ? std::wstring(kLevels[i - 1].name) : L"Store";
}

Widget::Item LevelCards::item(std::size_t i) const {
    const auto& level = kLevels[i];
    return {.name = std::format(L"{}, {}", level.name, level.note),
            .rect = card(static_cast<int>(i)),
            .role = Role::radio,
            .selected = static_cast<std::size_t>(level_) == i + 1,
            .position = i + 1,
            .count = kLevels.size()};
}

Rect LevelCards::card(int index) const {
    return {rect().x, rect().y + static_cast<float>(index) * (kCard + kGap), rect().w, kCard};
}

int LevelCards::index_at(Point p) const {
    for (int i = 0; i < 3; ++i)
        if (card(i).contains(p)) return i;
    return -1;
}

void LevelCards::pick(int index) {
    if (index < 0 || index > 2 || !enabled()) return;
    level_ = static_cast<Level>(index + 1);
    repaint();
    if (on_change) on_change(level_);
}

void LevelCards::mouse_move(const MouseEvent& e) {
    Control::mouse_move(e);
    if (const int i = index_at(e.at); i != hot_) hot_ = i, repaint();
}

void LevelCards::mouse_leave() {
    Control::mouse_leave();
    hot_ = -1;
}

void LevelCards::mouse_up(const MouseEvent& e) {
    Control::mouse_up(e);
    pick(index_at(e.at));
}

bool LevelCards::key_down(const KeyEvent& e) {
    const int at = static_cast<int>(level_) - 1;
    if (e.vk == VK_UP || e.vk == VK_LEFT) return pick(std::max(0, at - 1)), true;
    if (e.vk == VK_DOWN || e.vk == VK_RIGHT) return pick(std::min(2, at + 1)), true;
    return false;
}

void LevelCards::paint(Canvas& c) {
    const float press = c.follow(press_), focus = ring(c);
    const bool dark = c.theme().dark, usable = enabled();
    const auto dim = c.layer(usable ? 1.f : 0.45f, rect().inset(-6));
    const auto all_merits = merits_of(format_);
    for (int i = 0; i < 3; ++i) {
        const auto& text = kLevels[static_cast<std::size_t>(i)];
        const Merits merits = all_merits[static_cast<std::size_t>(i)];
        const Rect r = card(i);
        const bool on = usable && static_cast<int>(level_) == i + 1, hot = usable && hot_ == i;
        Color fill = c[Tok::surface1];
        if (on) fill = dark ? c[Tok::surface2] : c[Tok::surface1];
        if (hot) fill = c[Tok::surface2].mix(c[Tok::surface3], std::max(press, on && dark ? 0.6f : 0.f));
        c.fill(r, fill, 10);
        c.stroke(r, on ? c[Tok::accent] : hot ? c[Tok::line_strong] : c[Tok::line], 10, on ? 2.f : 0.f);
        if (on && focus > 0) c.focus_ring(r, 10, focus);

        Rect line = r.inset(14, 0);
        const Point dot = line.cut_left(16, 12).centre();
        c.ring(dot, 8, on ? c[Tok::accent] : c[hot ? Tok::text1 : Tok::text3], on ? 5.f : 1.5f);

        // Two meters of five blocks; more blocks are better in both.
        Rect meters = line.cut_right(104).middle(104, 32);
        for (const auto& [label, value] :
             {std::pair{L"Speed", merits.speed}, std::pair{L"Saving", merits.saving}}) {
            Rect m = meters.cut_top(16);
            c.text(m.cut_left(42), label, {.type = Type::caption}, c[Tok::text2]);
            for (int k = 0; k < 5; ++k) {
                const Rect block{m.x + static_cast<float>(k) * 12, m.centre().y - 2.5f, 10, 5};
                c.fill(block, k < value ? (on ? c[Tok::accent] : c[Tok::text2]) : c[Tok::text3].alpha(0.28f),
                       1.5f);
            }
        }
        Rect words = line.middle(line.w, 37);
        c.text(words.cut_top(20), text.name, {.type = Type::body_strong}, c[Tok::text1]);
        c.text(words, text.note, {.type = Type::caption}, c[Tok::text2]);
    }
}

// ---------------------------------------------------------------------------------------------
// Password strength
// ---------------------------------------------------------------------------------------------

int password_strength(std::wstring_view password) {
    if (password.empty()) return 0;
    bool lower = false, upper = false, digit = false, sign = false, wide = false;
    double steps = 0;  // characters that are not just the next or the same as the one before
    wchar_t last = 0;
    for (const wchar_t ch : password) {
        if (ch > 126) {
            wide = true;
        } else if (std::iswdigit(ch)) {
            digit = true;
        } else if (std::iswlower(ch)) {
            lower = true;
        } else if (std::iswupper(ch)) {
            upper = true;
        } else {
            sign = true;
        }
        steps += last && std::abs(ch - last) <= 1 ? 0.3 : 1;
        last = ch;
    }
    const double alphabet = 26 * lower + 26 * upper + 10 * digit + 32 * sign + 100 * wide;
    const double bits = steps * std::log2(std::max(2.0, alphabet)) * 0.85;
    return bits < 30 ? 1 : bits < 50 ? 2 : bits < 72 ? 3 : 4;
}

void StrengthBar::set(std::wstring_view password, bool mismatch, bool hides_names) {
    strength_ = password_strength(password), empty_ = password.empty(), mismatch_ = mismatch;
    hides_names_ = hides_names;
    repaint();
}

std::wstring StrengthBar::label() const {
    if (mismatch_) return L"The two passwords are not the same.";
    static constexpr std::array<std::wstring_view, 5> words = {L"", L"Easy to guess", L"Could be longer",
                                                               L"Strong", L"Very strong"};
    const std::wstring names = hides_names_ ? L"File names are encrypted too." : L"File names stay readable.";
    return empty_ ? names : std::format(L"{}. {}", words[static_cast<std::size_t>(strength_)], names);
}

void StrengthBar::paint(Canvas& c) {
    Rect r = rect();
    Rect bar = r.cut_top(5, 7);
    const Tok color = strength_ <= 1 ? Tok::bad : strength_ == 2 ? Tok::warn : Tok::good;
    const float w = (bar.w - 9) / 4;
    for (int i = 0; i < 4; ++i)
        c.fill(bar.cut_left(w, 3), i < strength_ ? c[color] : c[Tok::text3].alpha(0.28f), 2);
    c.text_top(r, label(), {.type = Type::caption}, c[mismatch_ ? Tok::bad : Tok::text2]);
}

// ---------------------------------------------------------------------------------------------
// Form
// ---------------------------------------------------------------------------------------------

CreateForm::CreateForm(App& app) : app_(app) {
    name = add<TextField>(L"Name", L"Name of the archive");
    name->tagged("name");
    name->on_change = [this](const std::wstring& text) {
        app_.draft->name = text;
        app_.draft->name_typed = !text.empty();
        name->set_error(false);
        format_changed();
    };
    format = add<Button>(L"");
    format->tagged("format");
    format->set_drop_down(true);
    format->set_tooltip(L"Choose another kind of archive");
    format->on_click = [this] { open_formats(); };
    folder = add<TextField>(L"Save in", L"Next to the files");
    folder->tagged("folder");
    folder->on_change = [this](const std::wstring& text) {
        app_.draft->folder = text;
        folder_typed_ = true;
        folder->set_error(false);
    };
    browse = add<Button>(L"Browse");
    browse->tagged("browse");
    browse->on_click = [this] {
        const auto picked = app_.host.pick_folder(L"Save the archive in", app_.draft->folder);
        if (picked.empty() || !app_.draft) return;
        app_.draft->folder = picked;
        folder_typed_ = true;
        folder->set_text(picked.wstring());
    };
    levels = add<LevelCards>();
    levels->tagged("level");
    levels->on_change = [this](Level level) { app_.draft->level = level; };
    protect = add<Switch>(L"Protect with a password");
    protect->tagged("protect");
    protect->on_change = [this](bool on) {
        app_.draft->protect = on;
        relayout();
        if (on) ui()->focus(password, ui()->focus_visible());
    };
    password = add<TextField>(L"Password", L"Password");
    password->tagged("password");
    password->set_password(true);
    repeated = add<TextField>(L"Repeat password", L"Repeat password");
    repeated->tagged("repeat");
    repeated->set_password(true);
    password->on_change = [this](const std::wstring& text) {
        app_.draft->password = text, passwords_changed();
    };
    repeated->on_change = [this](const std::wstring& text) {
        app_.draft->repeated = text, passwords_changed();
    };
    strength = add<StrengthBar>();
    strength->tagged("strength");
}

void CreateForm::load() {
    const auto& d = *app_.draft;
    name->set_text(d.name);
    folder->set_text(d.folder.wstring());
    levels->select(d.level);
    password->set_text(d.password), repeated->set_text(d.repeated);
    format_changed(false);
}

void CreateForm::open_formats() {
    std::vector<MenuItem> items;
    int now_chosen = 0;
    for (const auto& f : creatable_formats()) {
        const bool on = f.format == app_.draft->kind().format;
        if (on) now_chosen = static_cast<int>(items.size());
        items.push_back({.text = std::wstring(f.name),
                         .note = std::wstring(f.about),
                         .icon = on ? Icon::check : Icon::none,
                         .action = [this, chosen = f.format] { choose(chosen); }});
    }
    // Under the field, in line with its right end.
    const Rect field = name->rect(), button = format->rect();
    open_menu_under(*ui(), {button.x, field.y, field.right() - button.x, field.h}, std::move(items),
                    now_chosen);
}

void CreateForm::choose(Format chosen) {
    auto& d = *app_.draft;
    d.format = app_.settings.format = chosen;
    app_.save_settings();
    // An extension that says something else would win.
    while (d.kind().format != chosen) d.name = bare_name(d.name);
    name->set_text(d.name);
    format_changed();
}

// Shows what this kind of archive can do, and says why the rest is switched off.
void CreateForm::format_changed(bool animate) {
    const auto& d = *app_.draft;
    const auto& kind = d.kind();
    // What will be put behind the name. When that says it already, the kind.
    format->set_text(std::wstring(format_of(d.name) ? kind.name : kind.extension));
    format->set_label(std::format(L"Format: {}", kind.name));
    levels->set_format(kind.format);
    levels->enable(kind.format != Format::tar);
    levels->set_tooltip(levels->enabled() ? L"" : L"TAR does not compress");
    protect->enable(kind.passwords);
    protect->set_note(kind.passwords
                          ? std::wstring()
                          : std::format(L"Not with {}, only with {}", kind.name, formats_with_passwords()));
    if (protect->on() != d.encrypted() || !animate) protect->set_on(d.encrypted(), animate);
    passwords_changed();
    relayout();
}

void CreateForm::passwords_changed() {
    const auto& d = *app_.draft;
    // Only complain once the second one is as long as the first; before that it is still being typed.
    const bool wrong =
        !d.repeated.empty() && d.password != d.repeated && d.repeated.size() >= d.password.size();
    repeated->set_error(wrong);
    strength->set(d.password, wrong, d.kind().hides_names);
}

void CreateForm::suggest_name() {
    auto& d = *app_.draft;
    if (d.items.empty()) return;
    const auto& first = d.items.front().path;
    if (!d.name_typed) {
        // One thing: its name. Several: the folder they are in.
        auto source = d.items.size() == 1 ? (d.items.front().folder ? first.filename() : first.stem())
                                          : first.parent_path().filename();
        // Only what somebody types says what kind of archive is wanted.
        while (format_of(source)) source = bare_name(source.native());
        d.name = source.empty() ? L"Archive" : source.wstring();
        name->set_text(d.name);
        format_changed();
    }
    if (!folder_typed_) {
        d.folder =
            app_.settings.beside || app_.settings.folder.empty() ? first.parent_path() : app_.settings.folder;
        folder->set_text(d.folder.wstring());
    }
}

fs::path CreateForm::target() const {
    const auto& d = *app_.draft;
    auto file = d.name;
    if (!format_of(file)) file += d.kind().extension;
    return (d.folder.empty() ? fs::path(documents()) : d.folder) / file;
}

bool CreateForm::check() {
    const auto& d = *app_.draft;
    if (d.name.empty() || d.name.find_first_of(L"\\/:*?\"<>|") != d.name.npos) {
        name->set_error(true);
        ui()->focus(name, true);
        ui()->toast(
            d.name.empty() ? L"Give the archive a name." : L"A name cannot contain \\ / : * ? \" < > |",
            Icon::warning);
        return false;
    }
    if (!d.folder.empty() && !d.folder.is_absolute()) {
        folder->set_error(true);
        ui()->focus(folder, true);
        ui()->toast(L"That is not a folder on this PC.", Icon::warning);
        return false;
    }
    if (d.encrypted() && d.password.empty()) {
        password->set_error(true);
        ui()->focus(password, true);
        ui()->toast(L"Type a password, or turn protection off.", Icon::warning);
        return false;
    }
    if (d.encrypted() && d.password != d.repeated) {
        repeated->set_error(true);
        strength->set(d.password, true, d.kind().hides_names);
        ui()->focus(repeated, true);
        return false;
    }
    return true;
}

Size CreateForm::measure(float max_width) {
    float h = 2 * (kLabel + 32 + 14) + kLabel + 2 + levels->measure(max_width).h + 10 +
              protect->measure(max_width).h;
    if (app_.draft && app_.draft->encrypted()) h += 6 + 32 + 8 + 32 + 10 + strength->measure(max_width).h;
    return {max_width, h};
}

void CreateForm::layout() {
    Rect r = rect();
    name_label_ = r.cut_top(kLabel);
    const Rect field = r.cut_top(32, 14);
    const float w = format->measure(0).w;
    name->set_end_room(w);
    name->place(field);
    format->place({field.right() - w - 3, field.y + 3, w, field.h - 6});
    folder_label_ = r.cut_top(kLabel);
    Rect row = r.cut_top(32, 14);
    browse->place(row.cut_right(browse->measure(0).w, 8));
    folder->place(row);
    level_label_ = r.cut_top(kLabel, 2);
    levels->place(r.cut_top(levels->measure(r.w).h, 10));
    protect->place(r.cut_top(protect->measure(r.w).h, 6));
    const bool on = app_.draft && app_.draft->encrypted();
    for (Widget* hidden :
         {static_cast<Widget*>(password), static_cast<Widget*>(repeated), static_cast<Widget*>(strength)})
        hidden->show(on);
    if (!on) return;
    password->place(r.cut_top(32, 8));
    repeated->place(r.cut_top(32, 10));
    strength->place(r.cut_top(strength->measure(r.w).h));
}

void CreateForm::paint(Canvas& c) {
    const TextStyle label{.type = Type::row};
    c.text_top(name_label_, L"Name", label, c[Tok::text2]);
    c.text_top(folder_label_, L"Save in", label, c[Tok::text2]);
    c.text_top(level_label_, L"Level", label, c[Tok::text2]);
    if (!levels->enabled())
        c.text_top(level_label_, L"TAR does not compress", {.type = Type::caption, .align = Align::end},
                   c[Tok::text2]);
    paint_children(c);
}

// ---------------------------------------------------------------------------------------------
// View
// ---------------------------------------------------------------------------------------------

CreateView::CreateView(App& app) : View(app) {
    if (!app_.draft) {
        app_.draft = std::make_unique<Draft>();
        app_.draft->level = app_.settings.level, app_.draft->format = app_.settings.format;
    }
    list_ = add<InputList>(app);
    list_->on_remove = [this](std::size_t row) {
        auto& items = app_.draft->items;
        if (row >= items.size()) return;
        items.erase(items.begin() + static_cast<std::ptrdiff_t>(row));
        list_->rows_changed(true);
        items_changed();
    };
    add_files_ = add<Button>(L"Add files", Icon::add);
    add_files_->tagged("add-files");
    add_files_->on_click = [this] { add_paths(app_.host.pick_files()); };
    add_folder_ = add<Button>(L"Add folder", Icon::folder_add);
    add_folder_->tagged("add-folder");
    add_folder_->on_click = [this] { add_paths(app_.host.pick_folders()); };
    bar_ = add<CompositionBar>();
    scroll_ = add<ScrollView>();
    scroll_->set_bleed(18);  // the bar lives in the page margin
    form_ = scroll_->set_content<CreateForm>(app);
    create_ = add<Button>(L"Furl", Icon::none, Button::Look::accent);
    create_->tagged("create");
    create_->set_tooltip(L"Create the archive");
    create_->on_click = [this] { create(); };
}

CreateView::~CreateView() = default;

void CreateView::shown() {
    form_->load();
    form_->suggest_name();
    std::vector<unsigned> waiting;
    for (const auto& item : app_.draft->items)
        if (!item.counted) waiting.push_back(item.id);
    if (!waiting.empty()) scan_items(std::move(waiting));
    items_changed();
}

void CreateView::back() {
    app_.draft.reset();
    if (app_.session && app_.session->model) {
        app_.show_archive();  // Ctrl+N was pressed there
    } else {
        View::back();
    }
}

bool CreateView::shortcut(const KeyEvent& e) {
    if (e.vk == VK_RETURN && e.mods.ctrl) return create(), true;
    if (e.vk == VK_RETURN && !e.mods.alt && create_->enabled()) return create(), true;
    return false;
}

void CreateView::add_paths(std::vector<fs::path> paths) {
    std::vector<unsigned> fresh;
    for (auto& path : paths) {
        auto& items = app_.draft->items;
        // The same thing twice makes no sense; quietly keep the first.
        if (std::ranges::any_of(items, [&](const auto& i) {
                return CompareStringOrdinal(i.path.c_str(), -1, path.c_str(), -1, TRUE) == CSTR_EQUAL;
            }))
            continue;
        const auto attributes = GetFileAttributesW(path.c_str());
        Draft::Item item;
        item.folder = attributes != INVALID_FILE_ATTRIBUTES && attributes & FILE_ATTRIBUTE_DIRECTORY;
        item.path = std::move(path);
        item.id = next_item_id();
        fresh.push_back(item.id);
        items.push_back(std::move(item));
    }
    if (fresh.empty()) return;
    list_->rows_changed(true);
    list_->reveal_row(list_->count() - 1);
    scan_items(std::move(fresh));
    form_->suggest_name();
    items_changed();
}

void CreateView::add_ready(fs::path path, bool folder, ScanTotals totals) {
    app_.draft->items.push_back({std::move(path), folder, std::move(totals), true, next_item_id()});
    list_->rows_changed(true);
    form_->suggest_name();
    items_changed();
}

void CreateView::scan_items(std::vector<unsigned> ids) {
    std::vector<std::pair<unsigned, fs::path>> work;
    for (const auto& item : app_.draft->items)
        if (std::ranges::contains(ids, item.id)) work.emplace_back(item.id, item.path);
    // Results come back as messages; the view may be gone by then, which the weak pointer tells.
    scans_.emplace_back([this, work = std::move(work), alive = std::weak_ptr(alive_),
                         &host = app_.host](std::stop_token stop) {
        for (const auto& [id, path] : work) {
            const auto report = [&, id = id](const ScanTotals& totals, bool done) {
                host.post([this, alive, id, totals, done] {
                    if (alive.expired() || !app_.draft) return;
                    for (auto& item : app_.draft->items)
                        if (item.id == id) item.totals = totals, item.counted = done;
                    items_changed();
                });
            };
            const auto totals = scan(path, stop, [&](const ScanTotals& t) { report(t, false); });
            if (stop.stop_requested()) return;
            report(totals, true);
        }
    });
}

void CreateView::items_changed() {
    const auto& items = app_.draft->items;
    sum_ = {}, counting_ = false;
    for (const auto& item : items) sum_.add(item.totals), counting_ |= !item.counted;
    bar_->set(sum_.kinds);
    create_->enable(!items.empty());
    relayout();
}

void CreateView::drag(const DragFiles* files) {
    drag_.go(files ? 1.f : 0.f, now(), Motion::kMenu);
    repaint();
}

void CreateView::layout() {
    Rect r = rect().inset(24, 0);
    if (r.w > kPageWidth) r = r.middle(kPageWidth, r.h);
    r.cut_top(4);
    heading_ = r.cut_top(40, 12);
    r.cut_bottom(24);
    const float form = std::min(kFormWidth, r.w * 0.5f);
    Rect right = r.cut_right(form, 28);
    create_->place(right.cut_bottom(36, 14));
    scroll_->place(right);

    card_ = r;
    Rect inner = card_;
    Rect foot = inner.cut_bottom(48).inset(12, 0);
    add_files_->place(foot.cut_left(add_files_->measure(0).w, 8).middle(add_files_->measure(0).w, 32));
    add_folder_->place(foot.cut_left(add_folder_->measure(0).w, 12).middle(add_folder_->measure(0).w, 32));
    foot.cut_right(6);
    total_ = foot;
    bar_->place(inner.cut_bottom(18).inset(14, 0));
    inner.cut_top(6);
    list_->place(inner);
}

void CreateView::paint(Canvas& c) {
    const float drag = c.follow(drag_);
    c.text(heading_, L"New archive", {.type = Type::title}, c[Tok::text1]);
    c.fill(card_, c[Tok::surface1], 10);
    c.stroke(card_, c[Tok::line], 10);
    if (list_->count() == 0) {
        Rect box = list_->rect().inset(14, 8);
        ComPtr<ID2D1StrokeStyle> dashes;
        constexpr float pattern[] = {5, 4};
        c.gfx().factory()->CreateStrokeStyle(
            D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
                                        D2D1_LINE_JOIN_ROUND, 10, D2D1_DASH_STYLE_CUSTOM),
            pattern, 2, &dashes);
        ComPtr<ID2D1SolidColorBrush> ink;
        c.dc()->CreateSolidColorBrush(c[Tok::line_strong].mix(c[Tok::accent], drag).d2d(), &ink);
        const Rect s = c.snap(box).inset(0.5f);
        if (ink)
            c.dc()->DrawRoundedRectangle(D2D1::RoundedRect({s.x, s.y, s.right(), s.bottom()}, 8, 8),
                                         ink.Get(), 1 + drag, dashes.Get());
        Rect words = box.middle(box.w, 86);
        c.icon(words.cut_top(30, 10), Icon::add, c[Tok::text3].mix(c[Tok::accent], drag), 24);
        c.text(words.cut_top(22, 2), drag > 0.5f ? L"Release to add" : L"Drop files and folders here",
               {.type = Type::body, .align = Align::centre}, c[Tok::text1]);
        c.text(words.cut_top(20), L"or add them with the buttons below",
               {.type = Type::caption, .align = Align::centre}, c[Tok::text2].alpha(1 - drag));
        c.fill(bar_->rect().middle(bar_->rect().w, 6), c[Tok::surface3], 3);
    }
    auto total = plural(sum_.files, L"file", L"files") + L", " + format_size(sum_.bytes);
    const TextStyle number{.type = Type::row, .align = Align::end, .tabular = true};
    if (counting_) total = L"Counting... " + total;
    if (c.measure(total, number).w > total_.w) total = format_size(sum_.bytes);
    if (list_->count()) c.text(total_, total, number, c[Tok::text2]);
    paint_children(c);
    bar_->paint_legend(c);
}

void CreateView::begin(const fs::path& archive) {
    const auto& d = *app_.draft;
    JobPlan plan;
    plan.kind = JobKind::create;
    plan.archive = archive;
    plan.subject = archive.filename().wstring();
    for (const auto& item : d.items) plan.inputs.push_back({item.path, {}});
    plan.options.format = app_.settings.format = d.kind().format;
    plan.options.level = d.level;
    plan.options.threads = app_.settings.threads;
    if (d.encrypted()) plan.options.password = d.password;
    app_.save_settings();
    // One roll out of the rolls of all items, each as long as it is big.
    double all = 0;
    for (const auto& item : d.items) all += static_cast<double>(item.totals.bytes) + 1;
    for (const auto& item : d.items) {
        const auto part = static_cast<float>((static_cast<double>(item.totals.bytes) + 1) / all);
        for (const auto& s : item.totals.stripes) {
            if (!plan.stripes.empty() && plan.stripes.back().kind == s.kind) {
                plan.stripes.back().share += s.share * part;
            } else {
                plan.stripes.push_back({s.kind, s.share * part});
            }
        }
    }
    plan.stripes = simplify(plan.stripes, 16);
    app_.start(std::move(plan));
}

void CreateView::create() {
    if (app_.draft->items.empty() || !form_->check()) return;
    const auto target = form_->target();
    std::error_code error;
    if (const auto folder = target.parent_path(); !fs::is_directory(folder, error)) {
        confirm(*ui(), L"Make a new folder?", std::format(L"{} does not exist yet.", folder.wstring()),
                L"Make folder", Button::Look::accent, [this, folder] {
                    std::error_code failed;
                    fs::create_directories(folder, failed);
                    if (failed)
                        return app_.show_error(
                            {Errc::io, {}, folder, static_cast<std::uint32_t>(failed.value())},
                            L"The folder could not be made");
                    create();
                });
        return;
    }
    if (!fs::exists(target, error)) return begin(target);

    auto dialog = std::make_unique<Dialog>(target.filename().wstring() + L" already exists",
                                           L"Replace it, or give the new archive another name?");
    dialog->set_icon(Icon::warning, Tok::warn);
    dialog->add_button(L"Keep both", Button::Look::accent, [this, target] {
        const auto name = target.filename().wstring();
        const auto end = name.size() - extension_length(name);  // "a.tar.gz" becomes "a (2).tar.gz"
        auto other = target;
        std::error_code ignored;
        for (int i = 2; fs::exists(other, ignored); ++i)
            other.replace_filename(std::format(L"{} ({}){}", name.substr(0, end), i, name.substr(end)));
        begin(other);
    });
    dialog->add_button(L"Replace", Button::Look::plain, [this, target] { begin(target); });
    dialog->add_button(L"Cancel", Button::Look::plain);
    ui()->open(std::move(dialog));
}

}  // namespace furl::app
