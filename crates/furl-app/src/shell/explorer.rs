//! Furl in Explorer: opening archives and the right-click entries.
//!
//! Everything here lies below `Software\Classes`: of the whole PC for a copy that the installer has put into Program Files
//! (which only administrators may change, so that Windows asks), of the user for any other. Nothing is written unless somebody
//! wants it, and taking it back removes exactly what is ours.
use std::path::Path;

use furl_engine::{ARCHIVE_EXTENSIONS, EXTENSION};
use windows::Win32::Foundation::ERROR_SUCCESS;
use windows::Win32::System::Registry::*;
use windows::Win32::UI::Shell::{SHCNE_ASSOCCHANGED, SHCNF_IDLIST, SHChangeNotify};
use windows::core::HSTRING;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Part {
    /// .furl files open with Furl.
    OpenFiles,
    /// Right-click entries for packing anything and for .furl files.
    Menu,
    /// "Open with" offers Furl for archives of other kinds; what opens them stays as it is.
    OpenOthers,
    /// Right-click entries for extracting those.
    MenuOthers,
}

/// How the three switches in the settings stand.
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct ExplorerWish {
    pub open: bool,
    pub menu: bool,
    /// Also for archives of other kinds.
    pub others: bool,
}
impl ExplorerWish {
    /// For the command line: "open,menu,others"
    pub fn text(self) -> String {
        let names = [("open", self.open), ("menu", self.menu), ("others", self.others)];
        names.iter().filter(|n| n.1).map(|n| n.0).collect::<Vec<_>>().join(",")
    }
    pub fn from_text(text: &str) -> Self {
        let has = |name| text.split(',').any(|part| part.trim() == name);
        Self { open: has("open"), menu: has("menu"), others: has("others") }
    }
    fn parts(self) -> [(Part, bool); 4] {
        [
            (Part::OpenFiles, self.open),
            (Part::Menu, self.menu),
            (Part::OpenOthers, self.open && self.others),
            (Part::MenuOthers, self.menu && self.others),
        ]
    }
}

/// One string value; `key` is relative to `Software\Classes`, an empty `name` is the key's default value.
#[derive(Clone, PartialEq, Eq, Debug, Default)]
pub struct RegistryValue {
    pub key: String,
    pub name: String,
    pub data: String,
}
impl RegistryValue {
    /// Nobody else has a key with a name like that.
    fn is_ours(&self) -> bool {
        self.key.split('\\').any(|part| part.starts_with("Furl."))
    }
}

/// The registry as these functions need it, so that tests can use a pretend one.
pub trait RegistryStore {
    fn exists(&self, key: &str) -> bool;
    fn read(&self, key: &str, name: &str) -> Option<String>;
    fn write(&mut self, value: &RegistryValue) -> bool;
    fn erase(&mut self, key: &str, name: &str);
    /// Deletes the key if nothing is left in it.
    fn prune(&mut self, key: &str);
}
/// The real one.
pub struct Classes(HKEY);
impl Classes {
    pub fn of_user() -> Self {
        Self(HKEY_CURRENT_USER)
    }
    pub fn of_everybody() -> Self {
        Self(HKEY_LOCAL_MACHINE)
    }
    fn full(key: &str) -> HSTRING {
        HSTRING::from(format!("Software\\Classes\\{key}"))
    }
    fn open(&self, key: &str) -> Option<HKEY> {
        let mut handle = HKEY::default();
        let opened = unsafe { RegOpenKeyExW(self.0, &Self::full(key), None, KEY_READ, &mut handle) };
        (opened == ERROR_SUCCESS).then_some(handle)
    }
}
impl RegistryStore for Classes {
    fn exists(&self, key: &str) -> bool {
        let handle = self.open(key);
        if let Some(handle) = handle {
            _ = unsafe { RegCloseKey(handle) };
        }
        handle.is_some()
    }
    fn read(&self, key: &str, name: &str) -> Option<String> {
        super::platform::registry_text(self.0, &Self::full(key), name)
    }
    fn write(&mut self, v: &RegistryValue) -> bool {
        let data: Vec<u16> = v.data.encode_utf16().chain([0]).collect();
        let (key, name, size) = (Self::full(&v.key), HSTRING::from(&v.name), data.len() as u32 * 2);
        unsafe { RegSetKeyValueW(self.0, &key, &name, REG_SZ.0, Some(data.as_ptr().cast()), size) == ERROR_SUCCESS }
    }
    fn erase(&mut self, key: &str, name: &str) {
        _ = unsafe { RegDeleteKeyValueW(self.0, &Self::full(key), &HSTRING::from(name)) };
    }
    fn prune(&mut self, key: &str) {
        let Some(handle) = self.open(key) else { return };
        let (mut keys, mut values) = (1, 1);
        unsafe {
            let (some, more) = (Some(&raw mut keys), Some(&raw mut values));
            _ = RegQueryInfoKeyW(handle, None, None, None, some, None, None, more, None, None, None, None);
            _ = RegCloseKey(handle);
            if keys == 0 && values == 0 {
                _ = RegDeleteKeyExW(self.0, &Self::full(key), 0, None);
            }
        }
    }
}

