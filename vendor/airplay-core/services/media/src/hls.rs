//! HLS VOD output: how a cast URL is fetched and rendered, and the FCUP
//! playlist exchange used by AirPlay video senders.

use std::collections::HashMap;
use std::collections::hash_map::DefaultHasher;
use std::hash::{Hash, Hasher};
use std::io::{BufReader, Read, Write};
use std::process::{Child, ChildStdin, Command, Stdio};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};

use plist::{Dictionary, Value};
use tokio::sync::mpsc;
use tracing::{debug, info, warn};

/// Variant bitrate ceiling; if none fits, the fetcher selects the lowest.
#[derive(Clone)]
pub struct HlsOptions {
    pub max_bandwidth: u64,
    /// FFmpeg decoder selection and latency options.
    pub decoder: video::VideoOptions,
    /// Host-provided renderer for decoded frames.
    pub sink: video::FrameSinkFactory,
    /// Optional audio output for HLS playback.
    pub audio: Option<hls::AudioOptions>,
    /// When set, hand the localized master playlist to this external player
    /// (ffplay/GStreamer) instead of decoding frames in-process.
    pub external: Option<ExternalOptions>,
}

/// Platform hook that adjusts the player command before it is spawned:
/// console flags, `PATH` for the runtime, log level. The core stays free of
/// platform branches; the application supplies what its player needs.
pub type Prepare = Arc<dyn Fn(&mut Command) + Send + Sync>;
/// Platform hook called with the player's process id right after spawn, for
/// revealing a window whose startup state the shell may have hidden.
pub type Started = Arc<dyn Fn(u32) + Send + Sync>;

/// Command used for the external HLS player. `program` is started with
/// `args`, then the localized `master.m3u8` URL is appended after `url_flag`.
#[derive(Clone)]
pub struct ExternalOptions {
    pub program: String,
    pub args: Vec<String>,
    /// Flag before the URL; `None` passes the URL as a positional argument.
    pub url_flag: Option<String>,
    /// Flag that opens the stream at an offset (`-s` for gst-play, `-ss` for
    /// ffplay); `None` when the player is told in another way.
    pub start_flag: Option<String>,
    /// How pause, seek and position reach the player.
    pub control: Control,
    /// Prepared before spawn, for platform-specific process settings.
    pub prepare: Option<Prepare>,
    /// Called with the pid after spawn, for platform-specific window handling.
    pub started: Option<Started>,
}

impl std::fmt::Debug for ExternalOptions {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("ExternalOptions")
            .field("program", &self.program)
            .field("args", &self.args)
            .field("url_flag", &self.url_flag)
            .field("start_flag", &self.start_flag)
            .field("control", &self.control)
            .finish_non_exhaustive()
    }
}

/// How the receiver drives the external player.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Control {
    /// No control channel: pause stops the process and resume restarts it at
    /// the recorded position; seek restarts it at the requested position.
    Restart,
    /// `dexp-gst-player`: commands on stdin, `POSITION`/`DURATION`/`EOS`
    /// status lines on stdout, so pause and seek happen in place.
    Gst,
}

/// A running external HLS playback. The player owns its own HLS demuxer and
/// uses its hardware decoder; this type tracks the process, media time and the
/// small control vocabulary AirPlay needs.
pub struct ExternalPlayback {
    program: String,
    args: Vec<String>,
    url_flag: Option<String>,
    start_flag: Option<String>,
    control: Control,
    url: String,
    child: Child,
    input: Option<ChildStdin>,
    duration_ms: Arc<AtomicU64>,
    position_ms: Arc<AtomicU64>,
    /// Pause state reported by the player itself (panel pause included).
    player_paused: Arc<AtomicBool>,
    /// The player reached the end or failed on its own.
    ended: Arc<AtomicBool>,
    paused: bool,
    start: Duration,
    paused_at: Duration,
}

struct Spawned {
    child: Child,
    input: Option<ChildStdin>,
    duration_ms: Arc<AtomicU64>,
    position_ms: Arc<AtomicU64>,
    player_paused: Arc<AtomicBool>,
    ended: Arc<AtomicBool>,
}

impl ExternalPlayback {
    /// Opens the player before its playlist exists: the window appears at
    /// once and the player retries until the local master is served.
    pub fn spawn_waiting(
        options: ExternalOptions,
        url: &str,
        start: Duration,
    ) -> Result<Self, String> {
        let url = url.replace("http://localhost:", "http://127.0.0.1:");
        let spawned = spawn_process(&options, &url, start, true)?;
        Ok(Self {
            program: options.program,
            args: options.args,
            url_flag: options.url_flag,
            start_flag: options.start_flag,
            control: options.control,
            url,
            child: spawned.child,
            input: spawned.input,
            duration_ms: spawned.duration_ms,
            position_ms: spawned.position_ms,
            player_paused: spawned.player_paused,
            ended: spawned.ended,
            paused: false,
            start,
            paused_at: start,
        })
    }

    pub fn spawn(options: ExternalOptions, url: &str, start: Duration) -> Result<Self, String> {
        // ffplay may resolve localhost to ::1 first while the receiver listens
        // on IPv4. The localized playlist is always loopback.
        let url = url.replace("http://localhost:", "http://127.0.0.1:");
        let spawned = spawn_process(&options, &url, start, false)?;
        Ok(Self {
            program: options.program,
            args: options.args,
            url_flag: options.url_flag,
            start_flag: options.start_flag,
            control: options.control,
            url,
            child: spawned.child,
            input: spawned.input,
            duration_ms: spawned.duration_ms,
            position_ms: spawned.position_ms,
            player_paused: spawned.player_paused,
            ended: spawned.ended,
            paused: false,
            start,
            paused_at: start,
        })
    }

    fn options(&self) -> ExternalOptions {
        ExternalOptions {
            program: self.program.clone(),
            args: self.args.clone(),
            url_flag: self.url_flag.clone(),
            start_flag: self.start_flag.clone(),
            control: self.control,
            prepare: None,
            started: None,
        }
    }

    fn restart(&mut self, position: Duration) -> Result<(), String> {
        let spawned = spawn_process(&self.options(), &self.url, position, false)?;
        let _ = self.child.kill();
        let _ = self.child.wait();
        self.child = spawned.child;
        self.input = spawned.input;
        self.duration_ms = spawned.duration_ms;
        self.position_ms = spawned.position_ms;
        self.player_paused = spawned.player_paused;
        self.ended = spawned.ended;
        self.start = position;
        self.paused_at = position;
        self.paused = false;
        Ok(())
    }

    pub fn pause(&mut self) {
        if self.paused {
            return;
        }
        self.paused_at = self.position();
        self.paused = true;
        self.player_paused.store(true, Ordering::Relaxed);
        match self.control {
            Control::Gst => {
                debug!("HLS player pause");
                self.send("pause\n");
            }
            Control::Restart => {
                // This player cannot be paused in place: stop it and resume
                // later from the recorded position.
                debug!("HLS external pause");
                let _ = self.child.kill();
                let _ = self.child.wait();
            }
        }
    }

    pub fn resume(&mut self) {
        if !self.paused {
            return;
        }
        self.paused = false;
        self.player_paused.store(false, Ordering::Relaxed);
        match self.control {
            Control::Gst => {
                debug!("HLS player resume");
                self.send("resume\n");
            }
            Control::Restart => {
                debug!("HLS external resume");
                let position = self.paused_at;
                let _ = self.restart(position);
            }
        }
    }

    pub fn seek(&mut self, position: Duration) -> bool {
        let total = self.duration_ms.load(Ordering::Relaxed);
        if total > 0 && position.as_millis() as u64 > total {
            return false;
        }
        match self.control {
            Control::Gst => {
                self.send(&format!("seek {:.3}\n", position.as_secs_f64()));
                // The player queues a pre-preroll seek and applies it on
                // ASYNC_DONE, so the target is safe to show right away; the
                // next POSITION line confirms it.
                self.position_ms
                    .store(position.as_millis() as u64, Ordering::Relaxed);
                if self.paused {
                    self.paused_at = position;
                }
                true
            }
            Control::Restart => self.restart(position).is_ok(),
        }
    }

    pub fn position(&self) -> Duration {
        let reported = Duration::from_millis(self.position_ms.load(Ordering::Relaxed));
        // A seek the demuxer could not perform leaves GStreamer reporting a
        // position far beyond the media. Forwarding it made the sender show a
        // scrubber past the end and stop updating its UI, so the value is
        // bounded by the known duration.
        let total = self.duration_ms.load(Ordering::Relaxed);
        if total > 0 && reported.as_millis() as u64 > total {
            return Duration::from_millis(total);
        }
        if !reported.is_zero() {
            return reported;
        }
        if self.paused {
            self.paused_at
        } else {
            // Before the player reports its first POSITION the picture is
            // still loading: report the requested start, not a running clock.
            self.start
        }
    }

