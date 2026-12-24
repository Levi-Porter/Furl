//! What is going on, what has gone wrong, and what a single case may take.
use std::collections::{BTreeMap, BTreeSet};
use std::fmt::{Debug, Display};
use std::path::{Path, PathBuf};
use std::process::exit;
use std::ptr::{null, null_mut};
use std::sync::atomic::{AtomicU64, AtomicUsize, Ordering::Relaxed};
use std::sync::{Mutex, OnceLock};
use std::time::{Duration, Instant};
use std::{fs, thread};

use furl_engine::base::heap;
use furl_engine::{Errc, Result};
use furl_tests::Rng;
use windows_sys::Win32::Foundation::{CloseHandle, GENERIC_READ, GENERIC_WRITE, INVALID_HANDLE_VALUE};
use windows_sys::Win32::Storage::FileSystem::{CREATE_ALWAYS, CreateFileW, FILE_SHARE_READ};
use windows_sys::Win32::System::Diagnostics::Debug::{
    EXCEPTION_POINTERS, SEM_FAILCRITICALERRORS, SEM_NOGPFAULTERRORBOX, SetErrorMode, SetUnhandledExceptionFilter,
};
use windows_sys::Win32::System::JobObjects::{
    AssignProcessToJobObject, CreateJobObjectW, JOB_OBJECT_LIMIT_PROCESS_MEMORY, JOBOBJECT_EXTENDED_LIMIT_INFORMATION,
    JobObjectExtendedLimitInformation, SetInformationJobObject,
};
use windows_sys::Win32::System::LibraryLoader::GetModuleHandleW;
use windows_sys::Win32::System::Memory::{
    CreateFileMappingW, FILE_MAP_WRITE, MEMORY_MAPPED_VIEW_ADDRESS, MapViewOfFile, PAGE_READWRITE, UnmapViewOfFile,
};
use windows_sys::Win32::System::ProcessStatus::{
    GetProcessMemoryInfo, PROCESS_MEMORY_COUNTERS, PROCESS_MEMORY_COUNTERS_EX,
};
use windows_sys::Win32::System::Threading::{
    BELOW_NORMAL_PRIORITY_CLASS, GetCurrentProcess, GetPriorityClass, GetProcessAffinityMask, IDLE_PRIORITY_CLASS,
    SetPriorityClass, SetProcessAffinityMask,
};

pub struct Options {
    pub seed: u64,
    pub seconds: f64,
    pub quick: bool,
    /// The folder with the last archive stays.
    pub keep: bool,
    /// Wait for a debugger when a case does not end.
    pub stay: bool,
    pub only: String,
    /// A single case.
    pub one: Option<u64>,
    pub from: u64,
    /// For packing and extracting; testing and reading use all there are ...
    pub threads: u32,
    /// ... so this is what keeps the load down: 0 = all, or the number to stay on.
    pub processors: u32,
    /// Seconds that a case may take ...
    pub patience: f64,
    /// ... and megabytes.
    pub memory: usize,
    pub folder: PathBuf,
}
pub static OPTIONS: OnceLock<Options> = OnceLock::new();
pub fn options() -> &'static Options {
    OPTIONS.get().unwrap()
}

// ---- what is going on

/// Also in a mapped file, which survives the process however it ends.
struct Story {
    text: String,
    file: *mut u8,
}
unsafe impl Send for Story {}
static STORY: Mutex<Story> = Mutex::new(Story { text: String::new(), file: null_mut() });
const MOST: usize = 1 << 16;

