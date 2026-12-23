#include "app/gfx/roll.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace furl::app {
namespace {

constexpr float kPi = std::numbers::pi_v<float>;
constexpr float kUnderside = 0.24f;  // part of the thickness that lies in the ribbon's own shade

struct Vec {
    float x, y;
};
D2D1_POINT_2F point(Vec v) {
    return {v.x, v.y};
}

// Collects one stretch of ribbon as cubic curves given positions and tangents.
class Curve {
  public:
    explicit Curve(ID2D1Factory1* factory) {
        if (SUCCEEDED(factory->CreatePathGeometry(&geometry_))) geometry_->Open(&sink_);
    }
    void begin(Vec p) {
        if (sink_) sink_->BeginFigure(point(p), D2D1_FIGURE_BEGIN_HOLLOW);
    }
    // From the current point; `t0` and `t1` are derivatives over the whole step.
    void hermite(Vec p0, Vec t0, Vec p1, Vec t1) {
        if (!sink_) return;
        sink_->AddBezier(D2D1::BezierSegment({p0.x + t0.x / 3, p0.y + t0.y / 3},
                                             {p1.x - t1.x / 3, p1.y - t1.y / 3}, point(p1)));
    }
    void line(Vec p) {
        if (sink_) sink_->AddLine(point(p));
    }
    ID2D1PathGeometry1* end() {
        if (sink_) {
            sink_->EndFigure(D2D1_FIGURE_END_OPEN);
            sink_->Close();
            sink_.Reset();
        }
        return geometry_.Get();
    }

  private:
    ComPtr<ID2D1PathGeometry1> geometry_;
    ComPtr<ID2D1GeometrySink> sink_;
};

struct Piece {
    std::unique_ptr<Curve> curve;
    Color color;
    bool first = false, last = false;
};

// Paints the ribbon in its shade, then the lit face a little thinner and higher, so the shade shows along the
// lower edge everywhere: under the top of each turn, under the bottom, and under the flat part.
void paint(Canvas& c, std::vector<Piece>& pieces, float thickness) {
    for (auto& p : pieces)
        c.path_stroke(p.curve->end(), c.theme().under(p.color), thickness, p.first, p.last);
    const float shade = thickness * kUnderside;
    const auto up = c.transform(D2D1::Matrix3x2F::Translation(0, -shade / 2));
    for (auto& p : pieces) c.path_stroke(p.curve->end(), p.color, thickness - shade, p.first, p.last);
}

// Calls `draw(from, to, color, first, last)` for every band that overlaps [lo, hi] of a ribbon of length
// `total`.
template <class F>
void each_band(std::span<const Band> bands, float total, float lo, float hi, F&& draw) {
    float at = 0;
    for (std::size_t i = 0; i < bands.size(); ++i) {
        const float from = at;
        at = i + 1 == bands.size() ? total : at + bands[i].share * total;
        const float a = std::max(from, lo), b = std::min(at, hi);
        if (b > a) draw(a, b, bands[i].color, i == 0, i + 1 == bands.size());
    }
}

}  // namespace

std::vector<Band> bands_of(const Theme& theme, std::span<const Stripe> stripes) {
    std::vector<Band> bands;
    bands.reserve(stripes.size());
    for (const auto& s : stripes) bands.push_back({theme.ribbon(s.kind), s.share});
    if (bands.empty()) bands.push_back({theme[Tok::surface3], 1});
    return bands;
}

std::vector<Band> brand_bands(const Theme& theme) {
    return {{theme.roll_cream, 0.20f}, {theme.roll_coral, 0.80f}};
}

Roll::Roll(float outer, float turns, float core, float gap, float tail) {
    // outer = core + turns * pitch + thickness / 2, with everything measured in pitches.
    pitch_ = outer / (core + turns + (1 - gap) / 2);
    thickness_ = pitch_ * (1 - gap);
    core_ = core * pitch_;
    const float full = 2 * kPi * turns;
    rest_ = core_ * full + pitch_ * full * full / (4 * kPi);
    start_ = core_ * 2 * kPi * 0.9f;
    length_ = rest_ + tail * outer;
}

Roll Roll::of_thickness(float outer, float thickness, float core, float gap, float tail) {
    const float pitch = thickness / (1 - gap);
    return Roll(outer, std::max(0.9f, outer / pitch - core - (1 - gap) / 2), core, gap, tail);
}

