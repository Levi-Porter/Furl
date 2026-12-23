// What widgets draw with: Direct2D in DIPs, snapped to device pixels, coloured by theme tokens.
#pragma once

#include <string_view>

#include "app/base/geom.hpp"
#include "app/gfx/device.hpp"
#include "app/gfx/icons.hpp"
#include "app/gfx/text.hpp"
#include "app/gfx/theme.hpp"
#include "app/ui/anim.hpp"

namespace furl::app {

class Canvas {
  public:
    Canvas(Gfx& gfx, TextEngine& text, const Theme& theme, float scale, double now)
        : gfx_(gfx), text_(text), theme_(theme), dc_(gfx.dc()), scale_(scale), now_(now) {}

    // ---- Context
    [[nodiscard]] const Theme& theme() const { return theme_; }
    [[nodiscard]] Color operator[](Tok t) const { return theme_[t]; }
    [[nodiscard]] Color operator[](Kind k) const { return theme_[k]; }
    [[nodiscard]] ID2D1DeviceContext* dc() const { return dc_; }
    [[nodiscard]] Gfx& gfx() const { return gfx_; }
    [[nodiscard]] TextEngine& text_engine() const { return text_; }
    [[nodiscard]] float scale() const { return scale_; }
    [[nodiscard]] double now() const { return now_; }

    // ---- Animation: anything still moving asks for one more frame.
    void request_frame() { frame_wanted_ = true; }
    [[nodiscard]] bool frame_wanted() const { return frame_wanted_; }
    float follow(const Fade& f) {
        if (f.moving(now_)) frame_wanted_ = true;
        return f.at(now_);
    }

    // ---- Snapping
    [[nodiscard]] float snap(float v) const { return std::round(v * scale_) / scale_; }
    [[nodiscard]] Rect snap(const Rect& r) const {
        const float l = snap(r.x), t = snap(r.y);
        return {l, t, snap(r.right()) - l, snap(r.bottom()) - t};
    }
    [[nodiscard]] float hairline() const { return std::max(1.f, std::floor(scale_)) / scale_; }

    // ---- Shapes
    void fill(const Rect& r, const Color& c, float radius = 0);
    void fill_exact(const Rect& r, const Color& c, float radius);  // not snapped: for things in motion
    void stroke(const Rect& r, const Color& c, float radius = 0,
                float width = 0);  // inside `r`; 0 = hairline
    void hline(float x0, float x1, float y, const Color& c);
    void vline(float x, float y0, float y1, const Color& c);
    void line(Point a, Point b, const Color& c, float width);
    void circle(Point centre, float radius, const Color& c);
    void ring(Point centre, float radius, const Color& c, float width);
    void path(ID2D1Geometry* g, const Color& c);
    void path_stroke(ID2D1Geometry* g, const Color& c, float width, bool round_start = false,
                     bool round_end = false);
    // The soft shadow under things that float.
    void shadow(const Rect& r, float radius, float blur, float dy, float opacity);
    // Keyboard focus ring just outside `r`.
    void focus_ring(const Rect& r, float radius, float opacity = 1);

    // ---- Text and icons
    // Draws vertically centred in `r` and returns the width used.
    float text(const Rect& r, std::wstring_view s, const TextStyle& style, const Color& c);
    float text_top(const Rect& r, std::wstring_view s, const TextStyle& style, const Color& c);
    void icon(const Rect& r, Icon icon, const Color& c, float size = 16);
    [[nodiscard]] Size measure(std::wstring_view s, const TextStyle& style,
                               float max_width = TextEngine::kUnlimited) {
        return text_.measure(s, style, max_width);
    }

    // ---- Scoped state
    class Scope {
      public:
        enum class What { none, clip, layer, transform };
        Scope(Canvas* canvas, What what) : canvas_(canvas), what_(what) {}
        Scope(Scope&& o) noexcept
            : canvas_(o.canvas_), what_(std::exchange(o.what_, What::none)), saved_(o.saved_) {}
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
        Scope& operator=(Scope&&) = delete;
        ~Scope();

      private:
        friend class Canvas;
        Canvas* canvas_;
        What what_;
        D2D1_MATRIX_3X2_F saved_{};
    };
    [[nodiscard]] Scope clip(const Rect& r);
    [[nodiscard]] Scope layer(float opacity, const Rect& bounds);
    [[nodiscard]] Scope transform(const D2D1_MATRIX_3X2_F& m);  // applied before what is already there

  private:
    ID2D1SolidColorBrush* brush(const Color& c);

    Gfx& gfx_;
    TextEngine& text_;
    const Theme& theme_;
    ID2D1DeviceContext* dc_;
    float scale_;
    double now_;
    bool frame_wanted_ = false;
};

}  // namespace furl::app
