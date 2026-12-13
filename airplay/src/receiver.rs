//! The receiver profile and its lifetime.
//!
//! The working profile is fixed here, not in the settings UI: name `DEXP`,
//! model `OLED55C4RLA.DRUQLJP`, features `0x8100527FFEE7`, accessory type 1,
//! PIN 1111, source version 550.10. That combination is what produced the TV
//! icon and working mirroring on the iPhone; changing it needs a deliberate
//! experiment, not a settings slider.

use std::io::Cursor;
use std::path::PathBuf;
use std::sync::Arc;
use std::time::Duration;

use media::control::{Command, Remote};
use runtime::lifecycle::receiver as serve;

use super::audio_out;
use super::now_playing::NowPlaying;
use super::photo::PhotoSink;
use super::player;
use super::video as windows_video;

pub const MODEL: &str = "OLED55C4RLA.DRUQLJP";
/// The TV profile as observed on the real panel, including PTP (bit 41).
pub const DEXP_FEATURES: u64 = 0x8300527F_FEE7;
/// PTP stays on: the receiver opens its own clock listener on 319/320 and
/// follows the sender's timeline through it. The bit is cleared only when no
/// interface address can be found — then no clock would answer.
pub const FEATURES: u64 = DEXP_FEATURES;
/// Bit 41: the receiver answers PTP and uses the sender's clock.
pub const PTP_BIT: u64 = 1 << 41;

/// Address of the interface that carries the local network. It is found by
/// the route the system itself would take, not written into the code: the
/// machine changes network, and a fixed address would go stale.
fn ptp_bind_address() -> Option<std::net::IpAddr> {
    if let Some(value) = std::env::var_os("APPLE_PTP_BIND") {
        if let Ok(ip) = value.to_string_lossy().parse() {
            return Some(ip);
        }
    }
    for target in ["8.8.8.8:53", "1.1.1.1:53"] {
        let Ok(socket) = std::net::UdpSocket::bind("0.0.0.0:0") else {
            continue;
        };
        if socket.connect(target).is_err() {
            continue;
        }
        let Ok(local) = socket.local_addr() else {
            continue;
        };
        let ip = local.ip();
        if !ip.is_loopback() && !ip.is_unspecified() {
            return Some(ip);
        }
    }
    None
}
pub const ACCESSORY_TYPE: u64 = 1;
pub const STATUS_FLAGS: u32 = 4;
pub const SOURCE_VERSION: &str = "550.10";
pub const PIN: &str = "1111";

#[derive(Clone, Debug)]
pub struct AirplayConfig {
    pub enabled: bool,
    pub name: String,
    pub port: u16,
    pub audio_device: String,
    pub state_dir: PathBuf,
}

impl Default for AirplayConfig {
    fn default() -> Self {
        AirplayConfig {
            enabled: true,
            name: "DEXP".to_string(),
            port: 7123,
            audio_device: "default".to_string(),
            state_dir: default_state_dir(),
        }
    }
}

pub fn default_state_dir() -> PathBuf {
    std::env::var_os("LOCALAPPDATA")
        .map(PathBuf::from)
        .unwrap_or_else(std::env::temp_dir)
        .join("AppleEcosystem")
        .join("airplay")
}

pub struct AirplayHandle {
    runtime: tokio::runtime::Runtime,
    receiver: Option<runtime::AirPlay>,
    now_playing: Arc<NowPlaying>,
    /// Play/pause/next/seek to the sender. The fullscreen player inside the
    /// shared surface writes its actions to a file; the receiver forwards them
    /// here, so the picture and the transport share one window.
    remote: Remote,
}

