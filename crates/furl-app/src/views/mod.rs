//! The screens.
pub mod archive_list;
pub mod archive_view;
pub mod create_view;
pub mod dialogs;
pub mod home_view;
pub mod job_view;
pub mod opening_view;
pub mod settings_sheet;
pub mod title_bar;
pub mod update_sheet;

use std::path::PathBuf;

use furl_engine::is_archive_name;

use crate::base::geom::Point;
use crate::core::scan::name_of;
use crate::ui::widget::{KeyEvent, Widget};

/// Something dragged over the window from outside.
pub struct DragFiles {
    pub paths: Vec<PathBuf>,
}
impl DragFiles {
    pub fn single_archive(&self) -> bool {
        matches!(&self.paths[..], [path] if is_archive(path))
    }
}
/// By its name. A folder can be called "photos.zip" too.
pub fn is_archive(path: &std::path::Path) -> bool {
    is_archive_name(&name_of(path)) && !path.is_dir()
}

pub trait View: Widget {
    /// In the title bar.
    fn title(&self) -> String {
        "Furl".into()
    }
    /// In the taskbar.
    fn window_title(&self) -> String {
        self.title()
    }
    /// Just became the current view.
    fn shown(&self) {}
    fn has_back(&self) -> bool {
        true
    }
    /// Escape, the back button, the mouse's back button.
    fn back(&self);
    fn forward(&self) {}
    fn shortcut(&self, _: &KeyEvent) -> bool {
        false
    }
    fn takes_drop(&self) -> bool {
        false
    }
    /// Files are held over it all the same: say why not.
    fn refuse_drop(&self) {}
    /// None: gone again.
    fn drag(&self, _: Option<&DragFiles>) {}
    fn drag_move(&self, _: Point) {}
    fn drop_files(&self, _: Vec<PathBuf>) {}
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn one_archive_or_not() {
        let folder = std::env::temp_dir().join(format!("furl test {}.zip", std::process::id()));
        std::fs::create_dir(&folder).unwrap();
        let single = |paths: &[&std::path::Path]| {
            DragFiles { paths: paths.iter().map(|p| p.to_path_buf()).collect() }.single_archive()
        };
        let path = std::path::Path::new;
        assert!(single(&[path("C:\\x\\a.tar.gz")]) && single(&[path("C:\\x\\B.RAR")]));
        assert!(!single(&[path("C:\\x\\a.txt")]) && !single(&[&folder]) && !single(&[]));
        assert!(!single(&[path("C:\\x\\a.zip"), path("C:\\x\\b.zip")]));
        std::fs::remove_dir(folder).unwrap();
    }
}