// The names under which Windows knows .furl files, and archives of other kinds that are opened with Furl.
const PROGRAM: &str = "Furl.Archive";
const OTHER_PROGRAM: &str = "Furl.OtherArchive";

/// Of all archives but Furl's own. Windows only looks at what follows the last dot.
fn other_extensions() -> impl Iterator<Item = &'static str> {
    ARCHIVE_EXTENSIONS.iter().map(|e| e.0).filter(|&e| e != EXTENSION && e.rfind('.') == Some(0))
}

/// What a part writes for a program at `exe`.
pub fn values_of(part: Part, exe: &Path) -> Vec<RegistryValue> {
    let exe = exe.display();
    let mut out: Vec<RegistryValue> = Vec::new();
    let mut put = |key: &str, name: &str, data: &str| {
        out.push(RegistryValue { key: key.into(), name: name.into(), data: data.into() });
    };
    let verb = |put: &mut dyn FnMut(&str, &str, &str), key: &str, text: &str, argument: &str, many: bool| {
        put(key, "MUIVerb", text);
        put(key, "Icon", &format!("\"{exe}\",0"));
        if many {
            // All selected files at once; each arrives in its own process, which hands it to the first one.
            put(key, "MultiSelectModel", "Player");
        }
        put(&format!("{key}\\command"), "", &format!("\"{exe}\" {argument} \"%1\""));
    };
    let program = |put: &mut dyn FnMut(&str, &str, &str), id: &str, kind: &str| {
        put(id, "", kind);
        put(&format!("{id}\\DefaultIcon"), "", &format!("\"{exe}\",-2"));
        put(&format!("{id}\\shell\\open\\command"), "", &format!("\"{exe}\" \"%1\""));
    };
    // Attached to the extension, so they show up whichever program opens these files.
    let shell_of = |extension: &str| format!("SystemFileAssociations\\{extension}\\shell\\");
    let extract = |put: &mut dyn FnMut(&str, &str, &str), extension: &str| {
        let shell = shell_of(extension);
        verb(put, &format!("{shell}Furl.Extract1Here"), "Unfurl here", "--extract-here", false);
        verb(put, &format!("{shell}Furl.Extract2To"), "Unfurl to...", "--extract", false);
    };
    match part {
        Part::OpenFiles => {
            program(&mut put, PROGRAM, "Furl archive");
            put(&format!("{EXTENSION}\\OpenWithProgids"), PROGRAM, "");
            put(EXTENSION, "", PROGRAM);
        }
        Part::Menu => {
            verb(&mut put, "*\\shell\\Furl.Create", "Furl into an archive", "--create", true);
            verb(&mut put, "Directory\\shell\\Furl.Create", "Furl into an archive", "--create", true);
            extract(&mut put, EXTENSION);
            let test = format!("{}Furl.Extract3Test", shell_of(EXTENSION));
            verb(&mut put, &test, "Test archive", "--test", false);
        }
        Part::OpenOthers => {
            program(&mut put, OTHER_PROGRAM, "Archive");
            for extension in other_extensions() {
                put(&format!("{extension}\\OpenWithProgids"), OTHER_PROGRAM, "");
            }
        }
        Part::MenuOthers => other_extensions().for_each(|extension| extract(&mut put, extension)),
    }
    out
}

