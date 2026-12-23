// The app without a window: same views, same drawing code, its own clock. Screenshots are taken here.
#pragma once

#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <string_view>

#include "app/core/app.hpp"
#include "app/dev/pretend_updates.hpp"
#include "app/gfx/image.hpp"

namespace furl::app {

// The part of the registry the Explorer switches use, in memory.
class PretendRegistry final : public RegistryStore {
  public:
    std::map<std::wstring, std::map<std::wstring, std::wstring>> keys;
    int refuses_after = -1;  // so many writes work, then none; negative: all do

    [[nodiscard]] bool exists(const std::wstring& key) const override { return keys.contains(key); }
    [[nodiscard]] std::optional<std::wstring> read(const std::wstring& key,
                                                   const std::wstring& name) const override;
    bool write(const RegistryValue& v) override;
    void erase(const std::wstring& key, const std::wstring& name) override;
    void prune(const std::wstring& key) override;
};

class StageHost final : public Host {
  public:
    [[nodiscard]] double now() const override { return time; }
    void invalidate() override { dirty = true; }
    void wake_at(double when) override { wake = when; }
    void post(std::function<void()> fn) override {
        const std::lock_guard lock(mutex_);
        posted_.push_back(std::move(fn));
    }
    bool run_posted();
    [[nodiscard]] fs::path pick_folder(std::wstring_view, const fs::path&) override {
        return ++asked_for_folder, L"D:\\Backups";
    }
    void close_window() override { closed = true; }
    void open_page(const std::wstring& address) override { page = address; }
    void set_busy(bool on) override { busy = on; }
    [[nodiscard]] bool others_busy() const override { return others; }
    [[nodiscard]] bool explorer_on(const ExplorerRecord& record) const override {
        return registry && explorer_intact(*registry, record);
    }
    bool set_explorer(const ExplorerWish& wish, ExplorerState& state) override {
        return registry && explorer_apply(*registry, wish, L"C:\\Furl\\FurlApp.exe", state);
    }

    PretendRegistry* registry = nullptr;  // the Explorer switches only work with one
    double time = 100;
    double wake = 1e300;
    bool dirty = true, closed = false;
    bool busy = false, others = false;  // this window, and the ones that are not there
    int asked_for_folder = 0;
    std::wstring page;  // the last one that was opened

  private:
    std::mutex mutex_;
    std::deque<std::function<void()>> posted_;
};

class Stage {
  public:
    struct Setup {
        bool dark = true;
        bool contrast = false;  // one of Windows' own contrast themes
        float scale = 1;
        Size size{1080, 720};
        bool software = false;
    };
    explicit Stage(const Setup& setup);
    [[nodiscard]] bool ready() const { return ready_; }

    // ---- Time. Frames are drawn on the way, so animations take the steps they would take on screen.
    void advance(double seconds);
    void wait_for(const std::function<bool()>& done);  // real time, for worker threads

    // ---- Doing things
    [[nodiscard]] Widget* find(std::string_view tag);  // complains when it is not there
    void hover(std::string_view tag);
    void hover_at(Point p);
    void press(std::string_view tag);  // and hold
    void click(std::string_view tag);
    void click_at(Point p, int clicks = 1, Mods mods = {});
    void right_click_at(Point p);
    void focus(std::string_view tag);  // as if tabbed to
    void key(int vk, Mods mods = {});
    void type(std::wstring_view text);

    [[nodiscard]] HRESULT render(Image* out = nullptr);

    StageHost host;
    Gfx gfx;
    TextEngine text;
    std::unique_ptr<App> app;
    PretendUpdates* updates = nullptr;  // the app's

  private:
    Setup setup_;
    bool ready_ = false;
};

int run_shot(const std::vector<std::wstring>& arguments);   // --shot ...
int run_icons(const std::vector<std::wstring>& arguments);  // --write-icons <folder>
int run_selftest(HINSTANCE instance, const std::vector<std::wstring>& arguments);
int run_photo(HINSTANCE instance, const std::vector<std::wstring>& arguments);

void say(std::wstring_view line);  // to the console or pipe we were started from

}  // namespace furl::app
