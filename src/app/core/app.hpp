// The app itself: which view is showing, what is open, what is running. Knows nothing about windows or
// messages; those live behind Host.
#pragma once

#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "app/core/archive_model.hpp"
#include "app/core/job.hpp"
#include "app/core/scan.hpp"
#include "app/core/settings.hpp"
#include "app/core/worker.hpp"
#include "app/ui/ui.hpp"
#include "app/update/updates.hpp"

namespace furl::app {

class App;
class TitleBar;
class JobView;

// Something dragged over the window from outside.
struct DragFiles {
    std::vector<fs::path> paths;
    [[nodiscard]] bool single_archive() const;
};

class View : public Widget {
  public:
    explicit View(App& app) : app_(app) {}
    [[nodiscard]] virtual std::wstring title() const { return L"Furl"; }         // in the title bar
    [[nodiscard]] virtual std::wstring window_title() const { return title(); }  // in the taskbar
    virtual void shown() {}  // just became the current view
    [[nodiscard]] virtual bool has_back() const { return true; }
    virtual void back();  // Escape, the back button, the mouse's back button
    virtual void forward() {}
    virtual bool shortcut(const KeyEvent&) { return false; }
    [[nodiscard]] virtual bool takes_drop() const { return false; }
    virtual void refuse_drop() {}           // files are held over it all the same: say why not
    virtual void drag(const DragFiles*) {}  // null: gone again
    virtual void drag_move(Point) {}
    virtual void drop(std::vector<fs::path>) {}

    [[nodiscard]] Role role() const override { return Role::group; }

  protected:
    App& app_;
};

// What the New archive view is about to create. Lives here so it survives a trip through the job view.
struct Draft {
    struct Item {
        fs::path path;
        bool folder = false;
        ScanTotals totals;
        bool counted = false;
        unsigned id = 0;
    };
    std::vector<Item> items;
    std::wstring name;
    bool name_typed = false;  // the user chose it: stop suggesting
    fs::path folder;
    Format format = Format::furl;  // as chosen in the menu; see kind()
    Level level = Level::balanced;
    bool protect = false;
    std::wstring password, repeated;

    // An extension typed at the end of the name counts more than the menu, as long as it stands there.
    [[nodiscard]] const FormatInfo& kind() const { return *find_format(format_of(name).value_or(format)); }
    [[nodiscard]] bool encrypted() const { return protect && kind().passwords; }
};

// An open archive and where the user is in it. Shared by the archive view and jobs that return to it.
struct Session {
    fs::path path;
    std::wstring password;
    std::shared_ptr<ArchiveModel> model;  // null while loading
    std::wstring folder;                  // path being browsed, "" at the top
    std::vector<std::wstring> back, forward;
    std::wstring query;
    std::wstring focus_name;  // row to return to after a reload
    double scroll = 0;
};

// Something on screen that shows how far an update is.
class UpdateWatcher {
  public:
    virtual ~UpdateWatcher() = default;
    virtual void updates_changed() = 0;
};

class App {
  public:
    App(Host& host, TextEngine& text, Settings settings, fs::path settings_file);
    ~App();

    Host& host;
    Settings settings;
    Ui ui;

    [[nodiscard]] const Theme& theme() const { return theme_; }
    void system_theme(bool dark, bool high_contrast);                        // tell what Windows uses now
    void apply_theme();                                                      // after the setting changed
    void use_theme(const Theme& theme) { theme_ = theme, ui.invalidate(); }  // screenshots
    void save_settings();                                                    // soon
    void flush_settings();                                                   // now, before the program ends

    // ---- Navigation
    void show_home();
    void show_create(std::vector<fs::path> add = {});
    void open_archive(const fs::path& path);
    void show_archive();                           // back to the open one
    void reload_archive(std::wstring toast = {});  // after it was changed on disk
    void show_settings();
    void go_back();
    void go_forward();
    [[nodiscard]] View* view() const { return static_cast<View*>(ui.view()); }

