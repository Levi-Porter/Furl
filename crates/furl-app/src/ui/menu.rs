//! Drop-down and context menus, drawn inside the window like everything else.
use std::cell::Cell;
use std::ops::Range;
use std::rc::Rc;

use super::ui::{Overlay, OverlayKind, OverlayState, Ui};
use super::widget::*;
use crate::base::geom::*;
use crate::gfx::canvas::{Canvas, translation};
use crate::gfx::icons::Icon;
use crate::gfx::text::Type;
use crate::gfx::theme::Tok;

const PAD: f32 = 5.0;
const ROW: f32 = 32.0;
const LINE: f32 = 9.0;

pub struct MenuItem {
    pub text: String,
    /// Quieter, in a column of its own.
    pub note: String,
    /// What a screen reader adds.
    pub help: String,
    pub icon: Icon,
    pub shortcut: &'static str,
    pub enabled: bool,
    pub danger: bool,
    separator: bool,
    action: Rc<dyn Fn()>,
}
impl MenuItem {
    pub fn new(text: impl Into<String>, icon: Icon, action: impl Fn() + 'static) -> Self {
        Self {
            text: text.into(),
            note: String::new(),
            help: String::new(),
            icon,
            shortcut: "",
            enabled: true,
            danger: false,
            separator: false,
            action: Rc::new(action),
        }
    }
    pub fn line() -> Self {
        Self { separator: true, ..Self::new("", Icon::None, || {}) }
    }
    pub fn shortcut(self, shortcut: &'static str) -> Self {
        Self { shortcut, ..self }
    }
    pub fn enabled(self, enabled: bool) -> Self {
        Self { enabled, ..self }
    }
    pub fn danger(self) -> Self {
        Self { danger: true, ..self }
    }
    pub fn note(self, note: impl Into<String>) -> Self {
        Self { note: note.into(), ..self }
    }
    pub fn help(self, help: impl Into<String>) -> Self {
        Self { help: help.into(), ..self }
    }
    fn height(&self) -> f32 {
        if self.separator { LINE } else { ROW }
    }
    fn usable(&self) -> bool {
        !self.separator && self.enabled
    }
}

