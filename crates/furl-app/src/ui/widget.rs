//! The retained widget tree. Every widget has a rectangle in window DIPs, paints itself and its children, and may handle
//! input. Containers place their children in `layout()`. `Ui` (ui.rs) owns the root and routes events.
//!
//! Widgets live in `Rc`s and are only ever used through shared references; what changes in them sits in cells. A parent holds
//! its children, everything else (parents, handlers, focus) only knows them weakly. Nothing may keep a `RefCell` borrowed
//! while it calls a widget or a handler.
use std::any::Any;
use std::cell::{Cell, RefCell};
use std::ops::Range;
use std::rc::{Rc, Weak};

use super::anim::{Fade, HOVER, Moves};
use super::list::List;
use super::ui::Ui;
use crate::base::geom::*;
use crate::gfx::canvas::Canvas;

#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub enum Role {
    #[default]
    None,
    Group,
    Text,
    Button,
    MenuButton,
    Toggle,
    Checkbox,
    Radio,
    Edit,
    Slider,
    List,
    ListItem,
    Menu,
    MenuItem,
    Dialog,
    Progress,
    Image,
    TitleBar,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub enum Cursor {
    #[default]
    Arrow,
    Hand,
    Text,
    SizeWe,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct Mods {
    pub ctrl: bool,
    pub shift: bool,
    pub alt: bool,
}
impl Mods {
    pub const CTRL: Mods = Mods { ctrl: true, shift: false, alt: false };
    pub const SHIFT: Mods = Mods { ctrl: false, shift: true, alt: false };
    pub const ALT: Mods = Mods { ctrl: false, shift: false, alt: true };
}

#[derive(Clone, Copy, Debug)]
pub struct MouseEvent {
    pub at: Point,
    pub mods: Mods,
    pub clicks: u32,
    pub right: bool,
}
impl Default for MouseEvent {
    fn default() -> Self {
        Self { at: Point::default(), mods: Mods::default(), clicks: 1, right: false }
    }
}

/// Virtual key codes, as far as anybody here cares.
pub mod key {
    pub const BACK: u16 = 0x08;
    pub const TAB: u16 = 0x09;
    pub const ENTER: u16 = 0x0D;
    pub const ESCAPE: u16 = 0x1B;
    pub const SPACE: u16 = 0x20;
    pub const PAGE_UP: u16 = 0x21;
    pub const PAGE_DOWN: u16 = 0x22;
    pub const END: u16 = 0x23;
    pub const HOME: u16 = 0x24;
    pub const LEFT: u16 = 0x25;
    pub const UP: u16 = 0x26;
    pub const RIGHT: u16 = 0x27;
    pub const DOWN: u16 = 0x28;
    pub const DELETE: u16 = 0x2E;
    pub const MENU: u16 = 0x5D;
    pub const F3: u16 = 0x72;
    pub const F4: u16 = 0x73;
    pub const F5: u16 = 0x74;
    pub const F6: u16 = 0x75;
    pub const F10: u16 = 0x79;
    pub const COMMA: u16 = 0xBC;
    /// Letters and digits are what they are.
    pub const fn of(c: char) -> u16 {
        c as u16
    }
}
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct KeyEvent {
    pub vk: u16,
    pub mods: Mods,
    pub repeat: bool,
}
impl KeyEvent {
    pub fn plain(vk: u16) -> Self {
        Self { vk, ..Default::default() }
    }
    pub fn with(vk: u16, mods: Mods) -> Self {
        Self { vk, mods, repeat: false }
    }
}

#[derive(Clone, Copy, Debug, Default)]
pub struct WheelEvent {
    pub at: Point,
    /// DIPs to scroll, positive towards the end.
    pub dy: f32,
    /// From a touchpad: apply at once, it is smooth already.
    pub precise: bool,
}

/// Parts that are painted instead of being widgets of their own: rows, menu entries, choices.
#[derive(Clone, PartialEq, Debug)]
pub struct Item {
    pub name: String,
    pub help: String,
    pub rect: Rect,
    pub role: Role,
    pub selected: bool,
    pub enabled: bool,
    /// "3 of 12"
    pub position: usize,
    pub count: usize,
}
impl Default for Item {
    fn default() -> Self {
        Self {
            name: String::new(),
            help: String::new(),
            rect: Rect::default(),
            role: Role::ListItem,
            selected: false,
            enabled: true,
            position: 0,
            count: 0,
        }
    }
}

/// Numbers that belong to widgets and other owners of timers, never the same one twice.
pub fn next_id() -> u32 {
    thread_local!(static LAST: Cell<u32> = const { Cell::new(0) });
    LAST.set(LAST.get() + 1);
    LAST.get()
}

/// What all widgets have.
pub struct Base {
    id: u32,
    me: RefCell<Weak<dyn Widget>>,
    ui: RefCell<Weak<Ui>>,
    parent: RefCell<Option<Weak<dyn Widget>>>,
    children: RefCell<Vec<Rc<dyn Widget>>>,
    rect: Cell<Rect>,
    tooltip: RefCell<String>,
    tag: Cell<&'static str>,
    visible: Cell<bool>,
    enabled: Cell<bool>,
}
impl Base {
    pub fn new<T: Widget>(me: &Weak<T>) -> Self {
        let me: Weak<dyn Widget> = me.clone();
        Self {
            id: next_id(),
            me: RefCell::new(me),
            ui: RefCell::default(),
            parent: RefCell::new(None),
            children: RefCell::default(),
            rect: Cell::default(),
            tooltip: RefCell::default(),
            tag: Cell::new(""),
            visible: Cell::new(true),
            enabled: Cell::new(true),
        }
    }
    /// For a widget that is another one with something added, and has no base of its own.
    pub fn wear<T: Widget>(&self, outer: &Weak<T>) {
        *self.me.borrow_mut() = outer.clone();
    }
    fn me(&self) -> Weak<dyn Widget> {
        self.me.borrow().clone()
    }
}
impl Drop for Base {
    fn drop(&mut self) {
        if let Some(ui) = self.ui.get_mut().upgrade() {
            ui.forget(self.id);
        }
    }
}

/// What a widget does with input unless it says otherwise itself.
pub enum Behaviour<'a> {
    Plain,
    /// It can be hovered, pressed, focused and clicked.
    Control(&'a Control),
    List(&'a dyn List),
}
use Behaviour::{Control as IsControl, List as IsList, Plain};

pub trait Widget: Any {
    fn base(&self) -> &Base;
    fn behaviour(&self) -> Behaviour<'_> {
        Plain
    }

    // ---- geometry

    fn measure(&self, _max_width: f32) -> Size {
        size(self.rect().w, self.rect().h)
    }
    fn layout(&self) {
        if let IsList(list) = self.behaviour() {
            list.layout_list();
        }
    }
    /// The deepest widget that takes the mouse here.
    fn hit(&self, p: Point) -> Option<Rc<dyn Widget>> {
        self.hit_children(p)
    }
    /// Scrolls ancestors so that `r` is on screen.
    fn reveal(&self, r: Rect) {
        if let Some(parent) = self.parent() {
            parent.reveal(r);
        }
    }

    // ---- painting

    fn paint(&self, c: &Canvas) {
        match self.behaviour() {
            IsList(list) => list.paint_list(c),
            _ => self.paint_children(c),
        }
    }

    // ---- input. Handlers return true when they used the event; otherwise the parent gets it.

    fn takes_mouse(&self) -> bool {
        !matches!(self.behaviour(), Plain)
    }
    fn focusable(&self) -> bool {
        match self.behaviour() {
            Plain => false,
            IsControl(_) => true,
            IsList(list) => list.count() > 0,
        }
    }
    fn cursor(&self, _: Point) -> Cursor {
        Cursor::Arrow
    }
    fn tooltip(&self) -> String {
        self.base().tooltip.borrow().clone()
    }
    fn mouse_enter(&self) {
        if let IsControl(control) = self.behaviour() {
            control.enter(self.base());
        }
    }
    fn mouse_leave(&self) {
        match self.behaviour() {
            Plain => {}
            IsControl(control) => control.leave(self.base()),
            IsList(list) => list.leave_list(),
        }
    }
    fn mouse_move(&self, e: &MouseEvent) {
        match self.behaviour() {
            Plain => {}
            IsControl(control) => control.moved(self.base(), e),
            IsList(list) => list.move_in_list(e),
        }
    }
    fn mouse_down(&self, e: &MouseEvent) -> bool {
        match self.behaviour() {
            Plain => false,
            IsControl(control) => control.down(self.base(), e),
            IsList(list) => list.press_in_list(e),
        }
    }
    fn mouse_up(&self, e: &MouseEvent) {
        match self.behaviour() {
            Plain => {}
            IsControl(control) => {
                if control.up(self.base(), e) {
                    self.click();
                }
            }
            IsList(list) => list.release_in_list(e),
        }
    }
    /// Capture was taken away: forget the press.
    fn mouse_lost(&self) {
        match self.behaviour() {
            Plain => {}
            IsControl(control) => control.set_pressed(self.base(), false),
            IsList(list) => list.lose_press(),
        }
    }
    fn wheel(&self, e: &WheelEvent) -> bool {
        if let IsList(list) = self.behaviour() { list.wheel_over_list(e) } else { false }
    }
    fn key_down(&self, e: &KeyEvent) -> bool {
        match self.behaviour() {
            Plain => false,
            IsControl(_) => self.control_key(e),
            IsList(list) => list.key_in_list(e),
        }
    }
    fn character(&self, c: char) -> bool {
        if let IsList(list) = self.behaviour() { list.type_in_list(c) } else { false }
    }
    /// Right click at a point, or the menu key at the focused place.
    fn context_menu(&self, at: Option<Point>) -> bool {
        if let IsList(list) = self.behaviour() { list.menu_in_list(at) } else { false }
    }
    fn focus_changed(&self, on: bool) {
        match self.behaviour() {
            Plain => {}
            IsControl(control) => control.focused(self.base(), on),
            IsList(list) => list.focus_in_list(on),
        }
    }
    /// A control was pressed and let go, or Enter or the space bar was pressed on it.
    fn click(&self) {
        if let IsControl(control) = self.behaviour()
            && self.enabled()
        {
            control.on_click.call();
        }
    }

    // ---- accessibility

    fn role(&self) -> Role {
        if let IsList(_) = self.behaviour() { Role::List } else { Role::None }
    }
    fn label(&self) -> String {
        String::new()
    }
    fn value(&self) -> String {
        String::new()
    }
    fn set_value(&self, _: &str) {}
    /// None: not something that can be checked.
    fn checked(&self) -> Option<bool> {
        None
    }
    fn invoke(&self) {
        if let IsControl(_) = self.behaviour() {
            self.click();
        }
    }
    /// Those on the screen.
    fn items(&self) -> Range<usize> {
        if let IsList(list) = self.behaviour() { list.visible_rows() } else { 0..0 }
    }
    fn item(&self, i: usize) -> Item {
        if let IsList(list) = self.behaviour() { list.item_of(i) } else { Item::default() }
    }
    fn focused_item(&self) -> Option<usize> {
        if let IsList(list) = self.behaviour() { list.focus_row() } else { None }
    }
    fn select_item(&self, i: usize) {
        if let IsList(list) = self.behaviour() {
            list.select_row(i);
        }
    }
    fn invoke_item(&self, i: usize) {
        if let IsList(list) = self.behaviour()
            && i < list.count()
        {
            list.activate(i);
        }
    }

    /// There is news about a new version of Furl.
    fn updates_changed(&self) {}
}

/// What can be done with every widget.
impl dyn Widget {
    /// The same as the type that it really is.
    pub fn as_a<T: Widget>(&self) -> Option<&T> {
        let any: &dyn Any = self;
        any.downcast_ref()
    }
}
pub trait WidgetExt: Widget {
    fn id(&self) -> u32 {
        self.base().id
    }
    fn is(&self, other: &dyn Widget) -> bool {
        self.base().id == other.base().id
    }
    /// Only while it is alive, which it is as long as somebody can call this.
    fn this(&self) -> Rc<dyn Widget> {
        self.base().me().upgrade().expect("widgets are not used after their end")
    }

    // ---- tree

    fn add<T: Widget>(&self, child: Rc<T>) -> Rc<T> {
        self.adopt(child.clone(), usize::MAX);
        child
    }
    /// `at`: its place among the others, from below to above.
    fn adopt(&self, child: Rc<dyn Widget>, at: usize) {
        child.attach(&self.base().ui.borrow(), Some(&self.base().me()));
        let children = &self.base().children;
        let at = at.min(children.borrow().len());
        children.borrow_mut().insert(at, child);
        self.relayout();
    }
    /// Removes all children.
    fn clear(&self) {
        let gone = self.base().children.take();
        if !gone.is_empty() {
            gone.iter().for_each(|w| self.gone(&**w));
            self.relayout();
        }
    }
    fn remove(&self, child: &dyn Widget) {
        let mut children = self.base().children.borrow_mut();
        let Some(i) = children.iter().position(|w| w.is(child)) else { return };
        let gone = children.remove(i);
        drop(children);
        self.gone(&*gone);
        self.relayout();
    }
    fn gone(&self, child: &dyn Widget) {
        if let Some(ui) = self.try_ui() {
            ui.hidden(child);
        }
    }
    fn child(&self, i: usize) -> Option<Rc<dyn Widget>> {
        self.base().children.borrow().get(i).cloned()
    }
    fn children(&self) -> Vec<Rc<dyn Widget>> {
        self.base().children.borrow().clone()
    }
    fn parent(&self) -> Option<Rc<dyn Widget>> {
        self.base().parent.borrow().as_ref()?.upgrade()
    }
    fn try_ui(&self) -> Option<Rc<Ui>> {
        self.base().ui.borrow().upgrade()
    }
    /// For widgets that are somewhere in the tree.
    fn ui(&self) -> Rc<Ui> {
        self.try_ui().expect("this widget is not in a window")
    }
    fn attach(&self, ui: &Weak<Ui>, parent: Option<&Weak<dyn Widget>>) {
        *self.base().ui.borrow_mut() = ui.clone();
        *self.base().parent.borrow_mut() = parent.cloned();
        self.children().iter().for_each(|child| child.attach(ui, Some(&self.base().me())));
    }
    fn within(&self, ancestor: &dyn Widget) -> bool {
        if self.is(ancestor) {
            return true;
        }
        let mut next = self.parent();
        while let Some(w) = next {
            if w.is(ancestor) {
                return true;
            }
            next = w.parent();
        }
        false
    }
    fn find(&self, tag: &str) -> Option<Rc<dyn Widget>> {
        if self.tag() == tag {
            return Some(self.this());
        }
        self.children().iter().find_map(|child| child.find(tag))
    }

    // ---- geometry

    fn rect(&self) -> Rect {
        self.base().rect.get()
    }
    fn place(&self, r: Rect) {
        self.base().rect.set(r);
        self.layout();
    }
    fn hit_children(&self, p: Point) -> Option<Rc<dyn Widget>> {
        if !self.visible() || !self.rect().contains(p) {
            return None;
        }
        let found = self.children().iter().rev().find_map(|child| child.hit(p));
        found.or_else(|| self.takes_mouse().then(|| self.this()))
    }

    // ---- state

    fn visible(&self) -> bool {
        self.base().visible.get()
    }
    fn show(&self, on: bool) {
        if self.base().visible.replace(on) != on {
            self.changed(on);
            self.relayout();
        }
    }
    fn enabled(&self) -> bool {
        self.base().enabled.get()
    }
    fn enable(&self, on: bool) {
        if self.base().enabled.replace(on) != on {
            self.changed(on);
            self.repaint();
        }
    }
    fn changed(&self, on: bool) {
        if !on && let Some(ui) = self.try_ui() {
            ui.hidden(&*self.this());
        }
    }
    fn tag(&self) -> &'static str {
        self.base().tag.get()
    }
    fn set_tag(&self, tag: &'static str) {
        self.base().tag.set(tag);
    }
    fn set_tooltip(&self, text: impl Into<String>) {
        *self.base().tooltip.borrow_mut() = text.into();
    }

    fn paint_children(&self, c: &Canvas) {
        let mut i = 0;
        while let Some(child) = self.child(i) {
            if child.visible() {
                child.paint(c);
            }
            i += 1;
        }
    }
    fn repaint(&self) {
        if let Some(ui) = self.try_ui() {
            ui.invalidate();
        }
    }
    fn relayout(&self) {
        if let Some(ui) = self.try_ui() {
            ui.relayout();
        }
    }
    fn now(&self) -> f64 {
        self.try_ui().map_or(0.0, |ui| ui.now())
    }

    /// Space and Enter, for controls.
    fn control_key(&self, e: &KeyEvent) -> bool {
        let IsControl(control) = self.behaviour() else { return false };
        if !matches!(e.vk, key::SPACE | key::ENTER) || e.mods.ctrl || e.mods.alt || !self.enabled() {
            return false;
        }
        if !e.repeat {
            control.set_pressed(self.base(), true);
            control.set_pressed(self.base(), false);
            self.click();
        }
        true
    }
}
impl<T: Widget + ?Sized> WidgetExt for T {}

