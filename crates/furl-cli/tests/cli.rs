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

/// The real `Furl.sfx`, if it lies beside the program: `build.ps1` and the tests on GitHub put it there.
#[test]
fn archives_that_unpack_themselves() {
    let module = Path::new(env!("CARGO_BIN_EXE_furl")).with_file_name("Furl.sfx");
    if !module.exists() {
        return println!("There is no {}", module.display());
    }
    let s = Scratch::new("cli-self");
    save(s.join("in/one.txt"), "one");
    save(s.join("in/deep/zwei Käfer 🐞.txt"), "two");
    save(s.join("more.txt"), "more");
    let run = |args: &[&str]| furl(s.path(), args);
    let start = |name: &str, args: &[&str]| {
        let mut program = Command::new(s.join(name)).args(args).current_dir(s.path()).spawn().unwrap();
        for _ in 0..1200 {
            if let Some(done) = program.try_wait().unwrap() {
                return done.code().unwrap();
            }
            std::thread::sleep(std::time::Duration::from_millis(50));
        }
        _ = program.kill(); // perhaps it shows a message, which nobody will close
        panic!("{name} {args:?} does not come to an end");
    };
    assert_eq!(run(&["a", "a.furl.exe", "in", "more.txt", "-c", "Hello"]).0, 0);
    assert_eq!(run(&["a", "-sfx", "b.furl", "in", "--open", "in\\ONE.txt", "-p", "secret"]).0, 0);
    assert!(s.join("b.furl.exe").exists() && !s.join("b.furl").exists());
    // a whole name that somebody has typed stays, others get the usual end
    assert_eq!(run(&["a", "-sfx", "c", "in", "-q"]).0 + run(&["a", "-sfx", "My setup.EXE", "in", "-q"]).0, 0);
    assert!(s.join("c.furl.exe").exists() && s.join("My setup.EXE").exists());
    assert_eq!(start("My setup.EXE", &["-s", "-o", "mine"]), 0);
    let about = run(&["i", "a.furl.exe"]).1;
    assert!(about.contains("Furl, self-extracting") && about.contains("Hello"), "{about}");
    let about = run(&["i", "b.furl.exe", "-p", "secret"]).1;
    assert!(about.contains("in/one.txt when it has unpacked itself"), "{about}");
    assert_eq!(run(&["t", "a.furl.exe"]).0, 0);

    // several things get a folder of their own, a single one brings its own along
    assert_eq!(start("a.furl.exe", &["-s"]), 0);
    let names = |folder: &str| files_in(&s.join(folder)).into_keys().collect::<Vec<_>>();
    assert_eq!(names("a"), ["in/deep/zwei Käfer 🐞.txt", "in/one.txt", "more.txt"]);
    assert_eq!(start("a.furl.exe", &["/s", "-omore.txt\\below"]), 1, "where no folder can be");
    assert_eq!(start("a.furl.exe", &["-odd", "-s", "-what"]), 2, "a switch that does not exist");
    assert_eq!(start("b.furl.exe", &["-s", "-o", "to"]), 3, "no password");
    assert_eq!(start("b.furl.exe", &["-s", "-o", "to", "-pwrong"]), 3, "a wrong one");
    assert!(!s.join("to").exists());
    assert_eq!(start("b.furl.exe", &["-s", "-d", "to here", "-p", "secret"]), 0);
    assert_eq!(names("to here"), ["in/deep/zwei Käfer 🐞.txt", "in/one.txt"]);

    // it is still a program when something has changed, and does not pass over damage
    assert_eq!(run(&["d", "a.furl.exe", "in/one.txt"]).0, 0);
    assert_eq!(start("a.furl.exe", &["-s", "-o", "again"]), 0);
    assert_eq!(names("again"), ["in/deep/zwei Käfer 🐞.txt", "more.txt"]);
    let mut bytes = furl_tests::load(s.join("a.furl.exe"));
    let at = std::fs::metadata(&module).unwrap().len() as usize + 70;
    bytes[at] ^= 1;
    save(s.join("bad.furl.exe"), bytes);
    assert_eq!(start("bad.furl.exe", &["-s", "-o", "bad"]), 1);
    // what is no archive that unpacks itself does not become one
    std::fs::copy(&module, s.join("plain.exe")).unwrap();
    assert_eq!(run(&["a", "plain.exe", "more.txt"]).0, 1);
    assert_eq!(furl_tests::load(s.join("plain.exe")), furl_tests::load(&module));
    assert_eq!(run(&["a", "x.furl", "in", "--open", "in/one.txt"]).0, 2);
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
