//! The settings: a sheet over whatever is showing.
use std::cell::{Cell, RefCell};
use std::rc::{Rc, Weak};

use furl_engine::{Level, VERSION};

use super::update_sheet::available_text;
use crate::base::geom::*;
use crate::core::app::App;
use crate::core::settings::ThemeChoice;
use crate::gfx::canvas::Canvas;
use crate::gfx::icons::Icon;
use crate::gfx::roll::{Roll, brand_bands};
use crate::gfx::text::Type;
use crate::gfx::theme::Tok;
use crate::shell::explorer::{ExplorerWish, default_apps_page};
use crate::ui::controls::{Button, Look, Segmented, Slider, Switch};
use crate::ui::dialog::Dialog;
use crate::ui::scroll::ScrollView;
use crate::ui::text_field::TextField;
use crate::ui::widget::*;
use crate::update::Stage;

const ROW: f32 = 40.0;
const TALL_ROW: f32 = 52.0;
const FOLDER: f32 = 44.0;
const ABOUT: f32 = 48.0;
const GAP: f32 = 12.0;
const TITLE: f32 = 24.0;
const INDENT: f32 = 20.0;
const PAD: f32 = 16.0;
const ROLL: f32 = 42.0;
const ROLL_GAP: f32 = 12.0;
const BUTTON_GAP: f32 = 16.0;

/// A sentence in small print.
struct SmallPrint {
    base: Base,
    text: RefCell<String>,
    /// Kept free on the right.
    margin: f32,
}
impl SmallPrint {
    fn new(text: &str, margin: f32) -> Rc<Self> {
        Rc::new_cyclic(|me| Self { base: Base::new(me), text: RefCell::new(text.into()), margin })
    }
    fn set(&self, text: String) {
        if self.text.replace(text.clone()) != text {
            if let Some(ui) = self.try_ui() {
                ui.announce(&text);
            }
            self.relayout();
        }
    }
}
impl Widget for SmallPrint {
    fn base(&self) -> &Base {
        &self.base
    }
    fn measure(&self, max_width: f32) -> Size {
        let (text, width) = (&*self.text.borrow(), max_width - self.margin);
        let high = || self.ui().text().measure_in(text, Type::Caption.wrapped(), width).h;
        size(width, if text.is_empty() { 0.0 } else { high() })
    }
    fn paint(&self, c: &Canvas) {
        c.text_top(self.rect(), &self.text.borrow(), Type::Caption.wrapped(), c[Tok::Text2]);
    }
    fn role(&self) -> Role {
        if self.text.borrow().is_empty() { Role::None } else { Role::Text }
    }
    fn label(&self) -> String {
        self.text.borrow().clone()
    }
}

/// How long the small window stays; the last one is "never".
const CLOSE_AFTER: [Option<u32>; 5] = [Some(0), Some(1), Some(3), Some(5), None];

