#include "app/dev/pretend_updates.hpp"

#include <chrono>
#include <condition_variable>
#include <thread>

namespace furl::app {

UpdateStatus PretendUpdates::news(Stage stage) {
    UpdateStatus s;
    s.stage = stage;
    s.latest = Version{{1, 1, 0, 0}};
    s.notes = {
        {s.latest,
         {L"Large 7z archives open in half the time.", L"Files can be renamed inside an archive.",
          L"The list of files remembers its columns for each kind of archive, and long names show their "
          L"end as well."}}};
    return s;
}

UpdateStatus PretendUpdates::status() const {
    const std::lock_guard lock(mutex_);
    return status_;
}

void PretendUpdates::tell(UpdateStatus status) {
    {
        const std::lock_guard lock(mutex_);
        status_ = std::move(status);
    }
    changed_();
}

void PretendUpdates::tell(Stage stage, double progress, std::wstring message) {
    auto next = status();
    next.stage = stage, next.progress = progress, next.message = std::move(message);
    tell(std::move(next));
}

void PretendUpdates::download() {
    ++downloads;
    if (!deaf) tell(Stage::downloading);
}

void PretendUpdates::cancel() {
    ++cancels;
    if (!deaf && status().stage == Stage::downloading) tell(Stage::available);
}

bool PretendUpdates::install() {
    ++installs;
    if (!starts) tell(Stage::failed, 0, L"Windows did not start the installer. Try again.");
    return starts;
}

namespace {

class ByItself final : public Updates {
  public:
    explicit ByItself(std::function<void()> changed) : told_(std::move(changed)) {}

    [[nodiscard]] UpdateStatus status() const override { return told_.status(); }
    void check() override {
        told_.check();
        go([this](const std::stop_token& stop) {
            if (rest(stop, 1200)) told_.tell(PretendUpdates::news());
        });
    }
    void download() override {
        told_.download();
        go([this](const std::stop_token& stop) {
            for (int i = 1; i <= 60; ++i) {
                if (!rest(stop, 60)) return;
                told_.tell(UpdateStatus::Stage::downloading, i / 60.0);
            }
            told_.tell(UpdateStatus::Stage::ready, 1);
        });
    }
    void cancel() override { thread_ = {}, told_.cancel(); }
    [[nodiscard]] bool install() override { return told_.install(); }
    [[nodiscard]] bool installed() const override { return true; }
    [[nodiscard]] std::wstring page() const override { return told_.page(); }

  private:
    void go(std::function<void(const std::stop_token&)> what) {
        thread_ = std::jthread([what = std::move(what)](const std::stop_token& stop) { what(stop); });
    }
    // False when there is no need to go on.
    static bool rest(const std::stop_token& stop, int milliseconds) {
        std::mutex mutex;
        std::condition_variable_any never;
        std::unique_lock lock(mutex);
        never.wait_for(lock, stop, std::chrono::milliseconds(milliseconds), [] { return false; });
        return !stop.stop_requested();
    }
    PretendUpdates told_;
    std::jthread thread_;  // last: ends before the others go
};

}  // namespace

std::unique_ptr<Updates> pretend_updates(std::function<void()> changed) {
    return std::make_unique<ByItself>(std::move(changed));
}

}  // namespace furl::app
