// A viewport onto one taller child.
#pragma once

#include "app/ui/controls.hpp"

namespace furl::app {

class ScrollView : public Widget {
  public:
    ScrollView();
    template <class T, class... Args>
    T* set_content(Args&&... args) {
        auto content = std::make_unique<T>(std::forward<Args>(args)...);
        T* raw = content.get();
        put_content(std::move(content));
        return raw;
    }
    // Room kept free on the right for the scroll bar; 0 lets it overlap the content's own margin.
    void set_gutter(float g) { gutter_ = g; }
    // Focus rings and hairlines may stick out of the content by this much without being clipped.
    void set_bleed(float b) { bleed_ = b; }

    [[nodiscard]] Size measure(float max_width) override;
    void layout() override;
    void paint(Canvas& c) override;
    [[nodiscard]] Widget* hit(Point p) override;
    bool wheel(const WheelEvent& e) override;
    void reveal(const Rect& r) override;
    [[nodiscard]] float content_height() const { return height_; }

  private:
    void put_content(std::unique_ptr<Widget> content);
    void place_content();

    Widget* content_ = nullptr;
    ScrollBar* bar_ = nullptr;
    Glide scroll_;
    float height_ = 0, gutter_ = 0, bleed_ = 4;
};

}  // namespace furl::app
