//! What is new in the next version, and the way to it.
use std::cell::{Cell, RefCell};
use std::ops::Range;
use std::rc::{Rc, Weak};

use crate::base::geom::*;
use crate::core::app::App;
use crate::gfx::canvas::Canvas;
use crate::gfx::text::{TextStyle, Type};
use crate::gfx::theme::Tok;
use crate::ui::controls::{Button, Look};
use crate::ui::dialog::Dialog;
use crate::ui::scroll::ScrollView;
use crate::ui::ui::{Overlay, OverlayState};
use crate::ui::widget::*;
use crate::update::{Stage, UpdateStatus, Version, VersionNotes};

pub fn available_text(version: Version) -> String {
    format!("Furl {version} is available")
}

/// The sentences from the release, each with a dot in front. Versions are small headings when there are several.
struct Notes {
    base: Base,
    lines: Vec<Line>,
}
struct Line {
    text: String,
    heading: bool,
    place: Cell<Rect>,
}
impl Notes {
    fn new(notes: &[VersionNotes]) -> Rc<Self> {
        let line = |text, heading| Line { text, heading, place: Cell::default() };
        let mut lines = Vec::new();
        for version in notes.iter().filter(|v| !v.items.is_empty()) {
            if notes.len() > 1 {
                lines.push(line(version.version.to_string(), true));
            }
            lines.extend(version.items.iter().map(|text| line(text.clone(), false)));
        }
        Rc::new_cyclic(|me| Self { base: Base::new(me), lines })
    }
    fn style(line: &Line) -> TextStyle {
        if line.heading { Type::RowStrong.into() } else { Type::Row.wrapped() }
    }
    /// Returns the height of all lines.
    fn arrange(&self, r: Rect) -> f32 {
        let (ui, mut y) = (self.ui(), r.y);
        for line in &self.lines {
            if line.heading && y > r.y {
                y += 8.0;
            }
            let x = if line.heading { 0.0 } else { 18.0 };
            let h = ui.text().measure_in(&line.text, Self::style(line), r.w - x).h;
            line.place.set(rect(r.x + x, y, r.w - x, h));
            y += h + 6.0;
        }
        (y - r.y - 6.0).max(0.0)
    }
}
impl Widget for Notes {
    fn base(&self) -> &Base {
        &self.base
    }
    fn measure(&self, max_width: f32) -> Size {
        size(max_width, self.arrange(rect(0.0, 0.0, max_width, 0.0)))
    }
    fn layout(&self) {
        self.arrange(self.rect());
    }
    fn paint(&self, c: &Canvas) {
        for line in &self.lines {
            let place = line.place.get();
            if !line.heading {
                c.circle(point(place.x - 11.0, place.y + 9.0), 2.0, c[Tok::Accent]);
            }
            let ink = c[if line.heading { Tok::Text2 } else { Tok::Text1 }];
            c.text_top(place, &line.text, Self::style(line), ink);
        }
    }
    fn role(&self) -> Role {
        Role::List
    }
    fn label(&self) -> String {
        "What is new".into()
    }
    fn items(&self) -> Range<usize> {
        0..self.lines.len()
    }
    fn item(&self, i: usize) -> Item {
        let line = &self.lines[i];
        Item { name: line.text.clone(), rect: line.place.get(), role: Role::Text, ..Default::default() }
    }
}

