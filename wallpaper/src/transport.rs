//! The core's network transport, backed by the prototype's WinHTTP device.
//!
//! Catalogs are fetched into memory; a video body is read straight from the
//! socket into the core's cache file, so a clip is written to disk once and a
//! transfer only needs room for its final size.

use wallpaper_core::aerials::http::{Download, Transport};

use crate::devices;

/// WinHTTP transport with Apple's narrow certificate policy.
pub struct HttpTransport;

impl Transport for HttpTransport {
    fn fetch(&self, url: &str, limit: usize) -> Result<Vec<u8>, String> {
        devices::fetch_url(url, limit)
    }

    fn open(&self, url: &str) -> Result<Box<dyn Download>, String> {
        Ok(Box::new(StreamDownload {
            stream: devices::Stream::open(url)?,
        }))
    }
}

struct StreamDownload {
    stream: devices::Stream,
}

impl Download for StreamDownload {
    fn content_length(&self) -> Option<u64> {
        let total = self.stream.total();
        (total > 0.0).then_some(total as u64)
    }

    fn read(&mut self, buffer: &mut [u8]) -> Result<usize, String> {
        self.stream.read(buffer)
    }
}