    // ---- Work
    void start(JobPlan plan);
    [[nodiscard]] Job* job() const { return job_.get(); }
    void extract_to(std::vector<std::uint32_t> which, std::wstring strip_prefix,
                    std::wstring what);  // asks where
    void extract_into(std::vector<std::uint32_t> which, std::wstring strip_prefix, fs::path destination,
                      std::wstring what);
    void test_archive();
    // Into the folder on screen, or the one given.
    void add_to_archive(std::vector<fs::path> paths, std::optional<std::wstring> into = {});
    void delete_from_archive(std::vector<std::wstring> paths);
    // Extracts one file to a private temporary folder and opens it with whatever Windows uses for it.
    void open_entry(NodeId node);
    void drag_out(std::vector<NodeId> nodes);

    std::unique_ptr<Draft> draft;
    std::shared_ptr<Session> session;

    // ---- New versions of Furl
    void set_updates(std::unique_ptr<Updates> updates);
    [[nodiscard]] const Updates* updates() const { return updates_.get(); }  // null in most tests
    [[nodiscard]] UpdateStatus update_status() const {
        return updates_ ? updates_->status() : UpdateStatus{};
    }
    // Whether there is a new version to be had. The newest version in the status says nothing about that:
    // it may be there without a valid signature.
    [[nodiscard]] bool update_offered() const { return update_offered_; }
    // Why the last try did not work, in one sentence. Empty when it did, or when there was none.
    [[nodiscard]] std::wstring update_failure() const;
    void updates_changed();    // the status is another one, or a job has started or ended
    void look_for_updates();   // in a few seconds, if it is time to do so
    void check_for_updates();  // now
    void show_update();
    void update_now();  // downloads if necessary, and then installs without asking again
    void cancel_update();
    [[nodiscard]] bool updating() const { return updating_; }

    // ---- Command line and window
    void run_command_line(std::vector<std::wstring> arguments);
    void add_paths_late(std::vector<fs::path> paths);  // more files from the same Explorer selection
    [[nodiscard]] bool may_close();                    // false when it asked first
    void ask_to_stop();                                // before a long job is thrown away
    bool drag_over(std::vector<fs::path> paths);       // false when they cannot be dropped here
    void drag_move(Point p);
    void drag_leave();
    void drop(std::vector<fs::path> paths);
    [[nodiscard]] bool accepts_drop() const;

    // ---- Messages
    void show_error(const Error& error, std::wstring title = {});

    // Explorer started us for one task; finishing it closes the window.
    bool one_task = false;

    // For screenshots and tests.
    void put_view(std::unique_ptr<View> view);
    void set_dragging(bool on, std::vector<fs::path> paths);

  private:
    enum class Then : std::uint8_t { browse, extract_ask, extract_here, test };

    bool accelerator(const KeyEvent& e);
    void load(fs::path path, std::wstring password, Then then, std::wstring toast);
    void loaded(const fs::path& path, const std::wstring& password, std::shared_ptr<ArchiveModel> model,
                Then then, const std::wstring& toast);
    void load_failed(const Error& error, const fs::path& path, Then then);
    void remember(const ArchiveModel& model);
    void change_archive(JobPlan plan, std::wstring toast);
    void show_job_view();
    void close_question();  // the one about the running job, if it is still open
    void job_done(Result<Stats> result);
    [[nodiscard]] fs::path temporary_folder();  // a fresh one every time
    void paint_drag_outline(Canvas& c);

    fs::path settings_file_;
    Theme theme_;
    bool system_dark_ = true, system_contrast_ = false;
    TitleBar* title_bar_ = nullptr;
    LatestWorker opener_, saver_;
    Widget load_timer_, job_timer_, update_timer_;  // only owners of timers
    std::unique_ptr<Job> job_;
    std::unique_ptr<JobView> waiting_view_;  // of a quiet job that has not taken long enough to be shown
    JobView* job_view_ = nullptr;
    Overlay* shield_ = nullptr;  // keeps hands off while a quiet job runs
    unsigned question_ = 0;      // widget id: the dialog may be long gone
    unsigned temporary_count_ = 0, save_order_ = 0;
    bool dragging_ = false, dragging_out_ = false, closing_after_job_ = false;
    Fade drag_in_;
    std::unique_ptr<Updates> updates_;
    bool update_offered_ = false;
    bool updating_ = false;        // from "Update now" until it is installed, cancelled or has failed
    std::wstring update_trouble_;  // what kept us from installing, although the installer is ready
};

}  // namespace furl::app
