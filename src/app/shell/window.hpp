// The one real window: custom frame, input, frames on demand, and everything Host promises.
#pragma once

#include <deque>
#include <mutex>

#include "app/core/app.hpp"
#include "app/gfx/device.hpp"
#include "app/shell/drag_drop.hpp"

namespace furl::app {

class Accessibility;

class Window final : public Host {
  public:
    struct Options {
        bool software = false;    // draw with WARP
        bool test = false;        // off screen, never activated, no taskbar button
        bool force_mica = false;  // tests: even when transparency effects are off
        std::filesystem::path settings;
        // Makes what looks for new versions of Furl. Without it nobody does: tests stay off the network.
        std::function<std::unique_ptr<Updates>(std::function<void()> changed)> updates{};
    };
    explicit Window(Options options);
    ~Window() override;
    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;

    [[nodiscard]] bool create(HINSTANCE instance);  // still hidden: give the app something to show first
    void show(int how);                             // where it was last time, or in the middle
    int run();
    [[nodiscard]] App& app() { return *app_; }
    [[nodiscard]] HWND handle() const { return hwnd_; }
    void pump();  // handles what is queued, without waiting

    [[nodiscard]] unsigned files_arrived() const { return files_arrived_; }  // messages from other instances

    // ---- Tests
    void lose_device();  // as if the driver had crashed
    [[nodiscard]] std::uint64_t frames() const { return frames_; }
    [[nodiscard]] unsigned device_generation() const { return gfx_.generation(); }
    [[nodiscard]] double last_frame_seconds() const { return last_frame_seconds_; }
    [[nodiscard]] Gfx& gfx() { return gfx_; }
    [[nodiscard]] TextEngine& text() { return text_; }

    // ---- Host
    [[nodiscard]] double now() const override;
    void invalidate() override;
    void wake_at(double when) override;
    void post(std::function<void()> fn) override;
    void capture_mouse(bool on) override;
    void caret_at(const Rect& r) override { caret_ = r; }
    [[nodiscard]] double blink_seconds() const override;
    [[nodiscard]] std::wstring clipboard() override;
    void set_clipboard(std::wstring_view text) override;
    [[nodiscard]] HWND window() const override { return hwnd_; }
    void set_title(std::wstring_view title) override;
    void theme_changed(bool dark) override;
    void close_window() override;
    void window_command(Command command) override;
    void attention() override;
    [[nodiscard]] bool in_foreground() const override { return GetForegroundWindow() == hwnd_; }
    void taskbar(TaskbarState state, double value) override;
    [[nodiscard]] std::vector<fs::path> pick_files() override;
    [[nodiscard]] std::vector<fs::path> pick_folders() override;
    [[nodiscard]] fs::path pick_folder(std::wstring_view title, const fs::path& start) override;
    [[nodiscard]] fs::path pick_archive() override;
    void reveal(const fs::path& path) override;
    void document_opened(const fs::path& path) override;
    bool open_file(const fs::path& path) override;
    void open_page(const std::wstring& page) override;
    void set_busy(bool on) override;
    [[nodiscard]] bool others_busy() const override;
    void drag_out(DragOut drag) override;
    void run_until(const std::function<bool()>& done) override;
    [[nodiscard]] bool explorer_on(const ExplorerRecord& record) const override;
    bool set_explorer(const ExplorerWish& wish, ExplorerState& state) override;

    static constexpr const wchar_t* kClass = L"FurlWindow";
    [[nodiscard]] const wchar_t* busy_mark() const {
        return options_.test ? L"FurlTestIsBusy" : L"FurlIsBusy";
    }

  private:
    static LRESULT CALLBACK procedure(HWND hwnd, UINT message, WPARAM w, LPARAM l) noexcept;
    LRESULT handle_message(UINT message, WPARAM w, LPARAM l);
    std::optional<LRESULT> frame_message(UINT message, WPARAM w, LPARAM l);  // title bar and borders
    std::optional<LRESULT> input_message(UINT message, WPARAM w, LPARAM l);
    LRESULT hit_test(LPARAM l) const;
    void system_menu(POINT screen);
    void render();
    void apply_backdrop();
    void read_system_settings();
    void read_refresh_rate();
    void save_place();
    void run_posted();
    [[nodiscard]] Point to_dips(LPARAM client) const;
    [[nodiscard]] Point screen_to_dips(LPARAM screen) const;
    [[nodiscard]] Size client_dips() const;
    [[nodiscard]] int px(float dips) const { return static_cast<int>(std::lround(dips * scale_)); }

    Options options_;
    HWND hwnd_ = nullptr;
    Gfx gfx_;
    TextEngine text_;
    WindowSurface surface_;
    std::unique_ptr<App> app_;
    float scale_ = 1;
    DWORD refresh_rate_ = 60;
    bool mica_ = false, painting_ = false, tracking_ = false, tracking_nc_ = false, sizing_ = false;
    int clicks_ = 1, failures_ = 0;
    unsigned files_arrived_ = 0;
    DWORD click_time_ = 0;
    POINT click_at_{};
    double wake_ = 0;
    LONGLONG frequency_ = 1;
    std::uint64_t frames_ = 0;
    double last_frame_seconds_ = 0;
    Rect caret_{};
    POINT pan_{};
    std::atomic<HWND> post_to_ = nullptr;  // hwnd_ for other threads
    std::mutex posted_mutex_;
    std::deque<std::function<void()>> posted_;
    ComPtr<ITaskbarList3> taskbar_;
    ComPtr<DropTarget> drop_target_;
    std::unique_ptr<Accessibility> accessibility_;
};

[[nodiscard]] Mods current_mods();

}  // namespace furl::app
