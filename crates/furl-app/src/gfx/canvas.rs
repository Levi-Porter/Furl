//! What widgets draw with: Direct2D in DIPs, snapped to device pixels, coloured by theme tokens.
use std::cell::Cell;
use std::ops::Index;
use std::rc::Rc;

use windows::Win32::Graphics::Direct2D::Common::*;
use windows::Win32::Graphics::Direct2D::*;
use windows::Win32::Graphics::DirectWrite::*;
use windows::core::Interface;
use windows_numerics::{Matrix3x2, Vector2};

use super::device::{Device, Gfx};
use super::icons::Icon;
use super::text::{Align, TextEngine, TextStyle};
use super::theme::{Color, Theme, Tok};
use crate::base::geom::*;
use crate::base::kinds::Kind;
use crate::ui::anim::Fade;

pub struct Canvas<'a> {
    pub gfx: &'a Gfx,
    pub text_engine: &'a TextEngine,
    pub theme: &'a Theme,
    device: Rc<Device>,
    pub scale: f32,
    pub now: f64,
    frame_wanted: Cell<bool>,
}
impl Index<Tok> for Canvas<'_> {
    type Output = Color;
    fn index(&self, t: Tok) -> &Color {
        &self.theme[t]
    }
}
impl Index<Kind> for Canvas<'_> {
    type Output = Color;
    fn index(&self, k: Kind) -> &Color {
        &self.theme[k]
    }
}

fn d2d(r: &Rect) -> D2D_RECT_F {
    D2D_RECT_F { left: r.x, top: r.y, right: r.right(), bottom: r.bottom() }
}
fn rounded(r: &Rect, radius: f32) -> D2D1_ROUNDED_RECT {
    let radius = radius.min(r.w / 2.0).min(r.h / 2.0);
    D2D1_ROUNDED_RECT { rect: d2d(r), radiusX: radius, radiusY: radius }
}
pub fn vector(x: f32, y: f32) -> Vector2 {
    Vector2 { x, y }
}
pub fn translation(dx: f32, dy: f32) -> Matrix3x2 {
    Matrix3x2 { m11: 1.0, m12: 0.0, m21: 0.0, m22: 1.0, m31: dx, m32: dy }
}

impl<'a> Canvas<'a> {
    pub fn new(
        gfx: &'a Gfx, text_engine: &'a TextEngine, theme: &'a Theme, scale: f32, now: f64,
    ) -> windows::core::Result<Self> {
        let device = gfx.ensure()?;
        Ok(Self { gfx, text_engine, theme, device, scale, now, frame_wanted: Cell::new(false) })
    }
    pub fn dc(&self) -> &ID2D1DeviceContext {
        &self.device.dc
    }

    // ---- animation: anything still moving asks for one more frame

    pub fn request_frame(&self) {
        self.frame_wanted.set(true);
    }
    pub fn frame_wanted(&self) -> bool {
        self.frame_wanted.get()
    }
    pub fn follow(&self, f: &Cell<Fade>) -> f32 {
        let f = f.get();
        if f.moving(self.now) {
            self.request_frame();
        }
        f.at(self.now)
    }

    // ---- snapping

    pub fn snap(&self, v: f32) -> f32 {
        (v * self.scale).round() / self.scale
    }
    pub fn snap_rect(&self, r: &Rect) -> Rect {
        let (l, t) = (self.snap(r.x), self.snap(r.y));
        rect(l, t, self.snap(r.right()) - l, self.snap(r.bottom()) - t)
    }
    pub fn hairline(&self) -> f32 {
        self.scale.floor().max(1.0) / self.scale
    }

    // ---- shapes

