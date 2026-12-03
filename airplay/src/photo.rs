//! AirPlay photos arrive as JPEG/PNG bytes. They are written to a temp file
//! and shown by `photo-viewer.exe`, which owns the fullscreen window and the
//! WIC decode. The core keeps its size and header checks.

use std::fs;
use std::io::Write;
use std::path::PathBuf;
use std::process::{Child, ChildStdin, Command, Stdio};
use std::sync::Mutex;

use sessions::photo::{Photo, Sink};

const CREATE_NO_WINDOW: u32 = 0x0800_0000;
const KEEP_FILES: usize = 4;

pub struct PhotoSink {
    program: PathBuf,
    state: Mutex<State>,
}

struct State {
    child: Option<Child>,
    input: Option<ChildStdin>,
    sequence: u64,
    files: Vec<PathBuf>,
}

impl PhotoSink {
    pub fn new(program: PathBuf) -> PhotoSink {
        PhotoSink {
            program,
            state: Mutex::new(State {
                child: None,
                input: None,
                sequence: 0,
                files: Vec::new(),
            }),
        }
    }
}

impl Sink for PhotoSink {
    fn display(&self, photo: &Photo) {
        let Ok(mut state) = self.state.lock() else {
            return;
        };
        let directory = photo_dir();
        if fs::create_dir_all(&directory).is_err() {
            tracing::warn!("cannot create the photo directory");
            return;
        }
        state.sequence += 1;
        let extension = extension(photo.mime);
        let name = format!(
            "{}-{}.{}",
            sanitize(&photo.asset),
            state.sequence,
            extension
        );
        let path = directory.join(name);
        if let Err(error) = fs::write(&path, &photo.data) {
            tracing::warn!(%error, "cannot write the received photo");
            return;
        }
        state.files.push(path.clone());
        while state.files.len() > KEEP_FILES {
            let old = state.files.remove(0);
            let _ = fs::remove_file(old);
        }
        if !state.ready(&self.program) {
            return;
        }
        let Some(input) = state.input.as_mut() else {
            return;
        };
        let command = format!("show {}\n", path.to_string_lossy());
        if input.write_all(command.as_bytes()).is_err() || input.flush().is_err() {
            tracing::warn!("photo viewer stopped accepting commands");
            state.child = None;
            state.input = None;
        } else {
            tracing::info!(
                asset = %photo.asset,
                width = photo.width,
                height = photo.height,
                "photo shown"
            );
        }
    }

    fn clear(&self) {
        let Ok(mut state) = self.state.lock() else {
            return;
        };
        if let Some(input) = state.input.as_mut() {
            let _ = input.write_all(b"clear\n");
            let _ = input.flush();
        }
    }
}

impl State {
    fn ready(&mut self, program: &PathBuf) -> bool {
        if let Some(child) = self.child.as_mut() {
            if matches!(child.try_wait(), Ok(None)) {
                return true;
            }
        }
        self.child = None;
        self.input = None;
        if !program.is_file() {
            tracing::warn!(path = %program.display(), "photo viewer is missing");
            return false;
        }
        let directory = photo_dir();
        let log = fs::OpenOptions::new()
            .create(true)
            .append(true)
            .open(directory.join("photo-viewer.log"))
            .ok();
        let mut command = Command::new(program);
        command
            .stdin(Stdio::piped())
            .stdout(Stdio::null())
            .stderr(log.map(Stdio::from).unwrap_or_else(Stdio::null));
        #[cfg(windows)]
        {
            use std::os::windows::process::CommandExt;
            command.creation_flags(CREATE_NO_WINDOW);
        }
        match command.spawn() {
            Ok(mut child) => {
                tracing::info!(pid = child.id(), "photo viewer opened");
                super::wire::lifecycle("photo-viewer", "spawned");
                self.input = child.stdin.take();
                self.child = Some(child);
                true
            }
            Err(error) => {
                tracing::warn!(%error, "cannot start the photo viewer");
                super::wire::lifecycle("photo-viewer", "failed");
                false
            }
        }
    }
}

impl Drop for PhotoSink {
    fn drop(&mut self) {
        if let Ok(mut state) = self.state.lock() {
            if let Some(input) = state.input.as_mut() {
                let _ = input.write_all(b"quit\n");
            }
            if let Some(mut child) = state.child.take() {
                let _ = child.kill();
                let _ = child.wait();
            }
            for file in state.files.drain(..) {
                let _ = fs::remove_file(file);
            }
        }
    }
}

fn photo_dir() -> PathBuf {
    std::env::temp_dir().join("apple-ecosystem-photos")
}

fn extension(mime: &str) -> &'static str {
    if mime.contains("png") {
        "png"
    } else {
        "jpg"
    }
}

fn sanitize(asset: &str) -> String {
    let name: String = asset
        .chars()
        .map(|value| {
            if value.is_ascii_alphanumeric() || value == '-' || value == '_' {
                value
            } else {
                '_'
            }
        })
        .take(64)
        .collect();
    if name.is_empty() {
        "photo".to_string()
    } else {
        name
    }
}