Roll Roll::fitted(float size, float scale) {
    // Few, thick turns when small: a 20 px roll with eight turns is mud.
    const float turns = size < 18 ? 2.f : size < 34 ? 2.6f : size < 80 ? 4.f : 6.5f;
    const float gap = size < 34 ? 0.24f : 0.19f, core = size < 34 ? 0.95f : 1.1f;
    const float wanted = Roll(size / 2, turns, core, gap).thickness() * scale;
    return of_thickness(size / 2, std::max(1.f, std::round(wanted)) / scale, core, gap, 1.35f);
}

float Roll::theta(float u) const {
    return (std::sqrt(core_ * core_ + std::max(0.f, u) * pitch_ / kPi) - core_) * 2 * kPi / pitch_;
}

float Roll::radius_at(float wound) const {
    return std::sqrt(core_ * core_ + std::max(0.f, wound) * pitch_ / kPi) + thickness_ / 2;
}

// Draws the ribbon: wound up to `wound`, flat after that. `x_at(s)` says where a flat point lies, `y_at(x,
// s)` how high; the spiral is put where the flat part begins.
template <class X, class Y>
void Roll::weave(Canvas& c, float wound, float visible, float thickness, std::span<const Band> bands,
                 X&& x_at, Y&& y_at) const {
    const float k = pitch_ / (2 * kPi);  // radius gained per radian
    const float end = theta(wound), outer = core_ + k * end;
    // The ribbon leaves the spiral where its tangent is level, a hair to the right of the lowest point.
    const float contact = std::atan2(outer, k), lift = x_at(wound);
    const Vec centre{lift - outer * std::cos(contact), y_at(lift, wound) - outer * std::sin(contact)};

    const auto at = [&](float th) {
        const float r = core_ + k * th, phi = contact + (end - th);
        return Vec{centre.x + r * std::cos(phi), centre.y + r * std::sin(phi)};
    };
    const auto tangent = [&](float th, float step) {
        const float r = core_ + k * th, phi = contact + (end - th);
        return Vec{(k * std::cos(phi) + r * std::sin(phi)) * step,
                   (k * std::sin(phi) - r * std::cos(phi)) * step};
    };
    const auto flat = [&](float s) {
        const float x = x_at(s);
        return Vec{x, y_at(x, s)};
    };
    const auto slope = [&](float s, float step) {
        const Vec p = flat(s - 0.5f), q = flat(s + 0.5f);
        return Vec{(q.x - p.x) * step, (q.y - p.y) * step};
    };

    std::vector<Piece> pieces;
    each_band(bands, length_, 0, visible, [&](float a, float b, const Color& color, bool first, bool last) {
        // Every stretch runs on a little under the next one, so no background shines through the joint.
        if (!last) b = std::min(b + 0.7f, visible);
        auto curve = std::make_unique<Curve>(c.gfx().factory());
        const auto walk = [](float from, float to, float longest, auto&& step_to) {
            const int steps = std::max(1, static_cast<int>(std::ceil((to - from) / longest)));
            const float step = (to - from) / static_cast<float>(steps);
            for (int i = 0; i < steps; ++i) step_to(from + step * static_cast<float>(i), step);
        };
        if (a < wound) {
            curve->begin(at(theta(a)));
            walk(theta(a), theta(std::min(b, wound)), kPi / 5, [&](float t, float step) {
                curve->hermite(at(t), tangent(t, step), at(t + step), tangent(t + step, step));
            });
        } else {
            curve->begin(flat(a));
        }
        if (b > wound) {
            walk(std::max(a, wound), b, 24, [&](float s, float step) {
                curve->hermite(flat(s), slope(s, step), flat(s + step), slope(s + step, step));
            });
        }
        pieces.push_back({std::move(curve), color, first, last && b >= length_});
    });
    paint(c, pieces, thickness);
}

namespace {
// Waves that sit in the ribbon and travel with it. The roll pulls it straight where it takes it up, and what
// is left at the end lies flat.
float wave_at(float s, float distance, float flat_length) {
    const float t = std::clamp(distance / 220, 0.f, 1.f),
                rest = std::clamp((flat_length - 260) / 500, 0.f, 1.f);
    return t * t * (3 - 2 * t) * rest * std::sin(s * (2 * kPi / 330));
}
}  // namespace

