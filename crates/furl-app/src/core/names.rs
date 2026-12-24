//! Comparing and searching file names the way people expect: "file2" before "file10", case and accents ignored. Fast enough
//! for a million names; safe to call from any thread.
use std::cmp::Ordering;
use std::ops::Range;
use std::sync::OnceLock;

use furl_engine::extension_length;
use windows::Win32::Foundation::LPARAM;
use windows::Win32::Globalization::*;

const UNITS: usize = 0x10000;
/// One look into a table per character instead of a call into the system for each comparison.
fn table() -> &'static [u16; UNITS] {
    static TABLE: OnceLock<Box<[u16; UNITS]>> = OnceLock::new();
    TABLE.get_or_init(|| {
        let mut table: Vec<u16> = (0..=0xffff).collect();
        for part in [1..0xD800, 0xE000..UNITS] {
            let plain = table[part.clone()].to_vec();
            let to = Some(&mut table[part]);
            let zero = LPARAM(0);
            unsafe { LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, &plain, to, None, None, zero) };
        }
        // Letters with accents in the Latin, Greek and Cyrillic blocks lose them.
        for i in (0xC0..0x530).chain(0x1E00..0x2000) {
            let mut parts = [0; 8];
            let n = unsafe { FoldStringW(MAP_COMPOSITE, &[table[i]], Some(&mut parts)) };
            if n > 1 && (0x300..0x370).contains(&parts[1]) {
                table[i] = parts[0];
            }
        }
        table.into_boxed_slice().try_into().unwrap()
    })
}
/// Lower case without accents.
pub fn fold(c: char) -> char {
    let c = u32::from(c);
    // what comes out of the table for a letter is one again
    char::from_u32(table().get(c as usize).map_or(c, |&c| c.into())).unwrap_or(char::REPLACEMENT_CHARACTER)
}

/// Compares runs of digits at the start of both as numbers of any length, and returns what follows them.
fn compare_numbers<'a>(a: &'a str, b: &'a str) -> (Ordering, &'a str, &'a str) {
    let split = |s: &'a str| s.split_at(s.find(|c: char| !c.is_ascii_digit()).unwrap_or(s.len()));
    let ((x, a), (y, b)) = (split(a), split(b));
    let (x, y) = (x.trim_start_matches('0'), y.trim_start_matches('0'));
    // the longer one is larger
    (x.len().cmp(&y.len()).then_with(|| x.cmp(y)), a, b)
}
pub fn compare_names(a: &str, b: &str) -> Ordering {
    let (mut x, mut y) = (a, b);
    while let (Some(p), Some(q)) = (x.chars().next(), y.chars().next()) {
        if p.is_ascii_digit() && q.is_ascii_digit() {
            let order;
            (order, x, y) = compare_numbers(x, y);
            if order.is_ne() {
                return order;
            }
            continue;
        }
        let order = fold(p).cmp(&fold(q));
        if order.is_ne() {
            return order;
        }
        (x, y) = (&x[p.len_utf8()..], &y[q.len_utf8()..]);
    }
    // the same but for case or accents: any fixed order will do
    x.is_empty().cmp(&y.is_empty()).reverse().then_with(|| a.cmp(b))
}
/// Leading characters packed into one integer, so most comparisons in a big sort never touch the strings. Equal keys say
/// nothing; different keys order the same way `compare_names()` does.
pub fn name_key(name: &str) -> u64 {
    let (mut key, mut left) = (0u64, 4);
    for c in name.chars() {
        if left == 0 {
            break;
        }
        let folded = u32::from(fold(c));
        // What follows a digit compares as a number, which a prefix cannot express, and some letters are too large. All of
        // these sort alike here.
        let vague = c.is_ascii_digit() || folded >= 0xffff;
        key = key << 16 | u64::from(if c.is_ascii_digit() { u32::from('0') } else { folded.min(0xffff) });
        left -= 1;
        if vague {
            break;
        }
    }
    if left == 4 { 0 } else { key << (16 * left) }
}