pub struct Menu {
    base: Base,
    overlay: OverlayState,
    entries: Vec<MenuItem>,
    anchor: Rect,
    below: bool,
    card: Cell<Rect>,
    /// Where the second column starts.
    notes: Cell<f32>,
    hot: Cell<Option<usize>>,
    down: Cell<Option<usize>>,
}
impl Menu {
    fn new(entries: Vec<MenuItem>, anchor: Rect, below: bool) -> Rc<Self> {
        Rc::new_cyclic(|me| Self {
            base: Base::new(me),
            overlay: OverlayState::new(OverlayKind::Menu),
            entries,
            anchor,
            below,
            card: Cell::default(),
            notes: Cell::default(),
            hot: Cell::default(),
            down: Cell::default(),
        })
    }
    pub fn item_rect(&self, index: usize) -> Rect {
        let card = self.card.get();
        let above: f32 = self.entries[..index].iter().map(MenuItem::height).sum();
        rect(card.x + PAD, card.y + PAD + above, card.w - 2.0 * PAD, self.entries[index].height())
    }
    pub fn hot(&self) -> Option<usize> {
        self.hot.get()
    }
    pub fn set_hot(&self, i: Option<usize>) {
        if self.hot.replace(i) != i {
            self.repaint();
        }
    }
    fn index_at(&self, p: Point) -> Option<usize> {
        let fits = |&i: &usize| !self.entries[i].separator && self.item_rect(i).contains(p);
        (0..self.entries.len()).find(fits).filter(|_| self.card.get().contains(p))
    }
    fn run(&self, index: usize) {
        let entry = &self.entries[index];
        if entry.enabled {
            let action = entry.action.clone();
            self.ui().close(self);
            action();
        }
    }
    /// To the next one that can be used.
    fn step(&self, by: i32) {
        let n = self.entries.len();
        let mut i = self.hot();
        for _ in 0..n {
            let next = match i {
                None if by > 0 => 0,
                None => n - 1,
                Some(i) => (i + n).wrapping_add_signed(by as isize) % n,
            };
            i = Some(next);
            if self.entries[next].usable() {
                break;
            }
        }
        self.set_hot(i);
        self.ui().focus_item_changed();
    }
}
impl Overlay for Menu {
    fn overlay(&self) -> &OverlayState {
        &self.overlay
    }
}
impl Widget for Menu {
    fn base(&self) -> &Base {
        &self.base
    }
    fn layout(&self) {
        let ui = self.ui();
        let wide = |text: &str, style: Type| ui.text().measure(text, style).w;
        let with_notes = self.entries.iter().filter(|e| !e.note.is_empty());
        let notes = with_notes.fold(0f32, |w, e| w.max(wide(&e.text, Type::Row) + 20.0));
        self.notes.set(notes);
        let mut width = 180f32;
        for e in self.entries.iter().filter(|e| !e.separator) {
            let text = if e.note.is_empty() { wide(&e.text, Type::Row) } else { notes + wide(&e.note, Type::Caption) };
            let shortcut = if e.shortcut.is_empty() { 0.0 } else { wide(e.shortcut, Type::Caption) + 28.0 };
            width = width.max(46.0 + 18.0 + text + shortcut + 2.0 * PAD);
        }
        let height = 2.0 * PAD + self.entries.iter().map(MenuItem::height).sum::<f32>();
        let (all, anchor, below) = (self.rect().inset(6.0), self.anchor, self.below);
        let (mut x, mut y) = (anchor.x, if below { anchor.bottom() + 4.0 } else { anchor.y });
        if x + width > all.right() {
            x = if below { all.x.max(anchor.right() - width) } else { anchor.x - width };
        }
        if y + height > all.bottom() {
            y = anchor.y - height - if below { 4.0 } else { 0.0 };
        }
        let x = x.clamp(all.x, all.x.max(all.right() - width));
        let y = y.clamp(all.y, all.y.max(all.bottom() - height));
        self.card.set(rect(x, y, width, height));
    }
    fn hit(&self, _: Point) -> Option<Rc<dyn Widget>> {
        Some(self.this())
    }
    fn takes_mouse(&self) -> bool {
        true
    }
    fn paint(&self, c: &Canvas) {
        use Tok::*;
        let (shown, card, dark) = (self.overlay.shown(c), self.card.get(), c.theme.dark);
        let _slide = c.transform(translation(0.0, if self.overlay.closing() { 0.0 } else { (shown - 1.0) * 6.0 }));
        let _fade = c.layer(shown, card.inset(-48.0));
        c.shadow(card, 10.0, 26.0, 8.0, if dark { 0.55 } else { 0.20 });
        c.fill(card, c[if dark { Surface2 } else { Surface1 }], 10.0);
        c.stroke(card, c[LineStrong], 10.0);
        for (i, e) in self.entries.iter().enumerate() {
            let row = self.item_rect(i);
            if e.separator {
                c.hline(row.x + 6.0, row.right() - 6.0, row.centre().y, c[Line]);
                continue;
            }
            if self.hot() == Some(i) && e.enabled {
                let fill = if dark || self.down.get() == Some(i) { Surface3 } else { Surface2 };
                c.fill(row, c[fill], 6.0);
                c.stroke(row, c[Line], 6.0);
            }
            let ink = match e {
                _ if !e.enabled => c[Text3].alpha(0.8),
                _ if e.danger => c[Bad],
                _ => c[Text1],
            };
            let quiet = c[if e.enabled { Text2 } else { Text3 }];
            let mut line = row.inset_by(10.0, 0.0);
            c.icon(line.cut_left(16.0, 12.0), e.icon, ink);
            c.text(line, e.shortcut, Type::Caption.end(), quiet);
            if !e.note.is_empty() {
                let mut note = line;
                line = note.cut_left(self.notes.get(), 0.0);
                c.text(note, &e.note, Type::Caption, quiet);
            }
            c.text(line, &e.text, Type::Row, ink);
        }
    }
    fn mouse_move(&self, e: &MouseEvent) {
        self.set_hot(self.index_at(e.at));
    }
    fn mouse_leave(&self) {
        self.set_hot(None);
    }
    fn mouse_down(&self, e: &MouseEvent) -> bool {
        if self.card.get().contains(e.at) {
            self.down.set(self.index_at(e.at));
            self.repaint();
        } else {
            self.ui().close(self);
        }
        true
    }
    fn mouse_up(&self, e: &MouseEvent) {
        self.down.set(None);
        if let Some(i) = self.index_at(e.at) {
            self.run(i);
        }
    }
    fn key_down(&self, e: &KeyEvent) -> bool {
        match e.vk {
            key::DOWN => self.step(1),
            key::UP => self.step(-1),
            key::HOME | key::END => {
                self.hot.set(None);
                self.step(if e.vk == key::HOME { 1 } else { -1 });
            }
            key::ENTER | key::SPACE => {
                if let Some(hot) = self.hot() {
                    self.run(hot);
                }
            }
            key::TAB | key::LEFT | key::RIGHT => {}
            _ => return false,
        }
        true
    }
    fn character(&self, c: char) -> bool {
        let n = self.entries.len();
        let starts = |i: &usize| {
            let first = self.entries[*i].text.chars().next();
            self.entries[*i].enabled && first.is_some_and(|f| f.to_lowercase().eq(c.to_lowercase()))
        };
        let from = self.hot().map_or(0, |hot| hot + 1);
        if let Some(i) = (from..from + n).map(|i| i % n).find(starts) {
            self.set_hot(Some(i));
        }
        true
    }
    fn role(&self) -> Role {
        Role::Menu
    }
    fn items(&self) -> Range<usize> {
        0..self.entries.len()
    }
    fn item(&self, i: usize) -> Item {
        let e = &self.entries[i];
        Item {
            name: if e.note.is_empty() { e.text.clone() } else { format!("{}, {}", e.text, e.note) },
            help: e.help.clone(),
            rect: self.item_rect(i),
            role: if e.separator { Role::None } else { Role::MenuItem },
            enabled: e.enabled,
            ..Default::default()
        }
    }
    fn focused_item(&self) -> Option<usize> {
        self.hot()
    }
    fn invoke_item(&self, i: usize) {
        self.run(i);
    }
}

/// At a point, as context menus do. The keyboard starts on the first entry.
pub fn open_menu(ui: &Ui, at: Point, entries: Vec<MenuItem>) -> Rc<Menu> {
    open_from(ui, Menu::new(entries, rect(at.x, at.y, 0.0, 0.0), false), 0)
}
/// Under a button, aligned with its left edge. The keyboard starts on the entry given.
pub fn open_menu_under(ui: &Ui, button: Rect, entries: Vec<MenuItem>, start: usize) -> Rc<Menu> {
    open_from(ui, Menu::new(entries, button, true), start)
}
fn open_from(ui: &Ui, menu: Rc<Menu>, start: usize) -> Rc<Menu> {
    ui.close_menus();
    let menu = ui.open(menu);
    if ui.focus_visible() {
        menu.set_hot(start.checked_sub(1));
        menu.step(1);
    }
    menu
}
