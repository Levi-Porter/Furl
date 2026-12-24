//! Entry point: the command line, and handing files to a window that is already collecting them.
#![windows_subsystem = "windows"]
// Some of it is only there for the tools in dev/; with them the compiler knows best what nobody needs.
#![cfg_attr(not(feature = "mock"), allow(dead_code))]
mod base;
mod core;
#[cfg(feature = "dev")]
mod dev;
mod engine;
mod gfx;
mod shell;
mod ui;
#[cfg_attr(feature = "mock", allow(dead_code))]
mod update;
mod views;

use std::cell::{Cell, RefCell};
use std::io::Write;
use std::path::{Path, PathBuf};
use std::rc::Rc;
use std::time::Duration;

use windows::Win32::Foundation::*;
use windows::Win32::System::DataExchange::COPYDATASTRUCT;
use windows::Win32::System::Ole::{OleInitialize, OleUninitialize};
use windows::Win32::System::Threading::*;
use windows::Win32::UI::WindowsAndMessaging::*;
use windows::core::{HSTRING, PCWSTR, w};

use crate::core::job::wait_for_all;
use crate::core::settings::{Settings, local_folder};
use crate::shell::explorer::{self, Classes, ExplorerWish};
use crate::shell::platform::own_path;
use crate::shell::window::{CLASS, Options, Window};
use crate::ui::widget::next_id;
use crate::update::Updates;
use crate::update::updates::Changed;

furl_engine::checks_processor!();

/// Collect until no more files have arrived for so long (seconds); Explorer can take its time with a long selection.
const COLLECTING: f64 = 2.5;

/// Explorer starts one process per selected file. The first keeps the window; the others send it their file and leave. The
/// mutex says that a first one exists; it goes away a moment after the last file has arrived.
struct Collector {
    mutex: HANDLE,
    /// Property of the window that takes files.
    mark: PCWSTR,
}
enum Collected {
    First(Collector),
    Sent,
    /// The first one does not answer.
    Alone,
}
impl Collector {
    fn of(verb: &str, paths: &[String]) -> Collected {
        let (mutex, mark) = match verb {
            "--create-here" => (w!("Local\\FurlCollectsFilesHere"), w!("FurlCollectingHere")),
            _ => (w!("Local\\FurlCollectsFiles"), w!("FurlCollecting")),
        };
        // The first one may still be busy creating its window, or just be about to stop.
        for _ in 0..150 {
            let made = unsafe { CreateMutexW(None, false, mutex) };
            let there = unsafe { GetLastError() } == ERROR_ALREADY_EXISTS;
            let Ok(mutex) = made else { return Collected::Alone };
            let collector = Self { mutex, mark };
            if !there {
                return Collected::First(collector);
            }
            drop(collector);
            if Self::send(mark, paths) {
                return Collected::Sent;
            }
            std::thread::sleep(Duration::from_millis(20));
        }
        Collected::Alone
    }
    fn send(mark: PCWSTR, paths: &[String]) -> bool {
        let full = |p: &String| std::path::absolute(p).map_or_else(|_| p.clone(), |p| p.display().to_string());
        let text: Vec<u16> = paths.iter().map(|p| full(p) + "\n").collect::<String>().encode_utf16().collect();
        let data = COPYDATASTRUCT { dwData: 1, cbData: text.len() as u32 * 2, lpData: text.as_ptr() as _ };
        let mut after = None;
        unsafe {
            while let Ok(window) = FindWindowExW(None, after, CLASS, None) {
                after = Some(window);
                if GetPropW(window, mark).0.is_null() {
                    continue;
                }
                let (l, mut taken) = (LPARAM(&raw const data as isize), 0);
                let to = Some(&raw mut taken);
                let sent = SendMessageTimeoutW(window, WM_COPYDATA, WPARAM(0), l, SMTO_ABORTIFHUNG, 3000, to);
                if sent.0 != 0 && taken != 0 {
                    return true;
                }
            }
        }
        false
    }
}
impl Drop for Collector {
    fn drop(&mut self) {
        _ = unsafe { CloseHandle(self.mutex) };
    }
}
/// Keeps the collector as long as files keep coming.
fn collect(window: &Rc<Window>, collector: Collector, gathers: bool) {
    let mark = collector.mark;
    _ = unsafe { SetPropW(window.handle(), mark, Some(HANDLE(1 as _))) };
    let (from, collector) = (Rc::downgrade(window), RefCell::new(Some(collector)));
    let stop = move || {
        if let Some(window) = from.upgrade() {
            _ = unsafe { RemovePropW(window.handle(), mark) };
        }
        drop(collector.take());
    };
    if gathers {
        return window.app().on_gathered.set(stop); // it knows best when that was all
    }
    fn wait(window: &Rc<Window>, owner: u32, seen: Rc<Cell<u32>>, stop: Rc<dyn Fn()>) {
        let me = Rc::downgrade(window);
        window.app().ui.after(COLLECTING, owner, move || {
            let Some(window) = me.upgrade() else { return };
            if seen.replace(window.files_arrived()) == window.files_arrived() {
                stop()
            } else {
                wait(&window, owner, seen, stop)
            }
        });
    }
    wait(window, next_id(), Rc::default(), Rc::new(stop));
}

