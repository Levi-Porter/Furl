//! DirectWrite with a small type ramp and a cache of shaped lines, so that a frame which repeats text (nearly all of them)
//! costs no shaping.
use std::cell::{Cell, RefCell};
use std::collections::HashMap;
use std::hash::{DefaultHasher, Hash, Hasher};
use std::rc::Rc;

use windows::Win32::Graphics::DirectWrite::*;
use windows::core::{BOOL, PCWSTR, Result, w};

use super::icons::Icon;
use crate::base::geom::{Size, size};

#[derive(Clone, Copy, PartialEq, Eq, Hash, Debug)]
pub enum Type {
    /// 56 light: the percentage of a running job.
    Huge,
    /// 28 semibold: view titles.
    Title,
    /// 18 semibold
    Heading,
    /// 14
    Body,
    BodyStrong,
    /// 13: list rows and buttons.
    Row,
    RowStrong,
    /// 12
    Caption,
    CaptionStrong,
}
const TYPES: usize = Type::CaptionStrong as usize + 1;

#[derive(Clone, Copy, PartialEq, Eq, Hash, Debug)]
pub enum Align {
    Start,
    Centre,
    End,
}

#[derive(Clone, Copy, PartialEq, Eq, Hash, Debug)]
pub struct TextStyle {
    pub kind: Type,
    pub align: Align,
    pub wrap: bool,
    /// Digits of equal width, for numbers that change or line up.
    pub tabular: bool,
    /// Cut off without an ellipsis (text fields).
    pub clip: bool,
}
impl From<Type> for TextStyle {
    fn from(kind: Type) -> Self {
        Self { kind, align: Align::Start, wrap: false, tabular: false, clip: false }
    }
}
impl Type {
    pub fn aligned(self, align: Align) -> TextStyle {
        TextStyle { align, ..self.into() }
    }
    pub fn centre(self) -> TextStyle {
        self.aligned(Align::Centre)
    }
    pub fn end(self) -> TextStyle {
        self.aligned(Align::End)
    }
    pub fn wrapped(self) -> TextStyle {
        TextStyle { wrap: true, ..self.into() }
    }
    pub fn tabular(self) -> TextStyle {
        TextStyle { tabular: true, ..self.into() }
    }
    pub fn clipped(self) -> TextStyle {
        TextStyle { clip: true, ..self.into() }
    }
}
impl TextStyle {
    pub fn tabular(self) -> TextStyle {
        TextStyle { tabular: true, ..self }
    }
    pub fn wrapped(self) -> TextStyle {
        TextStyle { wrap: true, ..self }
    }
}

struct Face {
    family: PCWSTR,
    fallback: PCWSTR,
    weight: DWRITE_FONT_WEIGHT,
    size: f32,
}
const RAMP: [Face; TYPES] = {
    const DISPLAY: PCWSTR = w!("Segoe UI Variable Display");
    const TEXT: PCWSTR = w!("Segoe UI Variable Text");
    const SMALL: PCWSTR = w!("Segoe UI Variable Small");
    const PLAIN: PCWSTR = w!("Segoe UI");
    const fn face(family: PCWSTR, fallback: PCWSTR, weight: DWRITE_FONT_WEIGHT, size: f32) -> Face {
        Face { family, fallback, weight, size }
    }
    [
        face(DISPLAY, w!("Segoe UI Light"), DWRITE_FONT_WEIGHT_LIGHT, 56.0),
        face(DISPLAY, PLAIN, DWRITE_FONT_WEIGHT_SEMI_BOLD, 28.0),
        face(DISPLAY, PLAIN, DWRITE_FONT_WEIGHT_SEMI_BOLD, 18.0),
        face(TEXT, PLAIN, DWRITE_FONT_WEIGHT_NORMAL, 14.0),
        face(TEXT, PLAIN, DWRITE_FONT_WEIGHT_SEMI_BOLD, 14.0),
        face(TEXT, PLAIN, DWRITE_FONT_WEIGHT_NORMAL, 13.0),
        face(TEXT, PLAIN, DWRITE_FONT_WEIGHT_SEMI_BOLD, 13.0),
        face(SMALL, PLAIN, DWRITE_FONT_WEIGHT_NORMAL, 12.0),
        face(SMALL, PLAIN, DWRITE_FONT_WEIGHT_SEMI_BOLD, 12.0),
    ]
};

/// Of one step of the ramp.
struct Format {
    format: IDWriteTextFormat,
    ellipsis: IDWriteInlineObject,
    line_height: f32,
}

