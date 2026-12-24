//! ```text
//! FurlApp.exe --selftest [--warp] [--brief] [--pickers] [--only TEST]
//! FurlApp.exe --photo <out.png> [--mica] [arguments of the app...]
//! ```
//! Runs the real app in a real window that is never activated and sits far off screen, drives it with messages, and says what
//! is wrong. Uses its own settings file and a folder of its own for temporary files; writes nothing else and never touches the
//! registry.
use std::cell::Cell;
use std::path::Path;
use std::time::{Duration, Instant};

use windows::Win32::Foundation::{HWND, RECT};
use windows::Win32::Graphics::Gdi::*;
use windows::Win32::Storage::Xps::{PRINT_WINDOW_FLAGS, PrintWindow};
use windows::Win32::System::Threading::*;
use windows::Win32::UI::WindowsAndMessaging::{GetWindowRect, SW_SHOWNOACTIVATE};

use super::say;
use crate::gfx::device::Image;
use crate::gfx::image::save_png;
use crate::shell::window::{Options, Window};

#[derive(Default)]
pub struct Report {
    passed: Cell<u32>,
    failed: Cell<u32>,
}
impl Report {
    pub fn section(&self, name: &str) {
        say(&format!("\n{name}"));
    }
    pub fn check(&self, ok: bool, what: impl AsRef<str>) -> bool {
        let count = if ok { &self.passed } else { &self.failed };
        count.set(count.get() + 1);
        say(&format!("  {}  {}", if ok { "ok  " } else { "FAIL" }, what.as_ref()));
        ok
    }
    pub fn note(&self, text: impl AsRef<str>) {
        say(&format!("        {}", text.as_ref()));
    }
}

pub fn run(arguments: &[String]) -> i32 {
    // as in the real program
    _ = unsafe { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL) };
    let has = |name: &str| arguments.iter().any(|a| a == name);
    let only = arguments.iter().position(|a| a == "--only").and_then(|i| arguments.get(i + 1));
    let wanted = |name: &str| only.is_none_or(|only| only == name);
    let (r, start) = (Report::default(), Instant::now());
    #[cfg(feature = "mock")]
    super::staged_tests::ALL.iter().filter(|t| wanted(t.0)).for_each(|t| (t.1)(&r));
    super::window_tests::run(&r, has("--warp"), &|name| match name {
        "pickers" => has("--pickers"),
        "million" | "idling" if has("--brief") => false,
        _ => wanted(name),
    });
    let (passed, failed) = (r.passed.get(), r.failed.get());
    say(&format!("\n{passed} passed, {failed} failed, {:.0} s", start.elapsed().as_secs_f64()));
    i32::from(failed != 0)
}

/// The live window as the compositor sees it, saved as a picture. For looking at, not for judging.
fn photograph(window: HWND, out: &Path) -> bool {
    unsafe {
        let mut r = RECT::default();
        if GetWindowRect(window, &mut r).is_err() {
            return false;
        }
        let (w, h) = (r.right - r.left, r.bottom - r.top);
        let screen = GetDC(None);
        let dc = CreateCompatibleDC(Some(screen));
        let info = BITMAPINFO {
            bmiHeader: BITMAPINFOHEADER {
                biSize: size_of::<BITMAPINFOHEADER>() as u32,
                biWidth: w,
                biHeight: -h,
                biPlanes: 1,
                biBitCount: 32,
                biCompression: BI_RGB.0,
                ..Default::default()
            },
            ..Default::default()
        };
        let mut bits = std::ptr::null_mut();
        let Ok(bitmap) = CreateDIBSection(Some(dc), &info, DIB_RGB_COLORS, &mut bits, None, 0) else { return false };
        let old = SelectObject(dc, bitmap.into());
        const RENDER_FULL_CONTENT: PRINT_WINDOW_FLAGS = PRINT_WINDOW_FLAGS(2);
        let ok = PrintWindow(window, dc, RENDER_FULL_CONTENT).as_bool();
        _ = GdiFlush();
        let pixels = std::slice::from_raw_parts(bits.cast::<u32>(), (w * h) as usize);
        let pixels = pixels.iter().map(|p| p | 0xFF00_0000).collect();
        SelectObject(dc, old);
        _ = DeleteObject(bitmap.into());
        _ = DeleteDC(dc);
        ReleaseDC(None, screen);
        ok && save_png(&Image { width: w as u32, height: h as u32, pixels }, out).is_ok()
    }
}
/// Opens the window off screen, takes its picture, closes it.
pub fn photo(arguments: &[String]) -> i32 {
    let mica = arguments.iter().any(|a| a == "--mica");
    let mut rest = arguments.iter().filter(|a| *a != "--mica").cloned();
    let Some(out) = rest.next() else { return 2 };
    let Some(window) = Window::create(Options { test: true, force_mica: mica, ..Default::default() }) else { return 1 };
    window.app().run_command_line(&rest.map(Into::into).collect::<Vec<_>>());
    window.show(SW_SHOWNOACTIVATE);
    let start = Instant::now();
    while start.elapsed() < Duration::from_millis(1500) {
        window.pump();
        std::thread::sleep(Duration::from_millis(5));
    }
    let done = photograph(window.handle(), Path::new(&out));
    window.app().close();
    i32::from(!done)
}