    fn brush(&self, c: Color) -> &ID2D1SolidColorBrush {
        unsafe { self.device.brush.SetColor(&c.d2d()) };
        &self.device.brush
    }
    pub fn fill(&self, r: Rect, c: Color, radius: f32) {
        if r.is_empty() || c.a <= 0.0 {
            return;
        }
        let s = self.snap_rect(&r);
        if s.is_empty() {
            return;
        }
        unsafe {
            if radius > 0.0 {
                self.dc().FillRoundedRectangle(&rounded(&s, radius), self.brush(c));
            } else {
                self.dc().FillRectangle(&d2d(&s), self.brush(c));
            }
        }
    }
    /// Not snapped: for things in motion.
    pub fn fill_exact(&self, r: Rect, c: Color, radius: f32) {
        if !r.is_empty() && c.a > 0.0 {
            unsafe { self.dc().FillRoundedRectangle(&rounded(&r, radius), self.brush(c)) };
        }
    }
    /// Inside `r`, one hairline wide.
    pub fn stroke(&self, r: Rect, c: Color, radius: f32) {
        self.stroke_wide(r, c, radius, 0.0);
    }
    pub fn stroke_wide(&self, r: Rect, c: Color, radius: f32, width: f32) {
        if r.is_empty() || c.a <= 0.0 {
            return;
        }
        let w = if width > 0.0 { (width * self.scale).round().max(1.0) / self.scale } else { self.hairline() };
        let s = self.snap_rect(&r).inset(w / 2.0);
        unsafe {
            if radius > 0.0 {
                self.dc().DrawRoundedRectangle(&rounded(&s, radius - w / 2.0), self.brush(c), w, None);
            } else {
                self.dc().DrawRectangle(&d2d(&s), self.brush(c), w, None);
            }
        }
    }
    /// A dashed outline, for places where something can be put.
    pub fn dashes(&self, r: Rect, c: Color, radius: f32, width: f32) {
        let properties = D2D1_STROKE_STYLE_PROPERTIES {
            lineJoin: D2D1_LINE_JOIN_ROUND,
            miterLimit: 10.0,
            dashStyle: D2D1_DASH_STYLE_CUSTOM,
            ..Default::default()
        };
        let factory: &ID2D1Factory = self.gfx.factory();
        let s = self.snap_rect(&r).inset(0.5);
        unsafe {
            if let Ok(style) = factory.CreateStrokeStyle(&properties, Some(&[5.0, 4.0])) {
                self.dc().DrawRoundedRectangle(&rounded(&s, radius), self.brush(c), width, &style);
            }
        }
    }
    pub fn hline(&self, x0: f32, x1: f32, y: f32, c: Color) {
        let t = self.snap(y);
        let r = D2D_RECT_F { left: self.snap(x0), top: t, right: self.snap(x1), bottom: t + self.hairline() };
        unsafe { self.dc().FillRectangle(&r, self.brush(c)) };
    }
    pub fn vline(&self, x: f32, y0: f32, y1: f32, c: Color) {
        let l = self.snap(x);
        let r = D2D_RECT_F { left: l, top: self.snap(y0), right: l + self.hairline(), bottom: self.snap(y1) };
        unsafe { self.dc().FillRectangle(&r, self.brush(c)) };
    }
    pub fn circle(&self, centre: Point, radius: f32, c: Color) {
        let e = D2D1_ELLIPSE { point: vector(centre.x, centre.y), radiusX: radius, radiusY: radius };
        unsafe { self.dc().FillEllipse(&e, self.brush(c)) };
    }
    pub fn ring(&self, centre: Point, radius: f32, c: Color, width: f32) {
        let r = radius - width / 2.0;
        let e = D2D1_ELLIPSE { point: vector(centre.x, centre.y), radiusX: r, radiusY: r };
        unsafe { self.dc().DrawEllipse(&e, self.brush(c), width, None) };
    }
    pub fn path(&self, g: &ID2D1PathGeometry1, c: Color) {
        unsafe { self.dc().FillGeometry(g, self.brush(c), None) };
    }
    pub fn path_stroke(&self, g: &ID2D1PathGeometry1, c: Color, width: f32, round_start: bool, round_end: bool) {
        unsafe { self.dc().DrawGeometry(g, self.brush(c), width, self.gfx.stroke(round_start, round_end)) };
    }
    /// The soft shadow under things that float.
    pub fn shadow(&self, r: Rect, radius: f32, blur: f32, dy: f32, opacity: f32) {
        let recorder = &self.device.recorder;
        let draw = || unsafe {
            let shape = recorder.CreateCommandList()?;
            let effect = self.dc().CreateEffect(&CLSID_D2D1Shadow)?;
            recorder.SetTarget(&shape);
            recorder.BeginDraw();
            recorder.FillRoundedRectangle(&rounded(&r, radius), self.brush(Color::black(1.0)));
            let drawn = recorder.EndDraw(None, None);
            recorder.SetTarget(None);
            drawn?;
            shape.Close()?;
            effect.SetInput(0, &shape, true);
            let set = |property: D2D1_SHADOW_PROP, value: &[u8]| {
                effect.SetValue(property.0 as u32, D2D1_PROPERTY_TYPE_UNKNOWN, value)
            };
            set(D2D1_SHADOW_PROP_BLUR_STANDARD_DEVIATION, &(blur / 2.0).to_ne_bytes())?;
            let color = [0.0, 0.0, 0.0, opacity].map(f32::to_ne_bytes);
            set(D2D1_SHADOW_PROP_COLOR, color.as_flattened())?;
            set(D2D1_SHADOW_PROP_OPTIMIZATION, &D2D1_SHADOW_OPTIMIZATION_BALANCED.0.to_ne_bytes())?;
            let (smooth, over) = (D2D1_INTERPOLATION_MODE_LINEAR, D2D1_COMPOSITE_MODE_SOURCE_OVER);
            self.dc().DrawImage(&effect.GetOutput()?, Some(&vector(0.0, dy)), None, smooth, over);
            windows::core::Result::Ok(())
        };
        _ = draw();
    }
    /// Keyboard focus ring just outside `r`.
    pub fn focus_ring(&self, r: Rect, radius: f32, opacity: f32) {
        self.stroke_wide(r.inset(-3.0), self[Tok::Focus].alpha(opacity), radius + 3.0, 2.0);
    }