/// Under the notes: what will happen, what is going on, or what went wrong.
struct Progress {
    base: Base,
    text: RefCell<String>,
    ink: Cell<Tok>,
    /// Of the download.
    share: Cell<Option<f32>>,
}
impl Progress {
    fn new() -> Rc<Self> {
        Rc::new_cyclic(|me| Self {
            base: Base::new(me),
            text: RefCell::default(),
            ink: Cell::new(Tok::Text2),
            share: Cell::default(),
        })
    }
    fn say(&self, text: &str, ink: Tok) {
        *self.text.borrow_mut() = text.into();
        self.ink.set(ink);
        self.share.set(None);
        self.relayout();
    }
    fn percent(&self, share: f64) {
        *self.text.borrow_mut() = format!("Downloading... {:.0}%", (share * 100.0).floor());
        self.ink.set(Tok::Text2);
        if self.share.replace(Some(share.clamp(0.0, 1.0) as f32)).is_none() {
            self.relayout();
        }
        self.repaint();
    }
    fn text(&self) -> String {
        self.text.borrow().clone()
    }
    fn style() -> TextStyle {
        Type::Row.wrapped().tabular()
    }
}
impl Widget for Progress {
    fn base(&self) -> &Base {
        &self.base
    }
    fn measure(&self, max_width: f32) -> Size {
        size(max_width, self.ui().text().measure_in(&self.text(), Self::style(), max_width).h.max(36.0))
    }
    fn paint(&self, c: &Canvas) {
        let (mut r, ink) = (self.rect(), c[self.ink.get()]);
        let Some(share) = self.share.get() else {
            c.text_top(r, &self.text(), Self::style(), ink);
            return;
        };
        c.text(r.cut_top(20.0, 6.0), &self.text(), Self::style(), ink);
        let bar = r.cut_top(6.0, 0.0);
        c.fill(bar, c[Tok::Text3].alpha(0.28), 3.0);
        if share > 0.0 {
            c.fill(rect(bar.x, bar.y, (bar.w * share).max(6.0), bar.h), c[Tok::Accent], 3.0);
        }
    }
    fn role(&self) -> Role {
        if self.share.get().is_some() { Role::Progress } else { Role::Text }
    }
    fn label(&self) -> String {
        if self.share.get().is_some() { "Downloading".into() } else { self.text() }
    }
    fn value(&self) -> String {
        self.share.get().map_or(String::new(), |share| format!("{:.0}%", (share * 100.0).floor()))
    }
}

