//! The app icon and the document icon, drawn in code at each size.
use super::canvas::{Canvas, geometry_of};
use super::roll::*;
use super::theme::Color;
use crate::base::geom::*;

const INK: Color = Color::hex(0x141A21);
const INK_EDGE: Color = Color::hex(0x2A3440);
const CORAL: Color = Color::hex(0xFF7A4D);
const CREAM: Color = Color::hex(0xFFEBDD);
const PAPER: Color = Color::hex(0xFBF8F4);
const PAPER_EDGE: Color = Color::hex(0xCFC6BB);
const FOLD: Color = Color::hex(0xE6DED3);

/// A coral roll on a deep ink rounded square.
pub fn draw_app_icon(c: &Canvas, size: f32) {
    let all = rect(0.0, 0.0, size, size);
    let radius = size * 0.225;
    c.fill(all, INK, radius);
    // Fewer, thicker turns as the icon gets smaller, so that each keeps at least two pixels.
    let tiny = size <= 24.0;
    let (turns, gap) = match size {
        ..=16.0 => (1.15, 0.34),
        ..=24.0 => (1.4, 0.30),
        ..=40.0 => (1.75, 0.24),
        ..=48.0 => (2.1, 0.24),
        ..=64.0 => (2.1, 0.20),
        _ => (2.6, 0.20),
    };
    let outer = size * if tiny { 0.385 } else { 0.37 };
    // The ribbon runs in from the right edge of the square and is rolled up in the middle of it. Its flat part covers whole
    // pixels.
    let core = if tiny { 0.62 } else { 0.72 };
    let thickness = Roll::with(outer, turns, core, gap, 1.35).thickness().round().max(2.0);
    let roll = Roll::of_thickness(outer, thickness, core, gap, 4.0);
    let bands = [band(CREAM, if tiny { 0.20 } else { 0.17 }), band(CORAL, 0.80)];
    if let Some(square) = c.rounded(all, radius) {
        let _within = c.within(&geometry_of(&square));
        let bottom = (size * 0.5 + outer).round();
        let ground = point(size * 0.47, bottom - roll.thickness() / 2.0);
        roll.draw(c, ground, roll.rest(), &bands, size * 1.1, 0.0);
    }
    if size >= 32.0 {
        c.stroke_wide(all, INK_EDGE, radius, (size / 128.0).max(1.0));
    }
}

/// A sheet of paper with the roll on it, for .furl files.
pub fn draw_document_icon(c: &Canvas, size: f32) {
    // The outline is centred on half pixels so that its sides are crisp.
    let line = (size / 96.0).round().max(1.0);
    let (w, h) = ((size * 0.74 / 2.0).round() * 2.0 - line, (size * 0.94).round() - line);
    let fold = (size * 0.22).round();
    let (x, y, r) = ((size - w) / 2.0, ((size - h) / 2.0).floor() + line / 2.0, size * 0.05);
    let Some(sheet) = Outline::begin(c, x + r, y) else { return };
    sheet.line(x + w - fold, y).line(x + w, y + fold);
    sheet.line(x + w, y + h - r).corner(x + w - r, y + h, r);
    sheet.line(x + r, y + h).corner(x, y + h - r, r);
    sheet.line(x, y + r).corner(x + r, y, r);
    let sheet = sheet.close();
    c.path(&sheet, PAPER);
    let Some(ear) = Outline::begin(c, x + w - fold, y) else { return };
    ear.line(x + w, y + fold).line(x + w - fold, y + fold);
    c.path(&ear.close(), FOLD);
    c.path_stroke(&sheet, PAPER_EDGE, line, false, false);

    let outer = size * 0.25;
    let turns = match size {
        ..=24.0 => 1.15,
        ..=48.0 => 1.7,
        _ => 2.4,
    };
    let gap = if size <= 32.0 { 0.28 } else { 0.20 };
    let thickness = Roll::with(outer, turns, 0.7, gap, 1.35).thickness().round().max(1.5);
    let roll = Roll::of_thickness(outer, thickness, 0.7, gap, 1.22);
    let bands = [band(Color::hex(0xFFC4A8), 0.20), band(CORAL, 0.80)];
    roll.draw_still(c, rect(x, y + h * 0.32, w, h * 0.60), &bands, 0.0);
}
