#include "app/shell/window.hpp"

#include <format>
#include <limits>

#include "app/res/resource.h"
#include "app/shell/accessibility.hpp"
#include "app/shell/platform.hpp"
#include "app/ui/controls.hpp"
#include "app/views/title_bar.hpp"

namespace furl::app {
namespace {

constexpr UINT kPosted = WM_APP + 1;
constexpr UINT_PTR kWakeTimer = 1;
constexpr float kMinWidth = 760, kMinHeight = 520, kDefaultWidth = 1080, kDefaultHeight = 720;
constexpr float kResizeBand = 6;  // along the top edge, where the client area reaches the border

int metric(int index, UINT dpi) {
    return GetSystemMetricsForDpi(index, dpi);
}
int border(UINT dpi) {
    return metric(SM_CXSIZEFRAME, dpi) + metric(SM_CXPADDEDBORDER, dpi);
}

}  // namespace

Mods current_mods() {
    const auto down = [](int vk) { return (GetKeyState(vk) & 0x8000) != 0; };
    return {down(VK_CONTROL), down(VK_SHIFT), down(VK_MENU)};
}

Window::Window(Options options) : options_(std::move(options)), gfx_(options_.software) {
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    frequency_ = f.QuadPart;
}

Window::~Window() {
    if (app_) app_->ui.on_focus = {}, app_->ui.on_structure = {}, app_->ui.on_message = {};
    accessibility_.reset();
    app_.reset();
    if (hwnd_) DestroyWindow(hwnd_);
}

bool Window::create(HINSTANCE instance) {
    if (FAILED(text_.init())) return false;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = &Window::procedure;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kClass;
    LoadIconMetric(instance, MAKEINTRESOURCEW(IDI_APP), LIM_LARGE, &wc.hIcon);
    LoadIconMetric(instance, MAKEINTRESOURCEW(IDI_APP), LIM_SMALL, &wc.hIconSm);
    RegisterClassExW(&wc);

    const DWORD ex = WS_EX_NOREDIRECTIONBITMAP |
                     (options_.test ? WS_EX_NOACTIVATE | (options_.force_mica ? 0u : WS_EX_TOOLWINDOW) : 0u);
    const int away = options_.test ? -20000 : CW_USEDEFAULT;
    CreateWindowExW(ex, kClass, L"Furl", WS_OVERLAPPEDWINDOW, away, options_.test ? -20000 : 0, 1080, 720,
                    nullptr, nullptr, instance, this);
    if (!hwnd_) return false;
    scale_ = static_cast<float>(GetDpiForWindow(hwnd_)) / 96.f;

    app_ = std::make_unique<App>(*this, text_, Settings::load(options_.settings), options_.settings);
    read_system_settings();
    apply_backdrop();
    if (options_.updates)
        app_->set_updates(options_.updates([this] { post([this] { app_->updates_changed(); }); }));

    DropTarget::Calls calls;
    calls.enter = [this](std::vector<fs::path> files) { return app_->drag_over(std::move(files)); };
    calls.over = [this](POINT p) {
        ScreenToClient(hwnd_, &p);
        app_->drag_move({static_cast<float>(p.x) / scale_, static_cast<float>(p.y) / scale_});
    };
    calls.leave = [this] { app_->drag_leave(); };
    // The source waits until the drop returns; do the work after that.
    calls.drop = [this](std::vector<fs::path> files) {
        post([this, files = std::move(files)] { app_->drop(files); });
    };
    drop_target_.Attach(new DropTarget(hwnd_, std::move(calls)));
    RegisterDragDrop(hwnd_, drop_target_.Get());
    return true;
}

int Window::run() {
    MSG m{};
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    return static_cast<int>(m.wParam);
}

void Window::pump() {
    MSG m{};
    // A running animation always has the next frame waiting, so do not hope for an empty queue.
    for (int i = 0; i < 50 && PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE); ++i) {
        if (m.message == WM_QUIT) return PostQuitMessage(static_cast<int>(m.wParam));
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
}

void Window::run_until(const std::function<bool()>& done) {
    MSG m{};
    while (hwnd_ && !done()) {
        if (GetMessageW(&m, nullptr, 0, 0) <= 0) return PostQuitMessage(static_cast<int>(m.wParam));
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
}

// ---------------------------------------------------------------------------------------------
// Place on screen
// ---------------------------------------------------------------------------------------------

void Window::show(int how) {
    const auto& saved = app_->settings.window;
    const UINT dpi = GetDpiForWindow(hwnd_);
    RECT want{};
    if (options_.test) {
        want = {-20000, -20000, -20000 + px(kDefaultWidth), -20000 + px(kDefaultHeight)};
    } else if (saved.w > 0) {
        want = {saved.x, saved.y, saved.x + saved.w, saved.y + saved.h};
    } else {
        // Centred on the monitor Windows picked for us.
        MONITORINFO monitor{};
        monitor.cbSize = sizeof monitor;
        GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &monitor);
        const RECT& work = monitor.rcWork;
        const int w = std::min<int>(px(kDefaultWidth) + 2 * border(dpi), work.right - work.left);
        const int h = std::min<int>(px(kDefaultHeight) + border(dpi), work.bottom - work.top);
        want.left = work.left + (work.right - work.left - w) / 2;
        want.top = work.top + (work.bottom - work.top - h) / 2;
        want.right = want.left + w, want.bottom = want.top + h;
    }
    if (!options_.test) {
        // The monitor may be gone or smaller by now: keep the title bar where a mouse can reach it.
        MONITORINFO monitor{};
        monitor.cbSize = sizeof monitor;
        GetMonitorInfoW(MonitorFromRect(&want, MONITOR_DEFAULTTONEAREST), &monitor);
        const RECT& work = monitor.rcWork;
        const int w = want.right - want.left, h = want.bottom - want.top;
        want.left = std::clamp(want.left, work.left - w + px(200), work.right - px(200));
        want.top = std::clamp(want.top, work.top, std::max(work.top, work.bottom - px(120)));
        // Not exactly on top of another window of ours.
        for (HWND other = nullptr; (other = FindWindowExW(nullptr, other, kClass, nullptr)) != nullptr;) {
            RECT r{};
            if (other == hwnd_ || !IsWindowVisible(other) || !GetWindowRect(other, &r)) continue;
            if (std::abs(r.left - want.left) < 8 && std::abs(r.top - want.top) < 8)
                want.left += px(28), want.top += px(28);
        }
        want.right = want.left + w, want.bottom = want.top + h;
    }
    // Twice: when the first move crosses to a monitor with another scale, Windows resizes the window on the
    // way.
    for (int i = 0; i < 2; ++i) {
        SetWindowPos(hwnd_, nullptr, want.left, want.top, want.right - want.left, want.bottom - want.top,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
    scale_ = static_cast<float>(GetDpiForWindow(hwnd_)) / 96.f;
    app_->ui.resize(client_dips(), scale_);
    read_refresh_rate();
    if (options_.test) {
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        return;
    }
    if (saved.maximized && (how == SW_SHOWNORMAL || how == SW_SHOWDEFAULT)) how = SW_SHOWMAXIMIZED;
    // Have a first frame ready before the window appears.
    if (how != SW_SHOWMAXIMIZED) render();
    ShowWindow(hwnd_, how);
}

void Window::save_place() {
    if (options_.test) return;
    WINDOWPLACEMENT place{};
    place.length = sizeof place;
    if (!GetWindowPlacement(hwnd_, &place)) return;
    // rcNormalPosition is relative to the work area; the difference matters with a taskbar on the left or
    // top.
    MONITORINFO monitor{};
    monitor.cbSize = sizeof monitor;
    GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &monitor);
    const int dx = monitor.rcWork.left - monitor.rcMonitor.left,
              dy = monitor.rcWork.top - monitor.rcMonitor.top;
    const RECT& r = place.rcNormalPosition;
    app_->settings.window = {static_cast<int>(r.left) + dx, static_cast<int>(r.top) + dy,
                             static_cast<int>(r.right - r.left), static_cast<int>(r.bottom - r.top),
                             IsZoomed(hwnd_) != FALSE};
    app_->flush_settings();
}

// ---------------------------------------------------------------------------------------------
// Frames
// ---------------------------------------------------------------------------------------------

double Window::now() const {
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart) / static_cast<double>(frequency_);
}

void Window::invalidate() {
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

Size Window::client_dips() const {
    RECT r{};
    GetClientRect(hwnd_, &r);
    return {static_cast<float>(r.right) / scale_, static_cast<float>(r.bottom) / scale_};
}

void Window::render() {
    if (painting_ || !app_ || IsIconic(hwnd_)) return;
    painting_ = true;
    const Defer finished([this] { painting_ = false; });
    RECT client{};
    GetClientRect(hwnd_, &client);
    if (client.right <= 0 || client.bottom <= 0) return;

    HRESULT hr = gfx_.ensure();
    if (SUCCEEDED(hr))
        hr = surface_.prepare(gfx_, hwnd_, static_cast<UINT>(client.right), static_cast<UINT>(client.bottom));
    if (SUCCEEDED(hr)) {
        if (!sizing_) surface_.wait();
        const double started = now();
        auto* dc = gfx_.dc();
        dc->SetTarget(surface_.target());
        dc->SetDpi(96 * scale_, 96 * scale_);
        dc->BeginDraw();
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        Canvas canvas(gfx_, text_, app_->theme(), scale_, started);
        // Over Mica the background colour is only a tint.
        dc->Clear(canvas[Tok::bg].alpha(mica_ ? 0.78f : 1.f).d2d());
        app_->ui.paint(canvas);
        hr = dc->EndDraw();
        last_frame_seconds_ = now() - started;
        // While a job runs every core is wanted elsewhere: half the rate of a fast monitor is smooth enough.
        const UINT interval = sizing_ ? 0 : app_->job() && refresh_rate_ >= 110 ? 2 : 1;
        const HRESULT shown = surface_.present(gfx_, interval);
        if (SUCCEEDED(hr)) hr = shown;
        ++frames_;
        if (canvas.frame_wanted()) invalidate();
    }
    if (SUCCEEDED(hr)) {
        failures_ = 0;
    } else {
        // Usually the device is gone (driver update, crash, another graphics card). Start over; if that keeps
        // failing, wait for the next reason to draw instead of spinning.
        surface_.reset();
        gfx_.drop();
        if (++failures_ < 5) invalidate();
    }
}

void Window::lose_device() {
    surface_.reset();
    gfx_.drop();
    invalidate();
}

void Window::apply_backdrop() {
    const BOOL dark = app_->theme().dark;
    DwmSetWindowAttribute(hwnd_, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof dark);
    // Mica needs Windows 11 22H2, transparency effects, and no high contrast theme. Otherwise the plain
    // colour.
    const bool wanted = options_.force_mica || (system_transparency() && !system_high_contrast());
    const DWM_SYSTEMBACKDROP_TYPE type = wanted ? DWMSBT_MAINWINDOW : DWMSBT_NONE;
    const HRESULT hr = DwmSetWindowAttribute(hwnd_, DWMWA_SYSTEMBACKDROP_TYPE, &type, sizeof type);
    mica_ = wanted && SUCCEEDED(hr);
    // One pixel keeps the shadow and the border line. Extending the frame further is not needed for Mica,
    // which lies behind the whole window anyway, and would bring up Windows' own caption buttons under ours.
    constexpr MARGINS margins{0, 0, 1, 0};
    DwmExtendFrameIntoClientArea(hwnd_, &margins);
    invalidate();
}

void Window::theme_changed(bool dark) {
    const BOOL value = dark;
    if (hwnd_) DwmSetWindowAttribute(hwnd_, DWMWA_USE_IMMERSIVE_DARK_MODE, &value, sizeof value);
}

void Window::read_refresh_rate() {
    MONITORINFOEXW monitor{};
    monitor.cbSize = sizeof monitor;
    DEVMODEW mode{};
    mode.dmSize = sizeof mode;
    if (GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &monitor) &&
        EnumDisplaySettingsW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &mode))
        refresh_rate_ = std::max<DWORD>(mode.dmDisplayFrequency, 30);
}