const GAP: f32 = 16.0;
const MOST_NOTES: f32 = 264.0;
struct Body {
    base: Base,
    scroll: Rc<ScrollView>,
    notes: Rc<Notes>,
    progress: Rc<Progress>,
}
impl Body {
    fn new(notes: &[VersionNotes]) -> Rc<Self> {
        let body = Rc::new_cyclic(|me: &Weak<Self>| Self {
            base: Base::new(me),
            scroll: ScrollView::new(),
            notes: Notes::new(notes),
            progress: Progress::new(),
        });
        body.add(body.scroll.clone()).set_bleed(16.0); // the bar lives in the sheet's margin
        body.scroll.set_content(body.notes.clone());
        body.add(body.progress.clone()).set_tag("update-progress");
        body
    }
}
impl Widget for Body {
    fn base(&self) -> &Base {
        &self.base
    }
    fn measure(&self, max_width: f32) -> Size {
        let notes = || self.notes.measure(max_width).h.min(MOST_NOTES) + GAP;
        let notes = if self.notes.lines.is_empty() { 0.0 } else { notes() };
        size(max_width, notes + self.progress.measure(max_width).h)
    }
    fn layout(&self) {
        let mut r = self.rect();
        self.progress.place(r.cut_bottom(self.progress.measure(r.w).h, GAP));
        self.scroll.show(!self.notes.lines.is_empty());
        self.scroll.place(r);
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum Show {
    Offer,
    Page,
    Loading,
    Installing,
    Failed,
}
pub struct UpdateSheet {
    app: Weak<App>,
    installed: bool,
    dialog: Rc<Dialog>,
    body: Rc<Body>,
    main: Rc<Button>,
    other: Rc<Button>,
    show: Cell<Show>,
}
impl UpdateSheet {
    pub fn new(app: &Rc<App>, s: &UpdateStatus, installed: bool) -> Rc<Self> {
        let message = format!("You have {}.", Version::current());
        let dialog = Dialog::new(available_text(s.latest), message, 460.0);
        let body = dialog.set_body(Body::new(&s.notes));
        let sheet = Rc::new_cyclic(|me: &Weak<Self>| Self {
            app: Rc::downgrade(app),
            installed,
            main: dialog.add_staying_button("Update now", Look::Accent, when(me, Self::go)),
            other: dialog.add_staying_button("Later", Look::Plain, when(me, Self::leave)),
            dialog,
            body,
            show: Cell::new(Show::Offer),
        });
        sheet.base().wear(&Rc::downgrade(&sheet));
        sheet.set_tag("update-sheet");
        sheet.main.set_tag("update-now");
        sheet.other.set_tag("update-later");
        sheet.updates_changed();
        sheet
    }
    fn app(&self) -> Rc<App> {
        self.app.upgrade().expect("the app outlives its views")
    }
    fn what_to_show(&self) -> Show {
        let app = self.app();
        match () {
            _ if !self.installed => Show::Page,
            _ if app.updating() && app.update_status().stage == Stage::Installing => Show::Installing,
            _ if app.updating() => Show::Loading,
            _ if app.update_failure().is_empty() => Show::Offer,
            _ => Show::Failed,
        }
    }
    fn go(&self) {
        let app = self.app();
        if self.show.get() == Show::Page {
            app.open_download_page();
            self.dialog.close();
        } else {
            app.update_now();
        }
    }
    fn leave(&self) {
        if self.show.get() == Show::Loading { self.app().cancel_update() } else { self.dialog.close() }
    }
}
/// It is a dialog in all respects, and also listens to what there is to tell about the update.
impl Widget for UpdateSheet {
    fn base(&self) -> &Base {
        self.dialog.base()
    }
    fn takes_mouse(&self) -> bool {
        true
    }
    fn mouse_down(&self, _: &MouseEvent) -> bool {
        true
    }
    fn layout(&self) {
        self.dialog.layout();
    }
    fn paint(&self, c: &Canvas) {
        self.dialog.paint(c);
    }
    fn key_down(&self, e: &KeyEvent) -> bool {
        let dy = match e.vk {
            key::DOWN => 48.0,
            key::UP => -48.0,
            key::PAGE_DOWN => 220.0,
            key::PAGE_UP => -220.0,
            _ => return self.dialog.key_down(e),
        };
        self.body.scroll.wheel(&WheelEvent { dy, ..Default::default() });
        true
    }
    fn role(&self) -> Role {
        Role::Dialog
    }
    fn label(&self) -> String {
        self.dialog.label()
    }
    fn value(&self) -> String {
        self.dialog.value()
    }
    fn updates_changed(&self) {
        let (app, now) = (self.app(), self.what_to_show());
        let (s, before) = (app.update_status(), self.show.replace(now));
        let loading = now == Show::Loading;
        // What keeps us from starting. A download that was cancelled may need a moment to notice.
        let wait = match now {
            Show::Offer | Show::Failed if app.working() => "Wait until Furl has finished what it is doing.",
            Show::Offer | Show::Failed if s.stage == Stage::Downloading => "Stopping the download...",
            _ => "",
        };
        self.main.show(!loading && now != Show::Installing);
        self.main.set_text(match now {
            Show::Page => "Open download page",
            Show::Failed => "Try again",
            _ => "Update now",
        });
        self.main.enable(wait.is_empty());
        self.main.set_tooltip(wait);
        self.other.set_text(if loading { "Cancel" } else { "Later" });

        let line = &self.body.progress;
        let had = line.text();
        match now {
            Show::Loading => line.percent(s.progress),
            _ if !wait.is_empty() => line.say(wait, Tok::Text2),
            Show::Failed => line.say(&app.update_failure(), Tok::Bad),
            Show::Page => {
                line.say("This copy was not put here by the installer, so it cannot replace itself.", Tok::Text2);
            }
            Show::Offer => {
                line.say("Windows asks for permission. Then Furl closes for a moment and opens again.", Tok::Text2);
            }
            Show::Installing => line.say("Installing...", Tok::Text2),
        }
        let Some(ui) = self.try_ui().filter(|_| !self.overlay().closing()) else { return };
        // Percentages are there to be asked for; everything else is said once.
        if if loading { before != now } else { line.text() != had } {
            ui.announce(&if loading { "Downloading".into() } else { line.text() });
        }
        if ui.top().is_none_or(|top| top.id() != self.id()) {
            return;
        }
        if ui.focused().is_none() || (now == Show::Failed && before != now) {
            let usable = self.main.visible() && self.main.enabled();
            ui.focus(Some(&if usable { &self.main } else { &self.other }.this()), ui.focus_visible());
        }
    }
}
impl Overlay for UpdateSheet {
    fn overlay(&self) -> &OverlayState {
        self.dialog.overlay()
    }
    fn first_focus(&self) -> Option<Rc<dyn Widget>> {
        Some(if self.main.enabled() { &self.main } else { &self.other }.this())
    }
    /// Escape stops the download first, like the button. Once more, and the sheet is gone.
    fn dismiss(&self) -> bool {
        if self.show.get() != Show::Loading {
            return true;
        }
        self.app().cancel_update();
        false
    }
}