    /// Pause state of the window itself, so a panel pause reaches the sender.
    pub fn paused(&self) -> bool {
        self.player_paused.load(Ordering::Relaxed)
    }

    pub fn duration(&self) -> Option<Duration> {
        match self.duration_ms.load(Ordering::Relaxed) {
            0 => None,
            ms => Some(Duration::from_millis(ms)),
        }
    }

    pub fn finished(&self) -> bool {
        !self.paused && self.ended.load(Ordering::Relaxed)
    }

    pub fn stop(&mut self) {
        match self.control {
            Control::Gst => {
                // Ask for a clean shutdown so the window and the pipeline go
                // away; the kill below is the backstop.
                self.send("stop\n");
                let deadline = Instant::now() + Duration::from_millis(400);
                while Instant::now() < deadline {
                    match self.child.try_wait() {
                        Ok(Some(_)) | Err(_) => break,
                        Ok(None) => thread::sleep(Duration::from_millis(20)),
                    }
                }
            }
            Control::Restart => self.key(b"q"),
        }
        self.paused = false;
        let _ = self.child.kill();
        let _ = self.child.wait();
        self.ended.store(true, Ordering::Relaxed);
    }

    /// Sender volume, 0.0-1.0. The player owns its audio sink, so the value
    /// goes over the control channel instead of touching a local pipeline.
    pub fn set_volume(&mut self, volume: f32) {
        if self.control != Control::Gst {
            return;
        }
        self.send(&format!("volume {:.3}\n", volume.clamp(0.0, 1.0)));
    }

    fn send(&mut self, command: &str) {
        if let Some(input) = self.input.as_mut() {
            let _ = input.write_all(command.as_bytes());
            let _ = input.flush();
        }
    }

    fn key(&mut self, key: &[u8]) {
        if let Some(input) = self.input.as_mut() {
            let _ = input.write_all(key);
            let _ = input.flush();
        }
    }
}

impl Drop for ExternalPlayback {
    fn drop(&mut self) {
        self.stop();
    }
}

fn spawn_process(
    options: &ExternalOptions,
    url: &str,
    start: Duration,
    wait: bool,
) -> Result<Spawned, String> {
    let duration_ms = Arc::new(AtomicU64::new(0));
    let position_ms = Arc::new(AtomicU64::new(0));
    let player_paused = Arc::new(AtomicBool::new(false));
    let ended = Arc::new(AtomicBool::new(false));
    let mut command = Command::new(&options.program);
    command.args(&options.args);
    match options.control {
        Control::Gst => {
            if start > Duration::ZERO {
                command.arg(format!("--start={:.3}", start.as_secs_f64()));
            }
            if wait {
                command.arg("--wait");
            }
        }
        Control::Restart => {
            if start > Duration::ZERO {
                if let Some(flag) = &options.start_flag {
                    command
                        .arg(flag)
                        .arg(format!("{:.3}", start.as_secs_f64()));
                }
            }
        }
    }
    if let Some(flag) = &options.url_flag {
        command.arg(flag);
    }
    command.arg(url);
    command
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped());
    // Console flags, the runtime on PATH and window reveal belong to the
    // platform; the application supplies both hooks.
    if let Some(prepare) = &options.prepare {
        prepare(&mut command);
    }
    let mut child = command.spawn().map_err(|error| error.to_string())?;
    let pid = child.id();
    tracing::info!(
        target: "hls::external",
        pid,
        program = %options.program,
        url,
        "external player started"
    );
    if let Some(started) = &options.started {
        started(pid);
    }
    let input = child.stdin.take();
    if let Some(stderr) = child.stderr.take() {
        let duration = duration_ms.clone();
        let position = position_ms.clone();
        let done = ended.clone();
        let paused = player_paused.clone();
        thread::spawn(move || {
            read_player(Box::new(stderr), &duration, &position, &paused);
            tracing::info!(target: "hls::external", "player exited");
            done.store(true, Ordering::Relaxed);
        });
    }
    if let Some(stdout) = child.stdout.take() {
        let duration = duration_ms.clone();
        let position = position_ms.clone();
        let paused = player_paused.clone();
        thread::spawn(move || read_player(Box::new(stdout), &duration, &position, &paused));
    }
    Ok(Spawned {
        child,
        input,
        duration_ms,
        position_ms,
        player_paused,
        ended,
    })
}


fn read_player(
    stream: Box<dyn std::io::Read + Send>,
    duration: &Arc<AtomicU64>,
    position: &Arc<AtomicU64>,
    paused: &Arc<AtomicBool>,
) {
    let log_path = std::env::temp_dir().join("dexp-gst-player.log");
    let mut log = std::fs::OpenOptions::new()
        .create(true)
        .append(true)
        .open(log_path)
        .ok();
    let mut reader = BufReader::new(stream);
    let mut pending = Vec::new();
    let mut chunk = [0_u8; 4096];
    loop {
        let read = match reader.read(&mut chunk) {
            Ok(0) => break,
            Ok(read) => read,
            Err(_) => break,
        };
        pending.extend_from_slice(&chunk[..read]);
        // gst-play separates its status updates with a bare '\r', the custom
        // player uses '\n'; accept both.
        while let Some(end) = pending
            .iter()
            .position(|byte| *byte == b'\n' || *byte == b'\r')
        {
            let line: Vec<u8> = pending.drain(..=end).collect();
            player_line(&line[..end], duration, position, paused, &mut log);
        }
        // Never let a player without line breaks grow this without bound.
        if pending.len() > 64 * 1024 {
            pending.clear();
        }
    }
    if !pending.is_empty() {
        player_line(&pending, duration, position, paused, &mut log);
    }
}

fn player_line(
    line: &[u8],
    duration: &Arc<AtomicU64>,
    position: &Arc<AtomicU64>,
    paused: &Arc<AtomicBool>,
    log: &mut Option<std::fs::File>,
) {
    let text = String::from_utf8_lossy(line);
    let text = text.trim();
    if text.is_empty() {
        return;
    }
    if let Some((tag, value)) = text.split_once(' ') {
        match tag {
            "POSITION" => {
                if let Ok(ms) = value.trim().parse() {
                    position.store(ms, Ordering::Relaxed);
                }
                return;
            }
            "DURATION" => {
                if let Ok(ms) = value.trim().parse() {
                    duration.store(ms, Ordering::Relaxed);
                }
                return;
            }
            "PAUSED" => {
                paused.store(value.trim() == "1", Ordering::Relaxed);
                return;
            }
            _ => {}
        }
    }
    if let Some(log) = log.as_mut() {
        let _ = writeln!(log, "{text}");
    }
    // gst-play status: "0:00:12.4 / 0:25:36.3"
    if let Some((current, total)) = text.split_once(" / ") {
        if let Some(ms) = parse_duration_ms(total.trim()) {
            duration.store(ms, Ordering::Relaxed);
        }
        if let Some(ms) = parse_duration_ms(current.trim()) {
            position.store(ms, Ordering::Relaxed);
        }
    }
    if text.contains("ERROR")
        || text.contains("Error")
        || text.contains("Failed")
        || text.contains("Invalid")
        || text.contains("Cannot")
        || text.contains("Duration:")
    {
        tracing::info!(target: "hls::external", "{text}");
    }
}

fn parse_duration_ms(value: &str) -> Option<u64> {
    let value = value.split(',').next()?.trim();
    let mut parts = value.split(':');
    let hours: u64 = parts.next()?.parse().ok()?;
    let minutes: u64 = parts.next()?.parse().ok()?;
    let seconds: f64 = parts.next()?.parse().ok()?;
    Some((hours * 3600 + minutes * 60) * 1000 + (seconds * 1000.0) as u64)
}

const FCUP_USER_AGENT: &str =
    "AppleCoreMedia/1.0.0.11B554a (Apple TV; U; CPU OS 7_0_4 like Mac OS X; en_us";
const MAX_FCUP_PLAYLIST: usize = 2 * 1024 * 1024;
/// How long the video playlist may wait for the separate audio rendition
/// before the master is served without it. A sender that cannot answer the
/// audio request must not hold the picture back, but a normal answer arrives
/// in well under a second.
const AUDIO_GRACE: Duration = Duration::from_millis(1200);

