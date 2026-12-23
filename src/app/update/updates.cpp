#include "app/update/updates.hpp"

#include <windows.h>

#include <shlobj.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>

#include "app/base/json.hpp"
#include "app/update/installer.hpp"
#include "app/update/key.hpp"
#include "app/update/release.hpp"
#include "app/update/trust.hpp"
#include "furl/furl.hpp"

namespace furl::app {
namespace {

namespace fs = std::filesystem;

// %LOCALAPPDATA%\Furl\Updates
fs::path update_folder() {
    PWSTR path = nullptr;
    fs::path out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &path)))
        out = fs::path(path) / L"Furl" / L"Updates";
    CoTaskMemFree(path);
    return out;
}

class RealUpdates final : public Updates {
  public:
    RealUpdates(std::unique_ptr<Web> web, std::string_view key, Version current, fs::path folder,
                std::function<void()> changed)
        : web_(std::move(web)),
          key_(key),
          current_(current),
          folder_(std::move(folder)),
          changed_(std::move(changed)) {
        // what an update has left behind; while its installer is still running that stays until the next time
        std::error_code ignored;
        for (const auto& name : {installer(), partial()}) fs::remove(name, ignored);
    }
    ~RealUpdates() override {
        cancel();
        worker_ = {};
    }

    [[nodiscard]] UpdateStatus status() const override {
        const std::scoped_lock lock(mutex_);
        return status_;
    }
    void check() override {
        using enum UpdateStatus::Stage;
        begin(
            checking, [](UpdateStatus::Stage s) { return s != checking && s != downloading && s != ready; },
            [this] { look(); });
    }
    void download() override {
        using enum UpdateStatus::Stage;
        // after a failure as well, if it was the download that failed
        begin(
            downloading,
            [this](UpdateStatus::Stage s) {
                return (s == available || s == failed) && !release_.url.empty();
            },
            [this] { fetch(); });
    }
    // An answer that does not come must not keep anybody waiting.
    void cancel() override {
        stop_ = true;
        web_->stop();
    }

    [[nodiscard]] bool install() override {
        Release wanted;
        {
            const std::scoped_lock lock(mutex_);
            if (status_.stage != UpdateStatus::Stage::ready) return false;
            wanted = release_;
        }
        std::wstring why;
        if (start_installer(installer(), wanted.size, wanted.sha256, why)) return true;
        fail(why);
        return false;
    }
    [[nodiscard]] bool installed() const override { return is_installed_copy(); }
    [[nodiscard]] std::wstring page() const override { return from_utf8(kProject) + L"/releases/latest"; }

  private:
    [[nodiscard]] fs::path installer() const { return folder_ / fs::path(kInstaller); }
    [[nodiscard]] fs::path partial() const { return folder_ / (std::string(kInstaller) + ".download"); }

    template <class May, class Work>
    void begin(UpdateStatus::Stage stage, May&& may, Work&& work) {
        {
            const std::scoped_lock lock(mutex_);
            if (!may(status_.stage)) return;
            status_.stage = stage;
            status_.progress = 0;
            status_.message.clear();
        }
        changed_();
        worker_ = {};  // the one before has nothing more to do
        stop_ = false;
        web_->resume();
        worker_ = std::jthread([this, work] {
            try {
                work();
            } catch (...) {
                fail(L"There is not enough memory.");
            }
        });
    }
    void set(const std::function<void(UpdateStatus&)>& change) {
        {
            const std::scoped_lock lock(mutex_);
            change(status_);
        }
        changed_();
    }
    void fail(std::wstring why) {
        set([&](UpdateStatus& s) {
            s.stage = UpdateStatus::Stage::failed;
            s.message = std::move(why);
        });
    }

    void look() {
        Release r = newest_release(*web_, current_, key_);
        set([&](UpdateStatus& s) {
            using enum UpdateStatus::Stage;
            s.stage = r.verdict == Release::Verdict::good            ? available
                      : r.verdict == Release::Verdict::nothing_newer ? current
                                                                     : failed;
            s.latest = r.verdict == Release::Verdict::nothing_newer ? current_ : r.version;
            s.notes = r.notes;
            s.message = r.message;
            if (r.verdict != Release::Verdict::good) r.url.clear();
            release_ = std::move(r);
        });
    }

    void fetch() {
        Release wanted;
        {
            const std::scoped_lock lock(mutex_);
            wanted = release_;
        }
        std::error_code error;
        fs::create_directories(folder_, error);
        std::ofstream file(partial(), std::ios::binary | std::ios::trunc);
        if (!file) return fail(L"There is no room for the download.");
        Sha256 sha;
        std::uint64_t got = 0;
        int shown = 0;
        bool too_much = false;
        const Answer answer = web_->get(wanted.url, [&](std::string_view data) {
            too_much = data.size() > wanted.size - got;
            if (stop_ || too_much) return false;
            file.write(data.data(), static_cast<std::streamsize>(data.size()));
            sha.add(data);
            got += data.size();
            if (const int percent = static_cast<int>(got * 100 / wanted.size); percent != shown) {
                shown = percent;
                set([&](UpdateStatus& s) {
                    s.progress = static_cast<double>(got) / static_cast<double>(wanted.size);
                });
            }
            return file.good();
        });
        file.close();
        const auto give_up = [&](std::wstring why) {
            std::error_code ignored;
            fs::remove(partial(), ignored);
            fail(std::move(why));
        };
        if (stop_) {
            fs::remove(partial(), error);
            return set([](UpdateStatus& s) { s.stage = UpdateStatus::Stage::available; });
        }
        if (!file) return give_up(L"The download could not be written to the disk.");
        if (!answer.good() && !too_much) {
            return give_up(answer.error.empty()
                               ? L"GitHub does not answer (error " + std::to_wstring(answer.status) + L")."
                               : answer.error);
        }
        if (too_much || got != wanted.size || sha.finish() != wanted.sha256)
            return give_up(L"The download is not what it should be.");
        // only what has been checked gets the real name
        fs::rename(partial(), installer(), error);
        if (error) return give_up(L"The download could not be written to the disk.");
        set([](UpdateStatus& s) {
            s.stage = UpdateStatus::Stage::ready;
            s.progress = 1;
        });
    }

    const std::unique_ptr<Web> web_;
    const std::string key_;
    const Version current_;
    const fs::path folder_;
    const std::function<void()> changed_;
    mutable std::mutex mutex_;
    UpdateStatus status_;
    Release release_;
    std::atomic<bool> stop_{false};
    std::jthread worker_;  // the last one: it uses the others
};

}  // namespace

Version Version::current() {
    return *parse(to_utf8(kVersion));
}

std::unique_ptr<Updates> make_updates_with(std::unique_ptr<Web> web, std::string_view key, Version current,
                                           fs::path folder, std::function<void()> changed) {
    return std::make_unique<RealUpdates>(std::move(web), key, current, std::move(folder), std::move(changed));
}

std::unique_ptr<Updates> make_updates(std::function<void()> changed) {
    return make_updates_with(make_web(L"Furl/" + std::wstring(kVersion)), kReleaseKey, Version::current(),
                             update_folder(), std::move(changed));
}

}  // namespace furl::app
