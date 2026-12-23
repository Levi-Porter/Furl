// Colour tokens. Widgets name a token, never a raw colour, so both themes and high contrast come for free.
#pragma once

#include <array>
#include <cstdint>

#include "app/base/kinds.hpp"
#include "app/base/win.hpp"

namespace furl::app {

struct Color {
    float r = 0, g = 0, b = 0, a = 1;

    static constexpr Color hex(std::uint32_t rgb, float a = 1) {
        return {static_cast<float>(rgb >> 16 & 255) / 255.f, static_cast<float>(rgb >> 8 & 255) / 255.f,
                static_cast<float>(rgb & 255) / 255.f, a};
    }
    [[nodiscard]] constexpr Color alpha(float k) const { return {r, g, b, a * k}; }
    [[nodiscard]] constexpr Color mix(const Color& o, float t) const {
        return {r + (o.r - r) * t, g + (o.g - g) * t, b + (o.b - b) * t, a + (o.a - a) * t};
    }
    // This colour painted over an opaque one.
    [[nodiscard]] constexpr Color over(const Color& under) const {
        return {r * a + under.r * (1 - a), g * a + under.g * (1 - a), b * a + under.b * (1 - a), 1};
    }
    [[nodiscard]] D2D1_COLOR_F d2d() const { return {r, g, b, a}; }
};

enum class Tok : std::uint8_t {
    bg,
    surface1,
    surface2,
    surface3,
    line,
    line_strong,
    text1,
    text2,
    text3,
    accent,
    accent_hover,
    accent_pressed,
    on_accent,
    focus,
    good,
    warn,
    bad,
    danger,
    close_hover,
    on_danger,
    count
};

struct Theme {
    bool dark = true;
    bool high_contrast = false;
    std::array<Color, static_cast<std::size_t>(Tok::count)> tokens{};
    std::array<Color, kKinds> kinds{};    // for icons and text-sized marks
    std::array<Color, kKinds> ribbons{};  // the same hues for large areas: rolls, ribbons, composition bars
    Color roll_coral, roll_cream;         // the brand roll

    Color operator[](Tok t) const { return tokens[static_cast<std::size_t>(t)]; }
    Color operator[](Kind k) const { return kinds[static_cast<std::size_t>(k)]; }
    [[nodiscard]] Color ribbon(Kind k) const { return ribbons[static_cast<std::size_t>(k)]; }
    // One step darker, for the underside of a ribbon and pressed fills.
    [[nodiscard]] Color under(const Color& c) const { return c.mix({0, 0, 0, c.a}, dark ? 0.30f : 0.22f); }
};

[[nodiscard]] const Theme& dark_theme();
[[nodiscard]] const Theme& light_theme();
struct SystemColors {
    Color window, text, highlight, on_highlight, face, gray;
    static SystemColors read();  // what Windows uses now
};
[[nodiscard]] Theme high_contrast_theme(const SystemColors& colors);

// WCAG contrast ratio of two opaque colours.
[[nodiscard]] double contrast(const Color& a, const Color& b);

}  // namespace furl::app
