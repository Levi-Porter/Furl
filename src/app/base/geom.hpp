// Points and rectangles in device-independent pixels. Layout code cuts strips off a rectangle, which keeps
// it short: `auto header = page.cut_top(56, 12);` takes 56 high plus a gap of 12.
#pragma once

#include <algorithm>

namespace furl::app {

struct Point {
    float x = 0, y = 0;
    friend constexpr bool operator==(Point, Point) = default;
};

struct Size {
    float w = 0, h = 0;
    friend constexpr bool operator==(Size, Size) = default;
};

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;

    [[nodiscard]] constexpr float right() const { return x + w; }
    [[nodiscard]] constexpr float bottom() const { return y + h; }
    [[nodiscard]] constexpr Point centre() const { return {x + w / 2, y + h / 2}; }
    [[nodiscard]] constexpr bool empty() const { return w <= 0 || h <= 0; }
    [[nodiscard]] constexpr bool contains(Point p) const {
        return p.x >= x && p.x < x + w && p.y >= y && p.y < y + h;
    }
    [[nodiscard]] constexpr Rect inset(float d) const { return {x + d, y + d, w - 2 * d, h - 2 * d}; }
    [[nodiscard]] constexpr Rect inset(float dx, float dy) const {
        return {x + dx, y + dy, w - 2 * dx, h - 2 * dy};
    }
    [[nodiscard]] constexpr Rect moved(float dx, float dy) const { return {x + dx, y + dy, w, h}; }
    [[nodiscard]] constexpr Rect widened(float by) const { return {x, y, w + by, h}; }
    // A box of the given size in the middle of this one.
    [[nodiscard]] constexpr Rect middle(float bw, float bh) const {
        return {x + (w - bw) / 2, y + (h - bh) / 2, bw, bh};
    }
    [[nodiscard]] constexpr Rect united(const Rect& o) const {
        if (empty()) return o;
        if (o.empty()) return *this;
        const float l = std::min(x, o.x), t = std::min(y, o.y);
        return {l, t, std::max(right(), o.right()) - l, std::max(bottom(), o.bottom()) - t};
    }
    [[nodiscard]] constexpr Rect intersected(const Rect& o) const {
        const float l = std::max(x, o.x), t = std::max(y, o.y);
        return {l, t, std::max(0.f, std::min(right(), o.right()) - l),
                std::max(0.f, std::min(bottom(), o.bottom()) - t)};
    }

    // Cut a strip off one side, plus an optional gap, and return the strip.
    constexpr Rect cut_top(float n, float gap = 0) {
        const Rect r{x, y, w, std::clamp(n, 0.f, std::max(0.f, h))};
        const float used = std::min(std::max(0.f, h), n + gap);
        y += used, h -= used;
        return r;
    }
    constexpr Rect cut_bottom(float n, float gap = 0) {
        const float took = std::clamp(n, 0.f, std::max(0.f, h));
        const Rect r{x, y + h - took, w, took};
        h -= std::min(std::max(0.f, h), n + gap);
        return r;
    }
    constexpr Rect cut_left(float n, float gap = 0) {
        const Rect r{x, y, std::clamp(n, 0.f, std::max(0.f, w)), h};
        const float used = std::min(std::max(0.f, w), n + gap);
        x += used, w -= used;
        return r;
    }
    constexpr Rect cut_right(float n, float gap = 0) {
        const float took = std::clamp(n, 0.f, std::max(0.f, w));
        const Rect r{x + w - took, y, took, h};
        w -= std::min(std::max(0.f, w), n + gap);
        return r;
    }

    friend constexpr bool operator==(const Rect&, const Rect&) = default;
};

}  // namespace furl::app
