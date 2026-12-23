// The strip at the top: back, roll, name of the archive, update, settings, caption buttons.
#pragma once

#include "app/core/app.hpp"
#include "app/ui/controls.hpp"

namespace furl::app {

// What a point in the title bar means to Windows.
enum class CaptionPart : std::uint8_t { none, caption, icon, minimize, maximize, close };

class CaptionButton : public Control {
  public:
    CaptionButton(CaptionPart part, std::wstring label) : part_(part), label_(std::move(label)) {}
    void paint(Canvas& c) override;
    [[nodiscard]] bool focusable() const override { return false; }
    [[nodiscard]] Role role() const override { return Role::button; }
    [[nodiscard]] std::wstring label() const override { return label_; }
    [[nodiscard]] CaptionPart part() const { return part_; }

  private:
    CaptionPart part_;
    std::wstring label_;
};

class TitleBar : public Frame, public UpdateWatcher {
  public:
    static constexpr float kHeight = 44;
    explicit TitleBar(App& app);

    void refresh();  // after the view changed
    void updates_changed() override;
    void set_maximized(bool on);
    [[nodiscard]] bool maximized() const { return maximized_; }
    [[nodiscard]] CaptionPart part_at(Point p) const;

    void layout() override;
    void paint(Canvas& c) override;
    void paint_caption(Canvas& c) override;
    [[nodiscard]] Widget* caption_hit(Point p) override;
    [[nodiscard]] Role role() const override { return Role::title_bar; }
    [[nodiscard]] std::wstring label() const override { return title_; }

  private:
    App& app_;
    Button* back_;
    Button* update_;  // only there when there is something to be had
    Button* settings_;
    CaptionButton* minimize_;
    CaptionButton* maximize_;
    CaptionButton* close_;
    std::wstring title_ = L"Furl";
    Rect icon_, text_;
    bool maximized_ = false;
};

}  // namespace furl::app