/// What to do after an FCUP answer arrived on `POST /action`.
pub enum Action {
    /// The next playlist request went out on the reverse channel.
    Sent,
    /// Every playlist arrived; start playback at `url` from `position`.
    Start { url: String, position: f64 },
    /// A non-FCUP action (playlistInsert/playlistRemove): acknowledged.
    Ignored,
    /// Malformed answer; the sender gets 400.
    Invalid,
    /// No PTTH channel is attached; the sender gets 503.
    NoReverse,
    /// The playlist carries FairPlay SAMPLE-AES markers. Reported the moment
    /// the marker is seen instead of after the exchange: a slow or stalled
    /// exchange otherwise left the waiting window black instead of the card.
    Refused,
}

#[derive(Default)]
struct State {
    reverse: Option<mpsc::UnboundedSender<Vec<u8>>>,
    session_id: String,
    /// Number of the last FCUP request; 0 means the master was not asked yet.
    request_id: u32,
    master_url: String,
    /// URI prefix from `/play`, e.g. `mlhls://localhost`.
    prefix: String,
    start: f64,
    master: bool,
    /// The master declares FairPlay (SAMPLE-AES / skd://), so no local
    /// player can decode the segments.
    drm: bool,
    /// Media playlists still to request: the sender's original URI and
    /// the local path under which its answer is served.
    order: Vec<(String, String)>,
    next: usize,
    /// Local path of the separate audio rendition, and when to give up on it.
    audio_path: Option<String>,
    audio_deadline: Option<Instant>,
    playlists: HashMap<String, Vec<u8>>,
    /// Short local segment id -> original CDN URL, for ffplay's HLS parser.
    segments: HashMap<String, String>,
    /// Local path of the media playlist that was requested last and has not
    /// been answered yet. Some senders (YouTube) put the master URL in
    /// `FCUP_Response_URL` even for a media answer; the data then decides
    /// which playlist arrived, and this is where it belongs.
    awaiting: Option<String>,
    /// `/play` arrived and playback has not started yet.
    pending: bool,
}

/// One AirPlay video session's FCUP exchange.
///
/// The sender exposes the playlist only through its reverse HTTP channel: we
/// ask with `POST /event`, it answers on the normal channel with `POST
/// /action`, and the local HLS player reads the rewritten playlists from this
/// store. Only unprotected (`#EXTM3U`) playlists are accepted; FairPlay DRM
/// never turns into a playlist here.
pub struct Fcup {
    origin: String,
    max_bandwidth: u64,
    state: Mutex<State>,
}

impl Fcup {
    pub fn new(port: u16, max_bandwidth: u64) -> Self {
        Self {
            origin: format!("http://localhost:{port}"),
            max_bandwidth,
            state: Mutex::new(State::default()),
        }
    }