    // ---- text and icons

    /// Draws vertically centred in `r` and returns the width used.
    pub fn text(&self, r: Rect, s: &str, style: impl Into<TextStyle>, c: Color) -> f32 {
        let style = style.into();
        if s.is_empty() || r.w <= 0.0 {
            return 0.0;
        }
        let shaped = self.text_engine.shape(s, style, r.w);
        // The line box has more room above the capitals than below the baseline, which makes text in a control look low; lift
        // it by a fraction of a pixel per size and let the baseline land on a whole pixel.
        let lift = self.text_engine.line_height(style.kind) * 0.03;
        let top = r.y + (r.h - shaped.height) / 2.0 - lift;
        let clip = if style.clip { D2D1_DRAW_TEXT_OPTIONS_CLIP } else { D2D1_DRAW_TEXT_OPTIONS_NONE };
        self.draw_text(&r, top, &shaped, style, c, clip)
    }
    pub fn text_top(&self, r: Rect, s: &str, style: impl Into<TextStyle>, c: Color) -> f32 {
        if s.is_empty() || r.w <= 0.0 {
            return 0.0;
        }
        let style = style.into();
        let shaped = self.text_engine.shape(s, style, r.w);
        self.draw_text(&r, r.y, &shaped, style, c, D2D1_DRAW_TEXT_OPTIONS_NONE)
    }
    fn draw_text(
        &self, r: &Rect, top: f32, shaped: &super::text::Shaped, style: TextStyle, c: Color,
        options: D2D1_DRAW_TEXT_OPTIONS,
    ) -> f32 {
        let Some(layout) = &shaped.layout else { return 0.0 };
        let top = self.snap(top + shaped.baseline) - shaped.baseline;
        let left = if style.align == Align::Start { self.snap(r.x) } else { r.x };
        let options = D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT | options;
        unsafe { self.dc().DrawTextLayout(vector(left, top), layout, self.brush(c), options) };
        shaped.width
    }
    pub fn icon(&self, r: Rect, icon: Icon, c: Color) {
        self.icon_sized(r, icon, c, 16.0);
    }
    pub fn icon_sized(&self, r: Rect, icon: Icon, c: Color, size: f32) {
        let Some(glyph) = self.text_engine.icon(icon) else { return };
        let (x, y) = (self.snap(r.x + (r.w - size) / 2.0), self.snap(r.y + (r.h - size) / 2.0));
        let run = DWRITE_GLYPH_RUN {
            fontFace: core::mem::ManuallyDrop::new(Some(glyph.face)),
            fontEmSize: size,
            glyphCount: 1,
            glyphIndices: &glyph.index,
            glyphAdvances: &size,
            glyphOffsets: core::ptr::null(),
            isSideways: false.into(),
            bidiLevel: 0,
        };
        let dc: &ID2D1RenderTarget = self.dc();
        let at = vector(x, y + size * glyph.ascent);
        unsafe { dc.DrawGlyphRun(at, &run, self.brush(c), DWRITE_MEASURING_MODE_NATURAL) };
        drop(core::mem::ManuallyDrop::into_inner(run.fontFace));
    }
    pub fn measure(&self, s: &str, style: impl Into<TextStyle>) -> Size {
        self.text_engine.measure(s, style)
    }
    pub fn measure_in(&self, s: &str, style: impl Into<TextStyle>, max_width: f32) -> Size {
        self.text_engine.measure_in(s, style, max_width)
    }