impl AirplayHandle {
    pub fn start(
        config: &AirplayConfig,
        player: PathBuf,
        viewer: PathBuf,
        photo_viewer: PathBuf,
    ) -> Result<AirplayHandle, String> {
        std::fs::create_dir_all(&config.state_dir)
            .map_err(|error| format!("cannot create the AirPlay state directory: {error}"))?;
        let runtime = tokio::runtime::Builder::new_multi_thread()
            .enable_all()
            .thread_name("airplay")
            .build()
            .map_err(|error| format!("cannot start the AirPlay runtime: {error}"))?;

        let mirror = windows_video::viewer_factory(viewer)?;
        let external = player::external_options(player, &config.audio_device);
        // PTP: the address must be the real interface, or the sender's Announce
        // and Follow_Up packets never reach the clock listener.
        let ptp_bind = ptp_bind_address();
        let features = match ptp_bind {
            Some(ip) => {
                tracing::info!(
                    bind = %ip,
                    features = %format!("0x{FEATURES:X}"),
                    "PTP: включаем, адрес интерфейса для часов"
                );
                FEATURES
            }
            None => {
                tracing::warn!(
                    "PTP: адрес интерфейса не найден, бит 41 снят, отправитель остаётся на NTP"
                );
                FEATURES & !PTP_BIT
            }
        };
        // The sender schedules every group member itself through the shared
        // PTP timeline, so no artificial delay is added by default. The knob
        // stays for one-time calibration with `APPLE_GROUP_LATENCY_MS`.
        let group_latency_ms = std::env::var("APPLE_GROUP_LATENCY_MS")
            .ok()
            .and_then(|value| value.trim().parse::<i64>().ok())
            .unwrap_or(0)
            .clamp(-2_000, 2_000);
        tracing::info!(
            group_latency_ms,
            "звук: сдвиг для группы (мультирум)"
        );
        // The sender's sound follows the Windows default endpoint. Say once,
        // at start, which endpoint that is and what else exists: a monitor
        // without speakers as the default is the usual reason for silence.
        tracing::info!(
            device = %config.audio_device,
            outputs = ?audio_out::outputs(),
            "звук: устройство вывода"
        );
        let now_playing = Arc::new(NowPlaying::new(crate::now_playing::overlay_directory(
            &config.state_dir,
        )));
        let remote = Remote::new();
        let options = serve::Options {
            name: config.name.clone(),
            port: config.port,
            ptp_bind,
            pin: Some(PIN.to_string()),
            state_dir: config.state_dir.clone(),
            mdns: true,
            model: MODEL.to_string(),
            features: Some(device::Features(features)),
            status_flags: Some(STATUS_FLAGS),
            accessory_type: Some(ACCESSORY_TYPE),
            // AirPlay audio goes to the system output through our own sink: it
            // names the device in the log, counts the frames that reached the
            // card and rebuilds the stream when Windows invalidates it.
            audio: audio_stream::Config {
                device: config.audio_device.clone(),
                sink: Some(audio_out::factory(&config.audio_device)),
                group_latency_offset_ns: Some(group_latency_ms * 1_000_000),
                ..audio_stream::Config::default()
            },
            require_pin: false,
            mirror: Some(mirror),
            hls: Some(serve::HlsOptions {
                max_bandwidth: 8_000_000,
                decoder: Default::default(),
                sink: video::FrameSinkFactory::new(|| Box::new(DiscardFrames)),
                // The external player owns its WASAPI sink; a second in-process
                // output would play every item twice.
                audio: None,
                external: Some(external),
            }),
            display: device::Display::default(),
            photo: Some(Arc::new(PhotoSink::new(photo_viewer))),
            profile: None,
            ownership: Default::default(),
            remote: remote.clone(),
            mrp: serve::Mrp::Off,
            events: now_playing.clone(),
            volume_range_db: 30.0,
            apply_volume: true,
            source_version: SOURCE_VERSION.to_string(),
            enclosure_color: None,
            time: None,
        };

        let receiver = runtime
            .block_on(runtime::AirPlay::start(options))
            .map_err(|error| format!("AirPlay receiver: {error}"))?;
        tracing::info!(
            port = config.port,
            name = %config.name,
            model = MODEL,
            "AirPlay receiver started"
        );
        super::wire::emit(
            "win",
            "app.receiver",
            None,
            &[
                ("state", super::wire::Val::str("started")),
                ("port", super::wire::Val::U64(config.port as u64)),
                ("model", super::wire::Val::str(MODEL)),
                ("features", super::wire::Val::str(format!("{FEATURES:#x}"))),
                ("status_flags", super::wire::Val::U64(STATUS_FLAGS as u64)),
                ("srcvers", super::wire::Val::str(SOURCE_VERSION)),
            ],
        );
        Ok(AirplayHandle {
            runtime,
            receiver: Some(receiver),
            now_playing,
            remote,
        })
    }

    pub fn port(&self) -> u16 {
        self.receiver
            .as_ref()
            .map(|receiver| receiver.receiver().port())
            .unwrap_or(0)
    }

    /// Sends a transport action from the shared surface's music player.
    /// `false` when no sender has an audio session, so the UI can say so.
    pub fn send_music(&self, action: &str) -> bool {
        let command = match action.trim() {
            "playpause" => Command::PlayPause,
            "play" => Command::Play,
            "pause" => Command::Pause,
            "next" => Command::Next,
            "previous" => Command::Previous,
            other => {
                let Some(seconds) = other.strip_prefix("seek ") else {
                    return false;
                };
                let Ok(seconds) = seconds.trim().parse::<f64>() else {
                    return false;
                };
                if !seconds.is_finite() || seconds < 0.0 {
                    return false;
                }
                Command::Seek(seconds)
            }
        };
        self.remote.send(command)
    }