    fn lock(&self) -> std::sync::MutexGuard<'_, State> {
        self.state.lock().unwrap_or_else(|e| e.into_inner())
    }

    /// The reverse PTTH socket became writable. If `/play` already arrived,
    /// the deferred master request is sent now.
    pub fn attach(&self, tx: mpsc::UnboundedSender<Vec<u8>>) {
        let mut state = self.lock();
        state.reverse = Some(tx);
        if state.pending && state.request_id == 0 && !state.master_url.is_empty() {
            let _ = self.pump(&mut state);
        }
    }

    /// `POST /play` pointed at a sender-side playlist (`mlhls://...`). Stores
    /// the request and asks for the master playlist; `false` means the
    /// location or session id was unusable, not that playback failed.
    pub fn begin(&self, location: &str, start: f64, session_id: &str) -> bool {
        let Some(index) = location.find("/master.m3u8") else {
            return false;
        };
        if session_id.is_empty()
            || session_id.len() > 128
            || !session_id.bytes().all(|b| b.is_ascii_graphic())
        {
            return false;
        }
        let mut state = self.lock();
        let reverse = state.reverse.take();
        *state = State {
            reverse,
            session_id: session_id.to_owned(),
            master_url: location.to_owned(),
            prefix: location[..index].to_owned(),
            start,
            pending: true,
            ..State::default()
        };
        let _ = self.pump(&mut state);
        true
    }

    /// Handle the binary plist that follows a request as `POST /action`.
    pub fn action(&self, body: &[u8]) -> Action {
        if body.len() > MAX_FCUP_PLAYLIST {
            return Action::Invalid;
        }
        let Some(root) = rtsp::plist::parse(body).and_then(Value::into_dictionary) else {
            return Action::Invalid;
        };
        if root.get("type").and_then(Value::as_string) != Some("unhandledURLResponse") {
            return Action::Ignored;
        }
        let Some(params) = root.get("params").and_then(Value::as_dictionary) else {
            return Action::Invalid;
        };
        let Some(url) = params.get("FCUP_Response_URL").and_then(Value::as_string) else {
            return Action::Invalid;
        };
        let Some(data) = params.get("FCUP_Response_Data").and_then(Value::as_data) else {
            return Action::Invalid;
        };
        if !data.starts_with(b"#EXTM3U") {
            return Action::Invalid;
        }
        let mut state = self.lock();
        if !state.pending {
            debug!("FCUP answer outside a pending exchange");
            return Action::Invalid;
        }
        let media = is_media_playlist(data);
        if url.contains("/master.m3u8") {
            if state.master {
                // The sender repeats the master URL for some of its answers.
                // The payload decides what actually arrived: a media
                // playlist belongs to the request that is still awaited, and
                // refusing it made YouTube stop answering entirely.
                if media {
                    let Some(path) = state.awaiting.take() else {
                        debug!("FCUP media answer under the master URL, nothing awaited");
                        return Action::Ignored;
                    };
                    debug!(path, len = data.len(), "FCUP media playlist under the master URL");
                    if state.audio_path.as_deref() == Some(path.as_str()) {
                        state.audio_path = None;
                        state.audio_deadline = None;
                    }
                    state.playlists.insert(path, expand_condensed(data));
                } else {
                    debug!("FCUP master answer repeated");
                    return Action::Ignored;
                }
                return self.pump(&mut state);
            }
            // Ask only for the variant the local player will actually
            // choose (highest at or below the configured cap, preferring a
            // muxed rendition) and one audio rendition. Requesting every
            // variant in a YouTube master added seconds before first frame.
            let original = String::from_utf8_lossy(data);
            let (master, order) = match select_master(
                &original,
                &state.prefix,
                &self.origin,
                self.max_bandwidth,
            ) {
                Some(selected) => selected,
                None => {
                    // No stream-inf variants (audio-only master): keep the
                    // old behaviour and ask for every listed playlist.
                    let mut order: Vec<(String, String)> = Vec::new();
                    for line in original.lines() {
                        for uri in playlist_uris(line) {
                            let uri = if uri.contains("://") {
                                uri
                            } else {
                                format!(
                                    "{}/{}",
                                    state.prefix.trim_end_matches('/'),
                                    uri.trim_start_matches('/')
                                )
                            };
                            if let Some(path) = playlist_path(&uri)
                                && path != "/master.m3u8"
                                && !order.iter().any(|(_, seen)| *seen == path)
                            {
                                order.push((uri, path));
                            }
                        }
                    }
                    let Some(master) = self.localize(&state, data) else {
                        return Action::Invalid;
                    };
                    (expand_condensed(&master), order)
                }
            };
            state.playlists.insert("/master.m3u8".into(), master);
            state.master = true;
            state.order = order;
            state.next = 0;
            // The request queue is the source of truth for the local path:
            // the master text may still carry the sender's URI, and a
            // mismatch left the audio deadline unarmed (the master then
            // waited the whole 10 s and the player got a 404).
            let declared = master_audio_path(&state.playlists["/master.m3u8"]);
            state.audio_path = match (&declared, state.order.get(1)) {
                (Some(_), Some((_, path))) if state.order.len() == 2 => Some(path.clone()),
                _ => declared,
            };
            let drm = uses_drm(data);
            info!(
                playlists = state.order.len(),
                audio_rendition = original.contains("TYPE=AUDIO"),
                drm,
                "FCUP master playlist"
            );
            state.drm = drm;
            if drm {
                warn!("FCUP master uses FairPlay DRM; playback will be refused");
                state.pending = false;
                state.order.clear();
                state.awaiting = None;
                return Action::Refused;
            }
        } else {
            let Some(path) = playlist_path(url) else {
                return Action::Invalid;
            };
            if uses_drm(data) {
                // The master may hide its key line in the media playlist.
                warn!(url, "FCUP playlist uses DRM (SAMPLE-AES)");
                state.drm = true;
                state.pending = false;
                state.awaiting = None;
                return Action::Refused;
            }
            debug!(url, path, len = data.len(), "FCUP media playlist");
            if state.audio_path.as_deref() == Some(path.as_str()) {
                state.audio_path = None;
                state.audio_deadline = None;
            }
            if state.awaiting.as_deref() == Some(path.as_str()) {
                state.awaiting = None;
            }
            state.playlists.insert(path, expand_condensed(data));
        }
        self.pump(&mut state)
    }

    /// True when the current master declares FairPlay DRM.
    /// The local master playlist the player will be given. It is the same
    /// URL `pump` reports in `Action::Start`.
    pub fn master_url(&self) -> String {
        format!("{}/master.m3u8", self.origin)
    }

    pub fn drm(&self) -> bool {
        self.lock().drm
    }

    #[cfg(test)]
    fn expire_audio_now(&self) {
        self.lock().audio_deadline = Some(Instant::now());
    }

    /// Give up on an audio playlist the sender never answered: drop it from
    /// the served master and from the queue, so video still starts silently
    /// instead of not starting at all. A dangling `AUDIO=` group is tolerated
    /// by `hlsdemux2`.
    pub fn expire_audio(&self) {
        let mut state = self.lock();
        let Some(deadline) = state.audio_deadline else {
            return;
        };
        if Instant::now() < deadline {
            return;
        }
        let Some(path) = state.audio_path.take() else {
            return;
        };
        state.audio_deadline = None;
        if let Some(position) = state.order.iter().position(|(_, seen)| *seen == path) {
            state.order.remove(position);
            if position < state.next {
                state.next -= 1;
            }
        }
        if let Some(master) = state.playlists.get_mut("/master.m3u8") {
            let text = String::from_utf8_lossy(master).into_owned();
            let kept: String = text
                .lines()
                .filter(|line| {
                    !(line.starts_with("#EXT-X-MEDIA:") && line.contains("TYPE=AUDIO"))
                })
                .map(|line| format!("{line}\n"))
                .collect();
            *master = kept.into_bytes();
        }
        warn!("FCUP audio playlist did not arrive; continuing without audio");
        let _ = self.pump(&mut state);
    }

    /// Resolve a short `/seg/<id>` path to the original segment URL.
    pub fn segment(&self, path: &str) -> Option<String> {
        let id = path.strip_prefix("/seg/")?.split('.').next()?;
        self.lock().segments.get(id).cloned()
    }

    /// Replace long segment and init-map URLs with short `/seg/<id>` paths.
    /// FFmpeg's HLS parser rejects playlists whose lines exceed its internal
    /// URL buffer; YouTube segment URLs are far longer than that.
    pub fn shorten_playlist(&self, data: &[u8]) -> Vec<u8> {
        let Ok(text) = std::str::from_utf8(data) else {
            return data.to_vec();
        };
        let mut state = self.lock();
        let text = trim_playlist(text, state.start);
        let mut out = String::with_capacity(text.len());
        for line in text.lines() {
            let url = if line.starts_with("#EXT-X-MAP:") || line.starts_with("#EXT-X-KEY:") {
                attribute(line, "URI=")
            } else if !line.starts_with('#')
                && (line.starts_with("http://") || line.starts_with("https://"))
            {
                Some(line.to_owned())
            } else {
                None
            };
            if let Some(url) = url {
                let mut hasher = DefaultHasher::new();
                url.hash(&mut hasher);
                let id = format!("{:016x}", hasher.finish());
                state.segments.insert(id.clone(), url.clone());
                out.push_str(&line.replace(&url, &format!("/seg/{id}.ts")));
            } else {
                out.push_str(line);
            }
            out.push(char::from(10));
        }
        out.into_bytes()
    }

    /// Trim the media playlist to the AirPlay start position without
    /// rewriting segment URLs. GStreamer's hlsdemux handles long YouTube
    /// URLs natively, so it needs no `/seg` indirection.
    pub fn prepare_playlist(&self, data: &[u8]) -> Vec<u8> {
        // The whole media playlist is served. Dropping the segments before
        // the AirPlay start position made the local player start faster, but
        // it also removed the seekable range before that point: a seek made
        // in the TV window then failed in `hlsdemux2` and GStreamer reported
        // a position far beyond the media (`835500000` seconds), which froze
        // the sender's scrubber. The player is told `--start=` and seeks the
        // complete playlist instead.
        data.to_vec()
    }

    /// A playlist for the local HLS reader, looked up by request path only.
    pub fn playlist(&self, path: &str) -> Option<Vec<u8>> {
        let state = self.lock();
        state.playlists.get(path).cloned().or_else(|| {
            // ffplay may percent-encode or normalize a variant path slightly
            // differently from the FCUP response URL. Match by suffix before
            // declaring the playlist missing.
            state
                .playlists
                .iter()
                .find(|(key, _)| key.ends_with(path) || path.ends_with(key.as_str()))
                .map(|(_, body)| body.clone())
        })
    }

    /// The master's text without the playlists that have not arrived yet.
    ///
    /// `hlsdemux2` treats a 404 on a variant named by the master as a fatal
    /// "Invalid manifest", so a playlist that is still in flight — or that
    /// the sender never answers — must not be named there. Serving this
    /// starts playback with whatever is ready instead of failing the cast.
    pub fn ready_master(&self) -> Option<Vec<u8>> {
        let state = self.lock();
        let master = state.playlists.get("/master.m3u8")?;
        let text = String::from_utf8_lossy(master).into_owned();
        let arrived = |uri: &str| {
            playlist_path(uri).is_some_and(|path| state.playlists.contains_key(&path))
        };
        let mut out = String::with_capacity(text.len());
        let mut stream: Option<String> = None;
        for line in text.lines() {
            let trimmed = line.trim();
            if let Some(tag) = stream.take() {
                if !trimmed.is_empty() && !trimmed.starts_with('#') {
                    if arrived(trimmed) {
                        out.push_str(&tag);
                        out.push('\n');
                        out.push_str(line);
                        out.push('\n');
                    }
                    continue;
                }
                stream = Some(tag);
            }
            if trimmed.starts_with("#EXT-X-STREAM-INF:") {
                stream = Some(line.to_owned());
                continue;
            }
            if trimmed.starts_with("#EXT-X-MEDIA:")
                && let Some(uri) = attribute(trimmed, "URI=")
                && !arrived(&uri)
            {
                continue;
            }
            out.push_str(line);
            out.push('\n');
        }
        Some(out.into_bytes())
    }

    pub fn pending(&self) -> bool {
        self.lock().pending
    }

    /// The media playlist under `path` was requested and is still in flight.
    pub fn awaited(&self, path: &str) -> bool {
        self.lock().awaiting.as_deref() == Some(path)
    }

    /// `/stop`, TEARDOWN or a new `/play`: forget playlists, keep the socket.
    pub fn stop(&self) {
        let mut state = self.lock();
        let reverse = state.reverse.take();
        *state = State {
            reverse,
            ..State::default()
        };
    }

    fn pump(&self, state: &mut State) -> Action {
        if !state.pending {
            return Action::Ignored;
        }
        if state.request_id == 0 {
            let url = state.master_url.clone();
            return self.send(state, url);
        }
        if !state.master {
            // The master answer is still in flight; do not start the player.
            return Action::Ignored;
        }
        if state.next < state.order.len() {
            let url = state.order[state.next].0.clone();
            let path = state.order[state.next].1.clone();
            state.next += 1;
            state.awaiting = Some(path.clone());
            if state.audio_path.as_deref() == Some(path.as_str()) {
                // A sender that cannot answer this one must not hold video
                // back: the exchange continues without it after the deadline.
                state.audio_deadline = Some(Instant::now() + AUDIO_GRACE);
            }
            debug!(url, path, index = state.next, total = state.order.len(), "FCUP request media playlist");
            return self.send(state, url);
        }
        state.pending = false;
        Action::Start {
            url: format!("{}/master.m3u8", self.origin),
            position: state.start,
        }
    }

    fn send(&self, state: &mut State, url: String) -> Action {
        let Some(tx) = state.reverse.clone() else {
            return Action::NoReverse;
        };
        let request_id = state.request_id.saturating_add(1);
        let request = fcup_request(&state.session_id, request_id, &url);
        if tx.send(request).is_ok() {
            state.request_id = request_id;
            Action::Sent
        } else {
            state.reverse = None;
            Action::NoReverse
        }
    }

    fn localize(&self, state: &State, data: &[u8]) -> Option<Vec<u8>> {
        let text = std::str::from_utf8(data).ok()?;
        if state.prefix.is_empty() {
            return Some(text.as_bytes().to_vec());
        }
        Some(text.replace(&state.prefix, &self.origin).into_bytes())
    }
}

