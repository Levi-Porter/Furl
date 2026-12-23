// The questions and messages the app shows.
#pragma once

#include "app/core/archive_model.hpp"
#include "app/core/job.hpp"
#include "app/ui/dialog.hpp"

namespace furl::app {

// Returns the id of the dialog's widget.
unsigned confirm(Ui& ui, std::wstring title, std::wstring note, std::wstring yes, Button::Look look,
                 std::function<void()> action, std::wstring no = L"Cancel");

[[nodiscard]] std::unique_ptr<Dialog> make_password_dialog(const std::wstring& archive, bool wrong,
                                                           std::function<void(std::wstring)> ok,
                                                           std::function<void()> cancel);
[[nodiscard]] std::unique_ptr<Dialog> make_conflict_dialog(const JobQuestion& question,
                                                           std::function<void(Conflict, bool)> answer);
[[nodiscard]] std::unique_ptr<Dialog> make_error_dialog(const Error& error, std::wstring title);
[[nodiscard]] std::unique_ptr<Dialog> make_info_dialog(const ArchiveModel& model, const fs::path& path);

// What an error says beyond the one sentence, for whoever wants to know.
[[nodiscard]] std::wstring error_details(const Error& error);

// "Details" that unfolds into a box of small print, with a button to copy it.
class Details : public Widget {
  public:
    explicit Details(std::wstring text);
    void open(bool on);
    void set_centred(bool on) { centred_ = on; }  // the closed link in the middle instead of on the left
    [[nodiscard]] Size measure(float max_width) override;
    void layout() override;
    void paint(Canvas& c) override;

  private:
    std::wstring text_;
    Button* toggle_;
    Button* copy_;
    bool open_ = false, centred_ = false;
};

}  // namespace furl::app