void Window::read_system_settings() {
    Motion::enabled = system_animations();
    app_->system_theme(system_uses_dark(), system_high_contrast());
}

// ---------------------------------------------------------------------------------------------
// Messages
// ---------------------------------------------------------------------------------------------

LRESULT CALLBACK Window::procedure(HWND hwnd, UINT message, WPARAM w, LPARAM l) noexcept {
    auto* self = reinterpret_cast<Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        self = static_cast<Window*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
        self->post_to_ = hwnd;
    }
    if (!self) return DefWindowProcW(hwnd, message, w, l);
    try {
        return self->handle_message(message, w, l);
    } catch (...) {
        // Out of memory in the middle of something: drop this message rather than the program.
        return DefWindowProcW(hwnd, message, w, l);
    }
}

LRESULT Window::handle_message(UINT message, WPARAM w, LPARAM l) {
    if (const auto done = frame_message(message, w, l)) return *done;
    if (app_)
        if (const auto done = input_message(message, w, l)) return *done;
    switch (message) {
        case WM_PAINT:
            ValidateRect(hwnd_, nullptr);
            render();
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_SIZE:
            if (!app_ || w == SIZE_MINIMIZED) return 0;
            if (auto* bar = dynamic_cast<TitleBar*>(app_->ui.frame()))
                bar->set_maximized(w == SIZE_MAXIMIZED);
            app_->ui.resize(client_dips(), scale_);
            render();  // in step with the frame, not a message later
            return 0;
        case WM_ENTERSIZEMOVE:
            sizing_ = true;
            return 0;
        case WM_EXITSIZEMOVE:
            sizing_ = false;
            read_refresh_rate();
            invalidate();
            return 0;
        case WM_DPICHANGED: {
            scale_ = static_cast<float>(LOWORD(w)) / 96.f;
            const auto* r = reinterpret_cast<const RECT*>(l);
            SetWindowPos(hwnd_, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            if (app_) app_->ui.resize(client_dips(), scale_);
            invalidate();
            return 0;
        }
        case WM_ACTIVATE:
            if (app_) app_->ui.window_active(LOWORD(w) != WA_INACTIVE);
            break;  // Windows gives us the keyboard in its default handling
        case WM_SETTINGCHANGE:
        case WM_THEMECHANGED:
        case WM_SYSCOLORCHANGE:
            if (app_) read_system_settings(), apply_backdrop();
            return 0;
        case WM_DISPLAYCHANGE:
            read_refresh_rate(), invalidate();
            return 0;
        case WM_TIMER:
            if (w != kWakeTimer) break;
            KillTimer(hwnd_, kWakeTimer);
            wake_ = 0;
            app_->ui.on_wake();
            return 0;
        case kPosted:
            run_posted();
            return 0;
        case WM_COPYDATA: {
            // Another instance, started by Explorer for the next file of the same selection.
            const auto* data = reinterpret_cast<const COPYDATASTRUCT*>(l);
            if (!app_ || data->dwData != 1 || !data->lpData || data->cbData > 1 << 20) return FALSE;
            const std::wstring_view text(static_cast<const wchar_t*>(data->lpData),
                                         data->cbData / sizeof(wchar_t));
            std::vector<fs::path> paths;
            for (std::size_t at = 0; at < text.size();) {
                const auto end = std::min(text.find(L'\n', at), text.size());
                if (end > at) paths.emplace_back(text.substr(at, end - at));
                at = end + 1;
            }
            app_->add_paths_late(std::move(paths));
            ++files_arrived_;
            return TRUE;
        }
        case WM_GETOBJECT:
            if (static_cast<long>(l) == UiaRootObjectId && app_) {
                if (!accessibility_) {
                    // Somebody is listening: from now on tell them what happens.
                    accessibility_ = std::make_unique<Accessibility>(hwnd_, app_->ui);
                    app_->ui.on_focus = [this] { accessibility_->focus_moved(); };
                    app_->ui.on_structure = [this] { accessibility_->view_changed(); };
                    app_->ui.on_message = [this](const std::wstring& text) {
                        accessibility_->announce(text);
                    };
                }
                return accessibility_->root(w, l);
            }
            break;
        case WM_CLOSE:
            if (app_ && !app_->may_close()) return 0;
            close_window();
            return 0;
        case WM_QUERYENDSESSION:
            // Windows itself may end. An installer that wants to replace the program has to wait for the job.
            return !((l & ENDSESSION_CLOSEAPP) && app_ && app_->job());
        case WM_ENDSESSION:
            if (w && (l & ENDSESSION_CLOSEAPP)) {
                close_window();  // saves as well
            } else if (w && app_) {
                save_place();
            }
            return 0;
        case WM_DESTROY:
            RevokeDragDrop(hwnd_);
            if (accessibility_) accessibility_->disconnect();
            surface_.reset();
            post_to_ = nullptr;
            PostQuitMessage(0);
            return 0;
        case WM_NCDESTROY: {
            // The very last message.
            const HWND gone = std::exchange(hwnd_, nullptr);
            SetWindowLongPtrW(gone, GWLP_USERDATA, 0);
            return DefWindowProcW(gone, message, w, l);
        }
        default:
            break;
    }
    return DefWindowProcW(hwnd_, message, w, l);
}

// ---------------------------------------------------------------------------------------------
// Frame: our own title bar, everything else the way Windows does it
// ---------------------------------------------------------------------------------------------

LRESULT Window::hit_test(LPARAM l) const {
    // The invisible borders left, right and below are still Windows' own.
    const LRESULT standard = DefWindowProcW(hwnd_, WM_NCHITTEST, 0, l);
    if (standard != HTCLIENT || !app_) return standard;
    const Point p = screen_to_dips(l);
    const Size size = client_dips();
    if (!IsZoomed(hwnd_) && p.y < kResizeBand) {
        if (p.x < 12) return HTTOPLEFT;
        if (p.x > size.w - 12) return HTTOPRIGHT;
        return HTTOP;
    }
    const auto* bar = dynamic_cast<const TitleBar*>(app_->ui.frame());
    switch (bar ? bar->part_at(p) : CaptionPart::none) {
        case CaptionPart::caption:
            return HTCAPTION;
        case CaptionPart::icon:
            return HTSYSMENU;
        case CaptionPart::minimize:
            return HTMINBUTTON;
        case CaptionPart::maximize:
            return HTMAXBUTTON;  // this is what brings up the snap layouts
        case CaptionPart::close:
            return HTCLOSE;
        case CaptionPart::none:
            break;
    }
    return HTCLIENT;
}

void Window::system_menu(POINT screen) {
    const HMENU menu = GetSystemMenu(hwnd_, FALSE);
    if (!menu) return;
    const bool zoomed = IsZoomed(hwnd_) != FALSE;
    const auto set = [&](UINT id, bool on) {
        EnableMenuItem(menu, id, MF_BYCOMMAND | (on ? MF_ENABLED : MF_GRAYED));
    };
    set(SC_RESTORE, zoomed), set(SC_MOVE, !zoomed), set(SC_SIZE, !zoomed), set(SC_MAXIMIZE, !zoomed),
        set(SC_MINIMIZE, true);
    SetMenuDefaultItem(menu, zoomed ? SC_RESTORE : SC_MAXIMIZE, FALSE);
    const int command =
        TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screen.x, screen.y, 0, hwnd_, nullptr);
    if (command) PostMessageW(hwnd_, WM_SYSCOMMAND, static_cast<WPARAM>(command), 0);
}

