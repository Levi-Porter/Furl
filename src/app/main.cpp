// Entry point: the command line, and handing files to a window that is already collecting them.
#include <string>
#include <vector>

#include "app/base/win.hpp"
#ifdef FURL_DEV_TOOLS
#include "app/dev/pretend_updates.hpp"
#include "app/dev/stage.hpp"
#endif
#include "app/shell/platform.hpp"
#include "app/shell/window.hpp"

namespace furl::app {
namespace {

std::vector<std::wstring> command_line() {
    std::vector<std::wstring> out;
    int count = 0;
    if (wchar_t** list = CommandLineToArgvW(GetCommandLineW(), &count)) {
        for (int i = 1; i < count; ++i) out.emplace_back(list[i]);
        LocalFree(list);
    }
    return out;
}

// Explorer starts one process per selected file. The first keeps the window; the others send it their file
// and leave. The mutex says that a first one exists; it goes away a moment after the last file arrived.
class Collector {
  public:
    Collector()
        : mutex_(CreateMutexW(nullptr, FALSE, L"Local\\FurlCollectsFiles")),
          first_(GetLastError() != ERROR_ALREADY_EXISTS) {}
    Collector(const Collector&) = delete;
    Collector& operator=(const Collector&) = delete;
    ~Collector() { close(); }

    [[nodiscard]] bool first() const { return first_; }
    void close() {
        if (mutex_) CloseHandle(std::exchange(mutex_, nullptr));
    }

    static constexpr const wchar_t* kMark = L"FurlCollecting";  // window property of the one that takes files

    static bool send(const std::vector<std::wstring>& paths) {
        std::wstring text;
        for (const auto& p : paths) {
            std::error_code error;
            const auto full = fs::absolute(p, error);
            text += (error ? fs::path(p) : full).wstring() + L'\n';
        }
        // The first process may still be busy creating its window.
        for (int tries = 0; tries < 150; ++tries) {
            for (HWND w = nullptr; (w = FindWindowExW(nullptr, w, Window::kClass, nullptr)) != nullptr;) {
                if (!GetPropW(w, kMark)) continue;
                COPYDATASTRUCT data{1, static_cast<DWORD>(text.size() * sizeof(wchar_t)), text.data()};
                DWORD_PTR taken = 0;
                if (SendMessageTimeoutW(w, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&data), SMTO_ABORTIFHUNG,
                                        3000, &taken) &&
                    taken)
                    return true;
            }
            Sleep(20);
        }
        return false;
    }

  private:
    HANDLE mutex_;
    bool first_;
};

// Takes "--name value" out of the arguments.
std::wstring take(std::vector<std::wstring>& arguments, std::wstring_view name) {
    for (std::size_t i = 0; i + 1 < arguments.size(); ++i) {
        if (arguments[i] != name) continue;
        auto value = arguments[i + 1];
        arguments.erase(arguments.begin() + static_cast<std::ptrdiff_t>(i),
                        arguments.begin() + static_cast<std::ptrdiff_t>(i) + 2);
        return value;
    }
    return {};
}

int run(HINSTANCE instance, int show) {
    auto arguments = command_line();
    const auto first = arguments.empty() ? std::wstring() : arguments.front();
    const auto rest = [&] { return std::vector(arguments.begin() + 1, arguments.end()); };
#ifdef FURL_DEV_TOOLS
    if (first == L"--shot") return run_shot(rest());
    if (first == L"--write-icons") return run_icons(rest());
    if (first == L"--selftest") return run_selftest(instance, rest());
    if (first == L"--photo") return run_photo(instance, rest());
#endif

    const auto settings =
        take(arguments, L"--settings");  // for trying things out without touching the real ones
    const bool software = std::erase(arguments, L"--warp") > 0;
    const auto settings_file = settings.empty() ? Settings::default_file() : fs::path(settings);
    if (first == L"--add-menu") {  // the installer
        if (!add_to_menu(*user_classes(), settings_file, own_path())) return 1;
        explorer_notify();
        return 0;
    }
    if (first == L"--clean-up") {  // the uninstaller
        if (clean_up(*user_classes(), settings_file)) explorer_notify();
        return 0;
    }

    std::unique_ptr<Collector> collector;
    if (first == L"--create") {
        collector = std::make_unique<Collector>();
        if (!collector->first() && Collector::send(rest())) return 0;
    }
    // Jobs keep every core busy on purpose; the window must stay smooth meanwhile. It uses next to nothing
    // itself.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
#ifdef FURL_MOCK_ENGINE
    constexpr auto updates = pretend_updates;
#else
    constexpr auto updates = make_updates;
#endif
    Window window({.software = software, .settings = settings_file, .updates = updates});
    if (!window.create(instance)) {
        MessageBoxW(nullptr, L"Furl could not open its window. Restart Windows and try again.", L"Furl",
                    MB_ICONERROR);
        return 1;
    }
    auto& app = window.app();
    app.one_task = first == L"--extract" || first == L"--extract-here" || first == L"--test";
    app.run_command_line(std::move(arguments));
    window.show(show);
    app.look_for_updates();
    // Collect until no more files have arrived for a while; Explorer can take its time with a long selection.
    Widget timer;  // owns the timer below
    unsigned seen = 0;
    std::function<void()> wait = [&] {
        app.ui.after(2.5, &timer, [&] {
            if (std::exchange(seen, window.files_arrived()) != window.files_arrived()) return wait();
            RemovePropW(window.handle(), Collector::kMark);
            collector->close();
        });
    };
    if (collector && collector->first()) {
        SetPropW(window.handle(), Collector::kMark, reinterpret_cast<HANDLE>(1));
        wait();
    }
    return window.run();
}

}  // namespace
}  // namespace furl::app

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, LPWSTR, int show) {
    if (FAILED(OleInitialize(nullptr))) return 1;
    const int code = furl::app::run(instance, show);
    OleUninitialize();
    return code;
}