/// FCUP request over the reverse connection, as the YouTube iOS app expects:
/// a plist with the client reference, the requested URL and the playback
/// session id in both the request headers and `FCUP_Response_Headers`.
fn fcup_request(session_id: &str, request_id: u32, url: &str) -> Vec<u8> {
    let mut headers = Dictionary::new();
    headers.insert(
        "X-Playback-Session-Id".into(),
        Value::String(session_id.to_owned()),
    );
    headers.insert(
        "User-Agent".into(),
        Value::String(FCUP_USER_AGENT.to_owned()),
    );
    let mut request = Dictionary::new();
    request.insert("FCUP_Response_ClientInfo".into(), Value::Integer(1.into()));
    request.insert(
        "FCUP_Response_ClientRef".into(),
        Value::Integer(40_030_004.into()),
    );
    request.insert(
        "FCUP_Response_RequestID".into(),
        Value::Integer(i64::from(request_id).into()),
    );
    request.insert(
        "FCUP_Response_URL".into(),
        Value::String(url.to_owned()),
    );
    request.insert("sessionID".into(), Value::Integer(1.into()));
    request.insert("FCUP_Response_Headers".into(), Value::Dictionary(headers));
    let mut root = Dictionary::new();
    root.insert("sessionID".into(), Value::Integer(1.into()));
    root.insert(
        "type".into(),
        Value::String("unhandledURLRequest".into()),
    );
    root.insert("request".into(), Value::Dictionary(request));
    let mut body = Vec::new();
    Value::Dictionary(root)
        .to_writer_xml(&mut body)
        .expect("FCUP plist serialization to memory cannot fail");
    let mut out = format!(
        "POST /event HTTP/1.1\r\nX-Apple-Session-ID: {session_id}\r\nContent-Type: text/x-apple-plist+xml\r\nContent-Length: {}\r\n\r\n",
        body.len()
    )
    .into_bytes();
    out.extend_from_slice(&body);
    out
}

/// One `#EXT-X-STREAM-INF` entry and the URI line that follows it.
struct MasterVariant {
    tag: String,
    uri: String,
    bandwidth: Option<u64>,
    height: Option<u32>,
    frame_rate: Option<f64>,
    muxed: bool,
    avc: bool,
    /// `AUDIO` group the variant names, if any.
    audio_group: Option<String>,
}

/// One `#EXT-X-MEDIA:TYPE=AUDIO` rendition offered by the master.
///
/// A video-only variant carries no sound by itself: the master has to keep the
/// rendition line that names its audio group, otherwise the player receives a
/// silent video track.
struct AudioRendition {
    group: String,
    line: String,
    uri: String,
    default: bool,
}

