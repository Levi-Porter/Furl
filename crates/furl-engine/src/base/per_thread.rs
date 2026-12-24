//! Working memory of which every thread has its own.
//!
//! The system lets threads end one at a time and destroys their thread-local objects then. To give back the memory
//! of many threads takes a while in this way, so a thread of a pool empties all of these before it ends.
use core::cell::{Cell, RefCell};
use std::thread::LocalKey;

use super::heap;

/// To be used like this:
///
/// ```ignore
/// thread_local!(static ROOM: PerThread<Buffer<u8>> = const { PerThread::new() });
/// PerThread::with(&ROOM, |room| ...)
/// ```
///
/// The value is out of its place while f uses it. If f never comes back, because the disk has failed, the next one
/// gets a new value.
pub struct PerThread<T: 'static> {
    value: Cell<Option<Box<T>>>,
    listed: Cell<bool>,
}
trait Emptied {
    fn empty(&self);
}
impl<T> Emptied for PerThread<T> {
    fn empty(&self) {
        self.listed.set(false);
        drop(self.value.take());
    }
}
thread_local!(static ALL: RefCell<Vec<*const dyn Emptied>> = const { RefCell::new(Vec::new()) });

impl<T: Default> PerThread<T> {
    pub const fn new() -> Self {
        Self { value: Cell::new(None), listed: Cell::new(false) }
    }
    pub fn with<R>(place: &'static LocalKey<Self>, f: impl FnOnce(&mut T) -> R) -> R {
        place.with(|slot| {
            if !slot.listed.replace(true) {
                let it: *const dyn Emptied = slot;
                ALL.with_borrow_mut(|all| all.push(it));
            }
            let mut value = slot.value.take().unwrap_or_else(heap::boxed);
            let r = f(&mut value);
            slot.value.set(Some(value));
            r
        })
    }
}

/// Gives back what the calling thread has in all of them.
pub fn empty_all() {
    // Every one of them lives as long as the thread, which is still running.
    for x in ALL.take() {
        unsafe { (*x).empty() };
    }
}