fn with_story<R>(f: impl FnOnce(&mut Story) -> R) -> R {
    f(&mut STORY.lock().unwrap_or_else(|e| e.into_inner()))
}
impl Story {
    fn add(&mut self, s: &str) {
        let from = self.text.len();
        let room = MOST - 1 - from.min(MOST - 1);
        self.text.extend(s.chars().take(room / 4));
        if !self.file.is_null() {
            unsafe {
                self.text.as_ptr().add(from).copy_to(self.file.add(from), self.text.len() - from);
                *self.file.add(self.text.len()) = 0;
            }
        }
    }
}
pub fn keep_story_in(path: &Path) {
    let wide: Vec<u16> = path.to_string_lossy().encode_utf16().chain([0]).collect();
    unsafe {
        let access = GENERIC_READ | GENERIC_WRITE;
        let f = CreateFileW(wide.as_ptr(), access, FILE_SHARE_READ, null(), CREATE_ALWAYS, 0, null_mut());
        if f == INVALID_HANDLE_VALUE {
            return;
        }
        let m = CreateFileMappingW(f, null(), PAGE_READWRITE, 0, MOST as u32, null());
        if !m.is_null() {
            let view = MapViewOfFile(m, FILE_MAP_WRITE, 0, 0, MOST).Value;
            with_story(|s| s.file = view.cast());
            CloseHandle(m);
        }
        CloseHandle(f);
    }
}
/// So that the file can be deleted.
pub fn let_go_of_story() {
    with_story(|s| unsafe {
        let view = std::mem::replace(&mut s.file, null_mut());
        UnmapViewOfFile(MEMORY_MAPPED_VIEW_ADDRESS { Value: view.cast() });
    });
}
/// A new case. `how`: to repeat it.
pub fn begin_story(how: &str) {
    with_story(|s| {
        s.text.clear();
        s.add(how);
    });
}
pub fn note(what: impl Display) {
    with_story(|s| s.add(&format!("; {what}")));
}
pub fn story() -> String {
    with_story(|s| s.text.clone())
}

// ---- what is wrong

static FAILURES: AtomicUsize = AtomicUsize::new(0);
static CHECKS: AtomicU64 = AtomicU64::new(0);

pub fn failures() -> usize {
    FAILURES.load(Relaxed)
}
pub fn checks() -> u64 {
    CHECKS.load(Relaxed)
}
pub fn fail(what: impl Display) {
    println!("  FAILED: {what}\n    {}", story());
    if FAILURES.fetch_add(1, Relaxed) + 1 >= 25 {
        exit(1);
    }
}
pub fn check(ok: bool, what: impl Display) -> bool {
    CHECKS.fetch_add(1, Relaxed);
    if !ok {
        fail(what);
    }
    ok
}
pub fn die(what: impl Display, code: i32) -> ! {
    println!("  {what}\n    {}", story());
    exit(code);
}
unsafe extern "system" fn on_crash(e: *const EXCEPTION_POINTERS) -> i32 {
    let r = &*(*e).ExceptionRecord;
    let at = (r.ExceptionAddress as usize).wrapping_sub(GetModuleHandleW(null()) as usize);
    die(format!("CRASHED: exception {:08x} at +{at:x}", r.ExceptionCode), 2);
}
/// A panic in the engine is a mistake, though the engine makes an error of it. What it throws on purpose does not come
/// here.
pub fn watch_for_crashes() {
    std::panic::set_hook(Box::new(|p| {
        let trace = std::backtrace::Backtrace::capture();
        fail(format!("{p}\n{trace}"));
    }));
    unsafe {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
        SetUnhandledExceptionFilter(Some(on_crash));
    }
}

/// How the cases ended, to see that they get somewhere.
static TALLY: Mutex<BTreeMap<String, u64>> = Mutex::new(BTreeMap::new());
pub fn count(what: impl Into<String>) {
    *TALLY.lock().unwrap().entry(what.into()).or_default() += 1;
}
pub fn print_tally() {
    for (what, n) in std::mem::take(&mut *TALLY.lock().unwrap()) {
        println!("  {what:<34} {n}");
    }
}

// ---- what a case takes

fn usage() -> PROCESS_MEMORY_COUNTERS_EX {
    unsafe {
        let mut m: PROCESS_MEMORY_COUNTERS_EX = std::mem::zeroed();
        let size = size_of::<PROCESS_MEMORY_COUNTERS_EX>() as u32;
        GetProcessMemoryInfo(GetCurrentProcess(), (&raw mut m).cast::<PROCESS_MEMORY_COUNTERS>(), size);
        m
    }
}
static BASE: AtomicUsize = AtomicUsize::new(0);
static RECORD: AtomicUsize = AtomicUsize::new(0);
static PEAK: AtomicUsize = AtomicUsize::new(0);
static MORE: AtomicUsize = AtomicUsize::new(0);
/// Milliseconds after `start()`, 0 while there is no case.
static SINCE: AtomicU64 = AtomicU64::new(0);
fn now() -> u64 {
    static START: OnceLock<Instant> = OnceLock::new();
    START.get_or_init(Instant::now).elapsed().as_millis() as u64 + 1
}

