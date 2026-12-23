// Everything the app needs from the outside: a clock, frames, timers, and Windows itself. The real window
// implements all of it; screenshots and tests implement what they need and inherit harmless defaults.
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app/base/geom.hpp"
#include "app/base/win.hpp"
#include "app/shell/explorer.hpp"

namespace furl::app {

namespace fs = std::filesystem;

enum class TaskbarState : std::uint8_t { none, busy, normal, paused, error };

// A drag of archive entries out of the window. Paths exist only after `extract` ran, at the moment of the
// drop.
struct DragOut {
    std::vector<std::wstring> names;                   // what to hand over, relative to that folder
    std::function<std::optional<fs::path>()> extract;  // returns the folder that now holds them
};

class Host {
  public:
    virtual ~Host() = default;

    // ---- Frames and time
    [[nodiscard]] virtual double now() const = 0;     // seconds, monotonic
    virtual void invalidate() = 0;                    // draw a frame soon
    virtual void wake_at(double when) = 0;            // call Ui::on_wake() then; infinity cancels
    virtual void post(std::function<void()> fn) = 0;  // run on the UI thread; callable from any thread

    // ---- Input
    virtual void capture_mouse(bool) {}
    virtual void caret_at(const Rect&) {}  // where an input method should show its window
    [[nodiscard]] virtual double blink_seconds() const { return 0.53; }
    [[nodiscard]] virtual std::wstring clipboard() { return {}; }
    virtual void set_clipboard(std::wstring_view) {}

    // ---- Window
    [[nodiscard]] virtual HWND window() const { return nullptr; }
    virtual void set_title(std::wstring_view) {}
    virtual void theme_changed(bool dark) { (void)dark; }
    enum class Command : std::uint8_t { minimize, maximize_or_restore, close };
    virtual void window_command(Command) {}  // what the caption buttons do
    virtual void close_window() {}           // no questions asked
    virtual void attention() {}              // flash until the window comes forward
    [[nodiscard]] virtual bool in_foreground() const { return true; }
    virtual void taskbar(TaskbarState, double) {}

    // ---- Pickers. Empty when cancelled.
    [[nodiscard]] virtual std::vector<fs::path> pick_files() { return {}; }
    [[nodiscard]] virtual std::vector<fs::path> pick_folders() { return {}; }
    [[nodiscard]] virtual fs::path pick_folder(std::wstring_view, const fs::path&) { return {}; }
    [[nodiscard]] virtual fs::path pick_archive() { return {}; }

    // ---- Explorer
    virtual void reveal(const fs::path&) {}
    virtual void document_opened(const fs::path&) {}  // for the taskbar's jump list
    virtual bool open_file(const fs::path&) { return false; }
    virtual void open_page(const std::wstring&) {}  // in the browser
    // Several windows of Furl know nothing of each other, except whether one is in the middle of a job.
    virtual void set_busy(bool) {}
    [[nodiscard]] virtual bool others_busy() const { return false; }
    virtual void drag_out(DragOut) {}
    // Keeps the window alive and painting until `done()` says so. Only for callers that must not return
    // earlier.
    virtual void run_until(const std::function<bool()>& done) { (void)done; }
    [[nodiscard]] virtual bool explorer_on(const ExplorerRecord& record) const { return !record.empty(); }
    virtual bool set_explorer(const ExplorerWish&, ExplorerState&) { return false; }
};

}  // namespace furl::app