std::optional<LRESULT> Window::frame_message(UINT message, WPARAM w, LPARAM l) {
    const bool on_button = w == HTMINBUTTON || w == HTMAXBUTTON || w == HTCLOSE;
    switch (message) {
        case WM_NCCALCSIZE: {
            if (!w) return std::nullopt;
            auto& r = reinterpret_cast<NCCALCSIZE_PARAMS*>(l)->rgrc[0];
            const LONG top = r.top;
            const LRESULT result = DefWindowProcW(hwnd_, message, w, l);
            if (result != 0) return result;
            r.top = top;
            if (IsZoomed(hwnd_)) {
                // A maximised window hangs over the screen by its border.
                r.top += border(GetDpiForWindow(hwnd_));
                // Leave one pixel so that an auto-hiding taskbar can still be called up.
                for (const UINT edge : {ABE_BOTTOM, ABE_TOP, ABE_LEFT, ABE_RIGHT}) {
                    MONITORINFO monitor{};
                    monitor.cbSize = sizeof monitor;
                    GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &monitor);
                    APPBARDATA bar{};
                    bar.cbSize = sizeof bar;
                    bar.uEdge = edge, bar.rc = monitor.rcMonitor;
                    if (!SHAppBarMessage(ABM_GETAUTOHIDEBAREX, &bar)) continue;
                    if (edge == ABE_BOTTOM) r.bottom -= 1;
                    if (edge == ABE_TOP) r.top += 1;
                    if (edge == ABE_LEFT) r.left += 1;
                    if (edge == ABE_RIGHT) r.right -= 1;
                }
            }
            return 0;
        }
        case WM_NCHITTEST:
            return hit_test(l);
        case WM_GETMINMAXINFO: {
            const UINT dpi = hwnd_ ? GetDpiForWindow(hwnd_) : 96;
            const float s = static_cast<float>(dpi) / 96.f;
            auto* info = reinterpret_cast<MINMAXINFO*>(l);
            info->ptMinTrackSize = {static_cast<LONG>(std::lround(kMinWidth * s)) + 2 * border(dpi),
                                    static_cast<LONG>(std::lround(kMinHeight * s)) + border(dpi)};
            return 0;
        }
        case WM_NCMOUSEMOVE:
            if (!app_) return std::nullopt;
            if (!tracking_nc_) {
                TRACKMOUSEEVENT track{sizeof track, TME_LEAVE | TME_NONCLIENT, hwnd_, 0};
                tracking_nc_ = TrackMouseEvent(&track) != FALSE;
            }
            app_->ui.mouse_move({.at = screen_to_dips(l), .mods = current_mods()});
            return std::nullopt;
        case WM_NCMOUSELEAVE:
            tracking_nc_ = false;
            if (app_ && !tracking_) app_->ui.mouse_leave();
            return std::nullopt;
        case WM_NCLBUTTONDOWN:
        case WM_NCLBUTTONDBLCLK:
            if (!on_button || !app_) {
                if (app_) app_->ui.close_menus();
                return std::nullopt;
            }
            app_->ui.mouse_down({.at = screen_to_dips(l), .mods = current_mods()});
            return 0;
        case WM_NCLBUTTONUP:
            return on_button ? std::optional<LRESULT>(0) : std::nullopt;
        case WM_NCRBUTTONUP:
            if (w != HTCAPTION && w != HTSYSMENU) return std::nullopt;
            system_menu({GET_X_LPARAM(l), GET_Y_LPARAM(l)});
            return 0;
        case WM_SYSCOMMAND:
            // Tapping Alt would put the window into menu mode, with no menu to show for it.
            if ((w & 0xFFF0) == SC_KEYMENU && l == 0) return 0;
            return std::nullopt;
        default:
            return std::nullopt;
    }
}