/// Takes "--name value" out of the arguments.
fn take(arguments: &mut Vec<String>, name: &str) -> Option<String> {
    let i = arguments.iter().position(|a| a == name).filter(|i| i + 1 < arguments.len())?;
    arguments.remove(i);
    Some(arguments.remove(i))
}

/// What goes wrong inside the program is written down beside the settings, for somebody who wants to report it.
fn keep_crash_log() {
    std::panic::set_hook(Box::new(|info| {
        let Some(folder) = local_folder() else { return };
        let file = folder.join("crash.log");
        let long = file.metadata().is_ok_and(|m| m.len() > 256 << 10);
        _ = std::fs::create_dir_all(folder);
        let mut options = std::fs::File::options();
        if let Ok(mut log) = options.create(true).append(!long).write(true).truncate(long).open(file) {
            let thread = std::thread::current();
            let name = thread.name().unwrap_or("").to_string();
            _ = writeln!(log, "Furl {}, thread \"{name}\": {info}", furl_engine::VERSION);
        }
    }));
}

/// What the uninstaller wants to have gone, for everybody and for this user.
fn clean_up(settings_file: Option<&Path>) {
    let exe = own_path();
    for store in [&mut Classes::of_everybody(), &mut Classes::of_user()] {
        explorer::apply(store, ExplorerWish::default(), &exe);
    }
    let mut settings = Settings::load(settings_file);
    if settings.old_records.iter().any(|r| !r.is_empty()) {
        explorer::take_over(&mut Classes::of_user(), &mut settings.old_records);
        settings_file.map(|file| settings.save(file));
    }
    explorer::notify();
}

#[cfg(feature = "mock")]
fn make_updates(changed: Changed) -> Rc<dyn Updates> {
    dev::pretend_updates::PretendUpdates::new(changed, true)
}
#[cfg(not(feature = "mock"))]
fn make_updates(changed: Changed) -> Rc<dyn Updates> {
    Rc::new(update::updates::RealUpdates::new(changed))
}

fn run() -> i32 {
    let mut arguments: Vec<String> = std::env::args_os().skip(1).map(|a| a.to_string_lossy().into_owned()).collect();
    #[cfg(feature = "dev")]
    if let Some(code) = arguments.first().cloned().and_then(|verb| dev::run(&verb, &arguments[1..])) {
        return code;
    }
    // for trying things out without touching the real ones
    let settings = take(&mut arguments, "--settings").map(PathBuf::from).or_else(Settings::default_file);
    let warp = arguments.iter().position(|a| a == "--warp").map(|i| arguments.remove(i));
    let verb = arguments.first().cloned().unwrap_or_default();
    match &verb[..] {
        // the installer, and the switches in the settings of an installed copy: for everybody
        "--register" => {
            let wish = ExplorerWish::from_text(arguments.get(1).map_or("", String::as_str));
            let done = explorer::apply(&mut Classes::of_everybody(), wish, &own_path());
            explorer::notify();
            return i32::from(!done);
        }
        "--clean-up" => {
            clean_up(settings.as_deref());
            return 0;
        }
        _ => {}
    }
    keep_crash_log();

    let mut collector = None;
    if matches!(&verb[..], "--create" | "--create-here") && arguments.len() > 1 {
        match Collector::of(&verb, &arguments[1..]) {
            Collected::First(first) => collector = Some(first),
            Collected::Sent => return 0,
            Collected::Alone => {}
        }
    }
    // Jobs keep every core busy on purpose; the window must stay smooth meanwhile. It uses next to nothing itself.
    _ = unsafe { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL) };
    let options = Options { software: warp.is_some(), settings, updates: Some(make_updates), ..Default::default() };
    let Some(window) = Window::create(options) else {
        let text = w!("Furl could not open its window. Restart Windows and try again.");
        unsafe { MessageBoxW(None, text, w!("Furl"), MB_ICONERROR) };
        return 1;
    };
    window.app().run_command_line(&arguments);
    let mut start = STARTUPINFOW::default();
    unsafe { GetStartupInfoW(&mut start) };
    let how = if start.dwFlags.contains(STARTF_USESHOWWINDOW) { start.wShowWindow.into() } else { SW_SHOWDEFAULT.0 };
    window.show(SHOW_WINDOW_CMD(how));
    window.app().look_for_updates();
    if let Some(collector) = collector {
        collect(&window, collector, verb == "--create-here");
    }
    window.run();
    // What is still running has been told to stop. The window is gone already; nobody has to wait for that.
    window.app().close();
    drop(window);
    wait_for_all(Duration::from_secs(60));
    0
}

fn main() {
    if let Err(e) = unsafe { OleInitialize(None) } {
        let text = HSTRING::from(format!("Furl cannot start: {}", e.message()));
        unsafe { MessageBoxW(None, &text, w!("Furl"), MB_ICONERROR) };
        std::process::exit(1);
    }
    let code = run();
    unsafe { OleUninitialize() };
    std::process::exit(code);
}
