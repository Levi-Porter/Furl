// A running job, and in the same place its result. The roll is the progress bar.
#pragma once

#include <deque>

#include "app/core/app.hpp"
#include "app/ui/controls.hpp"
#include "app/ui/list.hpp"
#include "app/views/dialogs.hpp"

namespace furl::app {

class SkippedList : public ListBase {
  public:
    void set(std::vector<Skipped> items);
    [[nodiscard]] std::size_t count() const override { return items_.size(); }
    void paint_row(Canvas& c, std::size_t row, const Rect& r, const RowLook& look) override;
    [[nodiscard]] std::wstring row_label(std::size_t row) const override;
    [[nodiscard]] std::wstring label() const override { return L"Skipped files"; }

  private:
    std::vector<Skipped> items_;
    std::vector<std::wstring> reasons_;
    float names_ = 0;  // width of the widest name, so the reasons line up
};

class JobView : public View {
  public:
    JobView(App& app, const JobPlan& plan);

    void news(const JobNews& n);
    void done(const Result<Stats>& result);
    void cancelling();

    [[nodiscard]] std::wstring title() const override;
    [[nodiscard]] Role role() const override { return Role::progress; }
    [[nodiscard]] std::wstring label() const override {
        return state_ == State::running ? spoken_ + L" " + subject_ : spoken_ + L". " + summary_;
    }
    [[nodiscard]] std::wstring value() const override { return headline_; }
    [[nodiscard]] bool has_back() const override { return state_ != State::running; }
    void back() override;
    void layout() override;
    void paint(Canvas& c) override;
    [[nodiscard]] bool finished() const { return state_ != State::running; }
    [[nodiscard]] std::wstring headline() const { return headline_; }

    // Screenshots: jump to a moment without waiting for it.
    void settle();

  private:
    enum class State { running, finished, failed };
    struct Fact {
        std::wstring value, label;
    };
    void paint_stage(Canvas& c);
    void paint_graph(Canvas& c);
    void leave();

    JobKind kind_;
    bool checksums_ = true;  // of the archive that is tested
    std::wstring subject_, verb_;
    std::wstring spoken_;  // the verb, later the headline, in words that everybody knows
    fs::path archive_, destination_;
    Stripes stripes_;
    State state_ = State::running;

    JobNews news_;
    std::array<Fact, 4> facts_;
    std::wstring headline_, summary_;
    double speed_ = 0, last_seconds_ = 0;
    std::uint64_t last_bytes_ = 0;
    struct Sample {
        double at, speed;
    };
    std::deque<Sample> samples_;
    Glide roll_{7}, peak_{6};
    Fade finish_, facts_out_, flat_;  // the last stretch, after the engine is done
    float finish_from_ = 0;
    bool cancelling_ = false;

    Button* cancel_;
    Button* first_ = nullptr;
    Button* second_ = nullptr;
    Button* third_ = nullptr;
    SkippedList* skipped_;
    Details* details_ = nullptr;
    Rect stage_, percent_, subject_rect_, graph_, facts_rect_, file_, summary_rect_, skipped_title_,
        skipped_card_;
    std::size_t skipped_count_ = 0;
};

}  // namespace furl::app
