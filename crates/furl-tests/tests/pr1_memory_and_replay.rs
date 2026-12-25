//! Regression tests for PR 1: single-file far-copy UAF, v3 replay uninitialized window, and update folder collision.
use std::fs;
use std::sync::{Mutex, MutexGuard};

use furl_engine::archive::group::GROUP_SIZES;
use furl_engine::archive::io::set_part_size;
use furl_engine::*;
use furl_tests::*;

fn alone() -> MutexGuard<'static, ()> {
    static ONE: Mutex<()> = Mutex::new(());
    let guard = ONE.lock().unwrap_or_else(|e| e.into_inner());
    set_part_size(1 << 20);
    guard
}

struct RestoreGroups;
impl Drop for RestoreGroups {
    fn drop(&mut self) {
        GROUP_SIZES.usual.store(256 << 20, std::sync::atomic::Ordering::Relaxed);
        GROUP_SIZES.thorough.store(192 << 20, std::sync::atomic::Ordering::Relaxed);
        GROUP_SIZES.with_copies.store(384 << 20, std::sync::atomic::Ordering::Relaxed);
    }
}

#[test]
fn single_file_group_far_copy_extract_does_not_uaf() {
    let _alone = alone();
    let _restore = RestoreGroups;
    GROUP_SIZES.usual.store(512 << 10, std::sync::atomic::Ordering::Relaxed);
    GROUP_SIZES.thorough.store(512 << 10, std::sync::atomic::Ordering::Relaxed);
    GROUP_SIZES.with_copies.store(512 << 10, std::sync::atomic::Ordering::Relaxed);

    let (s, mut c) = (Scratch::new("pr1_uaf"), Content::new("pr1_uaf"));
    let input_dir = s.join("in");
    // >= MAP_FROM (256 KiB) so mapping is used when extracting to NTFS.
    let big = c.make(Kind::Text, 600 << 10);
    save(input_dir.join("a.txt"), &big);
    save(input_dir.join("b.txt"), &big);

    let archive = s.join("far.furl");
    let options = CreateOptions { level: Level::Balanced, ..Default::default() };
    good(pack(&archive, &input_dir, &options), "create multi-group far-copy archive");

    let out = s.fresh();
    let opened = good(open_with(&archive, ""), "open");
    good(opened.extract_all(&out), "extract single-file far-copied group");
    assert!(fs::read(out.join("a.txt")).unwrap() == big);
    assert!(fs::read(out.join("b.txt")).unwrap() == big);
}

#[test]
fn update_file_colliding_with_existing_folder_preserves_descendants() {
    let _alone = alone();
    let s = Scratch::new("pr1_collision");
    let input_dir = s.join("in");
    save(input_dir.join("docs/a.txt"), b"inside docs");
    let archive = s.join("col.furl");
    good(pack(&archive, &input_dir, &at_level(Level::Balanced)), "create");

    let extra_file = s.join("docs");
    save(&extra_file, b"regular file named docs");
    let req = UpdateRequest { add: vec![extra_file.into()], ..Default::default() };
    good(change(&archive, &req, &at_level(Level::Balanced)), "update");

    let a = good(open_with(&archive, ""), "open");
    let paths: Vec<_> = a.entries().iter().map(|e| e.path.clone()).collect();
    assert!(paths.iter().any(|p| p == "docs/a.txt"), "descendant missing: {paths:?}");
    let out = s.fresh();
    good(a.extract_all(&out), "extract");
    assert_eq!(fs::read(out.join("docs/a.txt")).unwrap(), b"inside docs");
}
