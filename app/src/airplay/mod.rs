//! Windows presentation for the AirPlay receiver.
//!
//! The protocols, HLS playlist exchange and playback state live in the
//! `runtime`/`media` crates from `CorsairGuy/AirPlay`. This module owns only
//! what is Windows: the receiver profile, the mirroring viewer process, the
//! fullscreen HLS player, the photo window, and the process hooks they need.

pub mod photo;
pub mod player;
pub mod receiver;
pub mod video;
