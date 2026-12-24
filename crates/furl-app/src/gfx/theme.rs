//! Colour tokens. Widgets name a token, never a raw colour, so both themes and high contrast come for free.
use std::ops::Index;

use windows::Win32::Graphics::Direct2D::Common::D2D1_COLOR_F;
use windows::Win32::Graphics::Gdi::*;

use crate::base::kinds::{KINDS, Kind};

#[derive(Clone, Copy, PartialEq, Debug, Default)]
pub struct Color {
    pub r: f32,
    pub g: f32,
    pub b: f32,
    pub a: f32,
}
impl Color {
    pub const fn hex(rgb: u32) -> Self {
        const fn part(byte: u32) -> f32 {
            (byte & 255) as f32 / 255.0
        }
        Self { r: part(rgb >> 16), g: part(rgb >> 8), b: part(rgb), a: 1.0 }
    }
    pub const fn black(a: f32) -> Self {
        Self { r: 0.0, g: 0.0, b: 0.0, a }
    }
    pub const fn alpha(self, k: f32) -> Self {
        Self { a: self.a * k, ..self }
    }
    pub const fn mix(self, o: Color, t: f32) -> Self {
        Self {
            r: self.r + (o.r - self.r) * t,
            g: self.g + (o.g - self.g) * t,
            b: self.b + (o.b - self.b) * t,
            a: self.a + (o.a - self.a) * t,
        }
    }
    /// This colour painted over an opaque one.
    pub const fn over(self, under: Color) -> Self {
        let a = self.a;
        Self {
            r: self.r * a + under.r * (1.0 - a),
            g: self.g * a + under.g * (1.0 - a),
            b: self.b * a + under.b * (1.0 - a),
            a: 1.0,
        }
    }
    pub const fn d2d(self) -> D2D1_COLOR_F {
        D2D1_COLOR_F { r: self.r, g: self.g, b: self.b, a: self.a }
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Tok {
    Bg,
    Surface1,
    Surface2,
    Surface3,
    Line,
    LineStrong,
    Text1,
    Text2,
    Text3,
    Accent,
    AccentHover,
    AccentPressed,
    OnAccent,
    Focus,
    Good,
    Warn,
    Bad,
    Danger,
    CloseHover,
    OnDanger,
}
const TOKENS: usize = Tok::OnDanger as usize + 1;

#[derive(Clone, PartialEq, Debug)]
pub struct Theme {
    pub dark: bool,
    pub high_contrast: bool,
    pub tokens: [Color; TOKENS],
    /// For icons and text-sized marks.
    pub kinds: [Color; KINDS],
    /// The same hues for large areas: rolls, ribbons, composition bars.
    pub ribbons: [Color; KINDS],
    /// The brand roll.
    pub roll_coral: Color,
    pub roll_cream: Color,
}
impl Index<Tok> for Theme {
    type Output = Color;
    fn index(&self, t: Tok) -> &Color {
        &self.tokens[t as usize]
    }
}
impl Index<Kind> for Theme {
    type Output = Color;
    fn index(&self, k: Kind) -> &Color {
        &self.kinds[k as usize]
    }
}
impl Theme {
    pub fn ribbon(&self, k: Kind) -> Color {
        self.ribbons[k as usize]
    }
    /// One step darker, for the underside of a ribbon and pressed fills.
    pub fn under(&self, c: Color) -> Color {
        c.mix(Color::black(c.a), if self.dark { 0.30 } else { 0.22 })
    }
}

const WHITE: Color = Color::hex(0xFFFFFF);
const BLACK: Color = Color::hex(0x000000);

pub static DARK: Theme = {
    let kinds = [
        Color::hex(0x46C2AE),
        Color::hex(0x62A3FF),
        Color::hex(0xB394FF),
        Color::hex(0xF4BD54),
        Color::hex(0xFF7C9C),
        Color::hex(0x8E9AA8),
    ];
    Theme {
        dark: true,
        high_contrast: false,
        tokens: [
            Color::hex(0x0F1216), // bg
            Color::hex(0x161B21), // surface1
            Color::hex(0x1F2730), // surface2
            Color::hex(0x2B3541), // surface3
            WHITE.alpha(0.09),    // line
            WHITE.alpha(0.20),    // line_strong
            Color::hex(0xF2F4F7), // text1
            Color::hex(0xA9B4C0), // text2
            Color::hex(0x7E8A97), // text3
            Color::hex(0xFF7A4D), // accent
            Color::hex(0xFF936D), // accent_hover
            Color::hex(0xE45F31), // accent_pressed
            Color::hex(0x1C0D06), // on_accent
            Color::hex(0xFFD2C1), // focus
            Color::hex(0x4CC38A), // good
            Color::hex(0xF5B83D), // warn
            Color::hex(0xFF6369), // bad
            Color::hex(0xD13A41), // danger
            Color::hex(0xC42B1C), // close_hover
            WHITE,                // on_danger
        ],
        kinds,
        ribbons: kinds,
        roll_coral: Color::hex(0xFF7A4D),
        roll_cream: Color::hex(0xFFE7D9),
    }
};
pub static LIGHT: Theme = Theme {
    dark: false,
    high_contrast: false,
    tokens: [
        Color::hex(0xF6F4F1), // bg
        Color::hex(0xFFFFFF), // surface1
        Color::hex(0xEFEBE6), // surface2
        Color::hex(0xE2DCD4), // surface3
        BLACK.alpha(0.10),    // line
        BLACK.alpha(0.24),    // line_strong
        Color::hex(0x1A1D21), // text1
        Color::hex(0x515963), // text2
        Color::hex(0x747D88), // text3
        Color::hex(0xD2451A), // accent
        Color::hex(0xB93A13), // accent_hover
        Color::hex(0x9A2E0D), // accent_pressed
        WHITE,                // on_accent
        Color::hex(0x7A2408), // focus
        Color::hex(0x18794E), // good
        Color::hex(0x9A6700), // warn
        Color::hex(0xCD2B31), // bad
        Color::hex(0xCD2B31), // danger
        Color::hex(0xC42B1C), // close_hover
        WHITE,                // on_danger
    ],
    kinds: [
        Color::hex(0x178A78),
        Color::hex(0x2368D1),
        Color::hex(0x7447D6),
        Color::hex(0xB47A06),
        Color::hex(0xC9355B),
        Color::hex(0x6B7683),
    ],
    // At icon size these must be dark to be read on white; spread over a whole roll that looks heavy.
    ribbons: [
        Color::hex(0x24A491),
        Color::hex(0x3F82EB),
        Color::hex(0x8D63E8),
        Color::hex(0xDFA021),
        Color::hex(0xE4557B),
        Color::hex(0x8A96A3),
    ],
    roll_coral: Color::hex(0xF2683A),
    roll_cream: Color::hex(0xFFCBAF),
};

#[derive(Clone, Copy, PartialEq, Debug)]
pub struct SystemColors {
    pub window: Color,
    pub text: Color,
    pub highlight: Color,
    pub on_highlight: Color,
    pub face: Color,
    pub gray: Color,
}
impl SystemColors {
    /// What Windows uses now.
    pub fn read() -> Self {
        let of = |index: SYS_COLOR_INDEX| {
            let c = unsafe { GetSysColor(index) };
            let part = |shift: u32| (c >> shift & 255) as f32 / 255.0;
            Color { r: part(0), g: part(8), b: part(16), a: 1.0 }
        };
        Self {
            window: of(COLOR_WINDOW),
            text: of(COLOR_WINDOWTEXT),
            highlight: of(COLOR_HIGHLIGHT),
            on_highlight: of(COLOR_HIGHLIGHTTEXT),
            face: of(COLOR_BTNFACE),
            gray: of(COLOR_GRAYTEXT),
        }
    }
}

pub fn high_contrast(colors: &SystemColors) -> Theme {
    let SystemColors { window, text, highlight, on_highlight, face, gray } = *colors;
    let mut t = if luminance(window) < 0.4 { DARK.clone() } else { LIGHT.clone() };
    t.high_contrast = true;
    // Hover needs a colour of its own; in most contrast themes the button face is the window colour again.
    let hover = if contrast(face, window) > 1.1 { face } else { window.mix(highlight, 0.2) };
    for (token, c) in [
        (Tok::Bg, window),
        (Tok::Surface1, window),
        (Tok::Surface2, hover),
        (Tok::Surface3, window.mix(highlight, 0.45)),
        (Tok::Line, text.mix(window, 0.35)),
        (Tok::LineStrong, text),
        (Tok::Text1, text),
        (Tok::Text2, text),
        (Tok::Text3, gray),
        (Tok::Accent, highlight),
        (Tok::AccentHover, highlight.mix(text, 0.25)),
        (Tok::AccentPressed, highlight.mix(window, 0.25)),
        (Tok::OnAccent, on_highlight),
        (Tok::Focus, text),
    ] {
        t.tokens[token as usize] = c;
    }
    t
}

fn luminance(c: Color) -> f64 {
    let channel = |c: f32| {
        let v = f64::from(c);
        if v <= 0.04045 { v / 12.92 } else { ((v + 0.055) / 1.055).powf(2.4) }
    };
    0.2126 * channel(c.r) + 0.7152 * channel(c.g) + 0.0722 * channel(c.b)
}
/// WCAG contrast ratio of two opaque colours.
pub fn contrast(a: Color, b: Color) -> f64 {
    let (a, b) = (luminance(a), luminance(b));
    (a.max(b) + 0.05) / (a.min(b) + 0.05)
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Every text can be read on everything that it is written on.
    #[test]
    fn contrasts() {
        let contrasty = SystemColors {
            window: BLACK,
            text: WHITE,
            highlight: Color::hex(0xD6B4FD),
            on_highlight: Color::hex(0x2B2B2B),
            face: BLACK,
            gray: Color::hex(0xA6A6A6),
        };
        for theme in [&DARK, &LIGHT, &high_contrast(&contrasty)] {
            let at_least = |ratio: f64, ink: Color, paper: Color, what: &str| {
                let found = contrast(ink, paper);
                assert!(found >= ratio, "{what}, dark {}: {found:.2}", theme.dark);
            };
            for ink in [Tok::Text1, Tok::Text2] {
                for paper in [Tok::Bg, Tok::Surface1, Tok::Surface2, Tok::Surface3] {
                    at_least(4.5, theme[ink], theme[paper], &format!("{ink:?} on {paper:?}"));
                }
            }
            for fill in [Tok::Accent, Tok::AccentHover, Tok::AccentPressed] {
                at_least(4.5, theme[Tok::OnAccent], theme[fill], &format!("{fill:?}"));
            }
            at_least(4.5, theme[Tok::OnDanger], theme[Tok::Danger], "a dangerous button");
            at_least(4.5, theme[Tok::Bad], theme[Tok::Bg], "an error");
            at_least(3.0, theme[Tok::Focus], theme[Tok::Bg], "the ring around what has the focus");
            for kind in Kind::ALL {
                at_least(3.0, theme[kind], theme[Tok::Bg], &format!("{kind:?}"));
            }
        }
        for theme in [&DARK, &LIGHT] {
            assert!(contrast(theme[Tok::Focus], theme[Tok::Accent]) >= 1.4, "the ring around an accent button");
        }
    }
}
