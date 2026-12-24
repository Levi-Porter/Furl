//! What the small window shows until its job can begin.
use std::cell::Cell;
use std::rc::{Rc, Weak};

use super::View;
use crate::base::geom::*;
use crate::core::app::App;
use crate::gfx::canvas::Canvas;
use crate::gfx::roll::{Roll, brand_bands};
use crate::gfx::text::Type;
use crate::gfx::theme::Tok;
use crate::ui::controls::Button;
use crate::ui::widget::*;

pub struct OpeningView {
    base: Base,
    app: Weak<App>,
    text: String,
    note: &'static str,
    cancel: Rc<Button>,
    /// Of the roll and the words.
    places: Cell<(Rect, Rect)>,
}
impl OpeningView {
    pub fn new(app: &Weak<App>, text: String, note: &'static str) -> Rc<Self> {
        let view = Rc::new_cyclic(|me: &Weak<Self>| Self {
            base: Base::new(me),
            app: app.clone(),
            text,
            note,
            cancel: Button::plain("Cancel"),
            places: Cell::default(),
        });
        view.add(view.cancel.clone()).set_tag("cancel");
        view.cancel.on_click(when(app, |app: &App| app.host().close_window()));
        view
    }
}
impl View for OpeningView {
    fn has_back(&self) -> bool {
        false
    }
    fn back(&self) {
        if let Some(app) = self.app.upgrade() {
            app.host().close_window();
        }
    }
}
impl Widget for OpeningView {
    fn base(&self) -> &Base {
        &self.base
    }
    fn layout(&self) {
        let mut r = self.rect().inset_by(20.0, 0.0);
        r.cut_bottom(16.0, 0.0);
        let mut row = r.cut_bottom(32.0, 0.0);
        self.cancel.place(row.cut_right(self.cancel.measure(0.0).w.max(96.0), 0.0));
        let roll = r.cut_left(106.0, 14.0).middle(106.0, 76.0);
        self.places.set((roll, r.middle(r.w, 48.0)));
    }
    fn paint(&self, c: &Canvas) {
        let (roll, mut words) = self.places.get();
        Roll::with(roll.h / 2.0, 4.0, 1.1, 0.19, 1.35).draw_still(c, roll, &brand_bands(c.theme), 0.0);
        let line = words.cut_top(24.0, 4.0);
        c.text(line, &c.text_engine.fit_middle(&self.text, Type::BodyStrong, line.w), Type::BodyStrong, c[Tok::Text1]);
        c.text(words, self.note, Type::Row, c[Tok::Text2]);
        self.paint_children(c);
    }
    fn role(&self) -> Role {
        Role::Group
    }
    fn label(&self) -> String {
        self.text.clone()
    }
}