/// A key and all those that it lies in, the innermost first.
fn levels(key: &str) -> impl Iterator<Item = &str> {
    std::iter::successors(Some(key), |key| key.rfind('\\').map(|i| &key[..i]))
}
/// False when Windows has refused; then nothing of it is there.
fn add(store: &mut dyn RegistryStore, values: &[RegistryValue]) -> bool {
    for v in values {
        // Someone else's value stays; ours would not come back out cleanly.
        let there = store.read(&v.key, &v.name);
        if there.is_some_and(|there| there != v.data) && !v.is_ours() {
            continue;
        }
        if !store.write(v) {
            remove(store, values);
            return false;
        }
    }
    true
}
/// Takes out what is still as we left it, then the keys that nothing else is in.
fn remove(store: &mut dyn RegistryStore, values: &[RegistryValue]) {
    for v in values {
        if store.read(&v.key, &v.name).as_ref() == Some(&v.data) {
            store.erase(&v.key, &v.name);
        }
    }
    for v in values.iter().rev() {
        levels(&v.key).for_each(|key| store.prune(key));
    }
}
/// Whether everything is there, but for what others have put in its place.
fn is_there(store: &dyn RegistryStore, values: &[RegistryValue]) -> bool {
    values.iter().all(|v| match store.read(&v.key, &v.name) {
        Some(there) => there == v.data || !v.is_ours(),
        None => false,
    })
}

/// What is switched on for a program at `exe`.
pub fn state(store: &dyn RegistryStore, exe: &Path) -> ExplorerWish {
    let on = |part| is_there(store, &values_of(part, exe));
    let (open, menu) = (on(Part::OpenFiles), on(Part::Menu));
    ExplorerWish { open, menu, others: (open && on(Part::OpenOthers)) || (menu && on(Part::MenuOthers)) }
}
/// Brings the registry to what is wished. False when Windows has refused a part of it; that part is off then.
pub fn apply(store: &mut dyn RegistryStore, wish: ExplorerWish, exe: &Path) -> bool {
    let parts = wish.parts();
    // The last ones first: they may use a key that an earlier one made, and that has to be empty to go.
    for (part, on) in parts.into_iter().rev() {
        if !on {
            remove(store, &values_of(part, exe));
        }
    }
    let mut all = true;
    for (part, on) in parts {
        let values = values_of(part, exe);
        if on && !is_there(store, &values) {
            all &= add(store, &values);
        }
    }
    all
}

/// What Furl 1.0 and 1.1 wrote down in their settings about what they had put into the registry of the user.
#[derive(Clone, PartialEq, Eq, Debug, Default)]
pub struct OldRecord {
    pub values: Vec<RegistryValue>,
    pub keys: Vec<String>,
}
impl OldRecord {
    pub fn is_empty(&self) -> bool {
        self.values.is_empty() && self.keys.is_empty()
    }
    pub fn take_back(&self, store: &mut dyn RegistryStore) {
        for v in &self.values {
            if store.read(&v.key, &v.name).as_ref() == Some(&v.data) {
                store.erase(&v.key, &v.name);
            }
        }
        self.keys.iter().rev().for_each(|key| store.prune(key));
    }
}

/// Takes back everything that is in the records of an old version. Returns what that was.
pub fn take_over(store: &mut dyn RegistryStore, records: &mut [OldRecord; 4]) -> ExplorerWish {
    let on = |i: usize| !records[i].is_empty();
    let wish = ExplorerWish { open: on(0), menu: on(1), others: on(2) || on(3) };
    for record in records.iter_mut().rev() {
        std::mem::take(record).take_back(store);
    }
    wish
}