// ---------------------------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------------------------

Point Window::to_dips(LPARAM client) const {
    return {static_cast<float>(GET_X_LPARAM(client)) / scale_,
            static_cast<float>(GET_Y_LPARAM(client)) / scale_};
}

Point Window::screen_to_dips(LPARAM screen) const {
    POINT p{GET_X_LPARAM(screen), GET_Y_LPARAM(screen)};
    ScreenToClient(hwnd_, &p);
    return {static_cast<float>(p.x) / scale_, static_cast<float>(p.y) / scale_};
}

std::optional<LRESULT> Window::input_message(UINT message, WPARAM w, LPARAM l) {
    auto& ui = app_->ui;
    switch (message) {
        case WM_MOUSEMOVE:
            if (!tracking_) {
                TRACKMOUSEEVENT track{sizeof track, TME_LEAVE, hwnd_, 0};
                tracking_ = TrackMouseEvent(&track) != FALSE;
            }
            ui.mouse_move({.at = to_dips(l), .mods = current_mods()});
            return 0;
        case WM_MOUSELEAVE:
            tracking_ = false;
            ui.mouse_leave();
            return 0;
        case WM_LBUTTONDOWN: {
            const auto time = static_cast<DWORD>(GetMessageTime());
            const POINT at{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            const bool again = time - click_time_ <= GetDoubleClickTime() &&
                               std::abs(at.x - click_at_.x) <= GetSystemMetrics(SM_CXDOUBLECLK) / 2 &&
                               std::abs(at.y - click_at_.y) <= GetSystemMetrics(SM_CYDOUBLECLK) / 2;
            clicks_ = again ? clicks_ + 1 : 1;
            click_time_ = time, click_at_ = at;
            ui.mouse_down({.at = to_dips(l), .mods = current_mods(), .clicks = clicks_});
            return 0;
        }
        case WM_LBUTTONUP:
            ui.mouse_up({.at = to_dips(l), .mods = current_mods()});
            return 0;
        case WM_RBUTTONDOWN:
            ui.mouse_down({.at = to_dips(l), .mods = current_mods(), .right = true});
            return 0;
        case WM_RBUTTONUP:
            ui.mouse_up({.at = to_dips(l), .mods = current_mods(), .right = true});
            return 0;
        case WM_XBUTTONUP:
            if (GET_XBUTTON_WPARAM(w) == XBUTTON1) {
                auto* view = app_->view();
                if (!ui.modal() && view && !view->shortcut({.vk = VK_LEFT, .mods = {.alt = true}}))
                    app_->go_back();
            } else {
                app_->go_forward();
            }
            return TRUE;
        case WM_CAPTURECHANGED:
            if (reinterpret_cast<HWND>(l) != hwnd_) ui.mouse_capture_lost();
            return 0;
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL: {
            const int delta = GET_WHEEL_DELTA_WPARAM(w);
            UINT lines = 3;
            SystemParametersInfoW(
                message == WM_MOUSEWHEEL ? SPI_GETWHEELSCROLLLINES : SPI_GETWHEELSCROLLCHARS, 0, &lines, 0);
            const float page = ui.size().h * 0.8f;
            const float step = lines == WHEEL_PAGESCROLL ? page : static_cast<float>(lines) * 32;
            const float by = static_cast<float>(delta) / WHEEL_DELTA * step;
            WheelEvent e{
                .at = screen_to_dips(l), .precise = delta % WHEEL_DELTA != 0, .mods = current_mods()};
            if (message == WM_MOUSEWHEEL) {
                e.dy = -by;
            } else {
                e.dx = by;
            }
            ui.wheel(e);
            return 0;
        }
        case WM_GESTURE: {
            GESTUREINFO info{};
            info.cbSize = sizeof info;
            if (!GetGestureInfo(reinterpret_cast<HGESTUREINFO>(l), &info) || info.dwID != GID_PAN)
                return std::nullopt;
            const POINT at{info.ptsLocation.x, info.ptsLocation.y};
            if (!(info.dwFlags & GF_BEGIN)) {
                POINT p = at;
                ScreenToClient(hwnd_, &p);
                ui.wheel({.at = {static_cast<float>(p.x) / scale_, static_cast<float>(p.y) / scale_},
                          .dx = static_cast<float>(pan_.x - at.x) / scale_,
                          .dy = static_cast<float>(pan_.y - at.y) / scale_,
                          .precise = true});
            }
            pan_ = at;
            CloseGestureInfoHandle(reinterpret_cast<HGESTUREINFO>(l));
            return 0;
        }
        case WM_SETCURSOR: {
            if (LOWORD(l) != HTCLIENT) return std::nullopt;
            const wchar_t* shape = IDC_ARROW;
            switch (ui.cursor()) {
                case Cursor::hand:
                    shape = IDC_HAND;
                    break;
                case Cursor::text:
                    shape = IDC_IBEAM;
                    break;
                case Cursor::size_we:
                    shape = IDC_SIZEWE;
                    break;
                case Cursor::arrow:
                    break;
            }
            SetCursor(LoadCursorW(nullptr, shape));
            return TRUE;
        }
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            if (w == VK_PROCESSKEY) return std::nullopt;
            const auto* before = ui.focused();
            const bool typing = before && before->role() == Role::edit;
            const bool used = ui.key_down(
                {.vk = static_cast<int>(w), .mods = current_mods(), .repeat = (l & (1 << 30)) != 0});
            if (used && !typing) {
                // The key did something already; the character it also produces must not end up in a text
                // field that has just received the focus.
                MSG character{};
                PeekMessageW(&character, hwnd_, WM_CHAR, WM_CHAR, PM_REMOVE);
            }
            if (used) return 0;
            return message == WM_SYSKEYDOWN ? std::nullopt : std::optional<LRESULT>(0);
        }
        case WM_CHAR:
            ui.character(static_cast<wchar_t>(w));
            return 0;
        case WM_SYSCHAR:
            return w == VK_SPACE ? std::nullopt : std::optional<LRESULT>(0);  // no beep for Alt+arrow
        case WM_IME_STARTCOMPOSITION:
            if (const HIMC context = ImmGetContext(hwnd_)) {
                COMPOSITIONFORM form{};
                form.dwStyle = CFS_POINT;
                form.ptCurrentPos = {px(caret_.x), px(caret_.y)};
                ImmSetCompositionWindow(context, &form);
                LOGFONTW font{};
                font.lfHeight = -px(13);
                wcscpy_s(font.lfFaceName, L"Segoe UI");
                ImmSetCompositionFontW(context, &font);
                ImmReleaseContext(hwnd_, context);
            }
            return std::nullopt;
        default:
            return std::nullopt;
    }
}