#[derive(Clone, Copy, Default)]
struct Places {
    look: Rect,
    packing: Rect,
    explorer: Rect,
    about: Rect,
    roll: Rect,
    version: Rect,
    titles: [Rect; 3],
    /// Of the row about the small window.
    window: Rect,
}
struct SettingsBody {
    base: Base,
    app: Weak<App>,
    cores: i32,
    theme: Rc<Segmented>,
    level: Rc<Segmented>,
    place: Rc<Segmented>,
    folder: Rc<TextField>,
    browse: Rc<Button>,
    threads: Rc<Slider>,
    open: Rc<Switch>,
    menu: Rc<Switch>,
    others: Rc<Switch>,
    defaults: Rc<Button>,
    close_after: Rc<Segmented>,
    state: Rc<SmallPrint>,
    check: Rc<Button>,
    get: Rc<Button>,
    look_for: Rc<Switch>,
    places: Cell<Places>,
}
impl SettingsBody {
    fn new(app: &Rc<App>) -> Rc<Self> {
        let cores = std::thread::available_parallelism().map_or(1, |n| n.get()) as i32;
        let note = "Adds Furl to their menus. The program that opens them stays the same.";
        let body = Rc::new_cyclic(|me: &Weak<Self>| Self {
            base: Base::new(me),
            app: Rc::downgrade(app),
            cores,
            theme: Segmented::new("Theme", &["System", "Light", "Dark"]),
            level: Segmented::new("Level for new archives", &["Fast", "Balanced", "Maximum"]),
            place: Segmented::new("New archives go", &["Next to the files", "In a folder"]),
            folder: TextField::new("Folder for new archives", "Choose a folder"),
            browse: Button::plain("Browse"),
            threads: Slider::new("Processor cores to use", 1, cores),
            open: Switch::new("Open .furl files with Furl", ""),
            menu: Switch::new("Show Furl in the right-click menu", ""),
            others: Switch::new("Also for ZIP, 7z, RAR, TAR and others", note),
            defaults: Button::plain("Default apps..."),
            close_after: Segmented::new(
                "How long the small window of a job stays when it is done",
                &["0 s", "1 s", "3 s", "5 s", "Never"],
            ),
            state: SmallPrint::new("", 0.0),
            check: Button::plain("Check for updates"),
            get: Button::new("Update", Icon::None, Look::Accent),
            look_for: Switch::new("Look for updates when Furl starts", ""),
            places: Cell::default(),
        });
        body.set_tag("settings-body");
        body.set_up(app, &Rc::downgrade(&body));
        body
    }
    fn set_up(&self, app: &App, me: &Weak<Self>) {
        let s = app.settings.borrow().clone();
        // what a control does with the settings
        let change = |f: Box<dyn Fn(&App)>| {
            when(&self.app, move |app: &App| {
                f(app);
                app.save_settings();
            })
        };

        self.add(self.theme.clone()).set_tag("theme");
        self.theme.select(s.theme as usize);
        self.theme.on_change.set_with(when_told(&self.app, |app: &App, &i: &usize| {
            app.settings.borrow_mut().theme = [ThemeChoice::System, ThemeChoice::Light, ThemeChoice::Dark][i];
            app.apply_theme();
            app.save_settings();
        }));

        self.add(self.level.clone()).set_tag("default-level");
        self.level.select((s.level as usize).clamp(1, 3) - 1);
        self.level.on_change.set_with(when_told(&self.app, |app: &App, &i: &usize| {
            app.settings.borrow_mut().level = Level::ALL[i + 1];
            app.save_settings();
        }));

        self.add(self.place.clone()).set_tag("place");
        self.place.select(usize::from(!s.beside));
        self.place.on_change.set_with(when_told(me, |body: &Self, &i: &usize| {
            let app = body.app();
            app.settings.borrow_mut().beside = i == 0;
            app.save_settings();
            body.relayout();
        }));
        self.add(self.folder.clone()).set_tag("default-folder");
        self.folder.set_text(&s.folder.display().to_string());
        self.folder.on_change.set_with(when_told(&self.app, |app: &App, text: &str| {
            app.settings.borrow_mut().folder = text.into();
            app.save_settings();
        }));
        self.add(self.browse.clone());
        self.browse.on_click(when(me, |body: &Self| {
            let app = body.app();
            let start = app.settings.borrow().folder.clone();
            if let Some(picked) = app.host().pick_folder("Put new archives in", &start) {
                body.folder.set_text(&picked.display().to_string());
                app.settings.borrow_mut().folder = picked;
                app.save_settings();
            }
        }));

        self.add(self.threads.clone()).set_tag("cores");
        self.threads.set(if s.threads != 0 { s.threads as i32 } else { self.cores });
        self.threads.on_change.set_with(when_told(me, |body: &Self, &n: &i32| {
            body.app().settings.borrow_mut().threads = if n >= body.cores { 0 } else { n as u32 };
            body.app().save_settings();
        }));

        for (switch, tag) in
            [(&self.open, "explorer-open"), (&self.menu, "explorer-menu"), (&self.others, "explorer-others")]
        {
            self.add(switch.clone()).set_tag(tag);
            switch.on_change.set_with(when_told(me, |body: &Self, _: &bool| body.explorer_changed()));
        }
        if app.host().explorer_is_shared() {
            self.open.set_tooltip("For everybody who uses this PC. Windows asks for permission.");
            self.menu.set_tooltip("For everybody who uses this PC. Windows asks for permission.");
        }
        self.show_explorer(app, false);
        self.add(self.defaults.clone()).set_tag("default-apps");
        self.defaults.set_tooltip("Windows only lets you say yourself what opens ZIP, 7z, RAR and others");
        self.defaults.on_click(when(&self.app, |app: &App| {
            app.host().open_page(default_apps_page(app.host().explorer_is_shared()))
        }));
        self.defaults.show(app.host().explorer_is_shared());
        self.add(self.close_after.clone()).set_tag("close-after");
        self.close_after.set_tooltip("The window for jobs from the right-click menu, when everything went well");
        let after = |s: &Option<u32>| s.map_or(u32::MAX, |s| s);
        let i = CLOSE_AFTER.iter().rposition(|c| after(c) <= after(&s.close_after)).unwrap_or(0);
        self.close_after.select(i);
        self.close_after.on_change.set_with(when_told(&self.app, |app: &App, &i: &usize| {
            app.settings.borrow_mut().close_after = CLOSE_AFTER[i];
            app.save_settings();
        }));

        self.add(self.state.clone()).set_tag("update-state");
        self.add(self.check.clone()).set_tag("check-updates");
        self.check.on_click(when(&self.app, |app: &App| app.check_for_updates()));
        self.add(self.get.clone()).set_tag("get-update");
        self.get.on_click(when(&self.app, |app: &App| app.show_update()));
        self.add(self.look_for.clone()).set_tag("look-for-updates");
        self.look_for.set_on(s.look_for_updates);
        let look_for = Rc::downgrade(&self.look_for);
        let look = change(Box::new(move |app| {
            if let Some(switch) = look_for.upgrade() {
                app.settings.borrow_mut().look_for_updates = switch.on();
            }
        }));
        self.look_for.on_change.set_with(move |_| look());
        self.updates_changed();
    }
    fn app(&self) -> Rc<App> {
        self.app.upgrade().expect("the app outlives its views")
    }

