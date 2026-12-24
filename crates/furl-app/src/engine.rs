//! What the app takes from the engine. With the feature `mock` it gets made-up archives instead, for work on the interface. The
//! extractor only knows Furl's own kind, and only how to read it.
#[cfg(feature = "mock")]
pub use crate::dev::mock_engine::{create, is_archive, open, settings_of, update};
#[cfg(not(any(feature = "mock", feature = "extractor")))]
pub use furl_engine::{archive::program::settings_of, create, is_archive, open, update};
#[cfg(all(feature = "extractor", not(feature = "mock")))]
pub use furl_engine::{
    archive::{open_own as open, program::settings_of},
    is_archive,
};
#[cfg(all(feature = "extractor", not(feature = "mock")))]
pub use nothing::{create, update};
#[cfg(all(feature = "extractor", not(feature = "mock")))]
mod nothing {
    use std::path::Path;

    use furl_engine::*;

    pub fn create(_: &Path, _: &[Input], _: &CreateOptions, _: Option<ProgressFn>, _: &StopToken) -> Result<Stats> {
        Err(Errc::Unsupported.into())
    }
    pub fn update(
        _: &Path, _: &UpdateRequest, _: &CreateOptions, _: Option<ProgressFn>, _: &StopToken,
    ) -> Result<Stats> {
        Err(Errc::Unsupported.into())
    }
}
