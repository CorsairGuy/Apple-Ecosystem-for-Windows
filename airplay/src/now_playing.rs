//! Publishes AirPlay now-playing data to the shared overlay.
//!
//! The receiver and the overlay windows live in different processes, so the
//! snapshot is a small UTF-8 key/value file under the application data folder.
//! Artwork is cached beside it; only the metadata the sender supplied is
//! written. The overlay never receives screen content or keys.

use std::fs;
use std::path::{Path, PathBuf};
use std::sync::Mutex;
use std::time::{Duration, Instant};

use media::events::{Events, Metadata, Progress};

struct Snapshot {
    title: String,
    artist: String,
    album: String,
    playing: bool,
    position_ms: u64,
    duration_ms: u64,
    cover: Option<PathBuf>,
}

impl Default for Snapshot {
    fn default() -> Self {
        Snapshot {
            title: String::new(),
            artist: String::new(),
            album: String::new(),
            playing: false,
            position_ms: 0,
            duration_ms: 0,
            cover: None,
        }
    }
}

pub struct NowPlaying {
    directory: PathBuf,
    state: Mutex<Snapshot>,
    last_progress: Mutex<Instant>,
}

impl NowPlaying {
    pub fn new(directory: PathBuf) -> NowPlaying {
        let player = NowPlaying {
            directory,
            state: Mutex::new(Snapshot::default()),
            last_progress: Mutex::new(Instant::now() - Duration::from_secs(2)),
        };
        player.clear();
        player
    }

    fn state_path(&self) -> PathBuf {
        self.directory.join("now-playing.ini")
    }

    fn write(&self, snapshot: &Snapshot) {
        let _ = fs::create_dir_all(&self.directory);
        let clean = |text: &str| text.replace('\r', " ").replace('\n', " ");
        let text = format!(
            "title={}\nartist={}\nalbum={}\nplaying={}\nposition_ms={}\nduration_ms={}\ncover={}\n",
            clean(&snapshot.title),
            clean(&snapshot.artist),
            clean(&snapshot.album),
            snapshot.playing as i32,
            snapshot.position_ms,
            snapshot.duration_ms,
            snapshot
                .cover
                .as_ref()
                .map(|path| path.display().to_string())
                .unwrap_or_default(),
        );
        let path = self.state_path();
        let temporary = path.with_extension("tmp");
        if fs::write(&temporary, text).is_ok() {
            let _ = fs::rename(&temporary, &path);
        }
    }

    pub fn clear(&self) {
        if let Ok(mut state) = self.state.lock() {
            *state = Snapshot::default();
            self.write(&state);
        }
    }

    fn update(&self, change: impl FnOnce(&mut Snapshot)) {
        if let Ok(mut state) = self.state.lock() {
            change(&mut state);
            self.write(&state);
        }
    }
}

impl Events for NowPlaying {
    fn playing(&self, playing: bool) {
        self.update(|state| state.playing = playing);
    }

    fn metadata(&self, metadata: &Metadata) {
        self.update(|state| {
            state.title = metadata.title.clone().unwrap_or_default();
            state.artist = metadata.artist.clone().unwrap_or_default();
            state.album = metadata.album.clone().unwrap_or_default();
            state.duration_ms = metadata
                .duration
                .map(|duration| duration.as_millis() as u64)
                .unwrap_or(0);
            // A new item starts without the previous item's artwork.
            state.cover = None;
            state.position_ms = 0;
        });
    }

    fn artwork(&self, _mime: &str, data: &[u8]) {
        if data.is_empty() {
            return;
        }
        let extension = if data.starts_with(&[0xFF, 0xD8]) {
            "jpg"
        } else if data.starts_with(&[0x89, b'P', b'N', b'G']) {
            "png"
        } else {
            "bin"
        };
        let _ = fs::create_dir_all(&self.directory);
        let path = self.directory.join(format!("cover.{extension}"));
        let temporary = self.directory.join(format!("cover.{extension}.tmp"));
        if fs::write(&temporary, data).is_err() || fs::rename(&temporary, &path).is_err() {
            return;
        }
        self.update(|state| state.cover = Some(path.clone()));
    }

    fn progress(&self, progress: Progress) {
        let should_write = {
            let mut last = match self.last_progress.lock() {
                Ok(last) => last,
                Err(_) => return,
            };
            if last.elapsed() < Duration::from_millis(900) {
                false
            } else {
                *last = Instant::now();
                true
            }
        };
        if !should_write {
            return;
        }
        self.update(|state| {
            state.position_ms = progress.position.as_millis() as u64;
            state.duration_ms = progress.duration.as_millis() as u64;
        });
    }
}

impl Drop for NowPlaying {
    fn drop(&mut self) {
        self.clear();
    }
}

/// The overlay directory for a receiver state directory
/// (`.../AppleEcosystem/airplay` -> `.../AppleEcosystem/overlay`).
pub fn overlay_directory(state_dir: &Path) -> PathBuf {
    // The app keeps the receiver at `<app data>/wallpaper/airplay`; the
    // overlay file is shared by the saver, viewer and player at
    // `<app data>/overlay`. A custom state directory still gets a sibling
    // `overlay` folder.
    for ancestor in state_dir.ancestors() {
        if ancestor
            .file_name()
            .is_some_and(|name| name.to_string_lossy() == "AppleEcosystem")
        {
            return ancestor.join("overlay");
        }
    }
    state_dir
        .parent()
        .map(|parent| parent.join("overlay"))
        .unwrap_or_else(|| state_dir.join("overlay"))
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::time::{SystemTime, UNIX_EPOCH};

    fn temp() -> PathBuf {
        let stamp = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        std::env::temp_dir().join(format!("apple-overlay-{stamp}"))
    }

    #[test]
    fn writes_metadata_artwork_and_clears() {
        let directory = temp();
        let player = NowPlaying::new(directory.clone());
        player.metadata(&Metadata {
            title: Some("Track\nName".to_string()),
            artist: Some("Artist".to_string()),
            duration: Some(Duration::from_secs(42)),
            ..Default::default()
        });
        player.playing(true);
        player.progress(Progress {
            position: Duration::from_secs(3),
            duration: Duration::from_secs(42),
        });
        player.artwork("image/jpeg", &[0xFF, 0xD8, 0xFF, 0x00]);
        let text = fs::read_to_string(directory.join("now-playing.ini")).expect("state");
        assert!(text.contains("title=Track Name"));
        assert!(text.contains("artist=Artist"));
        assert!(text.contains("playing=1"));
        assert!(text.contains("duration_ms=42000"));
        assert!(text.contains("cover="));
        assert!(directory.join("cover.jpg").is_file());
        player.clear();
        let text = fs::read_to_string(directory.join("now-playing.ini")).expect("state");
        assert!(text.contains("title=\n"));
        let _ = fs::remove_dir_all(&directory);
    }

    #[test]
    fn overlay_directory_is_next_to_the_app_data() {
        let path = PathBuf::from(r"C:\Users\me\AppData\Local\AppleEcosystem\wallpaper\airplay");
        assert_eq!(
            overlay_directory(&path),
            PathBuf::from(r"C:\Users\me\AppData\Local\AppleEcosystem\overlay")
        );
    }
}
