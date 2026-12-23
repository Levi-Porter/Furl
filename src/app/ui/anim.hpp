// Time-based values. There is no list of running animations: whoever paints a moving value asks the canvas
// for another frame, so when nothing moves nothing is scheduled.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace furl::app {

struct Motion {
    static inline bool enabled = true;  // the Windows "animation effects" setting
    static constexpr double kHover = 0.09, kMenu = 0.12, kView = 0.22, kRise = 12;
};

enum class Ease : std::uint8_t { out, in_out, linear };

[[nodiscard]] constexpr float ease(Ease kind, float t) {
    t = std::clamp(t, 0.f, 1.f);
    if (kind == Ease::linear) return t;
    if (kind == Ease::in_out) return t < 0.5f ? 4 * t * t * t : 1 - 4 * (1 - t) * (1 - t) * (1 - t);
    return 1 - (1 - t) * (1 - t) * (1 - t);
}

// A number that moves to a target over a fixed time.
class Fade {
  public:
    constexpr Fade() = default;
    constexpr explicit Fade(float v) : from_(v), to_(v) {}

    void go(float target, double now, double seconds, Ease kind = Ease::out) {
        if (target == to_ && (!moving(now) || seconds_ == seconds)) return;
        from_ = at(now), to_ = target, start_ = now, kind_ = kind;
        seconds_ = Motion::enabled ? seconds : 0;
    }
    void snap(float v) { from_ = to_ = v, seconds_ = 0; }

    [[nodiscard]] float at(double now) const {
        if (seconds_ <= 0) return to_;
        return from_ + (to_ - from_) * ease(kind_, static_cast<float>((now - start_) / seconds_));
    }
    [[nodiscard]] float target() const { return to_; }
    [[nodiscard]] bool moving(double now) const { return seconds_ > 0 && now < start_ + seconds_; }

  private:
    float from_ = 0, to_ = 0;
    double start_ = 0, seconds_ = 0;
    Ease kind_ = Ease::out;
};

// A number that chases its target and never overshoots; the target may move all the time (scrolling,
// progress).
class Glide {
  public:
    explicit Glide(double rate = 18) : rate_(rate) {}

    void to(double target) { target_ = target; }
    void snap(double v) { value_ = target_ = v, time_ = 0; }
    [[nodiscard]] double value() const { return value_; }
    [[nodiscard]] double target() const { return target_; }
    void rate(double r) { rate_ = r; }

    // Moves to `now`; returns true while still under way.
    bool step(double now, double close_enough) {
        const double dt = time_ > 0 ? std::clamp(now - time_, 0.0, 0.05) : 1.0 / 60;
        time_ = now;
        if (!Motion::enabled) value_ = target_;
        value_ += (target_ - value_) * (1 - std::exp(-dt * rate_));
        if (std::abs(target_ - value_) > close_enough) return true;
        value_ = target_, time_ = 0;
        return false;
    }

  private:
    double value_ = 0, target_ = 0, time_ = 0, rate_;
};

}  // namespace furl::app