void Window::capture_mouse(bool on) {
    if (on) {
        SetCapture(hwnd_);
    } else if (GetCapture() == hwnd_) {
        ReleaseCapture();
    }
}

double Window::blink_seconds() const {
    const UINT ms = GetCaretBlinkTime();
    return ms == INFINITE || ms == 0 ? 1e6 : ms / 1000.0;
}

// ---------------------------------------------------------------------------------------------
// Timers and posted work
// ---------------------------------------------------------------------------------------------

void Window::wake_at(double when) {
    if (!hwnd_ || when == wake_) return;
    if (when == std::numeric_limits<double>::infinity()) {
        if (wake_ != 0) KillTimer(hwnd_, kWakeTimer), wake_ = 0;
        return;
    }
    wake_ = when;
    const double ms = std::clamp((when - now()) * 1000 + 1, 10.0, 1e8);
    SetTimer(hwnd_, kWakeTimer, static_cast<UINT>(ms), nullptr);
}

void Window::post(std::function<void()> fn) {
    {
        const std::lock_guard lock(posted_mutex_);
        posted_.push_back(std::move(fn));
    }
    if (const HWND hwnd = post_to_) PostMessageW(hwnd, kPosted, 0, 0);
}

void Window::run_posted() {
    // Take only what is there now: work posted by this work comes with a message of its own.
    std::deque<std::function<void()>> batch;
    {
        const std::lock_guard lock(posted_mutex_);
        batch.swap(posted_);
    }
    for (auto& fn : batch) fn();
}