/// From here on somebody looks after the case that is running: nobody else can report one that never ends.
pub fn begin_case() {
    let m = usage();
    BASE.store(m.PrivateUsage, Relaxed);
    RECORD.store(m.PeakPagefileUsage, Relaxed);
    PEAK.store(0, Relaxed);
    SINCE.store(now(), Relaxed);
}
/// Megabytes, for the cases that follow.
pub fn allow_more_memory(megabytes: usize) {
    MORE.store(megabytes, Relaxed);
}
pub fn end_case() {
    SINCE.store(0, Relaxed);
    // the thread below may have missed a short peak, but the system does not
    let record = usage().PeakPagefileUsage;
    if record > RECORD.load(Relaxed) {
        PEAK.fetch_max(record.saturating_sub(BASE.load(Relaxed)), Relaxed);
    }
    let megabytes = PEAK.load(Relaxed) >> 20;
    check(megabytes <= options().memory + MORE.load(Relaxed), format!("took {megabytes} MB of memory"));
    look_for_carelessness();
}
/// If there was no memory for one of these, the program would end.
pub fn look_for_carelessness() {
    static KNOWN: Mutex<BTreeSet<String>> = Mutex::new(BTreeSet::new());
    for place in std::mem::take(&mut *heap::testing::CARELESS.lock().unwrap()) {
        if KNOWN.lock().unwrap().insert(place.clone()) {
            fail(format!("asks for much memory and is not prepared for a refusal: {place}"));
        }
    }
}
/// Megabytes that the last case took.
pub fn peak() -> usize {
    PEAK.load(Relaxed) >> 20
}
pub fn start_watching() {
    thread::spawn(|| {
        loop {
            thread::sleep(Duration::from_millis(5));
            let since = SINCE.load(Relaxed);
            if since == 0 {
                continue;
            }
            PEAK.fetch_max(usage().PrivateUsage.saturating_sub(BASE.load(Relaxed)), Relaxed);
            let o = options();
            if (now().saturating_sub(since) as f64) < o.patience * 1000.0 || SINCE.load(Relaxed) != since {
                continue;
            }
            println!("  FAILED: no end after {} seconds\n    {}", o.patience, story());
            if !o.stay {
                exit(3);
            }
            loop {
                thread::sleep(Duration::from_secs(1));
            }
        }
    });
}

/// Whatever goes wrong here must not drag the computer down, so the system limits the memory of this process.
pub fn limit_memory(bytes: usize) {
    unsafe {
        let mut limit: JOBOBJECT_EXTENDED_LIMIT_INFORMATION = std::mem::zeroed();
        limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_PROCESS_MEMORY;
        limit.ProcessMemoryLimit = bytes;
        let job = CreateJobObjectW(null(), null());
        let size = size_of_val(&limit) as u32;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, (&raw const limit).cast(), size);
        AssignProcessToJobObject(job, GetCurrentProcess());
    }
}
/// Others work on this computer as well.
pub fn behave() {
    unsafe {
        let me = GetCurrentProcess();
        if GetPriorityClass(me) != IDLE_PRIORITY_CLASS {
            SetPriorityClass(me, BELOW_NORMAL_PRIORITY_CLASS);
        }
        let (mut ours, mut all, mut chosen) = (0usize, 0usize, 0usize);
        if options().processors == 0 || GetProcessAffinityMask(me, &mut ours, &mut all) == 0 {
            return;
        }
        for _ in 0..options().processors {
            chosen |= ours & ours.wrapping_neg();
            ours &= ours.wrapping_sub(1);
        }
        if chosen != 0 {
            SetProcessAffinityMask(me, chosen);
        }
    }
}

// ---- cases

