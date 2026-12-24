//! The roll: a ribbon wound into a spiral, seen from the end, with a flat tail. One ribbon, one geometry; views only say how
//! much of it is wound up.
use std::f32::consts::PI;

use windows::Win32::Graphics::Direct2D::Common::*;
use windows::Win32::Graphics::Direct2D::*;
use windows_numerics::Vector2;

use super::canvas::{Canvas, translation, vector};
use super::theme::{Color, Theme, Tok};
use crate::base::geom::*;
use crate::base::kinds::Kind;

/// Part of the thickness that lies in the ribbon's own shade.
const UNDERSIDE: f32 = 0.24;

/// A stretch of ribbon in one colour. Shares add up to 1, from the core outwards to the tail.
#[derive(Clone, Copy, PartialEq, Debug)]
pub struct Band {
    pub color: Color,
    pub share: f32,
}
pub const fn band(color: Color, share: f32) -> Band {
    Band { color, share }
}

/// The same, by content; this is an archive's fingerprint.
#[derive(Clone, Copy, PartialEq, Debug)]
pub struct Stripe {
    pub kind: Kind,
    pub share: f32,
}

pub fn bands_of(theme: &Theme, stripes: &[Stripe]) -> Vec<Band> {
    if stripes.is_empty() {
        return vec![band(theme[Tok::Surface3], 1.0)];
    }
    stripes.iter().map(|s| band(theme.ribbon(s.kind), s.share)).collect()
}
/// Coral with a cream inner turn.
pub fn brand_bands(theme: &Theme) -> Vec<Band> {
    vec![band(theme.roll_cream, 0.20), band(theme.roll_coral, 0.80)]
}

/// Collects one stretch of ribbon as cubic curves given positions and tangents.
struct Curve(Option<(ID2D1PathGeometry1, ID2D1GeometrySink)>);
impl Curve {
    fn begin(c: &Canvas, p: Vector2) -> Self {
        let geometry = unsafe { c.gfx.factory().CreatePathGeometry() };
        let curve = Self(geometry.and_then(|g| unsafe { g.Open() }.map(|sink| (g, sink))).ok());
        if let Some((_, sink)) = &curve.0 {
            unsafe { sink.BeginFigure(p, D2D1_FIGURE_BEGIN_HOLLOW) };
        }
        curve
    }
    /// From the current point; `t0` and `t1` are derivatives over the whole step.
    fn hermite(&self, p0: Vector2, t0: Vector2, p1: Vector2, t1: Vector2) {
        let Some((_, sink)) = &self.0 else { return };
        let segment = D2D1_BEZIER_SEGMENT {
            point1: vector(p0.x + t0.x / 3.0, p0.y + t0.y / 3.0),
            point2: vector(p1.x - t1.x / 3.0, p1.y - t1.y / 3.0),
            point3: p1,
        };
        unsafe { sink.AddBezier(&segment) };
    }
    fn end(self) -> Option<ID2D1PathGeometry1> {
        let (geometry, sink) = self.0?;
        unsafe {
            sink.EndFigure(D2D1_FIGURE_END_OPEN);
            _ = sink.Close();
        }
        Some(geometry)
    }
}

struct Piece {
    curve: Option<ID2D1PathGeometry1>,
    color: Color,
    first: bool,
    last: bool,
}

/// Paints the ribbon in its shade, then the lit face a little thinner and higher, so the shade shows along the lower edge
/// everywhere: under the top of each turn, under the bottom, and under the flat part.
fn paint(c: &Canvas, pieces: &[Piece], thickness: f32) {
    let stroke = |p: &Piece, color, width| {
        if let Some(curve) = &p.curve {
            c.path_stroke(curve, color, width, p.first, p.last);
        }
    };
    pieces.iter().for_each(|p| stroke(p, c.theme.under(p.color), thickness));
    let shade = thickness * UNDERSIDE;
    let _up = c.transform(translation(0.0, -shade / 2.0));
    pieces.iter().for_each(|p| stroke(p, p.color, thickness - shade));
}