/// The name as it is safe to show. Invisible characters that turn the writing direction around can make "gpj.exe" read as
/// "exe.jpg"; they and control characters are shown as a mark instead.
pub fn visible_name(name: &str) -> String {
    let bad = |c: char| {
        matches!(c, '\u{202A}'..='\u{202E}' | '\u{2066}'..='\u{2069}' | '\u{200E}' | '\u{200F}' | '\u{7F}') || c < ' '
    };
    name.chars().map(|c| if bad(c) { char::REPLACEMENT_CHARACTER } else { c }).collect()
}

/// The name of an archive without what tells that it is one: "a.tar.gz" and "a.furl.exe" become "a". Any other name loses what follows its
/// last dot.
pub fn bare_name(file: &str) -> &str {
    match extension_length(file) {
        0 => &file[..file.rfind('.').filter(|&dot| dot != 0).unwrap_or(file.len())],
        n => &file[..file.len() - n],
    }
}
/// What the folder for the contents of an archive is called. It goes beside the archive, so it cannot have the same name.
pub fn folder_name(file: &str) -> String {
    // Windows takes dots and spaces off the end of a name without saying so.
    match bare_name(file).trim_end_matches(['.', ' ']) {
        "" => "Archive".into(),
        name if name == file => format!("{name} files"),
        name => name.into(),
    }
}

/// Where the folded word occurs in the text.
fn find_folded(text: &str, word: &[char]) -> Option<Range<usize>> {
    let mut rest = text;
    loop {
        let mut chars = rest.chars();
        if word.iter().all(|&w| chars.next().is_some_and(|c| fold(c) == w)) {
            return Some(text.len() - rest.len()..text.len() - chars.as_str().len());
        }
        rest = &rest[rest.chars().next()?.len_utf8()..];
    }
}
fn wildcard_match(text: &str, pattern: &[char]) -> bool {
    let text: Vec<char> = text.chars().map(fold).collect();
    let (mut t, mut p, mut star, mut resume) = (0, 0, None, 0);
    while t < text.len() {
        if p < pattern.len() && pattern[p] != '*' && (pattern[p] == '?' || pattern[p] == text[t]) {
            t += 1;
            p += 1;
        } else if p < pattern.len() && pattern[p] == '*' {
            star = Some(p);
            p += 1;
            resume = t;
        } else if let Some(star) = star {
            p = star + 1;
            resume += 1;
            t = resume;
        } else {
            return false;
        }
    }
    pattern[p..].iter().all(|&c| c == '*')
}

