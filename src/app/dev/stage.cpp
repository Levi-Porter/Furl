#include "app/dev/stage.hpp"

#include <chrono>
#include <format>
#include <thread>

#include "app/base/json.hpp"

namespace furl::app {

void say(std::wstring_view line) {
    static const HANDLE out = [] {
        HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
        if ((!h || h == INVALID_HANDLE_VALUE) && AttachConsole(ATTACH_PARENT_PROCESS))
            h = GetStdHandle(STD_OUTPUT_HANDLE);
        return h;
    }();
    if (!out || out == INVALID_HANDLE_VALUE) return;
    const auto text = to_utf8(line) + "\r\n";
    DWORD written = 0;
    WriteFile(out, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
}

std::optional<std::wstring> PretendRegistry::read(const std::wstring& key, const std::wstring& name) const {
    const auto k = keys.find(key);
    if (k == keys.end()) return std::nullopt;
    const auto v = k->second.find(name);
    return v == k->second.end() ? std::nullopt : std::optional(v->second);
}

bool PretendRegistry::write(const RegistryValue& v) {
    if (refuses_after == 0) return false;
    if (refuses_after > 0) --refuses_after;
    for (auto at = v.key.find(L'\\'); at != v.key.npos; at = v.key.find(L'\\', at + 1))
        keys[v.key.substr(0, at)];
    keys[v.key][v.name] = v.data;
    return true;
}

void PretendRegistry::erase(const std::wstring& key, const std::wstring& name) {
    if (const auto k = keys.find(key); k != keys.end()) k->second.erase(name);
}

void PretendRegistry::prune(const std::wstring& key) {
    const auto k = keys.find(key);
    const auto next = keys.lower_bound(key + L"\\");
    const bool parent = next != keys.end() && next->first.starts_with(key + L"\\");
    if (k != keys.end() && k->second.empty() && !parent) keys.erase(k);
}

bool StageHost::run_posted() {
    std::deque<std::function<void()>> batch;
    {
        const std::lock_guard lock(mutex_);
        batch.swap(posted_);
    }
    for (auto& fn : batch) fn();
    return !batch.empty();
}

Stage::Stage(const Setup& setup) : gfx(setup.software), setup_(setup) {
    if (FAILED(text.init()) || FAILED(gfx.ensure())) return;
    Settings settings;
    settings.theme = setup.dark ? ThemeChoice::dark : ThemeChoice::light;
    app = std::make_unique<App>(host, text, std::move(settings), fs::path());
    auto pretend =
        std::make_unique<PretendUpdates>([this] { host.post([this] { app->updates_changed(); }); });
    updates = pretend.get();
    app->set_updates(std::move(pretend));
    app->apply_theme();
    if (setup.contrast) {
        app->use_theme(
            high_contrast_theme({Color::hex(0x000000), Color::hex(0xFFFFFF), Color::hex(0xD6B4FD),
                                 Color::hex(0x2B2B2B), Color::hex(0x000000), Color::hex(0xA6A6A6)}));
    }
    app->ui.resize(setup.size, setup.scale);
    ready_ = true;
}

HRESULT Stage::render(Image* out) {
    const auto w = static_cast<UINT>(std::lround(setup_.size.w * setup_.scale)),
               h = static_cast<UINT>(std::lround(setup_.size.h * setup_.scale));
    ComPtr<ID2D1Bitmap1> target;
    if (const HRESULT hr = begin_offscreen(gfx, w, h, target); FAILED(hr)) return hr;
    auto* dc = gfx.dc();
    dc->SetDpi(96 * setup_.scale, 96 * setup_.scale);
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    host.dirty = false;
    Canvas canvas(gfx, text, app->theme(), setup_.scale, host.time);
    dc->Clear(canvas[Tok::bg].d2d());
    app->ui.paint(canvas);
    if (canvas.frame_wanted()) host.dirty = true;
    if (out) return end_offscreen(gfx, target.Get(), *out);
    const HRESULT hr = dc->EndDraw();
    dc->SetTarget(nullptr);
    return hr;
}

void Stage::advance(double seconds) {
    const double end = host.time + seconds, step = seconds > 0.35 ? 1.0 / 20 : 1.0 / 60;
    do {
        host.run_posted();
        if (host.wake <= host.time) {
            host.wake = 1e300;
            app->ui.on_wake();
        }
        if (host.dirty) (void)render();
        host.time = std::min(end, host.time + step);
    } while (host.time < end);
}

void Stage::wait_for(const std::function<bool()>& done) {
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!done() && std::chrono::steady_clock::now() < give_up) {
        if (!host.run_posted()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

Widget* Stage::find(std::string_view tag) {
    app->ui.layout_now();
    auto* w = app->ui.find(tag);
    if (!w) say(std::format(L"no widget is called {}", from_utf8(tag)));
    return w;
}

void Stage::hover_at(Point p) {
    app->ui.mouse_move({.at = p});
}

void Stage::hover(std::string_view tag) {
    if (const auto* w = find(tag)) hover_at(w->rect().centre());
}

void Stage::press(std::string_view tag) {
    if (const auto* w = find(tag))
        hover_at(w->rect().centre()), app->ui.mouse_down({.at = w->rect().centre()});
}

void Stage::click(std::string_view tag) {
    if (const auto* w = find(tag)) click_at(w->rect().centre());
}

void Stage::click_at(Point p, int clicks, Mods mods) {
    hover_at(p);
    for (int i = 1; i <= clicks; ++i) {
        app->ui.mouse_down({.at = p, .mods = mods, .clicks = i});
        app->ui.mouse_up({.at = p, .mods = mods, .clicks = i});
    }
}

void Stage::right_click_at(Point p) {
    hover_at(p);
    app->ui.mouse_down({.at = p, .right = true});
    app->ui.mouse_up({.at = p, .right = true});
}

void Stage::focus(std::string_view tag) {
    if (auto* w = find(tag)) app->ui.focus(w, true);
}

void Stage::key(int vk, Mods mods) {
    app->ui.key_down({.vk = vk, .mods = mods});
}

void Stage::type(std::wstring_view letters) {
    for (const wchar_t ch : letters) app->ui.character(ch);
}

}  // namespace furl::app
