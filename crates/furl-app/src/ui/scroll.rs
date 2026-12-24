//! A viewport onto one taller child.
use std::cell::{Cell, RefCell};
use std::rc::{Rc, Weak};

use super::anim::Glide;
use super::controls::ScrollBar;
use super::widget::*;
use crate::base::geom::*;
use crate::gfx::canvas::Canvas;
use crate::gfx::theme::Tok;

pub struct ScrollView {
    base: Base,
    content: RefCell<Option<Rc<dyn Widget>>>,
    bar: Rc<ScrollBar>,
    scroll: Cell<Glide>,
    height: Cell<f32>,
    bleed: Cell<f32>,
}
impl ScrollView {
    pub fn new() -> Rc<Self> {
        let view = Rc::new_cyclic(|me: &Weak<Self>| Self {
            base: Base::new(me),
            content: RefCell::default(),
            bar: ScrollBar::new(),
            scroll: Cell::default(),
            height: Cell::default(),
            bleed: Cell::new(4.0),
        });
        let me = Rc::downgrade(&view);
        view.add(view.bar.clone());
        view.bar.on_scroll.set_with(when_told(&me, |view: &Self, &to: &f64| {
            view.glide(|scroll| scroll.snap(to));
            view.relayout();
        }));
        view.bar.on_page.set_with(when_told(&me, |view: &Self, &by: &f64| {
            let page = f64::from(view.rect().h) * 0.9;
            view.scroll_to(view.scroll.get().target() + by * page);
        }));
        view
    }
    pub fn set_content<T: Widget>(&self, content: Rc<T>) -> Rc<T> {
        if let Some(old) = self.content.replace(Some(content.clone())) {
            self.remove(&*old);
        }
        self.adopt(content.clone(), 0); // below the bar
        content
    }
    /// Focus rings and hairlines may stick out of the content by this much without being clipped.
    pub fn set_bleed(&self, bleed: f32) {
        self.bleed.set(bleed);
    }
    fn content(&self) -> Option<Rc<dyn Widget>> {
        self.content.borrow().clone()
    }
    fn glide<R>(&self, f: impl FnOnce(&mut Glide) -> R) -> R {
        let mut scroll = self.scroll.get();
        let r = f(&mut scroll);
        self.scroll.set(scroll);
        r
    }
    fn range(&self) -> f64 {
        f64::from(self.height.get() - self.rect().h).max(0.0)
    }
    fn scroll_to(&self, to: f64) {
        let to = to.clamp(0.0, self.range());
        self.glide(|scroll| scroll.to(to));
        self.repaint();
    }
    fn offset(&self) -> f64 {
        self.scroll.get().value()
    }
    fn place_content(&self) {
        let r = self.rect();
        if let Some(content) = self.content() {
            let high = self.height.get().max(r.h);
            content.place(rect(r.x, r.y - self.offset() as f32, r.w, high));
        }
        self.bar.set(self.height.get().into(), r.h.into(), self.offset());
    }
}
impl Widget for ScrollView {
    fn base(&self) -> &Base {
        &self.base
    }
    fn measure(&self, max_width: f32) -> Size {
        let content = self.content();
        content.map_or(Size::default(), |c| size(max_width, c.measure(max_width).h))
    }
    fn layout(&self) {
        let Some(content) = self.content() else { return };
        let r = self.rect();
        self.height.set(content.measure(r.w).h);
        let range = self.range();
        self.glide(|scroll| {
            scroll.to(scroll.target().clamp(0.0, range));
            if scroll.value() > range {
                scroll.snap(range);
            }
        });
        self.bar.place(rect(r.right() + self.bleed.get() - ScrollBar::WIDTH, r.y, ScrollBar::WIDTH, r.h));
        self.place_content();
    }
    fn paint(&self, c: &Canvas) {
        let before = self.offset();
        if self.glide(|scroll| scroll.step(c.now, 0.3)) {
            c.request_frame();
        }
        if self.offset() != before {
            self.place_content();
        }
        let (r, bleed) = (self.rect(), self.bleed.get());
        if let Some(content) = self.content() {
            let _clip = c.clip(rect(r.x - bleed, r.y - 1.0, r.w + 2.0 * bleed, r.h + 2.0));
            content.paint(c);
        }
        // A hairline where the content goes on.
        let (left, right) = (r.x - bleed / 2.0, r.right() + bleed / 2.0);
        if self.offset() > 1.0 {
            c.hline(left, right, r.y - 1.0, c[Tok::LineStrong]);
        }
        if f64::from(self.height.get() - r.h) - self.offset() > 1.0 {
            c.hline(left, right, r.bottom(), c[Tok::LineStrong]);
        }
        self.bar.paint(c);
    }
    fn hit(&self, p: Point) -> Option<Rc<dyn Widget>> {
        let r = self.rect();
        if !self.visible() || p.y < r.y || p.y >= r.bottom() {
            return None;
        }
        self.bar.hit(p).or_else(|| self.content()?.hit(p))
    }
    fn wheel(&self, e: &WheelEvent) -> bool {
        let range = self.range();
        if range <= 0.0 || e.dy == 0.0 {
            return false;
        }
        let to = (self.scroll.get().target() + f64::from(e.dy)).clamp(0.0, range);
        if e.precise {
            self.glide(|scroll| scroll.snap(to));
            self.place_content();
        } else {
            self.glide(|scroll| scroll.to(to));
        }
        self.repaint();
        true
    }
    fn reveal(&self, r: Rect) {
        const MARGIN: f64 = 12.0;
        let mine = self.rect();
        // `r` is where the widget is now; undo the current offset to find where it sits in the content.
        let top = f64::from(r.y - mine.y) + self.offset();
        let bottom = top + f64::from(r.h);
        let mut to = self.scroll.get().target();
        if bottom + MARGIN > to + f64::from(mine.h) {
            to = bottom + MARGIN - f64::from(mine.h);
        }
        self.scroll_to(to.min(top - MARGIN));
    }
}