    pub fn stop(&mut self) {
        if let Some(receiver) = self.receiver.take() {
            self.runtime.block_on(receiver.stop());
            self.now_playing.clear();
            tracing::info!("AirPlay receiver stopped");
            super::wire::lifecycle("receiver", "stopped");
        }
    }
}

impl Drop for AirplayHandle {
    fn drop(&mut self) {
        self.stop();
    }
}

/// HLS decoding is disabled in-process: the external player renders it.
struct DiscardFrames;

impl video::FrameSink for DiscardFrames {
    fn show(&mut self, _picture: video::Picture) {}
}

/// Starts the receiver on a spare port and checks the card an iPhone reads.
pub fn self_test(
    config: &AirplayConfig,
    player: PathBuf,
    viewer: PathBuf,
    photo_viewer: PathBuf,
) -> Result<String, String> {
    let mut config = config.clone();
    config.port = 7124;
    let mut handle = AirplayHandle::start(&config, player, viewer, photo_viewer)?;
    std::thread::sleep(Duration::from_millis(300));
    let info = http_get(config.port, "/info")?;
    let server = http_get(config.port, "/server-info")?;
    handle.stop();

    let card = plist::Value::from_reader(Cursor::new(&info))
        .map_err(|error| format!("/info is not a plist: {error}"))?;
    let card = card
        .as_dictionary()
        .ok_or_else(|| "/info is not a dictionary".to_string())?;
    let text = |key: &str| card.get(key).and_then(|value| value.as_string());
    if text("name") != Some("DEXP") {
        return Err("/info does not advertise the DEXP name".to_string());
    }
    if text("model") != Some(MODEL) {
        return Err("/info does not advertise the TV model".to_string());
    }
    let features = card
        .get("features")
        .and_then(|value| value.as_unsigned_integer());
    // The profile is configured with FEATURES; the runtime adds the HLS
    // capability bit for screen profiles, which YouTube needs to open the
    // reverse channel.
    let expected = FEATURES | device::Features::HLS;
    if features != Some(expected) {
        return Err(format!(
            "/info features {features:?} do not match {expected:#x} ({FEATURES:#x} + HLS)"
        ));
    }
    let accessory = card
        .get("accessoryType")
        .and_then(|value| value.as_unsigned_integer());
    if accessory != Some(ACCESSORY_TYPE) {
        return Err(format!(
            "/info accessory type {accessory:?} does not match {ACCESSORY_TYPE}"
        ));
    }
    let server = String::from_utf8_lossy(&server);
    if !server.contains(MODEL) {
        return Err("/server-info does not contain the TV model".to_string());
    }
    if !server.contains("<integer>639</integer>") {
        return Err("/server-info does not advertise the video card mask".to_string());
    }
    Ok(format!(
        "AIRPLAY SELF-TEST ok port={} model={} name=DEXP features={FEATURES:#x} accessory={ACCESSORY_TYPE}",
        config.port, MODEL
    ))
}

fn http_get(port: u16, path: &str) -> Result<Vec<u8>, String> {
    use std::io::{Read, Write};
    use std::net::TcpStream;

    let mut stream = TcpStream::connect(("127.0.0.1", port))
        .map_err(|error| format!("connect to the receiver: {error}"))?;
    stream
        .set_read_timeout(Some(Duration::from_secs(3)))
        .map_err(|error| error.to_string())?;
    let request = format!("GET {path} HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n");
    stream
        .write_all(request.as_bytes())
        .map_err(|error| error.to_string())?;
    let mut response = Vec::new();
    let mut chunk = [0u8; 4096];
    let body_at = loop {
        if let Some(index) = response
            .windows(4)
            .position(|window| window == b"\r\n\r\n")
        {
            break index + 4;
        }
        let read = stream
            .read(&mut chunk)
            .map_err(|error| format!("read {path}: {error}"))?;
        if read == 0 {
            return Err(format!("{path}: empty HTTP response"));
        }
        response.extend_from_slice(&chunk[..read]);
    };
    let headers = String::from_utf8_lossy(&response[..body_at]);
    let length = headers.lines().find_map(|line| {
        let (name, value) = line.split_once(':')?;
        name.eq_ignore_ascii_case("content-length")
            .then(|| value.trim().parse::<usize>().ok())
            .flatten()
    });
    if let Some(length) = length {
        while response.len() < body_at + length {
            let read = stream
                .read(&mut chunk)
                .map_err(|error| format!("read {path}: {error}"))?;
            if read == 0 {
                break;
            }
            response.extend_from_slice(&chunk[..read]);
        }
    }
    let end = length
        .map(|length| (body_at + length).min(response.len()))
        .unwrap_or(response.len());
    Ok(response[body_at..end].to_vec())
}
