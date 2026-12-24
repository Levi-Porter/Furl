//! Names of files: for the system, for people and in archives.
use core::ptr::null;
use std::ffi::OsStr;
use std::os::windows::ffi::OsStrExt;
use std::path::Path;

use windows_sys::Win32::Globalization::{LCMAP_LOWERCASE, LCMapStringEx};

use crate::base::heap::{self, Roomy};

const BACKSLASH: u16 = b'\\' as u16;

/// For functions of Windows: UTF-16 with a zero at the end.
pub fn wide(s: impl AsRef<OsStr>) -> Vec<u16> {
    heap::gather(s.as_ref().encode_wide().chain([0]))
}

/// Absolute path for functions of Windows, with the prefix that lifts the 260 character limit if it needs that.
pub fn native(path: &Path) -> Vec<u16> {
    let absolute = if path.is_absolute() { None } else { std::path::absolute(path).ok() };
    let mut s = wide(absolute.as_deref().unwrap_or(path));
    for c in &mut s {
        if *c == u16::from(b'/') {
            *c = BACKSLASH;
        }
    }
    let begins = |x: &[u16], with: &str| x.iter().copied().zip(with.encode_utf16()).filter(|(a, b)| a == b).count();
    if begins(&s, r"\\?\") == 4 || begins(&s, r"\\.\") == 4 {
        return s;
    }
    let dots = |s: &[u16]| {
        let is = |a: &[u16], b: &str| a.iter().copied().eq(b.encode_utf16());
        s.windows(3).any(|x| is(x, r"\..") || is(x, r"\.\"))
    };
    if s.len() <= 240 && !dots(&s) {
        return s;
    }
    s.pop();
    let network = begins(&s, r"\\") == 2;
    let mut out: Vec<u16> = if network { r"\\?\UNC\" } else { r"\\?\" }.encode_utf16().collect();
    // the drive, or the server and what it shares
    let fixed = if network { 2 } else { 1 };
    let mut parts: Vec<&[u16]> = Vec::new();
    for (i, part) in s[if network { 2 } else { 0 }..].split(|&c| c == BACKSLASH).enumerate() {
        let is = |x: &str| part.iter().copied().eq(x.encode_utf16());
        if i < fixed {
            parts.add(part);
        } else if is("..") {
            if parts.len() > fixed {
                parts.pop();
            }
        } else if !part.is_empty() && !is(".") {
            parts.add(part);
        }
    }
    for (i, part) in parts.iter().enumerate() {
        if i != 0 {
            out.add(BACKSLASH);
        }
        out.add_all(part);
    }
    if parts.len() <= fixed {
        out.add(BACKSLASH);
    }
    out.add(0);
    out
}

/// In lower case, the same for everyone, whatever their language.
pub fn lower_wide(s: &mut Vec<u16>) {
    let mut plain = true;
    for c in s.iter_mut() {
        if (u16::from(b'A')..=u16::from(b'Z')).contains(c) {
            *c += 32;
        }
        plain &= *c < 128;
    }
    if plain {
        return;
    }
    let (from, n) = (s.clone(), s.len() as i32);
    const INVARIANT: [u16; 1] = [0]; // LOCALE_NAME_INVARIANT
    let (locale, to) = (INVARIANT.as_ptr(), s.as_mut_ptr());
    // every letter becomes one letter
    unsafe { LCMapStringEx(locale, LCMAP_LOWERCASE, from.as_ptr(), n, to, n, null(), null(), 0) };
}
pub fn lower(s: &str) -> String {
    if s.is_ascii() {
        return s.to_ascii_lowercase();
    }
    let mut wide: Vec<u16> = s.encode_utf16().collect();
    lower_wide(&mut wide);
    String::from_utf16_lossy(&wide)
}

/// Another name for a file when somebody has this one already: "folder/name (2).txt".
pub fn numbered(path: &str, number: u32) -> String {
    let name = path.rfind(['/', '\\']).map_or(0, |i| i + 1);
    let end = path.rfind('.').filter(|&dot| dot > name).unwrap_or(path.len());
    format!("{} ({number}){}", &path[..end], &path[end..])
}

/// `*` stands for anything, `?` for one letter; case does not matter.
pub fn wildcard_match(pattern: &str, name: &str) -> bool {
    let (pattern, name): (Vec<char>, Vec<char>) = (pattern.chars().collect(), name.chars().collect());
    let same = |a: char, b: char| a == b || a.to_lowercase().eq(b.to_lowercase());
    let (mut p, mut n, mut star, mut mark) = (0, 0, None, 0);
    while n < name.len() {
        if p < pattern.len() && (pattern[p] == '?' || (pattern[p] != '*' && same(pattern[p], name[n]))) {
            p += 1;
            n += 1;
        } else if p < pattern.len() && pattern[p] == '*' {
            star = Some(p);
            p += 1;
            mark = n;
        } else if let Some(star) = star {
            p = star + 1;
            mark += 1;
            n = mark;
        } else {
            return false;
        }
    }
    pattern[p..].iter().all(|&c| c == '*')
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn names_for_the_system() {
        let check = |path: &str, expected: &str| {
            let s = native(Path::new(path));
            assert_eq!(String::from_utf16_lossy(&s), format!("{expected}\0"), "{path}");
        };
        let long = "x".repeat(300);
        check("C:/a/b.txt", r"C:\a\b.txt");
        check(r"C:\a\..\b\.\c", r"\\?\C:\b\c");
        check(r"C:\a\..", r"\\?\C:\");
        check(r"C:\..\..\a", r"\\?\C:\a");
        check(&format!("C:/{long}/"), &format!(r"\\?\C:\{long}"));
        check(&format!(r"\\server\share\{long}\.\b"), &format!(r"\\?\UNC\server\share\{long}\b"));
        check(r"\\server\share\..\b", r"\\?\UNC\server\share\b");
        check(r"\\?\C:\a\..\b", r"\\?\C:\a\..\b");
        assert!(native(Path::new("a")).len() > 3);
    }

    #[test]
    fn letters() {
        assert_eq!(lower("ÄB/ß İ"), "äb/ß i\u{307}".replace("i\u{307}", &lower("İ")));
        assert_eq!(lower("ÄΣ"), "äσ");
        assert_eq!(numbered("a/b.c/d", 2), "a/b.c/d (2)");
        assert_eq!(numbered("a/b.txt", 3), "a/b (3).txt");
        assert_eq!(numbered("a/.txt", 3), "a/.txt (3)");
    }

    #[test]
    fn patterns() {
        for (pattern, name, fits) in [
            ("*.tmp", "a.TMP", true),
            ("*.tmp", "a.tmp.b", false),
            ("a?c", "abc", true),
            ("a?c", "ac", false),
            ("*", "", true),
            ("", "a", false),
            ("*a*b*", "xxaybz", true),
            ("ü*", "Übung", true),
            ("~$*", "~$a.docx", true),
            ("*b", "abab", true),
        ] {
            assert_eq!(wildcard_match(pattern, name), fits, "{pattern} {name}");
        }
    }
}
