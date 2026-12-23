#include "app/core/app.hpp"

#include <algorithm>
#include <format>
#include <random>

#include "app/base/format.hpp"
#include "app/views/archive_view.hpp"
#include "app/views/create_view.hpp"
#include "app/views/dialogs.hpp"
#include "app/views/home_view.hpp"
#include "app/views/job_view.hpp"
#include "app/views/settings_sheet.hpp"
#include "app/views/title_bar.hpp"
#include "app/views/update_sheet.hpp"

namespace furl::app {
namespace {

constexpr double kOpenPatience = 0.12;   // opening faster than this never shows an empty archive view
constexpr double kQuietPatience = 0.30;  // the same for quiet jobs and the job view
constexpr double kLongJob = 5;           // worth a flash in the taskbar when it ends in the background
constexpr double kUpdatePatience = 4;    // after the start, before looking for a new version

// By its name. A folder can be called "photos.zip" too.
bool is_archive(const fs::path& path) {
    if (!is_archive_name(path.native())) return false;
    const auto attributes = GetFileAttributesW(path.c_str());
    return attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

// Saves run on a worker except the last one. An older state must never land on top of a newer one.
void write_settings(const Settings& settings, const fs::path& file, unsigned order) {
    static std::mutex mutex;
    static unsigned newest = 0;
    const std::lock_guard lock(mutex);
    if (order < newest) return;
    newest = order;
    (void)settings.save(file);
}

// Invisible, takes every click and key.
class Shield final : public Overlay {
  public:
    [[nodiscard]] Kind kind() const override { return Kind::sheet; }
    [[nodiscard]] bool takes_mouse() const override { return true; }
    bool mouse_down(const MouseEvent&) override { return true; }
    bool key_down(const KeyEvent&) override { return true; }
    bool dismiss() override { return false; }
    void paint(Canvas& c) override { (void)shown(c); }
};

}  // namespace

bool DragFiles::single_archive() const {
    return paths.size() == 1 && is_archive(paths.front());
}

void View::back() {
    app_.show_home();
}

App::App(Host& h, TextEngine& text, Settings s, fs::path settings_file)
    : host(h),
      settings(std::move(s)),
      ui(h, text),
      settings_file_(std::move(settings_file)),
      theme_(dark_theme()),
      opener_(h),
      saver_(h) {
    auto bar = std::make_unique<TitleBar>(*this);
    title_bar_ = bar.get();
    ui.set_frame(std::move(bar), TitleBar::kHeight);
    ui.accelerator = [this](const KeyEvent& e) { return accelerator(e); };
    ui.paint_above_view = [this](Canvas& c) { paint_drag_outline(c); };
}

App::~App() {
    updates_.reset();  // its threads may still have something to tell
    job_.reset();
    waiting_view_.reset();
}

void App::save_settings() {
    // Off the UI thread: a busy disk can take its time. Only the newest state matters.
    if (settings_file_.empty()) return;
    saver_.run([copy = settings, file = settings_file_,
                order = ++save_order_](std::stop_token) -> std::function<void()> {
        write_settings(copy, file, order);
        return {};
    });
}

void App::flush_settings() {
    if (!settings_file_.empty()) write_settings(settings, settings_file_, ++save_order_);
}

void App::system_theme(bool dark, bool high_contrast) {
    system_dark_ = dark, system_contrast_ = high_contrast;
    apply_theme();
}

void App::apply_theme() {
    const bool dark =
        settings.theme == ThemeChoice::system ? system_dark_ : settings.theme == ThemeChoice::dark;
    theme_ = system_contrast_ ? high_contrast_theme(SystemColors::read())
             : dark           ? dark_theme()
                              : light_theme();
    host.theme_changed(theme_.dark);
    ui.invalidate();
}

// ---------------------------------------------------------------------------------------------
// Navigation
// ---------------------------------------------------------------------------------------------

void App::put_view(std::unique_ptr<View> next) {
    auto* raw = next.get();
    if (raw != job_view_) job_view_ = nullptr;
    ui.set_view(std::move(next));
    title_bar_->refresh();
    raw->shown();
}

void App::show_home() {
    opener_.cancel();
    ui.cancel_timers(&load_timer_);
    session.reset();
    draft.reset();
    put_view(std::make_unique<HomeView>(*this));
}

void App::show_create(std::vector<fs::path> add) {
    if (dynamic_cast<CreateView*>(view())) return add_paths_late(std::move(add));
    auto next = std::make_unique<CreateView>(*this);
    auto* create = next.get();
    put_view(std::move(next));
    if (!add.empty()) create->add_paths(std::move(add));
}

void App::add_paths_late(std::vector<fs::path> paths) {
    if (auto* create = dynamic_cast<CreateView*>(view())) create->add_paths(std::move(paths));
}

void App::show_archive() {
    if (session) put_view(std::make_unique<ArchiveView>(*this));
}

void App::open_archive(const fs::path& path) {
    load(path, {}, Then::browse, {});
}

void App::show_settings() {
    if (!ui.modal()) ui.open(make_settings_sheet(*this));
}

void App::go_back() {
    if (!ui.modal() && view()) view()->back();
}

void App::go_forward() {
    if (!ui.modal() && view()) view()->forward();
}

bool App::accelerator(const KeyEvent& e) {
    auto* current = view();
    if (!current) return false;
    if (current->shortcut(e)) return true;
    const bool ctrl = e.mods.ctrl && !e.mods.alt && !e.mods.shift;
    if (e.vk == VK_ESCAPE && !e.mods.ctrl && !e.mods.alt) return current->back(), true;
    if (ctrl && e.vk == VK_OEM_COMMA) return show_settings(), true;
    if (job_) return false;
    if (ctrl && e.vk == 'N') return show_create(), true;
    if (ctrl && e.vk == 'O') {
        if (const auto path = host.pick_archive(); !path.empty()) open_archive(path);
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------------------------
// Opening
// ---------------------------------------------------------------------------------------------

void App::load(fs::path path, std::wstring password, Then then, std::wstring toast) {
    opener_.run([this, path, password, then, toast](std::stop_token stop) -> std::function<void()> {
        auto opened = Archive::open(path, password, stop);
        if (!opened)
            return [this, error = std::move(opened.error()), path, then] { load_failed(error, path, then); };
        auto model = ArchiveModel::build(std::move(*opened), stop);
        if (!model) return {};
        return [this, path, password, model = std::move(model), then, toast] {
            loaded(path, password, model, then, toast);
        };
    });
    // Something on screen already shows this archive (a reload, or another try at the password): leave it.
    if (session && session->path == path) return;
    ui.cancel_timers(&load_timer_);
    ui.after(kOpenPatience, &load_timer_, [this, path] {
        if (!opener_.busy()) return;
        session = std::make_shared<Session>();
        session->path = path;
        show_archive();
    });
}

void App::loaded(const fs::path& path, const std::wstring& password, std::shared_ptr<ArchiveModel> model,
                 Then then, const std::wstring& toast) {
    ui.cancel_timers(&load_timer_);
    remember(*model);
    if (!session || session->path != path) session = std::make_shared<Session>();
    session->path = path, session->password = password;
    session->model = std::move(model);
    if (then == Then::extract_here)
        return extract_into({}, {}, path.parent_path(), path.filename().wstring());
    if (then == Then::test) return test_archive();
    if (auto* showing = dynamic_cast<ArchiveView*>(view()); showing && showing->shows(session)) {
        showing->model_ready();
        title_bar_->refresh();
    } else {
        show_archive();
    }
    if (!toast.empty()) ui.toast(toast, Icon::check);
    if (then == Then::extract_ask) {
        // After the window had a chance to show what is about to be extracted.
        ui.after(0.05, &load_timer_, [this, path] { extract_to({}, {}, path.filename().wstring()); });
    }
}

void App::load_failed(const Error& error, const fs::path& path, Then then) {
    ui.cancel_timers(&load_timer_);
    const auto name = path.filename().wstring();
    // A view that was waiting for this archive has nothing to show now. One that shows another archive stays.
    const auto give_up = [this, path] {
        if (one_task) return host.close_window();
        if (!view() || (session && session->path == path)) show_home();
    };
    if (error.code == Errc::password_required || error.code == Errc::wrong_password) {
        ui.open(make_password_dialog(
            name, error.code == Errc::wrong_password,
            [this, path, then](std::wstring password) { load(path, std::move(password), then, {}); },
            give_up));
        return;
    }
    if (!view() || (session && session->path == path)) show_home();
    auto dialog = make_error_dialog(error, std::format(L"{} could not be opened", name));
    if (error.code == Errc::not_found &&
        std::ranges::any_of(settings.recent, [&](const Recent& r) { return r.path == path; })) {
        dialog->add_button(L"Remove from list", Button::Look::plain, [this, path] {
            settings.forget(path);
            save_settings();
            if (auto* list = dynamic_cast<RecentList*>(ui.find("recent"))) list->rows_changed(true);
        });
    }
    if (one_task) dialog->on_cancel = [this] { host.close_window(); };
    ui.open(std::move(dialog));
}

void App::remember(const ArchiveModel& model) {
    const auto& info = model.info();
    settings.remember({model.archive().path(), info.bytes_unpacked, info.bytes_packed, now_filetime(),
                       simplify(model.stripes(), 8)});
    save_settings();
    host.document_opened(model.archive().path());
}

void App::reload_archive(std::wstring toast) {
    if (!session) return;
    load(session->path, session->password, Then::browse, std::move(toast));
}

// ---------------------------------------------------------------------------------------------
// Jobs
// ---------------------------------------------------------------------------------------------

void App::start(JobPlan plan) {
    if (job_) return;
    ui.close_menus();
    auto next = std::make_unique<JobView>(*this, plan);
    job_view_ = next.get();
    if (plan.quiet) {
        waiting_view_ = std::move(next);
        shield_ = ui.open(std::make_unique<Shield>());
        ui.after(kQuietPatience, &job_timer_, [this] { show_job_view(); });
    } else {
        put_view(std::move(next));
    }
    host.taskbar(TaskbarState::busy, 0);
    Job::Listener listener;
    listener.news = [this](const JobNews& n) {
        if (job_view_) job_view_->news(n);
        if (n.bytes_total)
            host.taskbar(TaskbarState::normal,
                         static_cast<double>(n.bytes_done) / static_cast<double>(n.bytes_total));
    };
    listener.question = [this](const JobQuestion& q) {
        show_job_view();
        host.taskbar(TaskbarState::paused, 1);
        if (!host.in_foreground()) host.attention();
        close_question();
        question_ = ui.open(make_conflict_dialog(q,
                                                 [this](Conflict choice, bool rest) {
                                                     if (job_) job_->answer(choice, rest);
                                                 }))
                        ->id();
    };
    listener.done = [this](Result<Stats> result) { job_done(std::move(result)); };
    job_ = std::make_unique<Job>(host, std::move(plan), std::move(listener));
    host.set_busy(true);
    updates_changed();
}

void App::show_job_view() {
    ui.cancel_timers(&job_timer_);
    if (shield_) ui.close(std::exchange(shield_, nullptr));
    if (waiting_view_) put_view(std::move(waiting_view_));
}

void App::close_question() {
    if (const auto id = std::exchange(question_, 0)) ui.close(dynamic_cast<Overlay*>(ui.by_id(id)));
}

void App::job_done(Result<Stats> result) {
    const std::unique_ptr<Job> job = std::move(job_);  // its thread has nothing left to do
    const auto& plan = job->plan();
    host.set_busy(false);
    updates_changed();
    ui.cancel_timers(&job_timer_);
    close_question();
    if (shield_) ui.close(std::exchange(shield_, nullptr));
    waiting_view_.reset();
    auto* shown = dynamic_cast<JobView*>(view());
    if (!shown) job_view_ = nullptr;
    host.taskbar(TaskbarState::none, 0);
    if (closing_after_job_) return host.close_window();

    const bool cancelled = !result && result.error().code == Errc::cancelled;
    if (plan.quiet) {
        if (shown && session) show_archive();
        if (plan.then) plan.then(result);
        if (!result && !cancelled) show_error(result.error(), plan.failure);
        return;
    }
    if (cancelled) {
        if (one_task) return host.close_window();
        if (plan.kind == JobKind::create) {
            show_create();
        } else {
            show_archive();
        }
        ui.toast(plan.kind == JobKind::create ? L"Cancelled. No archive was left behind." : L"Cancelled");
        return;
    }
    if (result && plan.kind == JobKind::create) {
        settings.remember({plan.archive, result->bytes_in, result->bytes_packed, now_filetime(),
                           simplify(plan.stripes, 8)});
        save_settings();
    }
    if (!result) host.taskbar(TaskbarState::error, 1);
    if (shown) shown->done(result), ui.announce(shown->label());
    title_bar_->refresh();
    const double seconds = result ? result->seconds : kLongJob + 1;
    if (seconds > kLongJob && !host.in_foreground()) host.attention();
}

void App::extract_to(std::vector<std::uint32_t> which, std::wstring strip_prefix, std::wstring what) {
    if (!session) return;
    const auto picked = host.pick_folder(std::format(L"Extract {} to", what), session->path.parent_path());
    if (picked.empty()) {
        if (one_task) host.close_window();
        return;
    }
    extract_into(std::move(which), std::move(strip_prefix), picked, std::move(what));
}

void App::extract_into(std::vector<std::uint32_t> which, std::wstring strip_prefix, fs::path destination,
                       std::wstring what) {
    if (!session || !session->model || !session->model->attached()) return;
    JobPlan plan;
    plan.kind = JobKind::extract;
    plan.archive = session->path;
    plan.subject = std::move(what);
    plan.source = session->model;
    plan.which = std::move(which);
    plan.destination = std::move(destination);
    plan.strip_prefix = std::move(strip_prefix);
    plan.options.threads = settings.threads;
    plan.stripes = session->model->stripes();
    start(std::move(plan));
}

void App::test_archive() {
    if (!session || !session->model || !session->model->attached()) return;
    JobPlan plan;
    plan.kind = JobKind::test;
    plan.archive = session->path;
    plan.subject = session->path.filename().wstring();
    plan.source = session->model;
    plan.stripes = session->model->stripes();
    start(std::move(plan));
}

// Adding and deleting rewrite the archive file, which must not be open while that happens. The view goes on
// showing a copy of the contents until the new ones are loaded.
void App::change_archive(JobPlan plan, std::wstring toast) {
    auto* showing = dynamic_cast<ArchiveView*>(view());
    if (job_ || !showing || !session || !session->model || !session->model->attached()) return;
    if (!session->model->info().can_change) return;
    plan.archive = session->path;
    plan.subject = session->path.filename().wstring();
    plan.options.level = session->model->info().level;
    plan.options.password = session->password;
    plan.options.threads = settings.threads;
    plan.stripes = session->model->stripes();
    plan.quiet = true;
    plan.failure = L"The archive was not changed";
    plan.wait_for = session->model;
    session->model = session->model->detached();
    showing->model_detached();
    plan.then = [this, toast = std::move(toast)](const Result<Stats>& result) {
        const auto missed = result ? result->skipped.size() : 0;
        reload_archive(result && !missed ? toast : std::wstring());
        if (missed)
            show_error(result->skipped.front().reason,
                       plural(missed, L"file was not added", L"files were not added"));
    };
    start(std::move(plan));
}

void App::add_to_archive(std::vector<fs::path> paths, std::optional<std::wstring> into) {
    if (paths.empty() || !session || !session->model || !session->model->info().can_change) return;
    const auto inside = into.value_or(session->folder);
    JobPlan plan;
    plan.kind = JobKind::add;
    const auto& model = *session->model;
    const NodeId folder = model.find_folder(inside);
    std::size_t replaced = 0;
    for (const auto& path : paths) {
        const auto name = path.filename().wstring();
        plan.inputs.push_back({path, inside.empty() ? name : inside + L"/" + name});
        replaced += std::ranges::any_of(model.children(folder), [&](NodeId id) {
            return compare_names(model.node(id).name(), name) == 0;
        });
    }
    // Afterwards the new file is selected, or the folder it went into.
    session->focus_name =
        inside == session->folder ? paths.back().filename().wstring() : inside.substr(inside.rfind(L'/') + 1);
    const auto toast = paths.size() == 1 ? std::format(L"Added {}", paths[0].filename().wstring())
                                         : std::format(L"Added {}", plural(paths.size(), L"item", L"items"));
    if (!replaced) return change_archive(std::move(plan), toast);
    confirm(ui,
            replaced == 1 && paths.size() == 1
                ? std::format(L"Replace \"{}\"?", paths[0].filename().wstring())
                : std::format(L"Replace {}?", plural(replaced, L"item", L"items")),
            L"The archive already has something with that name in this folder.", L"Replace",
            Button::Look::accent, [this, plan = std::move(plan), toast] { change_archive(plan, toast); });
}

void App::delete_from_archive(std::vector<std::wstring> paths) {
    if (paths.empty()) return;
    JobPlan plan;
    plan.kind = JobKind::remove;
    const auto toast = paths.size() == 1
                           ? std::format(L"Deleted {}", paths[0].substr(paths[0].rfind(L'/') + 1))
                           : std::format(L"Deleted {}", plural(paths.size(), L"item", L"items"));
    plan.remove = std::move(paths);
    change_archive(std::move(plan), toast);
}

fs::path App::temporary_folder() {
    std::error_code error;
    const auto base = fs::temp_directory_path(error) / L"Furl";
    if (error) return {};
    if (temporary_count_ == 0) {
        // Left over from earlier runs: whatever is older than a day is not being looked at any more.
        for (const auto& old : fs::directory_iterator(base, error)) {
            std::error_code ignored;
            if (fs::last_write_time(old, ignored) < fs::file_time_type::clock::now() - std::chrono::hours(24))
                fs::remove_all(old, ignored);
        }
    }
    std::random_device random;
    const auto folder = base / std::format(L"{:08x}{:04x}", random(), ++temporary_count_);
    fs::create_directories(folder, error);
    return error ? fs::path() : folder;
}

void App::open_entry(NodeId id) {
    if (!session || !session->model || !session->model->attached()) return;
    const auto& n = session->model->node(id);
    if (n.entry == kNoEntry) return;
    JobPlan plan;
    plan.kind = JobKind::extract;
    plan.archive = session->path;
    plan.subject = n.name();
    plan.source = session->model;
    plan.which = {n.entry};
    plan.strip_prefix = n.name_at ? std::wstring(n.path.substr(0, n.name_at - 1)) : std::wstring();
    plan.destination = temporary_folder();
    plan.options.threads = settings.threads;
    plan.stripes = {{n.kind, 1}};
    plan.quiet = true;
    plan.failure = L"The file could not be opened";
    plan.then = [this, file = plan.destination / n.name(),
                 archive = session->path](const Result<Stats>& result) {
        if (!result) return;
        if (!result->skipped.empty())  // damaged, or a link
            return show_error(result->skipped.front().reason, L"The file could not be opened");
        // Files from an archive that came from the internet are treated as from the internet themselves.
        std::error_code ignored;
        auto mark = archive, target = file;
        mark += L":Zone.Identifier", target += L":Zone.Identifier";
        CopyFileW(mark.c_str(), target.c_str(), FALSE);
        if (!host.open_file(file))
            ui.toast(std::format(L"Windows has nothing to open {} with.", file.filename().wstring()),
                     Icon::warning);
    };
    if (plan.destination.empty()) return ui.toast(L"There is no room for temporary files.", Icon::warning);
    start(std::move(plan));
}

void App::drag_out(std::vector<NodeId> nodes) {
    if (nodes.empty() || job_ || !session || !session->model || !session->model->attached()) return;
    const auto& model = *session->model;
    // Things from one folder travel without it. Search results can come from all over; those keep their
    // paths, and the target still gets each of them as a single file.
    const NodeId parent = model.node(nodes.front()).parent;
    const bool together =
        std::ranges::all_of(nodes, [&](NodeId id) { return model.node(id).parent == parent; });
    const std::wstring prefix(together ? model.node(parent).path : std::wstring_view{});
    DragOut drag;
    for (const NodeId id : nodes)
        drag.names.emplace_back(together ? model.node(id).name() : model.node(id).path);
    drag.extract = [this, nodes, prefix, source = session->model,
                    archive = session->path]() -> std::optional<fs::path> {
        if (job_) return std::nullopt;
        auto done = std::make_shared<std::optional<bool>>();
        JobPlan plan;
        plan.kind = JobKind::extract;
        plan.archive = archive;
        plan.subject = plural(nodes.size(), L"item", L"items");
        plan.source = source;
        plan.which = source->entries_of(nodes);
        plan.strip_prefix = prefix;
        plan.destination = temporary_folder();
        plan.options.threads = settings.threads;
        plan.stripes = source->stripes();
        plan.quiet = true;
        plan.failure = L"Not everything was extracted";
        plan.then = [this, done](const Result<Stats>& result) {
            // Of a damaged archive there is what could be read.
            *done = result || result.error().code == Errc::corrupt;
            if (result && !result->skipped.empty())
                ui.toast(std::format(L"{} could not be extracted",
                                     plural(result->skipped.size(), L"file", L"files")),
                         Icon::warning);
        };
        const auto folder = plan.destination;
        if (folder.empty()) return std::nullopt;
        start(std::move(plan));
        host.run_until([done] { return done->has_value(); });
        return done->value_or(false) ? std::optional(folder) : std::nullopt;
    };
    dragging_out_ = true;
    host.drag_out(std::move(drag));
    dragging_out_ = false;
}

// ---------------------------------------------------------------------------------------------
// Drops
// ---------------------------------------------------------------------------------------------

bool App::accepts_drop() const {
    return !dragging_out_ && !job_ && !ui.modal() && view() && view()->takes_drop();
}

void App::set_dragging(bool on, std::vector<fs::path> paths) {
    if (dragging_ == on) return;
    dragging_ = on;
    drag_in_.go(on ? 1.f : 0.f, ui.now(), Motion::kMenu);
    const DragFiles files{std::move(paths)};
    if (view()) view()->drag(on ? &files : nullptr);
    ui.invalidate();
}

bool App::drag_over(std::vector<fs::path> paths) {
    if (accepts_drop()) return set_dragging(true, std::move(paths)), true;
    if (!dragging_out_ && !job_ && !ui.modal() && view()) view()->refuse_drop();
    return false;
}

void App::drag_move(Point p) {
    if (dragging_ && view()) view()->drag_move(p);
}

void App::drag_leave() {
    set_dragging(false, {});
}

void App::drop(std::vector<fs::path> paths) {
    const bool wanted = accepts_drop();
    set_dragging(false, {});
    if (wanted && !paths.empty()) view()->drop(std::move(paths));
}

void App::paint_drag_outline(Canvas& c) {
    const float in = c.follow(drag_in_);
    if (in <= 0) return;
    Rect r{0, 0, ui.size().w, ui.size().h};
    r.cut_top(ui.frame_height());
    r = Rect{r.x + 8, r.y, r.w - 16, r.h - 8}.inset(4 * (1 - in));
    c.stroke(r, c[Tok::accent].alpha(in), 8, 2);
}

// ---------------------------------------------------------------------------------------------
// Updates
// ---------------------------------------------------------------------------------------------

void App::set_updates(std::unique_ptr<Updates> updates) {
    updates_ = std::move(updates);
    updates_changed();
}

std::wstring App::update_failure() const {
    if (!update_trouble_.empty()) return update_trouble_;
    const auto s = update_status();
    if (s.stage != UpdateStatus::Stage::failed) return {};
    return s.message.empty() ? L"That did not work. Try again later." : s.message;
}

void App::updates_changed() {
    using enum UpdateStatus::Stage;
    const auto stage = update_status().stage;
    // It stays on offer while it is downloaded, and when that fails.
    if (stage != downloading && stage != failed) update_offered_ = stage == available || stage == ready;
    if (updating_ && stage != downloading) {
        updating_ = false;
        if (stage == ready && !job_) {
            if (host.others_busy()) {
                // The installer would close that window as well.
                update_trouble_ = L"Another Furl window is still working. Try again when it is done.";
            } else if (updates_->install()) {
                // The installer waits for this window to go.
                flush_settings();
                return host.close_window();
            }
        }
    }
    title_bar_->updates_changed();
    for (const auto* tag : {"update-sheet", "settings-body"})
        if (auto* watcher = dynamic_cast<UpdateWatcher*>(ui.find(tag))) watcher->updates_changed();
}

void App::look_for_updates() {
    if (!updates_ || one_task || !settings.updates_due(now_filetime())) return;
    ui.after(kUpdatePatience, &update_timer_, [this] {
        // Meanwhile somebody may have switched it off, or looked by hand.
        if (settings.updates_due(now_filetime())) check_for_updates();
    });
}

void App::check_for_updates() {
    if (!updates_ || updates_->status().stage == UpdateStatus::Stage::checking) return;
    settings.updates_checked = now_filetime();
    save_settings();
    update_offered_ = false, update_trouble_.clear();
    updates_->check();
    updates_changed();
}

void App::show_update() {
    if (!updates_ || ui.find("update-sheet")) return;
    update_trouble_.clear();  // the other window may be done by now
    ui.open(make_update_sheet(*this));
}

void App::update_now() {
    if (!updates_ || job_ || updating_) return;
    updating_ = true, update_trouble_.clear();
    if (updates_->status().stage != UpdateStatus::Stage::ready) updates_->download();
    updates_changed();
}

void App::cancel_update() {
    updating_ = false;
    if (updates_) updates_->cancel();
    updates_changed();
}

// ---------------------------------------------------------------------------------------------
// Command line, closing, errors
// ---------------------------------------------------------------------------------------------

void App::run_command_line(std::vector<std::wstring> arguments) {
    std::erase_if(arguments, [](const std::wstring& a) { return a.empty(); });
    if (arguments.empty()) return show_home();
    const auto verb = arguments.front().starts_with(L"--") ? arguments.front() : std::wstring();
    if (verb == L"--updated") {
        show_home();
        return ui.toast(std::format(L"Furl has been updated to {}.", Version::current().text()), Icon::check);
    }
    std::vector<fs::path> paths;
    for (std::size_t i = verb.empty() ? 0 : 1; i < arguments.size(); ++i) {
        std::error_code error;
        // Explorer passes a bare drive as D:" because of the closing quote after the backslash.
        std::erase(arguments[i], L'"');
        const auto full = fs::absolute(arguments[i], error);
        paths.push_back(error ? fs::path(arguments[i]) : full);
    }
    if (paths.empty()) return show_home();
    if (verb == L"--create") return show_create(std::move(paths));
    const Then then = verb == L"--extract"        ? Then::extract_ask
                      : verb == L"--extract-here" ? Then::extract_here
                      : verb == L"--test"         ? Then::test
                                                  : Then::browse;
    load(paths.front(), {}, then, {});
}

namespace {
std::wstring stop_title(const JobPlan& plan) {
    const auto verb = plan.kind == JobKind::create    ? L"creating"
                      : plan.kind == JobKind::extract ? L"extracting"
                      : plan.kind == JobKind::test    ? L"testing"
                                                      : L"changing";
    return std::format(L"Stop {} {}?", verb, plan.subject);
}
std::wstring stop_note(const JobPlan& plan) {
    return plan.kind == JobKind::create    ? L"The unfinished archive will be removed."
           : plan.kind == JobKind::extract ? L"Files that are already extracted stay where they are."
                                           : L"The archive stays as it was.";
}
}  // namespace

bool App::may_close() {
    if (!job_ || closing_after_job_) return !job_;
    show_job_view();
    close_question();
    question_ = confirm(
        ui, stop_title(job_->plan()), stop_note(job_->plan()), L"Stop and close", Button::Look::danger,
        [this] {
            closing_after_job_ = true;
            if (job_) {
                job_->cancel();
            } else {
                host.close_window();
            }
        },
        L"Keep going");
    return false;
}

void App::ask_to_stop() {
    if (!job_ || !job_view_ || ui.modal()) return;
    question_ = confirm(
        ui, stop_title(job_->plan()), stop_note(job_->plan()), L"Stop", Button::Look::danger,
        [this] {
            if (job_view_) job_view_->cancelling();
        },
        L"Keep going");
}

void App::show_error(const Error& error, std::wstring title) {
    ui.open(make_error_dialog(error, title.empty() ? std::wstring(L"That did not work") : std::move(title)));
}

}  // namespace furl::app
