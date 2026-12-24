//! The command line tool as a real program: its exit codes, what it writes where, and what only shows in a program with a
//! manifest of its own.
use std::ffi::OsStr;
use std::path::Path;
use std::process::Command;

use furl_engine::archive::other::crc32;
use furl_tests::handmade::{Member, member, zip};
use furl_tests::{Scratch, files_in, in_old_letters, make, save};

/// Exit code, output, complaints.
fn furl(folder: &Path, args: &[impl AsRef<OsStr>]) -> (i32, String, String) {
    let mut program = Command::new(env!("CARGO_BIN_EXE_furl"));
    let done = program.args(args).current_dir(folder).output().unwrap();
    let text = |b: Vec<u8>| String::from_utf8(b).expect("what goes to a file is UTF-8");
    (done.status.code().unwrap(), text(done.stdout), text(done.stderr))
}

#[test]
fn everyday_use() {
    let s = Scratch::new("cli");
    save(s.join("in/one.txt"), "one");
    save(s.join("in/deep/zwei Käfer 🐞.txt"), "two");
    save(s.join("more.txt"), "more");
    for name in ["a.furl", "a.zip", "a.7z", "a.tar.gz"] {
        if name == "a.7z" && !furl_tests::with_7zip() {
            continue;
        }
        let run = |args: &[&str]| furl(s.path(), args);
        assert_eq!(run(&["a", name, "in"]).0, 0, "{name}: create");
        assert_eq!(run(&["a", name, "more.txt", "-q"]), (0, String::new(), String::new()), "{name}: add");
        let (code, list, _) = run(&["l", name]);
        assert_eq!(code, 0, "{name}: list");
        for there in ["in/one.txt", "in/deep/zwei Käfer 🐞.txt", "more.txt", "3 files"] {
            assert!(list.contains(there), "{name} does not list {there}: {list}");
        }
        assert_eq!(run(&["t", name]).0, 0, "{name}: test");
        assert_eq!(run(&["d", name, "in/one.txt"]).0, 0, "{name}: delete");
        assert_eq!(run(&["x", name, "-o", "out", "-y"]).0, 0, "{name}: extract");
        let there = files_in(&s.join("out"));
        let names: Vec<&str> = there.keys().map(|k| &k[..]).collect();
        assert_eq!(names, ["in/deep/zwei Käfer 🐞.txt", "more.txt"], "{name}");
        furl_tests::remove_all(&s.join("out")).unwrap();
    }
}

#[test]
fn exit_codes() {
    let s = Scratch::new("cli-codes");
    let run = |args: &[&str]| furl(s.path(), args);
    let version = run(&["--version"]);
    assert_eq!((version.0, version.2.is_empty()), (0, true));
    assert!(version.1.contains(env!("CARGO_PKG_VERSION")), "{}", version.1);
    let help = run(&["--help"]);
    assert!(help.0 == 0 && help.1.contains("furl x <archive>"));
    assert_eq!(help.1.matches('\n').count(), help.1.matches("\r\n").count(), "lines end as Windows expects it");
    assert_eq!(run(&["fold", "a.furl"]).0, 2, "a command that does not exist");
    assert_eq!(run(&["a", "a.furl", "--wrong"]).0, 2, "an option that does not exist");
    let (code, out, complaint) = run(&["t", "missing.furl"]);
    assert!(code == 1 && out.is_empty() && complaint.contains("missing.furl"), "{code}, {out}, {complaint}");
    save(s.join("bad.furl"), "this is no archive");
    assert_eq!(run(&["t", "bad.furl"]).0, 1);
    assert_eq!(run(&["a", "a.furl", "missing.txt"]).0, 1);
}

/// Old programs wrote names in the letters of the command line, and passwords in those of Windows. Neither the manifest nor
/// anything else in the program may change what these are.
#[test]
fn archives_of_old_programs() {
    let s = Scratch::new("cli-old");
    let name = b"\x84\x94\x81.txt"; // äöü.txt in most of Europe and in America
    save(s.join("old.zip"), zip(&[Member { flags: 0, ..member(name, "x") }]));
    let (code, list, _) = furl(s.path(), &["l", "old.zip"]);
    assert!(code == 0 && list.contains(&in_old_letters(name)), "{list}");
    assert_eq!(crc32(0, b"x"), 0x8cdc_1683);

    save(s.join("in.txt"), "secret");
    let password = "Straße";
    let options = furl_engine::CreateOptions { password: password.into(), ..Default::default() };
    make(s.join("locked.zip"), &[s.join("in.txt").into()], &options).unwrap();
    assert_eq!(furl(s.path(), &["t", "locked.zip", "-p", password]).0, 0, "a password with a letter beyond ASCII");
    assert_eq!(furl(s.path(), &["t", "locked.zip", "-p", "Strasse"]).0, 1, "a wrong password");
}