// ---------------------------------------------------------------------------------------------
// The rest of Host
// ---------------------------------------------------------------------------------------------

std::wstring Window::clipboard() {
    return clipboard_text(hwnd_);
}
void Window::set_clipboard(std::wstring_view text) {
    set_clipboard_text(hwnd_, text);
}
void Window::set_title(std::wstring_view title) {
    SetWindowTextW(hwnd_, std::wstring(title).c_str());
}

void Window::close_window() {
    if (!hwnd_) return;
    save_place();
    DestroyWindow(hwnd_);
}

void Window::window_command(Command command) {
    // The way the system menu does it, so that sounds, animations and hooks all work as usual.
    WPARAM code = SC_CLOSE;
    if (command == Command::minimize) code = SC_MINIMIZE;
    if (command == Command::maximize_or_restore) code = IsZoomed(hwnd_) ? SC_RESTORE : SC_MAXIMIZE;
    PostMessageW(hwnd_, WM_SYSCOMMAND, code, 0);
}

void Window::attention() {
    FLASHWINFO info{sizeof info, hwnd_, FLASHW_TRAY | FLASHW_TIMERNOFG, 3, 0};
    FlashWindowEx(&info);
}

void Window::taskbar(TaskbarState state, double value) {
    if (options_.test) return;
    if (!taskbar_ && (state == TaskbarState::none ||
                      FAILED(CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER,
                                              IID_PPV_ARGS(&taskbar_))) ||
                      FAILED(taskbar_->HrInit())))
        return;
    static constexpr std::array flags = {TBPF_NOPROGRESS, TBPF_INDETERMINATE, TBPF_NORMAL, TBPF_PAUSED,
                                         TBPF_ERROR};
    taskbar_->SetProgressState(hwnd_, flags[static_cast<std::size_t>(state)]);
    if (state != TaskbarState::none && state != TaskbarState::busy)
        taskbar_->SetProgressValue(hwnd_, static_cast<ULONGLONG>(std::clamp(value, 0.0, 1.0) * 1000), 1000);
}