#[derive(Clone, PartialEq, Eq, Debug)]
struct Word {
    /// Folded.
    text: Vec<char>,
    wildcard: bool,
    path: bool,
}
/// What was typed into the search field. Several words must all match; * and ? are wildcards for the whole name; a slash
/// makes a word match against the path instead of the name.
#[derive(Clone, PartialEq, Eq, Debug, Default)]
pub struct Query(Vec<Word>);
impl Query {
    pub fn new(text: &str) -> Self {
        let mut words = Vec::new();
        let mut rest = text.trim_start_matches(' ');
        while !rest.is_empty() {
            // Quotes keep words with spaces together.
            let (from, end) = if rest.starts_with('"') { (1, '"') } else { (0, ' ') };
            let (word, after) = rest[from..].split_once(end).unwrap_or((&rest[from..], ""));
            let text: Vec<char> = word.chars().map(|c| if c == '\\' { '/' } else { fold(c) }).collect();
            if !text.is_empty() {
                let (wildcard, path) = (text.iter().any(|c| matches!(c, '*' | '?')), text.contains(&'/'));
                words.push(Word { text, wildcard, path });
            }
            rest = after.trim_start_matches(' ');
        }
        Self(words)
    }
    pub fn is_empty(&self) -> bool {
        self.0.is_empty()
    }
    pub fn matches(&self, path: &str, name_at: usize) -> bool {
        self.0.iter().all(|word| {
            let text = if word.path { path } else { &path[name_at..] };
            if word.wildcard { wildcard_match(text, &word.text) } else { find_folded(text, &word.text).is_some() }
        })
    }
    /// Where the first plain word occurs in a name, to show that.
    pub fn highlight(&self, name: &str) -> Option<Range<usize>> {
        self.0.iter().filter(|w| !w.wildcard && !w.path).find_map(|w| find_folded(name, &w.text))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn order_of_names() {
        let sorted = [
            "",
            "a",
            "A1",
            "a01x",
            "a2",
            "a10",
            "a10b",
            "ab",
            "B",
            "é1",
            "e2",
            "file 9.txt",
            "file 10.txt",
            "z",
            "Ω",
            "日本",
            "\u{1F600}",
        ];
        for (i, a) in sorted.iter().enumerate() {
            for (k, b) in sorted.iter().enumerate() {
                assert_eq!(compare_names(a, b), i.cmp(&k), "{a} {b}");
                let (x, y) = (name_key(a), name_key(b));
                assert!(x == y || x.cmp(&y) == i.cmp(&k), "keys of {a} {b}: {x:x} {y:x}");
            }
        }
        assert_eq!(compare_names("File", "file"), "File".cmp("file"));
        assert_eq!((fold('É'), fold('ß'), fold('Я')), ('e', 'ß', 'я'));
    }

    /// Whatever the names are, the order is one: nothing goes round in circles, and the quick keys agree with it.
    #[test]
    fn a_proper_order() {
        let mut seed = 1u32;
        let mut random = move |n: usize| {
            seed = seed.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
            (seed >> 8) as usize % n
        };
        const LETTERS: [char; 12] = ['a', 'A', 'b', '0', '1', '2', '9', '_', 'é', '.', 'Z', 'z'];
        let names: Vec<String> =
            (0..300).map(|_| (0..random(7)).map(|_| LETTERS[random(LETTERS.len())]).collect()).collect();
        for a in &names {
            for b in &names {
                let order = compare_names(a, b);
                assert_eq!(order, compare_names(b, a).reverse(), "{a} {b}");
                assert_eq!(order.is_eq(), a == b, "{a} {b}");
                let (x, y) = (name_key(a), name_key(b));
                assert!(x == y || x.cmp(&y) == order, "keys of {a} {b}");
            }
        }
        for _ in 0..100_000 {
            let [a, b, c] = [0; 3].map(|_| &names[random(names.len())]);
            if compare_names(a, b).is_lt() && compare_names(b, c).is_lt() {
                assert!(compare_names(a, c).is_lt(), "{a} {b} {c}");
            }
        }
    }

    #[test]
    fn names_to_show() {
        assert_eq!(visible_name("a\u{202E}gpj.exe\n"), "a\u{fffd}gpj.exe\u{fffd}");
        for (file, bare, folder) in [
            ("a.tar.gz", "a", "a"),
            ("b.furl", "b", "b"),
            ("c.txt", "c", "c"),
            ("noend", "noend", "noend files"),
            (".hidden", ".hidden", ".hidden files"),
            ("dots...zip", "dots..", "dots"),
            ("... .zip", "... ", "Archive"),
        ] {
            assert_eq!((bare_name(file), folder_name(file).as_str()), (bare, folder), "{file}");
        }
    }

    #[test]
    fn searching() {
        let matches = |query: &str, path: &str| Query::new(query).matches(path, path.rfind('/').map_or(0, |i| i + 1));
        for (query, path, expected) in [
            ("read", "docs/README.md", true),
            ("docs", "docs/README.md", false),
            ("docs/", "docs/README.md", true),
            ("docs\\re", "docs/README.md", true),
            ("cafe", "Café.txt", true),
            ("me read", "docs/README.md", true),
            ("me reads", "docs/README.md", false),
            ("*.md", "docs/README.md", true),
            ("*.m", "docs/README.md", false),
            ("r?ad*", "docs/README.md", true),
            ("\"a b\"", "x a b.txt", true),
            ("\"a b\"", "a x b.txt", false),
            ("", "anything", true),
            ("ы", "ВЫХОД", true),
        ] {
            assert_eq!(matches(query, path), expected, "{query} {path}");
        }
        assert_eq!(Query::new("*x zwei").highlight("Eins Zwei"), Some(5..9));
        assert_eq!(Query::new("é").highlight("xÉy"), Some(1..3));
        assert_eq!(Query::new("a/b").highlight("a/b"), None);
        assert!(Query::new("  \"\" ").is_empty());
    }
}
