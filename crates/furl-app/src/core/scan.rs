//! Looks at files and folders on disk before they go into an archive: how many, how big, what kind.
use std::fs::{self, DirEntry, Metadata};
use std::os::windows::fs::MetadataExt;
use std::path::{Path, PathBuf};
use std::time::{Duration, Instant};

use furl_engine::StopToken;
use windows::Win32::Storage::FileSystem::{FILE_ATTRIBUTE_DIRECTORY, FILE_ATTRIBUTE_REPARSE_POINT};

use super::archive_model::{MOST_STRIPES, StripeBuilder};
use crate::base::kinds::{KindTotals, kind_of};
use crate::gfx::roll::Stripe;

#[derive(Clone, PartialEq, Debug, Default)]
pub struct ScanTotals {
    pub bytes: u64,
    pub files: u32,
    pub folders: u32,
    pub kinds: KindTotals,
    pub stripes: Vec<Stripe>,
}
impl ScanTotals {
    /// Everything but the stripes.
    pub fn add(&mut self, o: &ScanTotals) {
        self.bytes += o.bytes;
        self.files += o.files;
        self.folders += o.folders;
        self.kinds.iter_mut().zip(o.kinds).for_each(|(a, b)| *a += b);
    }
    fn count(&mut self, stripes: &mut StripeBuilder, name: &str, bytes: u64) {
        let kind = kind_of(name);
        self.files += 1;
        self.bytes += bytes;
        self.kinds[kind as usize] += bytes;
        stripes.add(kind, bytes);
    }
}

fn is_folder(m: &Metadata) -> bool {
    m.file_attributes() & FILE_ATTRIBUTE_DIRECTORY.0 != 0
}
/// What lies directly in a folder. That comes with the names, so nothing else has to be asked for.
fn inside(folder: &Path) -> impl Iterator<Item = (DirEntry, Metadata)> {
    let entries = fs::read_dir(folder).into_iter().flatten().flatten();
    entries.filter_map(|e| e.metadata().ok().map(|m| (e, m)))
}
pub fn name_of(path: &Path) -> String {
    path.file_name().unwrap_or_default().to_string_lossy().into_owned()
}

/// `news` hears about the running totals a few times a second. Stops early when asked to.
pub fn scan(source: &Path, stop: &StopToken, news: &dyn Fn(&ScanTotals)) -> ScanTotals {
    let (mut totals, mut stripes) = (ScanTotals::default(), StripeBuilder::default());
    let Ok(root) = fs::metadata(source) else { return totals };
    if !is_folder(&root) {
        totals.count(&mut stripes, &name_of(source), root.file_size());
        totals.stripes = stripes.finish(MOST_STRIPES);
        return totals;
    }
    let mut last_news = Instant::now();
    let mut open = vec![source.to_path_buf()];
    totals.folders = 1;
    while let Some(folder) = open.pop().filter(|_| !stop.stopped()) {
        for (e, m) in inside(&folder) {
            if stop.stopped() {
                break;
            }
            if !is_folder(&m) {
                totals.count(&mut stripes, &e.file_name().to_string_lossy(), m.file_size());
            } else if m.file_attributes() & FILE_ATTRIBUTE_REPARSE_POINT.0 == 0 {
                // Junctions and links could lead in circles or out of the folder.
                totals.folders += 1;
                open.push(e.path());
            }
        }
        if last_news.elapsed() > Duration::from_millis(120) {
            last_news = Instant::now();
            totals.stripes = stripes.finish(MOST_STRIPES);
            news(&totals);
        }
    }
    totals.stripes = stripes.finish(MOST_STRIPES);
    totals
}

/// A guess from the names alone, quick enough to run while files are being dragged over the window.
pub fn glance(paths: &[PathBuf]) -> Vec<Stripe> {
    let mut stripes = StripeBuilder::default();
    let mut budget = 400usize; // names looked at in total
    for path in paths {
        if budget == 0 {
            break;
        }
        budget -= 1;
        if !path.is_dir() {
            stripes.add(kind_of(&name_of(path)), 65536);
            continue;
        }
        for (e, m) in inside(path).take(budget) {
            budget -= 1;
            if !is_folder(&m) {
                stripes.add(kind_of(&e.file_name().to_string_lossy()), m.file_size() + 4096);
            }
        }
    }
    stripes.finish(12)
}