std::vector<fs::path> Window::pick_files() {
    return app::pick_files(hwnd_);
}
std::vector<fs::path> Window::pick_folders() {
    return app::pick_folders(hwnd_);
}
fs::path Window::pick_folder(std::wstring_view title, const fs::path& start) {
    return app::pick_folder(hwnd_, title, start);
}
fs::path Window::pick_archive() {
    return app::pick_archive(hwnd_);
}
void Window::reveal(const fs::path& path) {
    reveal_in_explorer(hwnd_, path);
}
void Window::open_page(const std::wstring& page) {
    if (!options_.test) open_in_browser(hwnd_, page);
}
// A mark on the window, which is gone when the program is, whatever ends it. Tests have one of their own, so
// that the user's windows do not matter to them.
void Window::set_busy(bool on) {
    if (on) {
        SetPropW(hwnd_, busy_mark(), reinterpret_cast<HANDLE>(1));
    } else {
        RemovePropW(hwnd_, busy_mark());
    }
}
bool Window::others_busy() const {
    for (HWND other = nullptr; (other = FindWindowExW(nullptr, other, kClass, nullptr)) != nullptr;)
        if (other != hwnd_ && GetPropW(other, busy_mark())) return true;
    return false;
}
bool Window::open_file(const fs::path& path) {
    return open_with_windows(hwnd_, path);
}

