//! For objects that Windows holds on to: COM asks for something that any thread may touch, although it brings all calls to the
//! thread that has made it.
use std::mem::ManuallyDrop;
use std::ops::Deref;
use std::thread::ThreadId;

/// Belongs to the thread that made it. Any other one that tries to look at it panics.
pub struct Here<T> {
    thread: ThreadId,
    value: ManuallyDrop<T>,
}
// Nobody else gets to see it.
unsafe impl<T> Send for Here<T> {}
unsafe impl<T> Sync for Here<T> {}
impl<T> Here<T> {
    pub fn new(value: T) -> Self {
        Self { thread: std::thread::current().id(), value: ManuallyDrop::new(value) }
    }
    fn is_ours(&self) -> bool {
        self.thread == std::thread::current().id()
    }
}
impl<T> Deref for Here<T> {
    type Target = T;
    fn deref(&self) -> &T {
        assert!(self.is_ours(), "called in another thread");
        &self.value
    }
}
impl<T> Drop for Here<T> {
    fn drop(&mut self) {
        // In a foreign thread it is better left behind than taken apart.
        if self.is_ours() {
            unsafe { ManuallyDrop::drop(&mut self.value) };
        }
    }
}