/// Calls `draw(from, to, color, first, last)` for every band that overlaps [0, high] of a ribbon of length `total`.
fn each_band(bands: &[Band], total: f32, high: f32, mut draw: impl FnMut(f32, f32, Color, bool, bool)) {
    let mut at = 0.0;
    for (i, band) in bands.iter().enumerate() {
        let from: f32 = at;
        let last = i + 1 == bands.len();
        at = if last { total } else { at + band.share * total };
        let (a, b) = (from.max(0.0), at.min(high));
        if b > a {
            draw(a, b, band.color, i == 0, last);
        }
    }
}
/// Goes from one place to another in equal steps, none of them longer than `longest`.
fn walk(from: f32, to: f32, longest: f32, mut step_to: impl FnMut(f32, f32)) {
    let steps = ((to - from) / longest).ceil().max(1.0) as i32;
    let step = (to - from) / steps as f32;
    for i in 0..steps {
        step_to(from + step * i as f32, step);
    }
}

#[derive(Clone, Copy, PartialEq, Debug)]
pub struct Roll {
    pitch: f32,
    thickness: f32,
    core: f32,
    length: f32,
    rest: f32,
    start: f32,
}
impl Roll {
    /// `outer` is the outside radius when wound up; the ribbon thickness follows from the number of turns. `tail` is the flat
    /// part that stays out at rest, in outside radii, measured from where it touches the roll.
    pub fn with(outer: f32, turns: f32, core: f32, gap: f32, tail: f32) -> Self {
        // outer = core + turns * pitch + thickness / 2, with everything measured in pitches.
        let pitch = outer / (core + turns + (1.0 - gap) / 2.0);
        let core = core * pitch;
        let full = 2.0 * PI * turns;
        let rest = core * full + pitch * full * full / (4.0 * PI);
        Self {
            pitch,
            thickness: pitch * (1.0 - gap),
            core,
            length: rest + tail * outer,
            rest,
            start: core * 2.0 * PI * 0.9,
        }
    }
    /// The same outside radius with a ribbon of exactly this thickness; the number of turns gives way.
    pub fn of_thickness(outer: f32, thickness: f32, core: f32, gap: f32, tail: f32) -> Self {
        let pitch = thickness / (1.0 - gap);
        Self::with(outer, (outer / pitch - core - (1.0 - gap) / 2.0).max(0.9), core, gap, tail)
    }
    /// A roll that suits a small square of `size` DIPs. Its ribbon covers whole pixels where it lies flat.
    pub fn fitted(size: f32, scale: f32) -> Self {
        // Few, thick turns when small: a 20 px roll with eight turns is mud.
        let turns = match size {
            ..18.0 => 2.0,
            ..34.0 => 2.6,
            ..80.0 => 4.0,
            _ => 6.5,
        };
        let (gap, core) = if size < 34.0 { (0.24, 0.95) } else { (0.19, 1.1) };
        let wanted = Self::with(size / 2.0, turns, core, gap, 1.35).thickness * scale;
        Self::of_thickness(size / 2.0, wanted.round().max(1.0) / scale, core, gap, 1.35)
    }

    /// Wound length when finished.
    pub fn rest(&self) -> f32 {
        self.rest
    }
    /// Wound length of the first curl.
    pub fn start(&self) -> f32 {
        self.start
    }
    pub fn thickness(&self) -> f32 {
        self.thickness
    }
    /// Angle wound at length u.
    fn theta(&self, u: f32) -> f32 {
        ((self.core * self.core + u.max(0.0) * self.pitch / PI).sqrt() - self.core) * 2.0 * PI / self.pitch
    }
    /// Outside radius with this much wound up.
    pub fn radius_at(&self, wound: f32) -> f32 {
        (self.core * self.core + wound.max(0.0) * self.pitch / PI).sqrt() + self.thickness / 2.0
    }
    /// Radius gained per radian.
    fn growth(&self) -> f32 {
        self.pitch / (2.0 * PI)
    }
    /// How far to the right of its centre a roll lets go of the ribbon.
    fn lift(&self, wound: f32) -> f32 {
        let (k, outer) = (self.growth(), self.core + self.growth() * self.theta(wound));
        outer * outer.atan2(k).cos()
    }