void Window::document_opened(const fs::path& path) {
    std::error_code error;
    if (!options_.test && fs::exists(path, error)) SHAddToRecentDocs(SHARD_PATHW, path.c_str());
}

void Window::drag_out(DragOut drag) {
    // A small label under the pointer: what is being dragged.
    const auto text = drag.names.size() == 1 ? fs::path(drag.names.front()).filename().wstring()
                                             : std::format(L"{} items", drag.names.size());
    Image picture;
    const TextStyle style{.type = Type::row_strong};
    const float width = std::min(text_.measure(text, style).w, 260.f) + kDragLabelRoom;
    const auto w = static_cast<UINT>(px(width)), h = static_cast<UINT>(px(kDragLabelHeight));
    (void)render_offscreen(gfx_, w, h, 96 * scale_, picture, [&] {
        Canvas c(gfx_, text_, app_->theme(), scale_, now());
        c.dc()->Clear(D2D1::ColorF(0, 0));
        draw_drag_label(c, {0, 0, width, kDragLabelHeight}, text);
    });
    run_drag(hwnd_, std::move(drag), picture, {px(14), px(18)});
    app_->ui.mouse_capture_lost();
}

bool Window::explorer_on(const ExplorerRecord& record) const {
    return !options_.test && explorer_intact(*user_classes(), record);
}

bool Window::set_explorer(const ExplorerWish& wish, ExplorerState& state) {
    if (options_.test) return false;
    const bool done = explorer_apply(*user_classes(), wish, own_path(), state);
    explorer_notify();
    return done;
}

}  // namespace furl::app
