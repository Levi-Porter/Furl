//! Everything the app needs from the outside: a clock, frames, timers, and Windows itself. The real window implements all of
//! it; screenshots and tests implement what they need and inherit harmless defaults.
use std::path::{Path, PathBuf};
use std::sync::Arc;

use crate::base::geom::Rect;
use crate::shell::explorer::ExplorerWish;

#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub enum TaskbarState {
    #[default]
    None,
    Busy,
    Normal,
    Paused,
    Error,
}

/// A drag of archive entries out of the window. Paths exist only after `extract` ran, at the moment of the drop.
pub struct DragOut {
    /// What to hand over, relative to that folder.
    pub names: Vec<String>,
    /// Returns the folder that now holds them.
    pub extract: Box<dyn FnOnce() -> Option<PathBuf>>,
}

/// What the caption buttons do.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Command {
    Minimize,
    MaximizeOrRestore,
    Close,
}

/// Runs something in the thread of the window; can be called from any other.
pub type Post = Arc<dyn Fn(Box<dyn FnOnce() + Send>) + Send + Sync>;

pub trait Host {
    // ---- frames and time

    /// Seconds, monotonic.
    fn now(&self) -> f64;
    /// Draw a frame soon.
    fn invalidate(&self);
    /// Call `Ui::on_wake()` then; infinity cancels.
    fn wake_at(&self, when: f64);
    fn post(&self) -> Post;

    // ---- input

    fn capture_mouse(&self, _on: bool) {}
    /// Where an input method should show its window.
    fn caret_at(&self, _: Rect) {}
    fn blink_seconds(&self) -> f64 {
        0.53
    }
    fn clipboard(&self) -> String {
        String::new()
    }
    fn set_clipboard(&self, _: &str) {}

    // ---- window

    fn set_title(&self, _: &str) {}
    fn theme_changed(&self, _dark: bool) {}
    fn window_command(&self, _: Command) {}
    /// No questions asked.
    fn close_window(&self) {}
    /// Flash until the window comes forward.
    fn attention(&self) {}
    fn in_foreground(&self) -> bool {
        true
    }
    fn taskbar(&self, _: TaskbarState, _progress: f64) {}

    // ---- pickers. Nothing when cancelled.

    fn pick_files(&self) -> Vec<PathBuf> {
        Vec::new()
    }
    fn pick_folders(&self) -> Vec<PathBuf> {
        Vec::new()
    }
    /// Any single one, `start`: where to look first.
    fn pick_file(&self, _title: &str, _start: &Path) -> Option<PathBuf> {
        None
    }
    fn pick_folder(&self, _title: &str, _start: &Path) -> Option<PathBuf> {
        None
    }
    fn pick_archive(&self) -> Option<PathBuf> {
        None
    }

    // ---- the disk, and Explorer

    /// With those that it lies in.
    fn make_folder(&self, _: &Path) -> std::io::Result<()>;
    fn reveal(&self, _: &Path) {}
    /// For the taskbar's jump list.
    fn document_opened(&self, _: &Path) {}
    fn open_file(&self, _: &Path) -> bool {
        false
    }
    /// In the browser.
    fn open_page(&self, _: &str) {}
    /// Several windows of Furl know nothing of each other, except whether one is in the middle of a job.
    fn set_busy(&self, _: bool) {}
    fn others_busy(&self) -> bool {
        false
    }
    fn drag_out(&self, _: DragOut) {}
    /// Keeps the window alive and painting until `done()` says so. Only for callers that must not return earlier.
    fn run_until(&self, _done: &dyn Fn() -> bool) {}
    /// What is switched on there.
    fn explorer(&self) -> ExplorerWish {
        ExplorerWish::default()
    }
    /// False when Windows or the person has refused.
    fn set_explorer(&self, _: ExplorerWish) -> bool {
        false
    }
    /// That is for everybody who uses this PC, so Windows asks for permission.
    fn explorer_is_shared(&self) -> bool {
        false
    }
}