void Roll::draw(Canvas& c, Point ground, float wound, std::span<const Band> bands, float right,
                float ripple) const {
    wound = std::clamp(wound, 0.f, length_);
    const float k = pitch_ / (2 * kPi), outer = core_ + k * theta(wound);
    const float lift = ground.x + outer * std::cos(std::atan2(outer, k));
    const float visible = std::min(length_, wound + std::max(0.f, right - lift) + thickness_);
    weave(
        c, wound, visible, thickness_, bands, [&](float s) { return lift + s - wound; },
        [&](float x, float s) {
            return ripple > 0 ? ground.y + ripple * wave_at(s, x - lift, length_ - wound) : ground.y;
        });
}

void Roll::draw_unfurl(Canvas& c, float t, Point ground, const Rect& rest, std::span<const Band> bands,
                       float right, float ripple) const {
    // What is left of the curl opens while every flat point glides to its place in the final, shorter
    // picture.
    const float wound = start_ * (1 - t);
    const float k = pitch_ / (2 * kPi), outer = core_ + k * theta(start_);
    const float lift = ground.x + outer * std::cos(std::atan2(outer, k));
    const auto x_at = [&](float s) {
        const float now = lift + s - wound, then = rest.x + rest.w * s / length_;
        return now + (then - now) * t;
    };
    const float per = (x_at(length_) - x_at(wound)) / (length_ - wound);  // DIPs per DIP of ribbon by now
    const float visible = std::min(length_, wound + (std::max(0.f, right - x_at(wound)) + thickness_) / per);
    const float level = ground.y + (rest.y - ground.y) * t;
    weave(c, wound, visible, thickness_ + 3 * t, bands, x_at, [&](float x, float s) {
        const float phase = 2 * kPi * (x - rest.x) / rest.w;
        return level + ripple * wave_at(s, x - x_at(wound), length_ - wound) * (1 - t) +
               6 * t * std::sin(phase * 1.1f + 0.7f);
    });
}

void Roll::draw_still(Canvas& c, const Rect& box, std::span<const Band> bands, float turn, bool left) const {
    const float outer = radius_at(rest_);
    // The tail sticks out to the right; shift the roll left by a part of that so the whole looks centred.
    const float over = (length_ - rest_) - outer;
    const float x = left ? box.x + outer : box.x + box.w / 2 - std::max(0.f, over) * 0.5f;
    const float y = c.snap(box.y + box.h / 2 + outer) - thickness_ / 2;
    draw(c, {x, y}, rest_ - turn, bands);
}

void draw_ribbon(Canvas& c, float x0, float x1, float y, float thickness, const Wave& wave,
                 std::span<const Band> bands) {
    const float k = 2 * kPi / wave.length, width = x1 - x0;
    const auto height = [&](float x) {
        const float s = (x - x0) / width, hump = std::sin(kPi * s);
        return y - wave.lift * hump * hump + wave.amplitude * std::sin(k * x + wave.phase) +
               wave.amplitude * 0.35f * std::sin(k * 0.43f * x + wave.phase * 0.6f + 1.3f);
    };
    const auto slope = [&](float x) { return (height(x + 0.5f) - height(x - 0.5f)); };
    std::vector<Piece> pieces;
    each_band(bands, width, 0, width, [&](float a, float b, const Color& color, bool first, bool last) {
        if (!last) b = std::min(b + 0.7f, width);
        auto curve = std::make_unique<Curve>(c.gfx().factory());
        const int steps = std::max(1, static_cast<int>(std::ceil((b - a) / 36)));
        const float step = (b - a) / static_cast<float>(steps);
        curve->begin({x0 + a, height(x0 + a)});
        for (int i = 0; i < steps; ++i) {
            const float s0 = x0 + a + step * static_cast<float>(i), s1 = s0 + step;
            curve->hermite({s0, height(s0)}, {step, slope(s0) * step}, {s1, height(s1)},
                           {step, slope(s1) * step});
        }
        pieces.push_back({std::move(curve), color, first, last});
    });
    paint(c, pieces, thickness);
}

}  // namespace furl::app