/// Tells Explorer to look again.
pub fn notify() {
    unsafe { SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, None, None) };
}

/// Where archives are offered to be opened with Furl in the settings of Windows. Only there somebody can say that they always
/// should be. The installer writes what that needs.
pub fn default_apps_page() -> &'static str {
    "ms-settings:defaultapps?registeredAppMachine=Furl"
}

/// A registry in memory.
#[cfg(any(test, feature = "dev"))]
pub mod pretend {
    use std::collections::BTreeMap;

    use super::*;

    /// Keys with their values.
    #[derive(Clone, PartialEq, Eq, Debug, Default)]
    pub struct Pretend {
        pub keys: BTreeMap<String, BTreeMap<String, String>>,
        /// Writing fails from this many values on.
        pub refuse_after: Option<usize>,
    }
    impl Pretend {
        pub fn set(&mut self, key: &str, name: &str, data: &str) {
            levels(key).for_each(|k| _ = self.keys.entry(k.into()).or_default());
            self.keys.get_mut(key).unwrap().insert(name.into(), data.into());
        }
    }
    impl RegistryStore for Pretend {
        fn exists(&self, key: &str) -> bool {
            self.keys.contains_key(key)
        }
        fn read(&self, key: &str, name: &str) -> Option<String> {
            self.keys.get(key)?.get(name).cloned()
        }
        fn write(&mut self, v: &RegistryValue) -> bool {
            if let Some(left) = &mut self.refuse_after {
                if *left == 0 {
                    return false;
                }
                *left -= 1;
            }
            self.set(&v.key, &v.name, &v.data);
            true
        }
        fn erase(&mut self, key: &str, name: &str) {
            self.keys.get_mut(key).map(|k| k.remove(name));
        }
        fn prune(&mut self, key: &str) {
            let below = format!("{key}\\");
            let empty = self.keys.get(key).is_some_and(|k| k.is_empty());
            if empty && !self.keys.keys().any(|k| k.starts_with(&below)) {
                self.keys.remove(key);
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::pretend::Pretend;
    use super::*;

    const ALL: ExplorerWish = ExplorerWish { open: true, menu: true, others: true };
    fn exe() -> &'static Path {
        Path::new("C:\\Program Files\\Furl\\FurlApp.exe")
    }

    #[test]
    fn on_and_off() {
        let mut store = Pretend::default();
        store.set(".zip", "", "CompressedFolder");
        store.set("*\\shell", "", "");
        let before = store.clone();
        assert_eq!(state(&store, exe()), ExplorerWish::default());
        assert!(apply(&mut store, ALL, exe()));
        assert_eq!(state(&store, exe()), ALL);
        let command = "\"C:\\Program Files\\Furl\\FurlApp.exe\" --extract-here \"%1\"";
        let key = "SystemFileAssociations\\.zip\\shell\\Furl.Extract1Here\\command";
        assert_eq!(store.read(key, "").unwrap(), command);
        assert_eq!(store.read(".furl", "").unwrap(), "Furl.Archive");
        assert_eq!(store.read(".zip", "").unwrap(), "CompressedFolder", "what opens them stays as it is");
        assert_eq!(store.read(".zip\\OpenWithProgids", "Furl.OtherArchive").unwrap(), "");
        for wish in [
            ExplorerWish { open: false, ..ALL },
            ExplorerWish { menu: false, ..ALL },
            ExplorerWish { others: false, ..ALL },
            ExplorerWish { menu: true, ..Default::default() },
            ALL,
        ] {
            assert!(apply(&mut store, wish, exe()));
            assert_eq!(state(&store, exe()), wish);
        }
        assert!(apply(&mut store, ExplorerWish::default(), exe()));
        assert_eq!(store, before, "nothing stays behind");
    }

    /// However somebody gets there, the same switches leave the same registry.
    #[test]
    fn any_order() {
        let (mut store, mut seen, mut seed) = (Pretend::default(), [const { None }; 8], 4u32);
        for _ in 0..300 {
            seed = seed.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
            let bits = (seed >> 16) as usize % 8;
            let wish = ExplorerWish { open: bits & 1 != 0, menu: bits & 2 != 0, others: bits & 4 != 0 };
            assert!(apply(&mut store, wish, exe()));
            let before: &mut Option<Pretend> = &mut seen[bits];
            assert_eq!(before.get_or_insert_with(|| store.clone()).keys, store.keys, "{wish:?}");
        }
        assert!(seen.iter().all(Option::is_some));
        // Windows would take any ".001" for the first part of a ZIP archive.
        let all = seen[7].as_ref().unwrap();
        assert!(all.exists(".rar\\OpenWithProgids") && !all.exists(".001") && !all.exists(".tar.gz"));
        // What opens a file is only ever set for .furl.
        let taken = |(key, values): (&String, &std::collections::BTreeMap<String, String>)| {
            (!key.contains('\\') && key.starts_with('.') && values.contains_key("")).then(|| key.clone())
        };
        assert_eq!(all.keys.iter().filter_map(taken).collect::<Vec<_>>(), [".furl"]);
    }

    #[test]
    fn others_keep_what_is_theirs() {
        let mut store = Pretend::default();
        store.set(".furl", "", "Somebody.Else");
        store.set(".furl\\OpenWithProgids", "Somebody.Else", "");
        let before = store.clone();
        assert!(apply(&mut store, ALL, exe()));
        assert_eq!(store.read(".furl", "").unwrap(), "Somebody.Else");
        assert_eq!(state(&store, exe()), ALL);
        assert!(apply(&mut store, ExplorerWish::default(), exe()));
        assert_eq!(store, before);
    }

    #[test]
    fn another_place() {
        let mut store = Pretend::default();
        let old = Path::new("D:\\old\\FurlApp.exe");
        assert!(apply(&mut store, ALL, old));
        assert_eq!(state(&store, exe()), ExplorerWish::default());
        assert!(apply(&mut store, ALL, exe()));
        assert_eq!((state(&store, exe()), state(&store, old)), (ALL, ExplorerWish::default()));
        // the old one cannot take away what the new one has written
        assert!(apply(&mut store, ExplorerWish::default(), old));
        let command = store.read("*\\shell\\Furl.Create\\command", "").unwrap();
        assert!(command.contains("Program Files"));
    }

    #[test]
    fn refusal() {
        for after in [0, 1, 5, 12] {
            let mut store = Pretend { refuse_after: Some(after), ..Default::default() };
            assert!(!apply(&mut store, ALL, exe()));
            store.refuse_after = None;
            apply(&mut store, ExplorerWish::default(), exe());
            assert!(store.keys.is_empty(), "{:?}", store.keys);
        }
    }

    #[test]
    fn what_old_versions_have_written() {
        let mut store = Pretend::default();
        store.set("*", "x", "y");
        let before = store.clone();
        let value = RegistryValue { key: "*\\shell\\Furl.Create".into(), name: "Icon".into(), data: "old".into() };
        let keys = vec!["*\\shell".into(), "*\\shell\\Furl.Create".into()];
        store.write(&value);
        let changed = RegistryValue { data: "other".into(), key: "*".into(), name: "x".into() };
        let mut records: [OldRecord; 4] = Default::default();
        assert_eq!(take_over(&mut store, &mut records), ExplorerWish::default());
        records[1] = OldRecord { values: vec![value, changed], keys };
        let wish = take_over(&mut store, &mut records);
        assert_eq!((wish, wish.text().as_str()), (ExplorerWish { menu: true, ..Default::default() }, "menu"));
        assert!(store == before && records.iter().all(OldRecord::is_empty));
        for wish in [ALL, ExplorerWish::default(), ExplorerWish { menu: false, ..ALL }] {
            assert_eq!(ExplorerWish::from_text(&wish.text()), wish);
        }
    }
}