    /// Draws the ribbon: wound up to `wound`, flat after that. `x_at(s)` says where a flat point lies, `y_at(x, s)` how high; the
    /// spiral is put where the flat part begins.
    fn weave(
        &self, c: &Canvas, wound: f32, visible: f32, thickness: f32, bands: &[Band], x_at: impl Fn(f32) -> f32,
        y_at: impl Fn(f32, f32) -> f32,
    ) {
        let k = self.growth();
        let end = self.theta(wound);
        let outer = self.core + k * end;
        // The ribbon leaves the spiral where its tangent is level, a hair to the right of the lowest point.
        let contact = outer.atan2(k);
        let lift = x_at(wound);
        let centre = vector(lift - outer * contact.cos(), y_at(lift, wound) - outer * contact.sin());

        let at = |th: f32| {
            let (r, phi) = (self.core + k * th, contact + (end - th));
            vector(centre.x + r * phi.cos(), centre.y + r * phi.sin())
        };
        let tangent = |th: f32, step: f32| {
            let (r, phi) = (self.core + k * th, contact + (end - th));
            vector((k * phi.cos() + r * phi.sin()) * step, (k * phi.sin() - r * phi.cos()) * step)
        };
        let flat = |s: f32| {
            let x = x_at(s);
            vector(x, y_at(x, s))
        };
        let slope = |s: f32, step: f32| {
            let (p, q) = (flat(s - 0.5), flat(s + 0.5));
            vector((q.x - p.x) * step, (q.y - p.y) * step)
        };

        let mut pieces = Vec::new();
        each_band(bands, self.length, visible, |a, mut b, color, first, last| {
            // Every stretch runs on a little under the next one, so no background shines through the joint.
            if !last {
                b = (b + 0.7).min(visible);
            }
            let curve;
            if a < wound {
                curve = Curve::begin(c, at(self.theta(a)));
                walk(self.theta(a), self.theta(b.min(wound)), PI / 5.0, |t, step| {
                    curve.hermite(at(t), tangent(t, step), at(t + step), tangent(t + step, step));
                });
            } else {
                curve = Curve::begin(c, flat(a));
            }
            if b > wound {
                walk(a.max(wound), b, 24.0, |s, step| {
                    curve.hermite(flat(s), slope(s, step), flat(s + step), slope(s + step, step));
                });
            }
            pieces.push(Piece { curve: curve.end(), color, first, last: last && b >= self.length });
        });
        paint(c, &pieces, thickness);
    }

    /// The flat ribbon lies with its centre line at `ground.y`; the roll sits on it, centred on `ground.x`. `right` is where
    /// the visible area ends. `ripple` lets a long flat part keep a little of its old curl.
    pub fn draw(&self, c: &Canvas, ground: Point, wound: f32, bands: &[Band], right: f32, ripple: f32) {
        let wound = wound.clamp(0.0, self.length);
        let lift = ground.x + self.lift(wound);
        let visible = self.length.min(wound + (right - lift).max(0.0) + self.thickness);
        let x_at = |s| lift + s - wound;
        self.weave(c, wound, visible, self.thickness, bands, x_at, |x, s| {
            if ripple > 0.0 { ground.y + ripple * wave_at(s, x - lift, self.length - wound) } else { ground.y }
        });
    }

    /// The end of an extraction. From the first curl at `ground` (t = 0) to all of the ribbon lying flat, scaled to fit the
    /// width of `rest` on the line `rest.y` (t = 1).
    pub fn draw_unfurl(&self, c: &Canvas, t: f32, ground: Point, rest: Rect, bands: &[Band], right: f32, ripple: f32) {
        // What is left of the curl opens while every flat point glides to its place in the final, shorter picture.
        let wound = self.start * (1.0 - t);
        let lift = ground.x + self.lift(self.start);
        let x_at = |s: f32| {
            let (now, then) = (lift + s - wound, rest.x + rest.w * s / self.length);
            now + (then - now) * t
        };
        // DIPs per DIP of ribbon by now
        let per = (x_at(self.length) - x_at(wound)) / (self.length - wound);
        let visible = self.length.min(wound + ((right - x_at(wound)).max(0.0) + self.thickness) / per);
        let level = ground.y + (rest.y - ground.y) * t;
        self.weave(c, wound, visible, self.thickness + 3.0 * t, bands, x_at, |x, s| {
            let phase = 2.0 * PI * (x - rest.x) / rest.w;
            level
                + ripple * wave_at(s, x - x_at(wound), self.length - wound) * (1.0 - t)
                + 6.0 * t * (phase * 1.1 + 0.7).sin()
        });
    }

    /// The finished roll, tail included, centred in `area` the way the eye sees it. `turn` unwinds it by that length.
    pub fn draw_still(&self, c: &Canvas, area: Rect, bands: &[Band], turn: f32) {
        // The tail sticks out to the right; shift the roll left by a part of that so the whole looks centred.
        let over = (self.length - self.rest) - self.radius_at(self.rest);
        self.draw_at(c, area, area.x + area.w / 2.0 - over.max(0.0) * 0.5, bands, turn);
    }
    /// The same with its left edge on the area's left edge.
    pub fn draw_still_left(&self, c: &Canvas, area: Rect, bands: &[Band], turn: f32) {
        self.draw_at(c, area, area.x + self.radius_at(self.rest), bands, turn);
    }
    fn draw_at(&self, c: &Canvas, area: Rect, x: f32, bands: &[Band], turn: f32) {
        let y = c.snap(area.y + area.h / 2.0 + self.radius_at(self.rest)) - self.thickness / 2.0;
        self.draw(c, point(x, y), self.rest - turn, bands, 1e6, 0.0);
    }
}

