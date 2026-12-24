//! What the app takes from the engine. With the feature `mock` it gets made-up archives instead, for work on the interface.
#[cfg(feature = "mock")]
pub use crate::dev::mock_engine::{create, open, update};
#[cfg(not(feature = "mock"))]
pub use furl_engine::{create, open, update};
