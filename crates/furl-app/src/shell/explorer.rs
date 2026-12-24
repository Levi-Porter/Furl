//! Furl in Explorer: opening archives and the right-click entries.
//!
//! Everything here lies below `Software` in the registry: of the whole PC for a copy that the installer has put into Program
//! Files (which only administrators may change, so that Windows asks), of the user for any other. Nothing is written unless
//! somebody wants it, and taking it back removes exactly what is ours.
use std::path::{Path, PathBuf};

use furl_engine::{ARCHIVE_EXTENSIONS, EXTENSION};
use windows::Win32::Foundation::ERROR_SUCCESS;
use windows::Win32::System::Registry::*;
use windows::Win32::UI::Shell::{SHCNE_ASSOCCHANGED, SHCNF_IDLIST, SHChangeNotify};
use windows::core::HSTRING;

use super::processes::same_place;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Part {
    /// .furl files open with Furl.
    OpenFiles,
    /// The right-click entry on anything, and on .furl files.
    Menu,
    /// "Open with" offers Furl for archives of other kinds; what opens them stays as it is.
    OpenOthers,
    /// The right-click entry on those also extracts.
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

/// One string value; `key` is relative to `Software`, an empty `name` is the key's default value.
#[derive(Clone, PartialEq, Eq, Debug, Default)]
pub struct RegistryValue {
    pub key: String,
    pub name: String,
    pub data: String,
}
impl RegistryValue {
    /// Nobody else has a key or value with a name like that.
    fn is_ours(&self) -> bool {
        self.key.split('\\').any(|part| part == "Furl" || part.starts_with("Furl.")) || self.name.starts_with("Furl")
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
pub struct Software {
    root: HKEY,
    /// "Software", or another key in which tests try things out.
    below: String,
}
impl Software {
    pub fn of_user() -> Self {
        Self { root: HKEY_CURRENT_USER, below: "Software".into() }
    }
    pub fn of_everybody() -> Self {
        Self { root: HKEY_LOCAL_MACHINE, below: "Software".into() }
    }
    pub fn below(self, key: Option<&str>) -> Self {
        Self { below: key.map_or(self.below, Into::into), ..self }
    }
    fn full(&self, key: &str) -> HSTRING {
        HSTRING::from(format!("{}\\{key}", self.below))
    }
    fn open(&self, key: &str) -> Option<HKEY> {
        let mut handle = HKEY::default();
        let opened = unsafe { RegOpenKeyExW(self.root, &self.full(key), None, KEY_READ, &mut handle) };
        (opened == ERROR_SUCCESS).then_some(handle)
    }
}
impl RegistryStore for Software {
    fn exists(&self, key: &str) -> bool {
        let handle = self.open(key);
        if let Some(handle) = handle {
            _ = unsafe { RegCloseKey(handle) };
        }
        handle.is_some()
    }
    fn read(&self, key: &str, name: &str) -> Option<String> {
        super::platform::registry_text(self.root, &self.full(key), name)
    }
    fn write(&mut self, v: &RegistryValue) -> bool {
        let data: Vec<u16> = v.data.encode_utf16().chain([0]).collect();
        let (key, name, size) = (self.full(&v.key), HSTRING::from(&v.name), data.len() as u32 * 2);
        unsafe { RegSetKeyValueW(self.root, &key, &name, REG_SZ.0, Some(data.as_ptr().cast()), size) == ERROR_SUCCESS }
    }
    fn erase(&mut self, key: &str, name: &str) {
        _ = unsafe { RegDeleteKeyValueW(self.root, &self.full(key), &HSTRING::from(name)) };
    }
    fn prune(&mut self, key: &str) {
        let Some(handle) = self.open(key) else { return };
        let (mut keys, mut values) = (1, 1);
        unsafe {
            let (some, more) = (Some(&raw mut keys), Some(&raw mut values));
            _ = RegQueryInfoKeyW(handle, None, None, None, some, None, None, more, None, None, None, None);
            _ = RegCloseKey(handle);
            if keys == 0 && values == 0 {
                _ = RegDeleteKeyExW(self.root, &self.full(key), 0, None);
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

/// The one right-click entry, "Furl", which opens to these. All menus have it under the same name: then Windows shows only that of the
/// extension on an archive, and not that of all files as well. So it needs everything that can be done with the file.
const ENTRY: &str = "Furl";
/// Name, text, argument, and whether it takes any number of files. Windows sorts by the names.
type Command = (&'static str, &'static str, &'static str, bool);
const EXTRACT: [Command; 2] =
    [("1Extract", "Unfurl here", "--extract-here", false), ("2ExtractTo", "Unfurl to...", "--extract", false)];
const TEST: [Command; 1] = [("3Test", "Test archive", "--test", false)];
const CREATE: [Command; 2] =
    [("4Create", "Furl here", "--create-here", true), ("5CreateTo", "Furl into an archive...", "--create", true)];

/// What a part writes for a program at `exe`.
pub fn values_of(part: Part, exe: &Path) -> Vec<RegistryValue> {
    let mut out = Out { values: Vec::new(), exe: exe.display().to_string() };
    match part {
        Part::OpenFiles => {
            out.program(PROGRAM, "Furl archive");
            out.class(&format!("{EXTENSION}\\OpenWithProgids"), PROGRAM, "");
            out.class(EXTENSION, "", PROGRAM);
            // so that the settings of Windows have a page about us
            out.put("RegisteredApplications", "Furl", "Software\\Furl\\Capabilities");
            out.put(CAPABILITIES, "ApplicationName", "Furl");
            out.put(CAPABILITIES, "ApplicationDescription", "Makes and opens archives");
            out.put(CAPABILITIES, "ApplicationIcon", &format!("\"{}\",0", exe.display()));
            out.put(&format!("{CAPABILITIES}\\FileAssociations"), EXTENSION, PROGRAM);
        }
        Part::Menu => {
            for what in ["*", "Directory"] {
                out.menu(&format!("{what}\\shell\\"), &CREATE);
            }
            out.menu(&shell_of(EXTENSION), &[&EXTRACT[..], &TEST, &CREATE].concat());
        }
        Part::OpenOthers => {
            out.program(OTHER_PROGRAM, "Archive");
            for extension in other_extensions() {
                out.class(&format!("{extension}\\OpenWithProgids"), OTHER_PROGRAM, "");
                out.put(&format!("{CAPABILITIES}\\FileAssociations"), extension, OTHER_PROGRAM);
            }
        }
        Part::MenuOthers => {
            other_extensions().for_each(|e| out.menu(&shell_of(e), &[&EXTRACT[..], &CREATE].concat()));
        }
    }
    out.values
}
/// What versions 1.2 and 1.3 have written in its place: each command as an entry of its own.
fn former_values_of(part: Part, exe: &Path) -> Vec<RegistryValue> {
    let mut out = Out { values: Vec::new(), exe: exe.display().to_string() };
    let extract = |out: &mut Out, extension| {
        let shell = shell_of(extension);
        out.verb(&format!("{shell}Furl.Extract1Here"), "Unfurl here", "--extract-here", false);
        out.verb(&format!("{shell}Furl.Extract2To"), "Unfurl to...", "--extract", false);
    };
    match part {
        Part::Menu => {
            for what in ["*", "Directory"] {
                out.verb(&format!("{what}\\shell\\Furl.Create1Here"), "Furl here", "--create-here", true);
                out.verb(&format!("{what}\\shell\\Furl.Create2To"), "Furl into an archive...", "--create", true);
            }
            extract(&mut out, EXTENSION);
            out.verb(&format!("{}Furl.Extract3Test", shell_of(EXTENSION)), "Test archive", "--test", false);
        }
        Part::MenuOthers => other_extensions().for_each(|e| extract(&mut out, e)),
        Part::OpenFiles | Part::OpenOthers => {}
    }
    out.values
}
const CAPABILITIES: &str = "Furl\\Capabilities";
/// Attached to the extension, so that entries in there show up whichever program opens these files.
fn shell_of(extension: &str) -> String {
    format!("SystemFileAssociations\\{extension}\\shell\\")
}
struct Out {
    values: Vec<RegistryValue>,
    exe: String,
}
impl Out {
    fn put(&mut self, key: &str, name: &str, data: &str) {
        self.values.push(RegistryValue { key: key.into(), name: name.into(), data: data.into() });
    }
    fn class(&mut self, key: &str, name: &str, data: &str) {
        self.put(&format!("Classes\\{key}"), name, data);
    }
    fn program(&mut self, id: &str, kind: &str) {
        self.class(id, "", kind);
        self.class(&format!("{id}\\DefaultIcon"), "", &format!("\"{}\",-2", self.exe));
        self.class(&format!("{id}\\shell\\open\\command"), "", &format!("\"{}\" \"%1\"", self.exe));
    }
    /// `many`: for more than 15 selected files, too. Each arrives in its own process, which hands it to the first one.
    fn entry(&mut self, key: &str, text: &str, many: bool) {
        self.class(key, "MUIVerb", text);
        self.class(key, "Icon", &format!("\"{}\",0", self.exe));
        if many {
            self.class(key, "MultiSelectModel", "Player");
        }
    }
    fn verb(&mut self, key: &str, text: &str, argument: &str, many: bool) {
        self.entry(key, text, many);
        self.class(&format!("{key}\\command"), "", &format!("\"{}\" {argument} \"%1\"", self.exe));
    }
    fn menu(&mut self, shell: &str, commands: &[Command]) {
        let key = format!("{shell}{ENTRY}");
        self.entry(&key, "Furl", true);
        self.class(&key, "SubCommands", ""); // they are in the key itself
        for (name, text, argument, many) in commands {
            self.verb(&format!("{key}\\shell\\{name}"), text, argument, *many);
        }
    }
}

/// A key and all those that it lies in, the innermost first.
fn levels(key: &str) -> impl Iterator<Item = &str> {
    std::iter::successors(Some(key), |key| key.rfind('\\').map(|i| &key[..i]))
}
/// The key of the command that tells whose a value is: copies of Furl in other places use the same names. For all of a menu it is the
/// first one in there.
fn command_of(part: Part, key: &str, values: &[RegistryValue]) -> String {
    const VERB: &str = "\\shell\\Furl";
    if let Some(at) = key.find(VERB) {
        let name = at + VERB.len();
        let end = key[name..].find('\\').map_or(key.len(), |i| name + i);
        let entry = format!("{}\\", &key[..end]);
        let command = values.iter().find(|v| v.key.starts_with(&entry) && v.key.ends_with(COMMAND));
        return command.map_or_else(String::new, |v| v.key.clone());
    }
    let program = if matches!(part, Part::OpenFiles | Part::Menu) { PROGRAM } else { OTHER_PROGRAM };
    format!("Classes\\{program}\\shell\\open\\command")
}
const COMMAND: &str = "\\command";
/// False when Windows has refused; then nothing of it is there.
fn add(store: &mut dyn RegistryStore, part: Part, values: &[RegistryValue]) -> bool {
    for v in values {
        // Someone else's value stays; ours would not come back out cleanly.
        let there = store.read(&v.key, &v.name);
        if there.is_some_and(|there| there != v.data) && !v.is_ours() {
            continue;
        }
        if !store.write(v) {
            remove(store, part, values);
            return false;
        }
    }
    true
}
/// Takes out what is still as we left it, then the keys that nothing else is in. What another copy has written stays, also
/// the parts of it that look the same.
fn remove(store: &mut dyn RegistryStore, part: Part, values: &[RegistryValue]) {
    let is_theirs = |v: &&RegistryValue| {
        let command = command_of(part, &v.key, values);
        let ours = values.iter().find(|x| x.key == command && x.name.is_empty());
        store.read(&command, "").is_some_and(|there| ours.is_some_and(|ours| ours.data != there))
    };
    let ours: Vec<&RegistryValue> = values.iter().filter(|v| !is_theirs(v)).collect();
    for v in &ours {
        if store.read(&v.key, &v.name).as_ref() == Some(&v.data) {
            store.erase(&v.key, &v.name);
        }
    }
    for v in ours.iter().rev() {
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
    state_by(|part| is_there(store, &values_of(part, exe)))
}
/// The same, if another version of it has written the entries, which had others or not all of them.
pub fn state_of_any_version(store: &dyn RegistryStore, exe: &Path) -> ExplorerWish {
    state_by(|part| has_command(store, &values_of(part, exe)) || has_command(store, &former_values_of(part, exe)))
}
/// Only commands tell which copy has written them.
fn has_command(store: &dyn RegistryStore, values: &[RegistryValue]) -> bool {
    let mut commands = values.iter().filter(|v| v.key.ends_with(COMMAND));
    commands.any(|v| store.read(&v.key, &v.name).as_ref() == Some(&v.data))
}
/// Gives the entries of an earlier version the form they have now. False if there are none.
pub fn renew(store: &mut dyn RegistryStore, exe: &Path) -> bool {
    let former = has_command(store, &former_values_of(Part::Menu, exe));
    if former {
        let wish = state_of_any_version(store, exe);
        apply(store, wish, exe);
    }
    former
}
fn state_by(on: impl Fn(Part) -> bool) -> ExplorerWish {
    let (open, menu) = (on(Part::OpenFiles), on(Part::Menu));
    ExplorerWish { open, menu, others: (open && on(Part::OpenOthers)) || (menu && on(Part::MenuOthers)) }
}
/// Brings the registry to what is wished. False when Windows has refused a part of it; that part is off then.
pub fn apply(store: &mut dyn RegistryStore, wish: ExplorerWish, exe: &Path) -> bool {
    let parts = wish.parts();
    // The last ones first: they may use a key that an earlier one made, and that has to be empty to go.
    for (part, on) in parts.into_iter().rev() {
        remove(store, part, &former_values_of(part, exe));
        if !on {
            remove(store, part, &values_of(part, exe));
        }
    }
    let mut all = true;
    for (part, on) in parts {
        let values = values_of(part, exe);
        if on && !is_there(store, &values) {
            all &= add(store, part, &values);
        }
    }
    all
}

/// What Furl 1.0 and 1.1 wrote down in their settings about what they had put into the registry of the user.
#[derive(Clone, PartialEq, Eq, Debug, Default)]
pub struct OldRecord {
    /// Here keys are relative to `Software\Classes`.
    pub values: Vec<RegistryValue>,
    pub keys: Vec<String>,
}
impl OldRecord {
    pub fn is_empty(&self) -> bool {
        self.values.is_empty() && self.keys.is_empty()
    }
    /// Of the copy that wrote it.
    fn program(&self) -> Option<PathBuf> {
        let command = self.values.iter().find(|v| v.key.ends_with("\\command"))?;
        command.data.strip_prefix('"')?.split_once('"').map(|(path, _)| path.into())
    }
    pub fn take_back(&self, store: &mut dyn RegistryStore) {
        let full = |key: &str| format!("Classes\\{key}");
        for v in &self.values {
            if store.read(&full(&v.key), &v.name).as_ref() == Some(&v.data) {
                store.erase(&full(&v.key), &v.name);
            }
        }
        self.keys.iter().rev().for_each(|key| store.prune(&full(key)));
    }
}

/// Whether they are about this program, or about one that is gone. Another copy that is still there needs its entries.
pub fn are_free(records: &[OldRecord; 4], exe: &Path) -> bool {
    records.iter().filter_map(OldRecord::program).all(|program| same_place(&program, exe) || !program.exists())
}
/// What an old version had switched on.
pub fn state_of_old(records: &[OldRecord; 4]) -> ExplorerWish {
    let on = |i: usize| !records[i].is_empty();
    ExplorerWish { open: on(0), menu: on(1), others: on(2) || on(3) }
}
/// Takes back everything that is in the records of an old version. Returns what that was.
pub fn take_over(store: &mut dyn RegistryStore, records: &mut [OldRecord; 4]) -> ExplorerWish {
    let wish = state_of_old(records);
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
/// should be.
pub fn default_apps_page(for_everybody: bool) -> &'static str {
    if for_everybody {
        "ms-settings:defaultapps?registeredAppMachine=Furl"
    } else {
        "ms-settings:defaultapps?registeredAppUser=Furl"
    }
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
        store.set("Classes\\.zip", "", "CompressedFolder");
        store.set("Classes\\*\\shell", "", "");
        let before = store.clone();
        assert_eq!(state(&store, exe()), ExplorerWish::default());
        assert!(apply(&mut store, ALL, exe()));
        assert_eq!(state(&store, exe()), ALL);
        let command = "\"C:\\Program Files\\Furl\\FurlApp.exe\" --extract-here \"%1\"";
        let key = "Classes\\SystemFileAssociations\\.zip\\shell\\Furl\\shell\\1Extract\\command";
        assert_eq!(store.read(key, "").unwrap(), command);
        assert_eq!(store.read("Classes\\.furl", "").unwrap(), "Furl.Archive");
        assert_eq!(store.read("Classes\\.zip", "").unwrap(), "CompressedFolder", "what opens them stays as it is");
        assert_eq!(store.read("Classes\\.zip\\OpenWithProgids", "Furl.OtherArchive").unwrap(), "");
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
        assert!(
            all.exists("Classes\\.rar\\OpenWithProgids")
                && !all.exists("Classes\\.001")
                && !all.exists("Classes\\.tar.gz")
        );
        // What opens a file is only ever set for .furl.
        let opened = all.keys.iter().filter(|(_, values)| values.contains_key(""));
        let extensions = opened.filter_map(|(key, _)| key.strip_prefix("Classes\\."));
        assert_eq!(extensions.filter(|e| !e.contains('\\')).collect::<Vec<_>>(), ["furl"]);
    }

    #[test]
    fn others_keep_what_is_theirs() {
        let mut store = Pretend::default();
        store.set("Classes\\.furl", "", "Somebody.Else");
        store.set("Classes\\.furl\\OpenWithProgids", "Somebody.Else", "");
        let before = store.clone();
        assert!(apply(&mut store, ALL, exe()));
        assert_eq!(store.read("Classes\\.furl", "").unwrap(), "Somebody.Else");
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
        // the old one cannot take away what the new one has written, not even when it is told to do something of its own
        let before = store.clone();
        assert!(apply(&mut store, ExplorerWish::default(), old));
        assert_eq!(store, before);
        assert!(apply(&mut store, ExplorerWish { open: true, ..Default::default() }, old));
        assert_eq!(state(&store, old), ExplorerWish { open: true, ..Default::default() });
        assert_eq!(state(&store, exe()).text(), "menu,others");
        assert_eq!(store.read("Classes\\*\\shell\\Furl\\shell\\4Create", "MUIVerb").unwrap(), "Furl here");
        // and both together leave nothing behind
        assert!(apply(&mut store, ExplorerWish::default(), exe()) && apply(&mut store, ExplorerWish::default(), old));
        assert!(store.keys.is_empty(), "{:?}", store.keys);
    }
    /// Wherever somebody clicks there is one entry, which has everything.
    #[test]
    fn one_entry() {
        let mut store = Pretend::default();
        assert!(apply(&mut store, ALL, exe()));
        let below = |shell: &str| -> Vec<String> {
            let names = store.keys.keys().filter_map(|k| k.strip_prefix(&format!("Classes\\{shell}\\")));
            names.filter(|n| !n.contains('\\')).map(Into::into).collect()
        };
        for (what, count) in
            [("*", 2), ("Directory", 2), ("SystemFileAssociations\\.furl", 5), ("SystemFileAssociations\\.7z", 4)]
        {
            assert_eq!(below(&format!("{what}\\shell")), ["Furl"], "{what}");
            let commands = below(&format!("{what}\\shell\\Furl\\shell"));
            assert!(commands.len() == count && commands.contains(&"4Create".into()), "{what}: {commands:?}");
        }
    }
    /// 1.2 and 1.3 had several entries, which must not stay beside the one.
    #[test]
    fn entries_of_former_versions() {
        let elsewhere = Path::new("D:\\old\\FurlApp.exe");
        for wish in [ALL, ExplorerWish { others: false, ..ALL }, ExplorerWish { open: false, ..ALL }] {
            let (mut store, mut fresh) = (Pretend::default(), Pretend::default());
            for (part, _) in wish.parts().into_iter().filter(|p| p.1) {
                let former = former_values_of(part, exe());
                let same = if former.is_empty() { values_of(part, exe()) } else { former };
                assert!(add(&mut store, part, &same));
            }
            assert!(apply(&mut fresh, wish, exe()));
            assert_eq!(state_of_any_version(&store, exe()), wish);
            assert_eq!(state_of_any_version(&store, elsewhere), ExplorerWish::default());
            let before = store.clone();
            assert!(!renew(&mut store, elsewhere) && store == before, "those of another copy are not ours to change");
            let mut off = store.clone();
            assert!(apply(&mut off, ExplorerWish::default(), exe()) && off.keys.is_empty(), "{:?}", off.keys);
            assert!(renew(&mut store, exe()) && store == fresh);
            assert!(!renew(&mut store, exe()) && store == fresh, "once is enough");
        }
    }

    #[test]
    fn whose_records() {
        let command = |exe: &str| RegistryValue {
            key: "*\\shell\\Furl.Create\\command".into(),
            data: format!("\"{exe}\" --create \"%1\""),
            ..Default::default()
        };
        let of = |exe| {
            [
                OldRecord { values: vec![command(exe)], keys: Vec::new() },
                Default::default(),
                Default::default(),
                Default::default(),
            ]
        };
        let (there, gone) = ("C:\\Windows\\explorer.exe", "C:\\Windows\\no such program.exe");
        assert!(!are_free(&of(there), exe()) && are_free(&of(there), Path::new("c:\\windows\\Explorer.EXE")));
        assert!(are_free(&of(gone), exe()) && are_free(&Default::default(), exe()));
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
        store.set("Classes\\*", "x", "y");
        let before = store.clone();
        let value = RegistryValue { key: "*\\shell\\Furl.Create".into(), name: "Icon".into(), data: "old".into() };
        let keys = vec!["*\\shell".into(), "*\\shell\\Furl.Create".into()];
        store.write(&RegistryValue { key: format!("Classes\\{}", value.key), ..value.clone() });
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
