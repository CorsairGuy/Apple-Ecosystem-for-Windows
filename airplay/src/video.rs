//! Screen mirroring output: decoded sender frames are already H.264/H.265
//! NAL units, so the receiver forwards them to one viewer process in the
//! private MRV1 framing. The viewer owns GStreamer, the decoder and the
//! fullscreen window; a viewer crash never takes the receiver down.

use std::io::Write;
use std::path::PathBuf;
use std::process::{Child, ChildStdin, Command, Stdio};

use mirror::{Codec, VideoSink, VideoSinkFactory};

const CREATE_NO_WINDOW: u32 = 0x0800_0000;

pub fn viewer_factory(program: PathBuf) -> Result<VideoSinkFactory, String> {
    if !program.is_absolute() || !program.is_file() {
        return Err(format!(
            "video viewer is missing: {}",
            program.display()
        ));
    }
    Ok(VideoSinkFactory::new(move |_| {
        Box::new(Viewer::spawn(&program))
    }))
}

struct Viewer {
    input: Option<ChildStdin>,
    child: Option<Child>,
    /// NAL length field declared by this sender's avcC/hvcC.
    nal_length_size: usize,
    /// Fingerprint of the last parameter sets, so a repeated config is told
    /// apart from a reconfiguration. macOS sends both, and only one of them
    /// changes the frame size.
    config_signature: u64,
}

impl Viewer {
    fn spawn(program: &PathBuf) -> Viewer {
        let mut command = Command::new(program);
        command
            .stdin(Stdio::piped())
            .stdout(Stdio::null())
            .stderr(Stdio::null());
        #[cfg(windows)]
        {
            use std::os::windows::process::CommandExt;
            command.creation_flags(CREATE_NO_WINDOW);
        }
        match command.spawn() {
            Ok(mut child) => {
                let input = child.stdin.take();
                tracing::info!(pid = child.id(), "mirroring viewer opened");
                super::wire::emit(
                    "win",
                    "app.viewer",
                    None,
                    &[
                        ("state", super::wire::Val::str("spawned")),
                        ("pid", super::wire::Val::U64(child.id() as u64)),
                    ],
                );
                Viewer {
                    input,
                    child: Some(child),
                    nal_length_size: 4,
                    config_signature: 0,
                }
            }
            Err(error) => {
                tracing::error!(%error, "cannot start the mirroring viewer");
                super::wire::lifecycle("video-viewer", "failed");
                Viewer {
                    input: None,
                    child: None,
                    nal_length_size: 4,
                    config_signature: 0,
                }
            }
        }
    }

    fn close(&mut self) {
        self.input.take();
        if let Some(mut child) = self.child.take() {
            let pid = child.id();
            if !matches!(child.try_wait(), Ok(Some(_))) {
                let _ = child.kill();
            }
            std::thread::spawn(move || {
                let _ = child.wait();
            });
            tracing::info!(pid, "mirroring viewer closed");
        }
    }

    fn packet(&mut self, kind: u8, codec: u8, pts: u64, data: &[u8]) -> std::io::Result<()> {
        let Some(input) = self.input.as_mut() else {
            return Ok(());
        };
        if data.len() > 32 * 1024 * 1024 {
            return Err(std::io::Error::other("video frame too large"));
        }
        let mut header = [0u8; 20];
        header[..4].copy_from_slice(b"MRV1");
        header[4] = kind;
        header[5] = codec;
        header[8..12].copy_from_slice(&(data.len() as u32).to_le_bytes());
        header[12..20].copy_from_slice(&pts.to_le_bytes());
        input.write_all(&header)?;
        input.write_all(data)
    }
}

impl VideoSink for Viewer {
    fn config(&mut self, codec: Codec, record: &[u8]) {
        // The viewer opens its pipeline from the first config packet; the
        // sender repeats parameter sets on resolution changes. The declared
        // length size is sender-specific; it must travel with the config.
        if let Some(info) = mirror::config_info(codec, record) {
            self.nal_length_size = usize::from(info.nal_length_size);
            tracing::info!(
                ?codec,
                profile = info.profile,
                level = info.level,
                nal_length_size = info.nal_length_size,
                parameter_sets = info.parameter_sets,
                "mirroring video config"
            );
        } else {
            tracing::warn!(?codec, len = record.len(), "mirroring config not parsed");
        }
        let signature = record.iter().fold(1469598103934665603u64, |hash, byte| {
            (hash ^ u64::from(*byte)).wrapping_mul(1099511628211)
        });
        let repeat = signature == self.config_signature;
        self.config_signature = signature;
        tracing::info!(repeat, "mirroring parameter sets");
        let Some(data) = mirror::parameter_sets(codec, record) else {
            tracing::warn!(?codec, "mirroring parameter sets not extracted");
            return;
        };
        let tag = match codec {
            Codec::H264 => 1,
            Codec::H265 => 2,
        };
        if let Err(error) = self.packet(1, tag, 0, &data) {
            tracing::warn!(%error, "mirroring config write failed");
            self.close();
        }
    }

    fn frame(&mut self, pts_ns: u64, nals: &[u8]) {
        let data = match mirror::avcc_to_annex_b_with_size(nals, self.nal_length_size) {
            Ok(data) => data,
            Err(()) => {
                tracing::warn!(
                    nal_length_size = self.nal_length_size,
                    len = nals.len(),
                    "mirroring frame lengths invalid"
                );
                return;
            }
        };
        if let Err(error) = self.packet(2, 0, pts_ns, &data) {
            tracing::warn!(%error, "mirroring frame write failed");
            self.close();
        }
    }

    fn end(&mut self) {
        self.close();
    }
}

impl Drop for Viewer {
    fn drop(&mut self) {
        self.close();
    }
}
