#include "app/gfx/theme.hpp"

#include <cmath>

namespace furl::app {
namespace {

constexpr Color kWhite = Color::hex(0xFFFFFF), kBlack = Color::hex(0x000000);

constexpr Theme make_dark() {
    Theme t;
    t.dark = true;
    t.tokens = {
        Color::hex(0x0F1216),  // bg
        Color::hex(0x161B21),  // surface1
        Color::hex(0x1F2730),  // surface2
        Color::hex(0x2B3541),  // surface3
        kWhite.alpha(0.09f),   // line
        kWhite.alpha(0.20f),   // line_strong
        Color::hex(0xF2F4F7),  // text1
        Color::hex(0xA9B4C0),  // text2
        Color::hex(0x7E8A97),  // text3
        Color::hex(0xFF7A4D),  // accent
        Color::hex(0xFF936D),  // accent_hover
        Color::hex(0xE45F31),  // accent_pressed
        Color::hex(0x1C0D06),  // on_accent
        Color::hex(0xFFD2C1),  // focus
        Color::hex(0x4CC38A),  // good
        Color::hex(0xF5B83D),  // warn
        Color::hex(0xFF6369),  // bad
        Color::hex(0xD13A41),  // danger
        Color::hex(0xC42B1C),  // close_hover
        kWhite,                // on_danger
    };
    t.kinds = {Color::hex(0x46C2AE), Color::hex(0x62A3FF), Color::hex(0xB394FF),
               Color::hex(0xF4BD54), Color::hex(0xFF7C9C), Color::hex(0x8E9AA8)};
    t.ribbons = t.kinds;
    t.roll_coral = Color::hex(0xFF7A4D);
    t.roll_cream = Color::hex(0xFFE7D9);
    return t;
}

constexpr Theme make_light() {
    Theme t;
    t.dark = false;
    t.tokens = {
        Color::hex(0xF6F4F1),  // bg
        Color::hex(0xFFFFFF),  // surface1
        Color::hex(0xEFEBE6),  // surface2
        Color::hex(0xE2DCD4),  // surface3
        kBlack.alpha(0.10f),   // line
        kBlack.alpha(0.24f),   // line_strong
        Color::hex(0x1A1D21),  // text1
        Color::hex(0x515963),  // text2
        Color::hex(0x747D88),  // text3
        Color::hex(0xD2451A),  // accent
        Color::hex(0xB93A13),  // accent_hover
        Color::hex(0x9A2E0D),  // accent_pressed
        kWhite,                // on_accent
        Color::hex(0x7A2408),  // focus
        Color::hex(0x18794E),  // good
        Color::hex(0x9A6700),  // warn
        Color::hex(0xCD2B31),  // bad
        Color::hex(0xCD2B31),  // danger
        Color::hex(0xC42B1C),  // close_hover
        kWhite,                // on_danger
    };
    t.kinds = {Color::hex(0x178A78), Color::hex(0x2368D1), Color::hex(0x7447D6),
               Color::hex(0xB47A06), Color::hex(0xC9355B), Color::hex(0x6B7683)};
    // At icon size these must be dark to be read on white; spread over a whole roll that looks heavy.
    t.ribbons = {Color::hex(0x24A491), Color::hex(0x3F82EB), Color::hex(0x8D63E8),
                 Color::hex(0xDFA021), Color::hex(0xE4557B), Color::hex(0x8A96A3)};
    t.roll_coral = Color::hex(0xF2683A);
    t.roll_cream = Color::hex(0xFFCBAF);
    return t;
}

constexpr Theme kDark = make_dark(), kLight = make_light();

Color system_color(int index) {
    const COLORREF c = GetSysColor(index);
    return {static_cast<float>(GetRValue(c)) / 255.f, static_cast<float>(GetGValue(c)) / 255.f,
            static_cast<float>(GetBValue(c)) / 255.f, 1};
}

double channel(float c) {
    const double v = c;
    return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
}

double luminance(const Color& c) {
    return 0.2126 * channel(c.r) + 0.7152 * channel(c.g) + 0.0722 * channel(c.b);
}

}  // namespace

const Theme& dark_theme() {
    return kDark;
}
const Theme& light_theme() {
    return kLight;
}

SystemColors SystemColors::read() {
    return {system_color(COLOR_WINDOW),        system_color(COLOR_WINDOWTEXT), system_color(COLOR_HIGHLIGHT),
            system_color(COLOR_HIGHLIGHTTEXT), system_color(COLOR_BTNFACE),    system_color(COLOR_GRAYTEXT)};
}

Theme high_contrast_theme(const SystemColors& colors) {
    const auto& [window, text, highlight, on_highlight, face, gray] = colors;
    Theme t = luminance(window) < 0.4 ? kDark : kLight;
    t.high_contrast = true;
    const auto set = [&](Tok token, const Color& c) { t.tokens[static_cast<std::size_t>(token)] = c; };
    set(Tok::bg, window), set(Tok::surface1, window);
    // Hover needs a colour of its own; in most contrast themes the button face is the window colour again.
    set(Tok::surface2, contrast(face, window) > 1.1 ? face : window.mix(highlight, 0.2f));
    set(Tok::surface3, window.mix(highlight, 0.45f));
    set(Tok::line, text.mix(window, 0.35f)), set(Tok::line_strong, text);
    set(Tok::text1, text), set(Tok::text2, text), set(Tok::text3, gray);
    set(Tok::accent, highlight), set(Tok::accent_hover, highlight.mix(text, 0.25f));
    set(Tok::accent_pressed, highlight.mix(window, 0.25f)), set(Tok::on_accent, on_highlight);
    set(Tok::focus, text);
    return t;
}

double contrast(const Color& a, const Color& b) {
    const double la = luminance(a), lb = luminance(b);
    return (std::max(la, lb) + 0.05) / (std::min(la, lb) + 0.05);
}

}  // namespace furl::app