    /// Of its first part. What went wrong can take a second line.
    fn about_height(&self, width: f32) -> f32 {
        let buttons = self.get.measure(0.0).w.max(self.check.measure(0.0).w);
        let words = width - 2.0 * PAD - ROLL - ROLL_GAP - BUTTON_GAP - buttons;
        (20.0 + self.state.measure(words).h + 12.0).max(ABOUT)
    }
    fn folder_height(&self) -> f32 {
        if self.app().settings.borrow().beside { 0.0 } else { FOLDER }
    }
    fn explorer_height(&self) -> f32 {
        3.0 * ROW + TALL_ROW + if self.defaults.visible() { ROW } else { 0.0 }
    }

    fn explorer_changed(&self) {
        let app = self.app();
        let wish = ExplorerWish { open: self.open.on(), menu: self.menu.on(), others: self.others.on() };
        if !app.host().set_explorer(wish) {
            self.ui().toast("Windows did not allow that change.", Icon::Warning);
        }
        self.show_explorer(&app, true);
        // it stays where it was put as long as the other two are off
        if !self.open.on() && !self.menu.on() && wish.others {
            self.others.set_on(true);
        }
    }
    /// The switches say what is in the registry, which other programs can change as well.
    fn show_explorer(&self, app: &App, animate: bool) {
        let now = app.host().explorer();
        for (switch, on) in [(&self.open, now.open), (&self.menu, now.menu), (&self.others, now.others)] {
            if !animate {
                switch.set_on(on);
            } else if switch.on() != on {
                switch.slide_to(on);
            }
        }
        self.others.enable(now.open || now.menu);
        self.others.set_tooltip(if self.others.enabled() { "" } else { "Turn on one of the two above first" });
    }
}
impl Widget for SettingsBody {
    fn base(&self) -> &Base {
        &self.base
    }
    fn updates_changed(&self) {
        let app = self.app();
        let (s, there) = (app.update_status(), app.update_offered());
        // One button takes the place of the other, together with the focus.
        let (shown, hidden) = if there { (&self.get, &self.check) } else { (&self.check, &self.get) };
        let ui = self.try_ui();
        let had = ui.as_ref().is_some_and(|ui| ui.has_focus(hidden.id()));
        self.state.set(match s.stage {
            _ if there => available_text(s.latest),
            Stage::Checking => "Checking...".into(),
            Stage::Current => "Furl is up to date".into(),
            _ => app.update_failure(),
        });
        hidden.show(false);
        shown.show(true);
        self.check.enable(app.has_updates()); // also while checking, or the focus would get lost
        if let Some(ui) = ui.filter(|_| had) {
            ui.focus(Some(&shown.this()), ui.focus_visible());
        }
    }
    fn measure(&self, max_width: f32) -> Size {
        let fixed = 3.0 * TITLE + 3.0 * GAP + 5.0 * ROW + self.explorer_height();
        size(max_width, fixed + self.folder_height() + self.about_height(max_width))
    }
    fn layout(&self) {
        let mut r = self.rect();
        let mut p = Places::default();
        let control = |row: Rect, w: &dyn Widget, width: f32| {
            w.place(row.inset_by(PAD, 0.0).cut_right(width, 0.0).middle(width, 32.0));
        };
        // Right under the title of the sheet, which says it all.
        p.look = r.cut_top(ROW, GAP);
        control(p.look, &*self.theme, self.theme.measure(0.0).w);

        p.titles[0] = r.cut_top(TITLE, 0.0);
        let folder = self.folder_height();
        p.packing = r.cut_top(3.0 * ROW + folder, GAP);
        let mut inner = p.packing;
        control(inner.cut_top(ROW, 0.0), &*self.level, self.level.measure(0.0).w);
        control(inner.cut_top(ROW, 0.0), &*self.place, self.place.measure(0.0).w);
        self.folder.show(folder > 0.0);
        self.browse.show(folder > 0.0);
        if folder > 0.0 {
            let mut line = inner.cut_top(FOLDER, 0.0).inset_by(PAD, 0.0);
            let w = self.browse.measure(0.0).w;
            self.browse.place(line.cut_right(w, 8.0).middle(w, 32.0));
            self.folder.place(line.middle(line.w, 32.0));
        }
        control(inner, &*self.threads, (inner.w * 0.42).min(220.0));

        p.titles[1] = r.cut_top(TITLE, 0.0);
        p.explorer = r.cut_top(self.explorer_height(), GAP);
        inner = p.explorer;
        self.open.place(inner.cut_top(ROW, 0.0).inset_by(PAD, 4.0));
        self.menu.place(inner.cut_top(ROW, 0.0).inset_by(PAD, 4.0));
        // Set in, because it depends on the two above.
        let mut sub = inner.cut_top(TALL_ROW, 0.0).inset_by(PAD, 0.0);
        sub.cut_left(INDENT, 0.0);
        self.others.place(sub.middle(sub.w, self.others.measure(sub.w).h));
        if self.defaults.visible() {
            control(inner.cut_top(ROW, 0.0), &*self.defaults, self.defaults.measure(0.0).w);
        }
        p.window = inner;
        control(inner, &*self.close_after, self.close_after.measure(0.0).w);

        p.titles[2] = r.cut_top(TITLE, 0.0);
        let height = self.about_height(r.w);
        p.about = r.cut_top(height + ROW, 0.0);
        inner = p.about;
        let mut line = inner.cut_top(height, 0.0).inset_by(PAD, 0.0);
        let w = self.get.measure(0.0).w.max(self.check.measure(0.0).w);
        let place = line.cut_right(w, BUTTON_GAP).middle(w, 32.0);
        let own = self.get.measure(0.0).w.max(88.0);
        self.check.place(place);
        self.get.place(rect(place.right() - own, place.y, own, place.h));
        p.roll = line.cut_left(ROLL, ROLL_GAP);
        let below = self.state.measure(line.w).h;
        let mut words = line.middle(line.w, 20.0 + below);
        p.version = words.cut_top(20.0, 0.0);
        self.state.place(words);
        self.look_for.place(inner.inset_by(PAD, 4.0));
        self.places.set(p);
    }
    fn paint(&self, c: &Canvas) {
        let p = self.places.get();
        for (r, title) in p.titles.iter().zip(["New archives", "Explorer", "About"]) {
            c.text_top(*r, title, Type::RowStrong, c[Tok::Text2]);
        }
        let card = |r: Rect| {
            c.fill(r, c[if c.theme.dark { Tok::Surface2 } else { Tok::Surface1 }], 10.0);
            c.stroke(r, c[Tok::Line], 10.0);
        };
        let name = |row: Rect, text: &str| c.text(row.inset_by(PAD, 0.0), text, Type::Body, c[Tok::Text1]);
        let rule = |r: Rect, y: f32| c.hline(r.x + PAD, r.right() - PAD, y, c[Tok::Line]);

        card(p.look);
        name(p.look, "Theme");
        card(p.packing);
        let mut r = p.packing;
        name(r.cut_top(ROW, 0.0), "Level");
        rule(p.packing, r.y);
        name(r.cut_top(ROW, 0.0), "Save in");
        r.cut_top(self.folder_height(), 0.0);
        rule(p.packing, r.y);
        let (used, cores) = (self.threads.get(), self.cores);
        let w = name(r, "Processor use");
        let threads = if used >= cores { format!("all {cores} threads") } else { format!("{used} of {cores} threads") };
        c.text(rect(r.x + PAD + w + 10.0, r.y, 160.0, r.h), &threads, Type::Row.tabular(), c[Tok::Text2]);

        card(p.explorer);
        rule(p.explorer, p.explorer.y + ROW);
        let e = p.explorer;
        c.hline(e.x + PAD + INDENT, e.right() - PAD, e.y + 2.0 * ROW, c[Tok::Line]);
        if self.defaults.visible() {
            let row = rect(e.x, p.window.y - ROW, e.w, ROW);
            rule(e, row.y);
            name(row, "What opens other archives");
        }
        rule(e, p.window.y);
        name(p.window, "Small window closes after");

        card(p.about);
        rule(p.about, p.about.bottom() - ROW);
        Roll::fitted(32.0, c.scale).draw_still(c, p.roll, &brand_bands(c.theme), 0.0);
        c.text(p.version, &format!("Furl {VERSION}"), Type::BodyStrong, c[Tok::Text1]);
        self.paint_children(c);
    }
}

pub fn settings_sheet(app: &Rc<App>) -> Rc<Dialog> {
    let sheet = Dialog::new("Settings", "", 580.0);
    let scroll = sheet.set_body(ScrollView::new());
    scroll.set_bleed(16.0); // the bar lives in the sheet's margin
    scroll.set_content(SettingsBody::new(app));
    sheet.add_button("Done", Look::Accent, || {}).set_tag("ok");
    let credit = "Opens RAR, 7z and others with the library of 7-Zip (GNU LGPL, 7-zip.org).";
    sheet.set_corner(SmallPrint::new(credit, 16.0));
    sheet
}
