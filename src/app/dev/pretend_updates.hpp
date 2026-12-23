// New versions of Furl that do not exist: for tests, pictures and the ui preset. Asks nobody, downloads and
// starts nothing.
#pragma once

#include <mutex>

#include "app/update/updates.hpp"

namespace furl::app {

class PretendUpdates final : public Updates {
  public:
    explicit PretendUpdates(std::function<void()> changed) : changed_(std::move(changed)) {}

    // ---- On command
    using Stage = UpdateStatus::Stage;
    void tell(UpdateStatus status);  // this is how things are from now on
    void tell(Stage stage, double progress = 0, std::wstring message = {});  // version and notes stay
    [[nodiscard]] static UpdateStatus news(Stage stage = Stage::available);  // 1.1.0, and what is new in it

    int checks = 0, downloads = 0, cancels = 0, installs = 0;  // how often somebody asked for it
    bool from_installer = true;                                // what installed() says
    bool starts = true;                                        // whether install() works
    bool deaf = false;                                         // download() and cancel() do nothing

    // ---- Updates
    [[nodiscard]] UpdateStatus status() const override;
    void check() override { ++checks, tell(Stage::checking); }
    void download() override;
    void cancel() override;
    [[nodiscard]] bool install() override;
    [[nodiscard]] bool installed() const override { return from_installer; }
    [[nodiscard]] std::wstring page() const override { return L"https://example.com/furl"; }

  private:
    mutable std::mutex mutex_;
    UpdateStatus status_;
    std::function<void()> changed_;
};

// One that goes from stage to stage by itself, with the pauses of a real one.
[[nodiscard]] std::unique_ptr<Updates> pretend_updates(std::function<void()> changed);

}  // namespace furl::app
