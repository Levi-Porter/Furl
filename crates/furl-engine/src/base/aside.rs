//! A result that a thread of its own works out.
use std::thread::{Builder, Scope, ScopedJoinHandle};

use super::pool::attempt;
use super::{Fault, Res};

pub struct Aside<'scope, T>(ScopedJoinHandle<'scope, Res<T>>);
impl<'scope, T: Send + 'scope> Aside<'scope, T> {
    pub fn new<'env>(scope: &'scope Scope<'scope, 'env>, make: impl FnOnce() -> Res<T> + Send + 'scope) -> Res<Self> {
        let thread = Builder::new().name("furl aside".into()).spawn_scoped(scope, || attempt(make));
        // that is what comes when there is no memory for a thread
        thread.map(Self).map_err(|_| Fault::NoMemory)
    }
    /// Waits for it.
    pub fn get(self) -> Res<T> {
        self.0.join().unwrap_or(Err(Fault::NoMemory))
    }
}
