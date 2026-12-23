// The roll: a ribbon wound into a spiral, seen from the end, with a flat tail. One ribbon, one geometry;
// views only say how much of it is wound up.
#pragma once

#include <span>
#include <vector>

#include "app/gfx/canvas.hpp"

namespace furl::app {

// A stretch of ribbon in one colour. Shares add up to 1, from the core outwards to the tail.
struct Band {
    Color color;
    float share = 0;
};

// The same, by content; this is an archive's fingerprint.
struct Stripe {
    Kind kind = Kind::other;
    float share = 0;
    friend bool operator==(const Stripe&, const Stripe&) = default;
};
using Stripes = std::vector<Stripe>;

[[nodiscard]] std::vector<Band> bands_of(const Theme& theme, std::span<const Stripe> stripes);
[[nodiscard]] std::vector<Band> brand_bands(const Theme& theme);  // coral with a cream inner turn

class Roll {
  public:
    // `outer` is the outside radius when wound up; the ribbon thickness follows from the number of turns.
    // `tail` is the flat part that stays out at rest, in outside radii, measured from where it touches the
    // roll.
    Roll(float outer, float turns, float core = 1.15f, float gap = 0.17f, float tail = 1.35f);

    [[nodiscard]] float length() const { return length_; }  // whole ribbon
    [[nodiscard]] float rest() const { return rest_; }      // wound length when finished
    [[nodiscard]] float start() const { return start_; }    // wound length of the first curl
    [[nodiscard]] float thickness() const { return thickness_; }
    [[nodiscard]] float radius_at(float wound) const;  // outside radius with this much wound up

    // The flat ribbon lies with its centre line at `ground.y`; the roll sits on it, centred on `ground.x`.
    // `right` is where the visible area ends. `ripple` lets a long flat part keep a little of its old curl.
    void draw(Canvas& c, Point ground, float wound, std::span<const Band> bands, float right = 1e6f,
              float ripple = 0) const;

    // The end of an extraction. From the first curl at `ground` (t = 0) to all of the ribbon lying flat,
    // scaled to fit the width of `rest` on the line `rest.y` (t = 1).
    void draw_unfurl(Canvas& c, float t, Point ground, const Rect& rest, std::span<const Band> bands,
                     float right, float ripple) const;

    // The finished roll, tail included, centred in `box` the way the eye sees it, or with its left edge on
    // the box's left edge. `turn` unwinds it by that length.
    void draw_still(Canvas& c, const Rect& box, std::span<const Band> bands, float turn = 0,
                    bool left = false) const;

    // The same outside radius with a ribbon of exactly this thickness; the number of turns gives way.
    static Roll of_thickness(float outer, float thickness, float core, float gap, float tail);
    // A roll that suits a small square of `size` DIPs. Its ribbon covers whole pixels where it lies flat.
    static Roll fitted(float size, float scale);

  private:
    template <class X, class Y>
    void weave(Canvas& c, float wound, float visible, float thickness, std::span<const Band> bands, X&& x_at,
               Y&& y_at) const;
    [[nodiscard]] float theta(float u) const;  // angle wound at length u

    float pitch_, thickness_, core_, length_, rest_, start_;
};

// A flat ribbon from `x0` to `x1` whose centre line is `y + height(x)`.
struct Wave {
    float amplitude = 0;
    float length = 520;  // of one wave
    float phase = 0;
    float lift = 0;  // a single hump in the middle, for "something is about to land here"
};
void draw_ribbon(Canvas& c, float x0, float x1, float y, float thickness, const Wave& wave,
                 std::span<const Band> bands);

}  // namespace furl::app