/// Pick the variant the local fetcher will pick and build a master that
/// contains only it and one audio rendition. `None` means the master has no
/// stream-inf variants, so the caller keeps the old fetch-everything path.
/// Drop segments before the AirPlay start position. ffplay then opens the
/// playlist at the requested segment without an input seek, which would scan
/// the whole HLS timeline first.
fn trim_playlist(text: &str, start: f64) -> String {
    if start <= 0.0 {
        return text.to_owned();
    }
    let mut out = String::with_capacity(text.len());
    let mut time = 0.0_f64;
    let mut skipped = 0_u64;
    let mut sequence: Option<u64> = None;
    let mut inf: Option<&str> = None;
    let mut emitted_sequence = false;
    for line in text.lines() {
        if let Some(value) = line.strip_prefix("#EXT-X-MEDIA-SEQUENCE:") {
            sequence = value.trim().parse().ok();
            continue;
        }
        if line.starts_with("#EXTINF:") {
            inf = Some(line);
            continue;
        }
        let segment = !line.starts_with('#')
            && (line.starts_with("http://")
                || line.starts_with("https://")
                || line.starts_with("/seg/"));
        if segment {
            let duration = inf
                .and_then(|tag| tag.trim_start_matches("#EXTINF:").split(',').next())
                .and_then(|value| value.trim().parse::<f64>().ok())
                .unwrap_or(0.0);
            if time + duration <= start {
                time += duration;
                skipped += 1;
                inf = None;
                continue;
            }
            if skipped > 0 && !emitted_sequence {
                if let Some(sequence) = sequence {
                    out.push_str(&format!("#EXT-X-MEDIA-SEQUENCE:{}
", sequence + skipped));
                }
                emitted_sequence = true;
            }
            if let Some(tag) = inf.take() {
                out.push_str(tag);
                out.push(char::from(10));
            }
            out.push_str(line);
            out.push(char::from(10));
            time += duration;
            continue;
        }
        out.push_str(line);
        out.push(char::from(10));
    }
    out
}

fn select_master(
    text: &str,
    prefix: &str,
    origin: &str,
    max_bandwidth: u64,
) -> Option<(Vec<u8>, Vec<(String, String)>)> {
    let mut variants: Vec<MasterVariant> = Vec::new();
    let mut audio: Vec<AudioRendition> = Vec::new();
    let mut global: Vec<String> = Vec::new();
    let mut pending: Option<String> = None;
    for line in text.lines() {
        let line = line.trim();
        if line.starts_with("#EXT-X-MEDIA:") {
            if any_attribute(line, "TYPE=").as_deref() == Some("AUDIO")
                && let Some(uri) = attribute(line, "URI=")
                && let Some(group) = any_attribute(line, "GROUP-ID=")
            {
                audio.push(AudioRendition {
                    group,
                    line: line.to_owned(),
                    uri,
                    default: any_attribute(line, "DEFAULT=").as_deref() == Some("YES"),
                });
            }
            continue;
        }
        if line.starts_with("#EXT-X-STREAM-INF:") {
            pending = Some(line.to_owned());
            continue;
        }
        if !line.starts_with('#') && line.contains(".m3u8") {
            if let Some(tag) = pending.take() {
                let codecs = attribute(&tag, "CODECS=").unwrap_or_default();
                variants.push(MasterVariant {
                    bandwidth: number_attribute(&tag, "BANDWIDTH="),
                    height: resolution_height(&tag),
                    frame_rate: attribute(&tag, "FRAME-RATE=")
                        .and_then(|value| value.parse().ok()),
                    muxed: is_muxed(&codecs),
                    avc: codecs.contains("avc1"),
                    audio_group: any_attribute(&tag, "AUDIO="),
                    tag,
                    uri: line.to_owned(),
                });
            }
            continue;
        }
        if line.starts_with("#EXT-X-VERSION:") || line == "#EXT-X-INDEPENDENT-SEGMENTS" {
            global.push(line.to_owned());
        }
    }
    if variants.is_empty() {
        return None;
    }
    // Honour the configured bitrate cap first: it exists for slow links, so a
    // variant above it is worse than a smaller one below it.
    let within_cap: Vec<&MasterVariant> = variants
        .iter()
        .filter(|variant| variant.bandwidth.is_none_or(|bandwidth| bandwidth <= max_bandwidth))
        .collect();
    let pool = if within_cap.is_empty() {
        variants.iter().collect::<Vec<_>>()
    } else {
        within_cap
    };
    // Software decoding should not be handed a 1440p/4K stream just because
    // its bitrate is below the cap. Prefer the highest resolution up to 1080p,
    // then the highest frame rate, then bitrate.
    let fits: Vec<&MasterVariant> = pool
        .iter()
        .copied()
        .filter(|variant| variant.height.is_none_or(|height| height <= 1080))
        .collect();
    let pool = if fits.is_empty() { pool } else { fits };
    // Prefer H.264: YouTube also publishes VP9/AV1 variants, which on this
    // class of hardware decode in software and delay the first frame. The
    // audio rendition is requested separately, so a video-only AVC variant is
    // fine.
    let avc: Vec<&MasterVariant> = pool.iter().copied().filter(|variant| variant.avc).collect();
    let choose = if avc.is_empty() { &pool } else { &avc };
    let chosen = choose
        .iter()
        .copied()
        .max_by(|a, b| {
            a.height
                .cmp(&b.height)
                .then(a.frame_rate.partial_cmp(&b.frame_rate).unwrap_or(std::cmp::Ordering::Equal))
                .then(a.bandwidth.cmp(&b.bandwidth))
        })
        .or_else(|| variants.first())?;

    let mut out = String::from("#EXTM3U\n");
    for tag in &global {
        out.push_str(tag);
        out.push('\n');
    }
    // A variant whose CODECS name audio already carries its sound; otherwise
    // the rendition named by its AUDIO group has to stay in the master, or the
    // player plays the video without any audio track. `playbin3` prerolls only
    // after every declared rendition arrived, so the same playlist is also
    // requested over FCUP below.
    // A variant that names an AUDIO group takes its sound from that group even
    // when CODECS also lists an audio codec: Kaltura publishes
    // `CODECS="hvc1...,mp4a..."` on variants whose audio is a separate
    // rendition. Trusting CODECS here dropped the rendition and left the
    // player with a silent video track. Only a variant without a group may
    // be carrying muxed audio.
    let rendition = if let Some(group) = chosen.audio_group.as_deref() {
        audio
            .iter()
            .filter(|rendition| rendition.group == group)
            .max_by_key(|rendition| rendition.default)
    } else if chosen.muxed {
        None
    } else {
        (audio.len() == 1).then(|| &audio[0])
    };
    debug!(
        variants = variants.len(),
        renditions = audio.len(),
        audio_group = chosen.audio_group.as_deref().unwrap_or(""),
        muxed = chosen.muxed,
        attached = rendition.is_some(),
        "FCUP master selection"
    );
    // Video first: the sender answers one FCUP request at a time, and the
    // video playlist is what the cast cannot do without. The audio rendition
    // is requested right after it and is dropped if it never arrives.
    let mut video_entry: Option<(String, String)> = None;
    let mut audio_order: Vec<(String, String)> = Vec::new();
    let mut tag = chosen.tag.clone();
    // Every playlist the served master names is rewritten to this receiver's
    // origin, even when the sender wrote an absolute URI outside the master's
    // prefix. Leaving such a URI untouched made the player fetch it straight
    // from the CDN (or ignore the `yp://`/`mlhls://` scheme entirely), while
    // the same playlist was never requested over FCUP: the variant then
    // arrived without its separate audio rendition (`STREAMS audio=0`).
    if let Some(rendition) = rendition {
        if chosen.audio_group.is_none()
            && let Some(colon) = tag.find(':')
        {
            tag.insert_str(colon + 1, &format!("AUDIO=\"{}\",", rendition.group));
        }
        let absolute = absolute_playlist_uri(&rendition.uri, prefix);
        match playlist_path(&absolute) {
            Some(path) => {
                let local = format!("{origin}{path}");
                out.push_str(&rendition.line.replace(&rendition.uri, &local));
                out.push('\n');
                if !audio_order.iter().any(|(_, seen)| *seen == path) {
                    debug!(path, group = %rendition.group, "FCUP audio rendition served locally");
                    audio_order.push((absolute, path));
                }
            }
            None => {
                // Without a path there is nothing to serve or request; keep
                // the sender's line so the player can still try it itself.
                warn!(group = %rendition.group, "FCUP audio rendition has no servable path");
                out.push_str(&rendition.line);
                out.push('\n');
            }
        }
    }
    let absolute = absolute_playlist_uri(&chosen.uri, prefix);
    if let Some(path) = playlist_path(&absolute) {
        let local = format!("{origin}{path}");
        out.push_str(&tag.replace(&chosen.uri, &local));
        out.push('\n');
        out.push_str(&local);
        out.push('\n');
        video_entry = Some((absolute, path));
    }
    let mut order = Vec::new();
    if let Some(video) = video_entry {
        order.push(video);
    }
    for entry in audio_order {
        if !order.iter().any(|(_, seen)| *seen == entry.1) {
            order.push(entry);
        }
    }
    if order.is_empty() {
        return None;
    }
    Some((out.into_bytes(), order))
}

fn absolute_playlist_uri(uri: &str, prefix: &str) -> String {
    if uri.contains("://") {
        return uri.to_owned();
    }
    if uri.starts_with('/') {
        // Kaltura/Yandex masters use root-relative media URIs. Resolving them
        // against the master's directory produced `.../ts=.../vod/...`, a URL
        // the sender never answers; root-relative means scheme://host only.
        let origin = prefix
            .split_once("://")
            .map(|(scheme, rest)| {
                format!("{scheme}://{}", rest.split('/').next().unwrap_or_default())
            })
            .unwrap_or_default();
        return format!("{origin}{uri}");
    }
    {
        // `prefix` can be the full master URL rather than its directory.
        // Joining directly produced `.../master.m3u8/vod/...`, which the
        // sender never answers. Resolve relative URIs against the master's
        // directory instead.
        let base = prefix
            .split(['?', '#'])
            .next()
            .unwrap_or(prefix)
            .trim_end_matches('/');
        let base = if base.ends_with(".m3u8") {
            base.rsplit_once('/').map_or(base, |(dir, _)| dir)
        } else {
            base
        };
        format!("{}/{}", base, uri.trim_start_matches('/'))
    }
}

fn resolution_height(line: &str) -> Option<u32> {
    let value = attribute(line, "RESOLUTION=")?;
    value.rsplit_once('x')?.1.parse().ok()
}

fn number_attribute(line: &str, key: &str) -> Option<u64> {
    let start = line.find(key)? + key.len();
    let rest = &line[start..];
    let end = rest
        .find(|c: char| !c.is_ascii_digit())
        .unwrap_or(rest.len());
    rest[..end].parse().ok()
}

/// FairPlay material: the `SAMPLE-AES` key method and the `skd://` key URI
/// Apple uses for licensed video. Only the marker is inspected; key material
/// and key URIs are never parsed, stored or logged.
/// A media playlist, as opposed to a master: it lists segments rather than
/// stream variants. Used to tell a repeated master answer from the media
/// answer that arrived under the master's URL.
fn is_media_playlist(data: &[u8]) -> bool {
    let Ok(text) = std::str::from_utf8(data) else {
        return false;
    };
    !text.contains("#EXT-X-STREAM-INF:")
        && (text.contains("#EXTINF:") || text.contains("#EXT-X-TARGETDURATION:"))
}

fn uses_drm(data: &[u8]) -> bool {
    [
        &b"SAMPLE-AES"[..],
        &b"com.apple.streamingkeydelivery"[..],
        &b"skd://"[..],
    ]
    .iter()
    .any(|needle| data.windows(needle.len()).any(|window| window == *needle))
}

fn is_muxed(codecs: &str) -> bool {
    let video = ["avc1", "hvc1", "hev1", "vp09", "av01"]
        .iter()
        .any(|codec| codecs.contains(codec));
    let audio = ["mp4a", "ac-3", "ec-3", "opus"]
        .iter()
        .any(|codec| codecs.contains(codec));
    video && audio
}

/// Playlist URIs in a master playlist: plain URI lines and the `URI=` of
/// `EXT-X-MEDIA` / `EXT-X-I-FRAME-STREAM-INF` tags.
fn playlist_uris(line: &str) -> Vec<String> {
    let line = line.trim();
    if line.is_empty() {
        return Vec::new();
    }
    if line.starts_with('#') {
        let uri_tag = line.starts_with("#EXT-X-MEDIA:")
            || line.starts_with("#EXT-X-I-FRAME-STREAM-INF:");
        return if uri_tag {
            attribute(line, "URI=").into_iter().collect()
        } else {
            Vec::new()
        };
    }
    if line.contains(".m3u8") {
        vec![line.to_owned()]
    } else {
        Vec::new()
    }
}

fn attribute(line: &str, key: &str) -> Option<String> {
    let start = line.find(key)? + key.len();
    let rest = line[start..].strip_prefix('"').unwrap_or(&line[start..]);
    let end = rest.find('"')?;
    Some(rest[..end].to_owned())
}

/// Like [`attribute`], but also accepts an unquoted value. Senders write
/// `TYPE=AUDIO` and `DEFAULT=YES` both with and without quotes, and an
/// unquoted value ends at the next comma, not at the next quote.
fn any_attribute(line: &str, key: &str) -> Option<String> {
    let start = line.find(key)? + key.len();
    let rest = &line[start..];
    if let Some(quoted) = rest.strip_prefix('"') {
        let end = quoted.find('"')?;
        return Some(quoted[..end].to_owned());
    }
    let end = rest.find(',').unwrap_or(rest.len());
    Some(rest[..end].trim().to_owned())
}

/// Local path of the audio rendition declared by a served master, if any.
fn master_audio_path(master: &[u8]) -> Option<String> {
    let text = std::str::from_utf8(master).ok()?;
    text.lines()
        .filter(|line| line.starts_with("#EXT-X-MEDIA:"))
        .filter(|line| line.contains("TYPE=AUDIO"))
        .find_map(|line| attribute(line, "URI="))
        .and_then(|uri| playlist_path(&uri))
}

/// Local request path for a playlist URI; only absolute URIs have one.
fn playlist_path(url: &str) -> Option<String> {
    let url = url.split('?').next().unwrap_or(url);
    if !url.contains("://") {
        return None;
    }
    let rest = url.split_once("://")?.1;
    let slash = rest.find('/')?;
    let path = rest[slash..].to_owned();
    if path.starts_with('/') && path.ends_with(".m3u8") {
        Some(path)
    } else {
        None
    }
}

/// YouTube sometimes sends a condensed playlist: segment lines start with
/// `PREFIX` and the parameters are encoded as extra path components. Expand
/// it before the local player reads it; malformed input is returned verbatim.
fn expand_condensed(data: &[u8]) -> Vec<u8> {
    let Ok(text) = std::str::from_utf8(data) else {
        return data.to_vec();
    };
    let Some(header) = text
        .lines()
        .find(|line| line.starts_with("#YT-EXT-CONDENSED-URL:"))
    else {
        return data.to_vec();
    };
    let (Some(base), Some(params), Some(prefix)) = (
        attribute(header, "BASE-URI="),
        attribute(header, "PARAMS="),
        attribute(header, "PREFIX="),
    ) else {
        return data.to_vec();
    };
    let params: Vec<&str> = params.split(',').filter(|param| !param.is_empty()).collect();
    if base.is_empty() || prefix.is_empty() || params.is_empty() {
        return data.to_vec();
    }
    let mut out = String::with_capacity(text.len() * 2);
    for line in text.lines() {
        if line.starts_with('#') || line.trim().is_empty() {
            out.push_str(line);
            out.push('\n');
            continue;
        }
        let Some(at) = line.find(&prefix) else {
            out.push_str(line);
            out.push('\n');
            continue;
        };
        let rest = &line[at + prefix.len()..];
        let parts: Vec<&str> = rest.splitn(params.len(), '/').collect();
        if parts.len() != params.len() || parts.iter().any(|part| part.is_empty()) {
            out.push_str(line);
            out.push('\n');
            continue;
        }
        out.push_str(&line[..at]);
        out.push_str(&base);
        for (param, part) in params.iter().zip(parts.iter()) {
            out.push('/');
            out.push_str(param);
            out.push('/');
            out.push_str(part);
        }
        out.push('\n');
    }
    out.into_bytes()
}

#[cfg(test)]
mod tests {
    use super::*;

    fn action(url: &str, data: &[u8]) -> Vec<u8> {
        let mut params = Dictionary::new();
        params.insert("FCUP_Response_URL".into(), url.into());
        params.insert("FCUP_Response_Data".into(), Value::Data(data.to_vec()));
        let mut root = Dictionary::new();
        root.insert("type".into(), "unhandledURLResponse".into());
        root.insert("params".into(), Value::Dictionary(params));
        let mut out = Vec::new();
        Value::Dictionary(root).to_writer_binary(&mut out).unwrap();
        out
    }

    #[test]
    fn fcup_asks_for_master_then_media_and_starts_the_local_player() {
        let fcup = Fcup::new(7260, u64::MAX);
        let (tx, mut rx) = mpsc::unbounded_channel();
        fcup.attach(tx);
        assert!(fcup.begin("mlhls://localhost/master.m3u8", 12.5, "session-1"));
        let request = String::from_utf8(rx.try_recv().unwrap()).unwrap();
        assert!(request.starts_with("POST /event HTTP/1.1\r\n"));
        assert!(request.contains("X-Apple-Session-ID: session-1\r\n"));
        let body = request.split("\r\n\r\n").nth(1).unwrap();
        let value = rtsp::plist::parse(body.as_bytes()).unwrap();
        let request = value.as_dictionary().unwrap()["request"]
            .as_dictionary()
            .unwrap();
        assert_eq!(
            request["FCUP_Response_URL"].as_string(),
            Some("mlhls://localhost/master.m3u8")
        );

        let master = b"#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=100\nmlhls://localhost/itag/1/mediadata.m3u8\n";
        assert!(matches!(
            fcup.action(&action("mlhls://localhost/master.m3u8", master)),
            Action::Sent
        ));
        let request = String::from_utf8(rx.try_recv().unwrap()).unwrap();
        assert!(request.contains("FCUP_Response_URL"));
        assert!(request.contains("mlhls://localhost/itag/1/mediadata.m3u8"));
        let served = String::from_utf8(fcup.playlist("/master.m3u8").unwrap()).unwrap();
        assert!(served.contains("http://localhost:7260/itag/1/mediadata.m3u8"));

        let media = b"#EXTM3U\n#EXTINF:4,\nseg.ts\n#EXT-X-ENDLIST\n";
        match fcup.action(&action("http://localhost:7260/itag/1/mediadata.m3u8", media)) {
            Action::Start { url, position } => {
                assert_eq!(url, "http://localhost:7260/master.m3u8");
                assert_eq!(position, 12.5);
            }
            _ => panic!("media playlist must start playback"),
        }
        assert!(fcup.playlist("/itag/1/mediadata.m3u8").is_some());
    }

    #[test]
    fn condensed_youtube_playlist_is_expanded() {
        let data = b"#EXTM3U\n#YT-EXT-CONDENSED-URL:BASE-URI=\"https://cdn.example\",PARAMS=\"p1,p2\",PREFIX=\"s/\"\n#EXTINF:4,\ns/abc/def\n";
        let expanded = String::from_utf8(expand_condensed(data)).unwrap();
        assert!(
            expanded.contains("https://cdn.example/p1/abc/p2/def"),
            "{expanded}"
        );
    }

    #[test]
    fn malformed_action_is_refused() {
        let fcup = Fcup::new(7000, u64::MAX);
        assert!(matches!(fcup.action(b"not a plist"), Action::Invalid));
        let (tx, _rx) = mpsc::unbounded_channel();
        fcup.attach(tx);
        assert!(fcup.begin("mlhls://localhost/master.m3u8", 0.0, "s"));
        assert!(matches!(
            fcup.action(&action("mlhls://localhost/master.m3u8", b"#EXTM3U\n")),
            Action::Start { .. }
        ));
    }
    #[test]
    fn a_variant_that_names_a_group_uses_it_even_with_audio_in_codecs() {
        // Kaltura lists `mp4a` on a video-only variant; the sound is the
        // rendition, so dropping it played the film silently.
        let master = b"#EXTM3U\n#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",DEFAULT=YES,URI=\"mlhls://localhost/audio.m3u8\"\n#EXT-X-STREAM-INF:BANDWIDTH=900,CODECS=\"hvc1.2.4.L120,mp4a.40.2\",AUDIO=\"aud\"\nmlhls://localhost/video.m3u8\n";
        let (served, order) = select_master(
            std::str::from_utf8(master).unwrap(),
            "mlhls://localhost",
            "http://localhost:7260",
            u64::MAX,
        )
        .expect("master has variants");
        let served = String::from_utf8(served).unwrap();
        assert!(served.contains("audio.m3u8"), "{served}");
        assert!(served.contains("video.m3u8"), "{served}");
        assert_eq!(order.len(), 2);
        assert_eq!(order[0].1, "/video.m3u8");
        assert_eq!(order[1].1, "/audio.m3u8");
    }

    #[test]
    fn a_muxed_variant_without_a_group_gets_no_second_track() {
        let master = b"#EXTM3U\n#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",DEFAULT=YES,URI=\"mlhls://localhost/audio.m3u8\"\n#EXT-X-STREAM-INF:BANDWIDTH=900,CODECS=\"avc1.4d401f,mp4a.40.2\"\nmlhls://localhost/muxed.m3u8\n";
        let (served, order) = select_master(
            std::str::from_utf8(master).unwrap(),
            "mlhls://localhost",
            "http://localhost:7260",
            u64::MAX,
        )
        .expect("master has variants");
        let served = String::from_utf8(served).unwrap();
        assert!(!served.contains("audio.m3u8"), "{served}");
        assert_eq!(order.len(), 1);
    }

    #[test]
    fn a_rendition_from_another_group_is_not_attached() {
        let master = b"#EXTM3U\n#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"commentary\",DEFAULT=YES,URI=\"mlhls://localhost/commentary.m3u8\"\n#EXT-X-STREAM-INF:BANDWIDTH=900,CODECS=\"avc1.4d401f\",AUDIO=\"aud\"\nmlhls://localhost/video.m3u8\n";
        let (served, order) = select_master(
            std::str::from_utf8(master).unwrap(),
            "mlhls://localhost",
            "http://localhost:7260",
            u64::MAX,
        )
        .expect("master has variants");
        let served = String::from_utf8(served).unwrap();
        assert!(!served.contains("commentary.m3u8"), "{served}");
        assert_eq!(order.len(), 1);
    }

    #[test]
    fn a_fairplay_media_playlist_marks_the_session_as_drm() {
        let fcup = Fcup::new(7260, u64::MAX);
        let (tx, mut rx) = mpsc::unbounded_channel();
        fcup.attach(tx);
        assert!(fcup.begin("mlhls://localhost/master.m3u8", 0.0, "session-drm"));
        let _ = rx.try_recv();
        let master = b"#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=900,CODECS=\"avc1.4d401f\"\nmlhls://localhost/index.m3u8\n";
        assert!(matches!(
            fcup.action(&action("mlhls://localhost/master.m3u8", master)),
            Action::Sent
        ));
        assert!(!fcup.drm(), "a clear master must stay playable");
        let media = b"#EXTM3U\n#EXT-X-KEY:METHOD=SAMPLE-AES,URI=\"skd://asset\"\n#EXTINF:4,\nseg.ts\n#EXT-X-ENDLIST\n";
        let _ = fcup.action(&action("http://localhost:7260/index.m3u8", media));
        assert!(fcup.drm(), "a FairPlay key line must mark the session");
    }

    #[test]
    fn the_bandwidth_cap_is_respected() {
        let master = b"#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=1000000,CODECS=\"avc1\"\nmlhls://localhost/low.m3u8\n#EXT-X-STREAM-INF:BANDWIDTH=20000000,CODECS=\"avc1\"\nmlhls://localhost/high.m3u8\n";
        let (served, _) = select_master(
            std::str::from_utf8(master).unwrap(),
            "mlhls://localhost",
            "http://localhost:7260",
            8_000_000,
        )
        .expect("master has variants");
        let served = String::from_utf8(served).unwrap();
        assert!(served.contains("low.m3u8"), "{served}");
        assert!(!served.contains("high.m3u8"), "{served}");
    }

    #[test]
    fn an_unanswered_audio_playlist_falls_back_to_silent_video() {
        let fcup = Fcup::new(7260, u64::MAX);
        let (tx, mut rx) = mpsc::unbounded_channel();
        fcup.attach(tx);
        assert!(fcup.begin("mlhls://localhost/master.m3u8", 0.0, "session-slow"));
        let _ = rx.try_recv();
        let master = b"#EXTM3U\n#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",DEFAULT=YES,URI=\"mlhls://localhost/audio.m3u8\"\n#EXT-X-STREAM-INF:BANDWIDTH=900,CODECS=\"avc1\",AUDIO=\"aud\"\nmlhls://localhost/video.m3u8\n";
        assert!(matches!(
            fcup.action(&action("mlhls://localhost/master.m3u8", master)),
            Action::Sent
        ));
        // Video is asked first; the audio rendition follows it.
        let request = String::from_utf8(rx.try_recv().unwrap()).unwrap();
        assert!(request.contains("mlhls://localhost/video.m3u8"));
        let video = b"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1.0,\nseg0.ts\n";
        assert!(matches!(
            fcup.action(&action("mlhls://localhost/video.m3u8", video)),
            Action::Sent
        ));
        let request = String::from_utf8(rx.try_recv().unwrap()).unwrap();
        assert!(request.contains("mlhls://localhost/audio.m3u8"));
        // The audio answer never comes: after the grace it is dropped and the
        // cast continues with silent video instead of failing.
        fcup.expire_audio_now();
        fcup.expire_audio();
        let served = String::from_utf8(fcup.playlist("/master.m3u8").unwrap()).unwrap();
        assert!(!served.contains("audio.m3u8"), "{served}");
        assert!(!fcup.pending());
    }

    #[test]
    fn master_requests_only_the_selected_variant_and_audio() {
        let master = b"#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",DEFAULT=YES,URI=\"mlhls://localhost/audio.m3u8\"\n#EXT-X-STREAM-INF:BANDWIDTH=100,CODECS=\"avc1\"\nmlhls://localhost/low.m3u8\n#EXT-X-STREAM-INF:BANDWIDTH=900,CODECS=\"avc1\"\nmlhls://localhost/high.m3u8\n";
        let (served, order) = select_master(
            std::str::from_utf8(master).unwrap(),
            "mlhls://localhost",
            "http://localhost:7260",
            u64::MAX,
        )
        .expect("master has variants");
        let served = String::from_utf8(served).unwrap();
        assert!(served.contains("http://localhost:7260/audio.m3u8"));
        assert!(served.contains("http://localhost:7260/high.m3u8"));
        assert!(!served.contains("low.m3u8"));
        assert_eq!(order.len(), 2);
        assert_eq!(order[0].1, "/high.m3u8");
        assert_eq!(order[1].1, "/audio.m3u8");
    }

    #[test]
    fn a_media_answer_under_the_master_url_is_stored_for_the_awaited_playlist() {
        let fcup = Fcup::new(7260, u64::MAX);
        let (tx, mut rx) = mpsc::unbounded_channel();
        fcup.attach(tx);
        assert!(fcup.begin("mlhls://localhost/master.m3u8", 0.0, "session-master-url"));
        let _ = rx.try_recv();
        let master = b"#EXTM3U\n#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",DEFAULT=YES,URI=\"mlhls://localhost/audio.m3u8\"\n#EXT-X-STREAM-INF:BANDWIDTH=900,CODECS=\"avc1\",AUDIO=\"aud\"\nmlhls://localhost/video.m3u8\n";
        assert!(matches!(
            fcup.action(&action("mlhls://localhost/master.m3u8", master)),
            Action::Sent
        ));
        // YouTube names the master URL again for the media answer. The video
        // variant is requested first, so the first answer lands on its path.
        let video = b"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1.0,\nseg0.ts\n";
        assert!(matches!(
            fcup.action(&action("mlhls://localhost/master.m3u8", video)),
            Action::Sent
        ));
        assert!(fcup.playlist("/video.m3u8").is_some());
        let audio = b"#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1.0,\naud0.ts\n";
        assert!(matches!(
            fcup.action(&action("mlhls://localhost/master.m3u8", audio)),
            Action::Start { .. }
        ));
        assert!(!fcup.pending());
        let served = String::from_utf8(fcup.ready_master().unwrap()).unwrap();
        assert!(served.contains("/video.m3u8"), "{served}");
        assert!(served.contains("/audio.m3u8"), "{served}");
    }

    #[test]
    fn a_rendition_on_another_host_is_served_from_this_receiver() {
        let master = b"#EXTM3U\n#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",DEFAULT=YES,URI=\"https://cdn.example/audio/a1.m3u8\"\n#EXT-X-STREAM-INF:BANDWIDTH=900,CODECS=\"hvc1\",AUDIO=\"aud\"\nhttps://cdn.example/video/v1.m3u8\n";
        let (served, order) = select_master(
            std::str::from_utf8(master).unwrap(),
            "yp://strm.example/dir",
            "http://localhost:7260",
            u64::MAX,
        )
        .expect("master has variants");
        let served = String::from_utf8(served).unwrap();
        assert!(served.contains("http://localhost:7260/audio/a1.m3u8"), "{served}");
        assert!(served.contains("http://localhost:7260/video/v1.m3u8"), "{served}");
        assert_eq!(order.len(), 2);
        assert_eq!(order[0].1, "/video/v1.m3u8");
        assert_eq!(order[1].1, "/audio/a1.m3u8");
    }

    #[test]
    fn a_repeated_master_answer_does_not_end_the_exchange() {
        let fcup = Fcup::new(7260, u64::MAX);
        let (tx, mut rx) = mpsc::unbounded_channel();
        fcup.attach(tx);
        assert!(fcup.begin("mlhls://localhost/master.m3u8", 0.0, "session-repeat"));
        let _ = rx.try_recv();
        let master = b"#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=900,CODECS=\"avc1\"\nmlhls://localhost/video.m3u8\n";
        assert!(matches!(
            fcup.action(&action("mlhls://localhost/master.m3u8", master)),
            Action::Sent
        ));
        assert!(matches!(
            fcup.action(&action("mlhls://localhost/master.m3u8", master)),
            Action::Ignored
        ));
        assert!(fcup.pending());
    }
}
