//! Tells the caller how far the work is, at a steady pace and from a thread of its own.
use core::sync::atomic::{AtomicU32, AtomicU64, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant};

use crate::base::pool::lock;
use crate::{Phase, Progress, ProgressFn};

/// What there is to tell. The threads that do the work write to it.
pub struct Status {
    pub bytes_total: AtomicU64,
    pub bytes_done: AtomicU64,
    /// How much of `bytes_total` nobody knows of: what has been opened in files. It takes its time, but the numbers that people get to
    /// see are about their files.
    pub bytes_opened: AtomicU64,
    pub bytes_packed: AtomicU64,
    pub files_total: AtomicU32,
    pub files_done: AtomicU32,
    /// The most that has been reported: it never becomes less.
    seen: AtomicU64,
    phase: Mutex<Phase>,
    current: Mutex<String>,
    start: Instant,
}
impl Status {
    pub fn new(phase: Phase) -> Self {
        Self {
            bytes_total: AtomicU64::new(0),
            bytes_done: AtomicU64::new(0),
            bytes_opened: AtomicU64::new(0),
            seen: AtomicU64::new(0),
            bytes_packed: AtomicU64::new(0),
            files_total: AtomicU32::new(0),
            files_done: AtomicU32::new(0),
            phase: Mutex::new(phase),
            current: Mutex::new(String::new()),
            start: Instant::now(),
        }
    }
    pub fn phase(&self, phase: Phase) {
        *lock(&self.phase) = phase;
    }
    /// The file that is being worked on.
    pub fn current(&self, name: &str) {
        let mut current = lock(&self.current);
        current.clear();
        current.push_str(name);
    }
    pub fn seconds(&self) -> f64 {
        self.start.elapsed().as_secs_f64()
    }
    pub fn progress(&self) -> Progress {
        let bytes_total = self.bytes_total.load(Ordering::Relaxed);
        let most = if bytes_total != 0 { bytes_total } else { u64::MAX };
        let all = bytes_total + self.bytes_opened.load(Ordering::Relaxed);
        let done = self.bytes_done.load(Ordering::Relaxed);
        let done = if all != bytes_total {
            (u128::from(done) * u128::from(bytes_total) / u128::from(all)) as u64
        } else {
            done
        };
        let bytes_done = done.min(most);
        Progress {
            phase: *lock(&self.phase),
            bytes_total,
            bytes_done: self.seen.fetch_max(bytes_done, Ordering::Relaxed).max(bytes_done),
            bytes_packed: self.bytes_packed.load(Ordering::Relaxed),
            files_total: self.files_total.load(Ordering::Relaxed),
            files_done: self.files_done.load(Ordering::Relaxed),
            seconds: self.seconds(),
            current: lock(&self.current).clone(),
        }
    }
}

/// Runs `work` and reports meanwhile. The last report, when it is done, shows the final state.
pub fn reporting<R>(status: &Status, report: Option<ProgressFn<'_>>, work: impl FnOnce() -> R) -> R {
    let Some(report) = report else { return work() };
    let done = Arc::new((Mutex::new(false), Condvar::new()));
    /// Ends the thread, whatever happens to the work.
    struct Finish(Arc<(Mutex<bool>, Condvar)>);
    impl Drop for Finish {
        fn drop(&mut self) {
            *lock(&self.0.0) = true;
            self.0.1.notify_all();
        }
    }
    let r = std::thread::scope(|scope| {
        let finish = Finish(done.clone());
        // without memory for a thread there are no reports
        let _ = std::thread::Builder::new().name("furl progress".into()).spawn_scoped(scope, || {
            let (flag, wake) = &*done;
            let mut over = lock(flag);
            while !*over {
                over = wake.wait_timeout(over, Duration::from_millis(16)).unwrap_or_else(|e| e.into_inner()).0;
                if !*over {
                    report(&status.progress());
                }
            }
        });
        let r = work();
        drop(finish);
        r
    });
    report(&status.progress());
    r
}