/// Some widget that may be gone by now.
#[derive(Default)]
pub struct Link(RefCell<Option<Weak<dyn Widget>>>);
impl Link {
    pub fn get(&self) -> Option<Rc<dyn Widget>> {
        self.0.borrow().as_ref()?.upgrade()
    }
    pub fn set(&self, w: Option<&Rc<dyn Widget>>) {
        *self.0.borrow_mut() = w.map(Rc::downgrade);
    }
    /// Returns what was there before.
    pub fn replace(&self, w: Option<&Rc<dyn Widget>>) -> Option<Rc<dyn Widget>> {
        let before = self.get();
        self.set(w);
        before
    }
    pub fn is(&self, w: &dyn Widget) -> bool {
        self.get().is_some_and(|x| x.is(w))
    }
}

/// What somebody wants to be told. Called without any borrow, so that it may do whatever it likes, even set another one.
pub struct Handler<A: ?Sized = ()>(RefCell<Option<Rc<dyn Fn(&A)>>>);
impl<A: ?Sized> Default for Handler<A> {
    fn default() -> Self {
        Self(RefCell::new(None))
    }
}
impl<A: ?Sized> Handler<A> {
    pub fn set_with(&self, f: impl Fn(&A) + 'static) {
        *self.0.borrow_mut() = Some(Rc::new(f));
    }
    pub fn tell(&self, a: &A) {
        let f = self.0.borrow().clone();
        if let Some(f) = f {
            f(a);
        }
    }
    pub fn is_set(&self) -> bool {
        self.0.borrow().is_some()
    }
}
impl Handler {
    pub fn set(&self, f: impl Fn() + 'static) {
        self.set_with(move |()| f());
    }
    pub fn call(&self) {
        self.tell(&());
    }
}
/// A handler for a widget (or anything else) that does nothing when that is gone. Handlers must not hold what holds them.
pub fn when<T: ?Sized + 'static>(me: &Weak<T>, f: impl Fn(&T) + 'static) -> impl Fn() + 'static {
    let me = me.clone();
    move || {
        if let Some(me) = me.upgrade() {
            f(&me);
        }
    }
}
/// The same with something to be told.
pub fn when_told<T: ?Sized + 'static, A: ?Sized>(me: &Weak<T>, f: impl Fn(&T, &A) + 'static) -> impl Fn(&A) + 'static {
    let me = me.clone();
    move |a| {
        if let Some(me) = me.upgrade() {
            f(&me, a);
        }
    }
}