pub struct Shaped {
    pub layout: Option<IDWriteTextLayout>,
    pub width: f32,
    pub height: f32,
    pub baseline: f32,
    text: String,
    used: Cell<u64>,
}

/// One icon glyph in an em box.
pub struct IconGlyph {
    pub face: IDWriteFontFace,
    pub index: u16,
    /// Em box top to baseline, as a fraction of the size.
    pub ascent: f32,
}

pub struct TextEngine {
    factory: IDWriteFactory,
    tabular: IDWriteTypography,
    icons: Option<(IDWriteFontFace, f32)>,
    formats: Vec<Format>,
    cache: RefCell<HashMap<u64, Rc<Shaped>>>,
    glyphs: RefCell<HashMap<Icon, u16>>,
    frame: Cell<u64>,
}
pub const UNLIMITED: f32 = 1e6;

pub fn utf16(s: &str) -> Vec<u16> {
    s.encode_utf16().collect()
}
impl TextEngine {
    pub fn new() -> Result<Self> {
        unsafe {
            let factory: IDWriteFactory = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED)?;
            let tabular = factory.CreateTypography()?;
            tabular.AddFontFeature(DWRITE_FONT_FEATURE {
                nameTag: DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES,
                parameter: 1,
            })?;
            let mut fonts = None;
            factory.GetSystemFontCollection(&mut fonts, false)?;
            let fonts = fonts.unwrap();
            let find = |family: PCWSTR| {
                let (mut index, mut exists) = (0, BOOL(0));
                let found = fonts.FindFamilyName(family, &mut index, &mut exists).is_ok() && exists.as_bool();
                found.then_some(index)
            };
            let mut formats = Vec::new();
            for f in &RAMP {
                let family = if find(f.family).is_some() { f.family } else { f.fallback };
                let (style, stretch) = (DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL);
                let format = factory.CreateTextFormat(family, None, f.weight, style, stretch, f.size, w!("en-us"))?;
                let ellipsis = factory.CreateEllipsisTrimmingSign(&format)?;
                let probe = factory.CreateTextLayout(&utf16("Xg"), &format, 1000.0, 1000.0)?;
                let mut m = DWRITE_TEXT_METRICS::default();
                probe.GetMetrics(&mut m)?;
                formats.push(Format { format, ellipsis, line_height: m.height });
            }
            let icons = || {
                let family = find(w!("Segoe Fluent Icons")).or_else(|| find(w!("Segoe MDL2 Assets")))?;
                let (weight, stretch) = (DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STRETCH_NORMAL);
                let family = fonts.GetFontFamily(family).ok()?;
                let font = family.GetFirstMatchingFont(weight, stretch, DWRITE_FONT_STYLE_NORMAL).ok()?;
                let face = font.CreateFontFace().ok()?;
                let mut m = DWRITE_FONT_METRICS::default();
                face.GetMetrics(&mut m);
                let (ascent, descent) = (f32::from(m.ascent), f32::from(m.descent));
                Some((face, ascent / (ascent + descent)))
            };
            Ok(Self {
                tabular,
                icons: icons(),
                formats,
                cache: RefCell::default(),
                glyphs: RefCell::default(),
                frame: Cell::new(1),
                factory,
            })
        }
    }
    pub fn line_height(&self, kind: Type) -> f32 {
        self.formats[kind as usize].line_height
    }

    pub fn shape(&self, text: &str, style: impl Into<TextStyle>, max_width: f32) -> Rc<Shaped> {
        let style = style.into();
        let max_width = ((max_width * 4.0).round() / 4.0).clamp(0.0, UNLIMITED);
        let mut key = DefaultHasher::new();
        (text, style, max_width.to_bits()).hash(&mut key);
        let key = key.finish();
        let mut cache = self.cache.borrow_mut();
        if let Some(shaped) = cache.get(&key).filter(|s| s.text == text) {
            shaped.used.set(self.frame.get());
            return shaped.clone();
        }
        let shaped = self.shape_anew(text, style, max_width).unwrap_or_else(|_| Shaped {
            layout: None,
            width: 0.0,
            height: 0.0,
            baseline: 0.0,
            text: text.into(),
            used: Cell::new(0),
        });
        shaped.used.set(self.frame.get());
        let shaped = Rc::new(shaped);
        cache.insert(key, shaped.clone());
        shaped
    }
    fn shape_anew(&self, text: &str, style: TextStyle, max_width: f32) -> Result<Shaped> {
        let f = &self.formats[style.kind as usize];
        let wide = utf16(text);
        unsafe {
            let layout = self.factory.CreateTextLayout(&wide, &f.format, max_width, UNLIMITED)?;
            layout.SetWordWrapping(if style.wrap {
                DWRITE_WORD_WRAPPING_WRAP
            } else {
                DWRITE_WORD_WRAPPING_NO_WRAP
            })?;
            match style.align {
                Align::Start => {}
                Align::Centre => layout.SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER)?,
                Align::End => layout.SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING)?,
            }
            if !style.clip && !style.wrap {
                let trimming = DWRITE_TRIMMING {
                    granularity: DWRITE_TRIMMING_GRANULARITY_CHARACTER,
                    delimiter: 0,
                    delimiterCount: 0,
                };
                layout.SetTrimming(&trimming, &f.ellipsis)?;
            }
            if style.tabular {
                let all = DWRITE_TEXT_RANGE { startPosition: 0, length: wide.len() as u32 };
                layout.SetTypography(&self.tabular, all)?;
            }
            let mut m = DWRITE_TEXT_METRICS::default();
            layout.GetMetrics(&mut m)?;
            let (mut line, mut count) = ([DWRITE_LINE_METRICS::default()], 0);
            _ = layout.GetLineMetrics(Some(&mut line), &mut count); // there may be more of them
            Ok(Shaped {
                layout: Some(layout),
                width: m.widthIncludingTrailingWhitespace,
                height: m.height,
                baseline: line[0].baseline,
                text: text.into(),
                used: Cell::new(0),
            })
        }
    }
    pub fn measure_in(&self, text: &str, style: impl Into<TextStyle>, max_width: f32) -> Size {
        let s = self.shape(text, style, max_width);
        size(s.width.ceil(), s.height.ceil())
    }
    pub fn measure(&self, text: &str, style: impl Into<TextStyle>) -> Size {
        self.measure_in(text, style, UNLIMITED)
    }

    /// Shortens the middle so that the start and the end (the file name) both stay readable.
    pub fn fit_middle(&self, text: &str, kind: Type, width: f32) -> String {
        let shaped = self.shape(text, kind.clipped(), UNLIMITED);
        let wide = utf16(text);
        let Some(layout) = shaped.layout.as_ref().filter(|_| shaped.width > width && wide.len() >= 5) else {
            return text.into();
        };
        let mut clusters = vec![DWRITE_CLUSTER_METRICS::default(); wide.len()];
        let mut count = 0;
        if unsafe { layout.GetClusterMetrics(Some(&mut clusters), &mut count) }.is_err() {
            return text.into();
        }
        clusters.truncate(count as usize);
        let room = width - self.measure("\u{2026}", kind.clipped()).w;
        // The end matters more than the start: it holds the file name and extension.
        let tail_room = room * 0.6;
        let (mut used, mut tail, mut tail_chars) = (0.0, clusters.len(), 0);
        while tail > 0 && used + clusters[tail - 1].width <= tail_room {
            tail -= 1;
            used += clusters[tail].width;
            tail_chars += usize::from(clusters[tail].length);
        }
        let (mut head, mut head_chars) = (0, 0);
        while head < tail && used + clusters[head].width <= room {
            used += clusters[head].width;
            head_chars += usize::from(clusters[head].length);
            head += 1;
        }
        let part = |s: &[u16]| String::from_utf16_lossy(s);
        part(&wide[..head_chars]) + "\u{2026}" + &part(&wide[wide.len() - tail_chars..])
    }

    pub fn icon(&self, icon: Icon) -> Option<IconGlyph> {
        let (face, ascent) = self.icons.as_ref().filter(|_| icon.is_some())?;
        let index = *self.glyphs.borrow_mut().entry(icon).or_insert_with(|| {
            let mut index = 0;
            _ = unsafe { face.GetGlyphIndices(&u32::from(icon.0), 1, &mut index) };
            index
        });
        Some(IconGlyph { face: face.clone(), index, ascent: *ascent })
    }

    /// Drops lines that have not been used for a while.
    pub fn end_frame(&self) {
        let frame = self.frame.get() + 1;
        self.frame.set(frame);
        let mut cache = self.cache.borrow_mut();
        // Scrolling a list touches a lot of text once; keep a few seconds' worth and sweep rarely.
        if cache.len() > 3000 {
            cache.retain(|_, s| s.used.get() + 120 >= frame);
        }
        if cache.len() > 12000 {
            cache.clear();
        }
    }
}