/// Whether a quick run has seen enough of something that began at `start`.
pub fn enough(start: Instant, seconds: f64) -> bool {
    options().quick && start.elapsed().as_secs_f64() > seconds
}
fn mix(a: u64, b: u64) -> u64 {
    (a ^ b.wrapping_add(0x9e37_79b9_7f4a_7c15)).wrapping_mul(0xd6e8_feb8_6659_fd93) ^ a >> 29
}
/// The random numbers of a case, which do not depend on those before it.
pub fn numbers_of(stage: &str, case: u64) -> Rng {
    let salt = stage.bytes().fold(7, |n: u64, c| n * 31 + u64::from(c));
    Rng::from(mix(mix(options().seed, salt), case))
}
pub fn how_to_repeat(stage: &str, case: u64) -> String {
    format!("fuzz --seed {} --only {stage} --case {case}", options().seed)
}
/// Calls one(random numbers) until the time is up, or only for the case that was asked for.
pub fn run_cases(stage: &str, seconds: f64, mut one: impl FnMut(&mut Rng)) {
    let o = options();
    let (start, mut n) = (Instant::now(), 0);
    for i in o.one.unwrap_or(o.from).. {
        begin_story(&how_to_repeat(stage, i));
        one(&mut numbers_of(stage, i));
        n += 1;
        if o.one.is_some() || start.elapsed().as_secs_f64() >= seconds {
            break;
        }
    }
    println!("{stage:<9} {n} cases, {:.1} s", start.elapsed().as_secs_f64());
}

/// Notes how something went. Too little memory or a failing disk mean that something was not checked.
pub fn judge<T>(what: &str, r: &Result<T>) {
    let ending = match r {
        Ok(_) => "succeeds",
        Err(e) if e.code == Errc::Cancelled => "is cancelled",
        Err(_) => "fails",
    };
    count(format!("{what} {ending}"));
    match r {
        Ok(_) => note("ok"),
        Err(e) => {
            note(e);
            check(matches!(e.code, Errc::Corrupt | Errc::Cancelled), format!("{what} fails with {}", full(e)));
        }
    }
}
pub fn full(e: &impl Debug) -> String {
    format!("{e:?}")
}

// ---- files

/// Paths of any length, taken literally.
pub fn literal(p: &Path) -> PathBuf {
    let s = p.to_string_lossy();
    if s.starts_with(r"\\?\") {
        return p.to_path_buf();
    }
    let whole = std::path::absolute(p).unwrap();
    PathBuf::from(format!(r"\\?\{}", whole.to_string_lossy()))
}
/// Deletes what is below a folder of ours. Links are taken away, not followed. Folders can lie very deep, so nothing here
/// calls itself.
pub fn clear(folder: &Path) {
    use std::os::windows::fs::MetadataExt;
    const FOLDER: u32 = 16;
    let (mut folders, mut next) = (vec![folder.to_path_buf()], 0);
    while next < folders.len() {
        for e in fs::read_dir(&folders[next]).into_iter().flatten().flatten() {
            let (path, Ok(m)) = (e.path(), e.metadata()) else { continue };
            if m.permissions().readonly() {
                let mut p = m.permissions();
                #[allow(clippy::permissions_set_readonly_false)] // there are no others on Windows
                p.set_readonly(false);
                _ = fs::set_permissions(&path, p);
            }
            if m.file_attributes() & FOLDER == 0 {
                _ = fs::remove_file(&path);
            } else if m.is_symlink() {
                _ = fs::remove_dir(&path);
            } else {
                folders.push(path);
            }
        }
        next += 1;
    }
    for f in folders[1..].iter().rev() {
        _ = fs::remove_dir(f);
    }
}
/// The names of what is directly in a folder.
pub fn names_in(folder: &Path) -> Vec<String> {
    let all = fs::read_dir(folder).into_iter().flatten().flatten();
    all.map(|e| e.file_name().to_string_lossy().into_owned()).collect()
}
pub fn save_file(path: &Path, data: &[u8]) {
    // the same archives on every day
    let time = std::time::SystemTime::UNIX_EPOCH + Duration::from_secs(1_400_000_000);
    let r = fs::write(path, data).and_then(|()| fs::File::options().write(true).open(path)?.set_modified(time));
    if let Err(e) = r {
        die(format!("cannot write {}: {e}", path.display()), 1);
    }
}