// ---- controls

/// What everything has that can be hovered, pressed, focused and clicked.
#[derive(Default)]
pub struct Control {
    pub on_click: Handler,
    pub hover: Cell<Fade>,
    pub press: Cell<Fade>,
    pub focus: Cell<Fade>,
    pressed: Cell<bool>,
    hovered: Cell<bool>,
}
impl Control {
    pub fn set_pressed(&self, w: &Base, on: bool) {
        if self.pressed.replace(on) == on {
            return;
        }
        let Some(ui) = w.ui.borrow().upgrade() else { return };
        // Down at once, so even a quick click is seen; back up gently.
        if on {
            self.press.snap(1.0);
        } else {
            self.press.go(0.0, ui.now(), HOVER * 1.6);
        }
        ui.invalidate();
    }
    fn fade(&self, w: &Base, which: &Cell<Fade>, to: f32) {
        if let Some(ui) = w.ui.borrow().upgrade() {
            which.go(to, ui.now(), HOVER);
            ui.invalidate();
        }
    }
    pub fn enter(&self, w: &Base) {
        self.hovered.set(true);
        self.fade(w, &self.hover, 1.0);
    }
    pub fn leave(&self, w: &Base) {
        self.hovered.set(false);
        self.fade(w, &self.hover, 0.0);
    }
    pub fn moved(&self, w: &Base, e: &MouseEvent) {
        let captured = w.ui.borrow().upgrade().is_some_and(|ui| ui.has_capture(w.id));
        if captured {
            self.set_pressed(w, w.rect.get().contains(e.at));
        }
    }
    pub fn down(&self, w: &Base, e: &MouseEvent) -> bool {
        if e.right || !w.enabled.get() {
            return false;
        }
        let (ui, me) = (w.ui.borrow().upgrade(), w.me().upgrade());
        if let (Some(ui), Some(me)) = (ui, me) {
            ui.focus(Some(&me), false);
            ui.capture(&me);
        }
        self.set_pressed(w, true);
        true
    }
    /// Whether that was a click.
    pub fn up(&self, w: &Base, e: &MouseEvent) -> bool {
        let Some(ui) = w.ui.borrow().upgrade().filter(|ui| ui.has_capture(w.id)) else { return false };
        ui.release();
        let hit = self.pressed.get() && w.rect.get().contains(e.at);
        self.set_pressed(w, false);
        hit
    }
    pub fn focused(&self, w: &Base, on: bool) {
        let ring = on && w.ui.borrow().upgrade().is_some_and(|ui| ui.focus_visible());
        self.fade(w, &self.focus, if ring { 1.0 } else { 0.0 });
    }
    /// Strength of the focus ring; 0 unless focused from the keyboard.
    pub fn ring(&self, c: &Canvas) -> f32 {
        c.follow(&self.focus)
    }
    /// For pictures of every state side by side.
    pub fn pose(&self, hover: f32, press: f32, focus: f32) {
        self.hover.snap(hover);
        self.press.snap(press);
        self.focus.snap(focus);
        self.pressed.set(press > 0.0);
    }
}