    // ---- scoped state

    #[must_use]
    pub fn clip(&self, r: Rect) -> Scope {
        unsafe { self.dc().PushAxisAlignedClip(&d2d(&self.snap_rect(&r)), D2D1_ANTIALIAS_MODE_ALIASED) };
        self.scope(What::Clip)
    }
    #[must_use]
    pub fn layer(&self, opacity: f32, bounds: Rect) -> Scope {
        if opacity >= 0.999 {
            return self.scope(What::Nothing);
        }
        self.push_layer(d2d(&bounds), None, opacity.max(0.0), D2D1_ANTIALIAS_MODE_ALIASED);
        self.scope(What::Layer)
    }
    pub fn rounded(&self, r: Rect, radius: f32) -> Option<ID2D1RoundedRectangleGeometry> {
        let shape = D2D1_ROUNDED_RECT { rect: d2d(&r), radiusX: radius, radiusY: radius };
        let factory: &ID2D1Factory = self.gfx.factory();
        unsafe { factory.CreateRoundedRectangleGeometry(&shape) }.ok()
    }
    /// Everything outside of the shape is cut off, with smooth edges.
    #[must_use]
    pub fn within(&self, shape: &ID2D1Geometry) -> Scope {
        const FAR: f32 = f32::MAX;
        let everywhere = D2D_RECT_F { left: -FAR, top: -FAR, right: FAR, bottom: FAR };
        self.push_layer(everywhere, Some(shape), 1.0, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        self.scope(What::Layer)
    }
    fn push_layer(&self, bounds: D2D_RECT_F, mask: Option<&ID2D1Geometry>, opacity: f32, edges: D2D1_ANTIALIAS_MODE) {
        let mut p = D2D1_LAYER_PARAMETERS1 {
            contentBounds: bounds,
            geometricMask: core::mem::ManuallyDrop::new(mask.cloned()),
            maskAntialiasMode: edges,
            maskTransform: translation(0.0, 0.0),
            opacity,
            opacityBrush: core::mem::ManuallyDrop::new(None),
            layerOptions: D2D1_LAYER_OPTIONS1_NONE,
        };
        unsafe {
            self.dc().PushLayer(&p, None);
            core::mem::ManuallyDrop::drop(&mut p.geometricMask);
        }
    }
    /// Applied before what is already there.
    #[must_use]
    pub fn transform(&self, m: Matrix3x2) -> Scope {
        let mut saved = Matrix3x2::default();
        unsafe {
            self.dc().GetTransform(&mut saved);
            self.dc().SetTransform(&(m * saved));
        }
        self.scope(What::Transform(saved))
    }
    fn scope(&self, what: What) -> Scope {
        Scope { dc: self.dc().clone(), what }
    }
}

enum What {
    Nothing,
    Clip,
    Layer,
    Transform(Matrix3x2),
}
/// Takes a clip, a layer or a transform back at its end.
pub struct Scope {
    dc: ID2D1DeviceContext,
    what: What,
}
impl Drop for Scope {
    fn drop(&mut self) {
        unsafe {
            match &self.what {
                What::Nothing => {}
                What::Clip => self.dc.PopAxisAlignedClip(),
                What::Layer => self.dc.PopLayer(),
                What::Transform(saved) => self.dc.SetTransform(saved),
            }
        }
    }
}
/// As the base class that some calls want.
pub fn geometry_of(g: &impl Interface) -> ID2D1Geometry {
    g.cast().unwrap()
}