/// Waves that sit in the ribbon and travel with it. The roll pulls it straight where it takes it up, and what is left at the end
/// lies flat.
fn wave_at(s: f32, distance: f32, flat_length: f32) -> f32 {
    let t = (distance / 220.0).clamp(0.0, 1.0);
    let rest = ((flat_length - 260.0) / 500.0).clamp(0.0, 1.0);
    t * t * (3.0 - 2.0 * t) * rest * (s * (2.0 * PI / 330.0)).sin()
}

/// How a flat ribbon lies.
#[derive(Clone, Copy, Debug)]
pub struct Wave {
    pub amplitude: f32,
    /// Of one wave.
    pub length: f32,
    pub phase: f32,
    /// A single hump in the middle, for "something is about to land here".
    pub lift: f32,
}
impl Default for Wave {
    fn default() -> Self {
        Self { amplitude: 0.0, length: 520.0, phase: 0.0, lift: 0.0 }
    }
}
/// A flat ribbon from `x0` to `x1` whose centre line is around `y`.
pub fn draw_ribbon(c: &Canvas, x0: f32, x1: f32, y: f32, thickness: f32, wave: &Wave, bands: &[Band]) {
    let (k, width) = (2.0 * PI / wave.length, x1 - x0);
    let height = |x: f32| {
        let hump = (PI * ((x - x0) / width)).sin();
        y - wave.lift * hump * hump
            + wave.amplitude * (k * x + wave.phase).sin()
            + wave.amplitude * 0.35 * (k * 0.43 * x + wave.phase * 0.6 + 1.3).sin()
    };
    let slope = |x: f32| height(x + 0.5) - height(x - 0.5);
    let mut pieces = Vec::new();
    each_band(bands, width, width, |a, mut b, color, first, last| {
        if !last {
            b = (b + 0.7).min(width);
        }
        let curve = Curve::begin(c, vector(x0 + a, height(x0 + a)));
        let steps = ((b - a) / 36.0).ceil().max(1.0) as i32;
        let step = (b - a) / steps as f32;
        for i in 0..steps {
            let s0 = x0 + a + step * i as f32;
            let s1 = s0 + step;
            let (t0, t1) = (vector(step, slope(s0) * step), vector(step, slope(s1) * step));
            curve.hermite(vector(s0, height(s0)), t0, vector(s1, height(s1)), t1);
        }
        pieces.push(Piece { curve: curve.end(), color, first, last });
    });
    paint(c, &pieces, thickness);
}

/// Closed figures out of straight lines and round corners, for the icons.
pub struct Outline(ID2D1PathGeometry1, ID2D1GeometrySink);
impl Outline {
    pub fn begin(c: &Canvas, x: f32, y: f32) -> Option<Self> {
        let geometry = unsafe { c.gfx.factory().CreatePathGeometry() }.ok()?;
        let sink = unsafe { geometry.Open() }.ok()?;
        unsafe { sink.BeginFigure(vector(x, y), D2D1_FIGURE_BEGIN_FILLED) };
        Some(Self(geometry, sink))
    }
    pub fn line(&self, x: f32, y: f32) -> &Self {
        unsafe { self.1.AddLine(vector(x, y)) };
        self
    }
    /// A quarter of a circle to there, clockwise.
    pub fn corner(&self, x: f32, y: f32, radius: f32) -> &Self {
        let arc = D2D1_ARC_SEGMENT {
            point: vector(x, y),
            size: D2D_SIZE_F { width: radius, height: radius },
            rotationAngle: 0.0,
            sweepDirection: D2D1_SWEEP_DIRECTION_CLOCKWISE,
            arcSize: D2D1_ARC_SIZE_SMALL,
        };
        unsafe { self.1.AddArc(&arc) };
        self
    }
    pub fn close(self) -> ID2D1PathGeometry1 {
        unsafe {
            self.1.EndFigure(D2D1_FIGURE_END_CLOSED);
            _ = self.1.Close();
        }
        self.0
    }
}
