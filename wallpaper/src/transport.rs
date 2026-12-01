//! The core's network transport, backed by the prototype's WinHTTP device.
//!
//! Catalogs are fetched into memory; videos are downloaded to a temp file and
//! then streamed into the core, which keeps its SHA-256 and truncation checks.

use std::fs::File;
use std::io::Read;
use std::path::PathBuf;

use wallpaper_core::aerials::http::{Download, Transport};

use crate::devices;

/// WinHTTP transport with Apple's narrow certificate policy.
pub struct HttpTransport;

impl Transport for HttpTransport {
    fn fetch(&self, url: &str, limit: usize) -> Result<Vec<u8>, String> {
        devices::fetch_url(url, limit)
    }

    fn open(&self, url: &str) -> Result<Box<dyn Download>, String> {
        let path = devices::temp_path("body");
        match devices::download_url(url, &path) {
            Ok((sha, total)) => {
                let file = File::open(&path)
                    .map_err(|error| format!("cannot read {}: {error}", path.display()))?;
                Ok(Box::new(FileDownload {
                    file,
                    path,
                    total,
                    sha,
                }))
            }
            Err(error) => {
                let _ = std::fs::remove_file(&path);
                Err(error)
            }
        }
    }
}

struct FileDownload {
    file: File,
    path: PathBuf,
    total: u64,
    sha: String,
}

impl Download for FileDownload {
    fn content_length(&self) -> Option<u64> {
        Some(self.total)
    }

    fn read(&mut self, buffer: &mut [u8]) -> Result<usize, String> {
        self.file.read(buffer).map_err(|error| error.to_string())
    }
}

impl Drop for FileDownload {
    fn drop(&mut self) {
        let _ = std::fs::remove_file(&self.path);
        let _ = &self.sha;
    }
}
