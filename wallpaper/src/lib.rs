//! Windows integration for the shared wallpaper core.
//!
//! [`host::Host`] owns the surfaces, the decoders, the wallpaper layer and the
//! saver hand-off. It never decides what to show: [`wallpaper_core`] does,
//! and the host executes its commands.

pub mod clock_engine;
pub mod desktop;
pub mod devices;
pub mod host;
pub mod memory;
pub mod net;
pub mod transport;

pub use host::{HostHandle, HostOptions};
