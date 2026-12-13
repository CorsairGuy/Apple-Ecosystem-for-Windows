//! Sound output for AirPlay audio on Windows.
//!
//! The receiver hands decoded stereo PCM to an `audio::Sink`. The core crate
//! `audio` also has a cpal sink, but it opens the device silently: nothing in
//! the log says which device was chosen, and a WASAPI stream that reports
//! "configuration is no longer valid" stays dead for the rest of the session.
//!
//! This sink does the same job with what the owner needs to see:
//!
//! * the resolved device name **and its Windows endpoint id**, the format the
//!   card mixes at, and the endpoint's own volume and mute, so a monitor whose
//!   HDMI output is muted or at nought is told apart from a silent decoder;
//! * the sender's AirPlay volume, which this sink applies itself, so the peak
//!   it counts is the decoder's own output and not something a volume has
//!   already flattened to zero;
//! * how many frames reached the card and what peak they carried, per window,
//!   so a silent decoder is told apart from a silent speaker;
//! * rebuild of the stream after a device or format change.
//!
//! The sender's volume is applied here and not by the core (`set_volume` takes
//! it over). A value at or below the bottom of the range -- the sender's mute,
//! which iOS sends as -144 dB -- would otherwise multiply every sample by zero
//! and leave a fully working decoder sounding like silence. Such a value is
//! reported and played at full level instead; the Windows volume of the
//! endpoint sets the loudness.

use std::collections::VecDeque;
use std::io;
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant};

use audio::Sink;
use cpal::traits::{DeviceTrait, HostTrait, StreamTrait};
use tracing::{info, warn};

/// AirPlay audio is stereo.
const CHANNELS: usize = 2;
/// How often the sink reports its counters.
const STATS: Duration = Duration::from_secs(5);

struct Shared {
    queue: Mutex<VecDeque<i16>>,
    space: Condvar,
    capacity: usize,
    /// Frames inside the card buffer (last callback size).
    device_frames: AtomicU32,
    closed: AtomicBool,
    /// The stream asked to be rebuilt (the error callback fired).
    rebuild: AtomicBool,
    error: Mutex<Option<String>>,
    /// The device cpal actually opened.
    resolved: Mutex<String>,
    /// The Windows endpoint id of that device.
    endpoint: Mutex<String>,
    written: AtomicU64,
    /// Peak of the decoder's own samples, before the sender's volume.
    peak_in: AtomicU32,
    peak: AtomicU32,
    underruns: AtomicU64,
    rebuilds: AtomicU64,
}

impl Shared {
    fn new(capacity: usize) -> Shared {
        Shared {
            queue: Mutex::new(VecDeque::with_capacity(capacity)),
            space: Condvar::new(),
            capacity,
            device_frames: AtomicU32::new(0),
            closed: AtomicBool::new(false),
            rebuild: AtomicBool::new(false),
            error: Mutex::new(None),
            resolved: Mutex::new(String::new()),
            endpoint: Mutex::new(String::new()),
            written: AtomicU64::new(0),
            peak_in: AtomicU32::new(0),
            peak: AtomicU32::new(0),
            underruns: AtomicU64::new(0),
            rebuilds: AtomicU64::new(0),
        }
    }

    fn resolved(&self) -> String {
        self.resolved
            .lock()
            .map(|name| name.clone())
            .unwrap_or_default()
    }

    fn endpoint(&self) -> String {
        self.endpoint
            .lock()
            .map(|id| id.clone())
            .unwrap_or_default()
    }

    fn take_error(&self) -> String {
        self.error
            .lock()
            .ok()
            .and_then(|mut slot| slot.take())
            .unwrap_or_else(|| "поток вывода сообщил об ошибке".to_string())
    }
}

/// One open device. Dropping it closes the stream.
pub struct Output {
    shared: Arc<Shared>,
    rate: u32,
    /// The name cpal reported for the opened device.
    pub device: String,
    /// The Windows endpoint id of that device: what Windows' own sound panel
    /// lists, and what is looked up to read the endpoint's volume and mute.
    pub device_id: String,
    /// The sender's volume in dB, `None` until it says one.
    sender_db: Option<f32>,
    /// The volume this sink applies to samples (see `set_volume`).
    gain_db: f32,
    volume_warned: bool,
    last_stats: Instant,
    said_first: bool,
    silent_warned: bool,
}

impl Output {
    /// Opens `device` (`default` means the system endpoint).
    ///
    /// The call returns only when a stream has started, so a caller that gets
    /// `Ok` knows the device was reached.
    pub fn open(device: &str, rate: u32, latency: Duration) -> io::Result<Output> {
        let capacity =
            (latency.as_millis().max(20) as usize * rate as usize / 1000) * CHANNELS;
        let shared = Arc::new(Shared::new(capacity));
        let (ready_tx, ready_rx) = std::sync::mpsc::channel();
        let thread_shared = shared.clone();
        let requested = device.to_string();
        std::thread::Builder::new()
            .name("audio-out".into())
            .spawn(move || run(&requested, rate, thread_shared, ready_tx))?;
        ready_rx
            .recv_timeout(Duration::from_secs(5))
            .map_err(|_| io::Error::other("поток вывода звука не ответил"))??;
        let name = shared.resolved();
        let device_id = shared.endpoint();
        // The endpoint's own state, as Windows shows it: a monitor's HDMI
        // output that is muted or at nought explains silence on its own.
        let state = endpoint_state(&device_id);
        info!(
            device = %name,
            device_id = %device_id,
            endpoint_read = state.is_some(),
            endpoint_volume_percent = state.map(|(volume, _)| (volume * 100.0).round()),
            endpoint_mute = state.map(|(_, muted)| muted),
            requested = %device,
            rate,
            "звук: устройство вывода открыто"
        );
        if let Some((volume, muted)) = state {
            if muted || volume <= 0.0 {
                warn!(
                    device = %name,
                    device_id = %device_id,
                    volume_percent = (volume * 100.0).round(),
                    muted,
                    "звук: у выходного устройства выключен звук или громкость 0"
                );
            }
        }
        Ok(Output {
            shared,
            rate,
            device: name,
            device_id,
            sender_db: None,
            gain_db: 0.0,
            volume_warned: false,
            last_stats: Instant::now(),
            said_first: false,
            silent_warned: false,
        })
    }

    fn report(&mut self) {
        let written = self.shared.written.load(Ordering::Relaxed);
        // Per window, so a stream that has gone silent now is visible now.
        let peak = self.shared.peak.swap(0, Ordering::Relaxed);
        let peak_in = self.shared.peak_in.swap(0, Ordering::Relaxed);
        let underruns = self.shared.underruns.load(Ordering::Relaxed);
        let state = endpoint_state(&self.device_id);
        info!(
            device = %self.device,
            device_id = %self.device_id,
            rate = self.rate,
            frames = written,
            seconds = written / self.rate.max(1) as u64,
            peak_decoder = peak_in,
            peak_written = peak,
            sender_db = self.sender_db.map(f64::from),
            applied_db = self.gain_db,
            endpoint_volume_percent = state.map(|(volume, _)| (volume * 100.0).round()),
            endpoint_mute = state.map(|(_, muted)| muted),
            underruns,
            "звук: вывод работает"
        );
    }
}

impl Sink for Output {
    fn sample_rate(&self) -> u32 {
        self.rate
    }

    fn write(&mut self, samples: &[i16]) -> io::Result<()> {
        if samples.is_empty() {
            return Ok(());
        }
        // What the decoder produced, before this sink's own volume: a peak of
        // zero here means the sound was lost earlier, not at the speaker.
        let peak_in = samples
            .iter()
            .map(|sample| sample.unsigned_abs() as u32)
            .max()
            .unwrap_or(0);
        self.shared.peak_in.fetch_max(peak_in, Ordering::Relaxed);
        let gain = audio::gain_q15(self.gain_db);
        let mut scaled: Vec<i16> = Vec::new();
        let samples: &[i16] = if gain >= 32768 {
            samples
        } else {
            scaled.extend_from_slice(samples);
            audio::apply_gain(&mut scaled, gain);
            &scaled
        };
        let mut rest = samples;
        {
            let mut queue = self
                .shared
                .queue
                .lock()
                .unwrap_or_else(|error| error.into_inner());
            while !rest.is_empty() {
                // The device is closing (stream teardown): do not wait for a
                // callback that will never run again.
                if self.shared.closed.load(Ordering::Relaxed) {
                    return Ok(());
                }
                let free = self.shared.capacity.saturating_sub(queue.len());
                if free < CHANNELS {
                    queue = self
                        .shared
                        .space
                        .wait_timeout(queue, Duration::from_millis(100))
                        .unwrap_or_else(|error| error.into_inner())
                        .0;
                    continue;
                }
                let n = free.min(rest.len()) / CHANNELS * CHANNELS;
                queue.extend(&rest[..n]);
                rest = &rest[n..];
            }
        }

        let frames = (samples.len() / CHANNELS) as u64;
        self.shared.written.fetch_add(frames, Ordering::Relaxed);
        let peak = samples
            .iter()
            .map(|sample| sample.unsigned_abs() as u32)
            .max()
            .unwrap_or(0);
        self.shared.peak.fetch_max(peak, Ordering::Relaxed);

        if !self.said_first && peak > 0 {
            self.said_first = true;
            info!(
                device = %self.device,
                rate = self.rate,
                peak,
                "звук: пошли первые сэмплы"
            );
        }
        if !self.silent_warned && self.shared.written.load(Ordering::Relaxed) > self.rate as u64 {
            // A full second of zeros means the decoder or the volume gave us
            // silence, not the card.
            if self.shared.peak.load(Ordering::Relaxed) == 0 {
                self.silent_warned = true;
                warn!(
                    device = %self.device,
                    "звук: в устройство идут одни нули (декодер или громкость дают тишину)"
                );
            }
        }
        if self.last_stats.elapsed() >= STATS {
            self.last_stats = Instant::now();
            self.report();
        }
        Ok(())
    }

    fn delay_frames(&mut self) -> u32 {
        let queued = self
            .shared
            .queue
            .lock()
            .map_or(0, |queue| queue.len() / CHANNELS) as u32;
        queued + self.shared.device_frames.load(Ordering::Relaxed)
    }

    fn stop(&mut self) {
        if let Ok(mut queue) = self.shared.queue.lock() {
            queue.clear();
        }
    }

    /// The sender's AirPlay volume, applied here rather than by the core: the
    /// peak logged above then belongs to the decoder and not to a volume that
    /// may already have flattened the samples to zero.
    ///
    /// A value at or below the bottom of the range (iOS sends -144 dB for its
    /// mute) is the sender saying "nothing"; applied as it stands it would
    /// silence a perfectly good stream. It is reported and played at full
    /// level instead, and the Windows volume of the monitor sets the loudness.
    fn set_volume(&mut self, db: f32) -> bool {
        let below_range = db <= -30.0;
        let applied = if below_range { 0.0 } else { db };
        if self.sender_db != Some(db) || self.gain_db != applied {
            info!(
                device = %self.device,
                sender_db = db,
                applied_db = applied,
                "звук: громкость отправителя"
            );
        }
        if below_range && !self.volume_warned {
            self.volume_warned = true;
            warn!(
                device = %self.device,
                sender_db = db,
                "звук: отправитель просит тишину (громкость на минимуме); играю в полную громкость — уровень задаёт Windows"
            );
        }
        self.sender_db = Some(db);
        self.gain_db = applied;
        true
    }
}

impl Drop for Output {
    fn drop(&mut self) {
        self.shared.closed.store(true, Ordering::Relaxed);
        self.shared.space.notify_all();
        info!(
            device = %self.device,
            frames = self.shared.written.load(Ordering::Relaxed),
            rebuilds = self.shared.rebuilds.load(Ordering::Relaxed),
            "звук: вывод закрыт"
        );
    }
}

/// The factory the receiver hands to the core: every stream gets this sink.
pub fn factory(device: &str) -> audio::SinkFactory {
    let device = device.to_string();
    audio::SinkFactory::new(move |rate, latency| {
        Ok(Box::new(Output::open(&device, rate, latency)?) as Box<dyn Sink>)
    })
}

/// Owns the cpal stream and rebuilds it when Windows invalidates it.
fn run(
    requested: &str,
    rate: u32,
    shared: Arc<Shared>,
    ready: std::sync::mpsc::Sender<io::Result<()>>,
) {
    let mut first = true;
    loop {
        if shared.closed.load(Ordering::Relaxed) {
            return;
        }
        match build(requested, rate, &shared) {
            Ok(stream) => {
                if first {
                    first = false;
                    let _ = ready.send(Ok(()));
                } else {
                    shared.rebuilds.fetch_add(1, Ordering::Relaxed);
                    info!(
                        device = %shared.resolved(),
                        "звук: поток вывода пересоздан и играет"
                    );
                }
                // Keep the stream alive until it dies or the sink is closed.
                while !shared.closed.load(Ordering::Relaxed) {
                    if shared.rebuild.swap(false, Ordering::Relaxed) {
                        warn!(
                            device = %shared.resolved(),
                            reason = %shared.take_error(),
                            "звук: устройство сообщило об ошибке, пересоздаю поток"
                        );
                        break;
                    }
                    std::thread::sleep(Duration::from_millis(100));
                }
                drop(stream);
            }
            Err(error) => {
                let text = format!("{error}");
                warn!(device = %requested, error = %text, "звук: устройство не открылось");
                if first {
                    let _ = ready.send(Err(io::Error::other(text)));
                    return;
                }
                // The device may come back (headset plugged in, endpoint
                // restored); retry without flooding the log.
                std::thread::sleep(Duration::from_secs(1));
            }
        }
    }
}

/// One output endpoint as Windows lists it, with the state shown in its sound
/// panel.
struct Endpoint {
    device: cpal::Device,
    name: String,
    /// Звук идёт по HDMI/DisplayPort в монитор или телевизор (форма-фактор
    /// Windows `DigitalAudioDisplayDevice`), а не в колонки на столе.
    display: bool,
}

/// The endpoint chosen for the sound, why, and whether it is the one the
/// settings name.
struct Choice {
    endpoint: Endpoint,
    reason: &'static str,
    matched: bool,
}

/// Имя без номера Windows («1 - ») и без скобок с драйвером: так одно и то же
/// устройство находится, когда Windows перенумеровало его или сменила
/// описание драйвера.
fn stem(name: &str) -> String {
    let name = name.trim();
    let name = match name.find(" - ") {
        Some(index) if name[..index].trim().chars().all(|c| c.is_ascii_digit()) => {
            &name[index + 3..]
        }
        _ => name,
    };
    let name = match name.rfind(" (") {
        Some(index) if name.ends_with(')') => &name[..index],
        _ => name,
    };
    name.trim().to_lowercase()
}

/// The endpoint for the settings name. A name that no longer exists must not
/// leave the sender silent: the owner's monitor is usually still there under a
/// new name (HDMI endpoints are named after the display).
fn choose_output(host: &cpal::Host, requested: &str) -> Option<Choice> {
    let endpoints: Vec<Endpoint> = host
        .output_devices()
        .ok()?
        .filter_map(|device| {
            let name = device.description().ok()?.name().to_string();
            let display = device
                .id()
                .ok()
                .and_then(|id| endpoint_form_factor(id.id()))
                == Some(DISPLAY_FORM_FACTOR);
            Some(Endpoint {
                device,
                name,
                display,
            })
        })
        .collect();
    let wanted = requested.trim();
    let as_default = wanted.is_empty() || wanted.eq_ignore_ascii_case("default");
    let default_name = host
        .default_output_device()
        .and_then(|device| device.description().ok())
        .map(|description| description.name().to_string());
    let is_default = |endpoint: &Endpoint| default_name.as_deref() == Some(endpoint.name.as_str());

    // The device the settings name, by full name, by name without the Windows
    // number, or as a part of the name.
    if !as_default {
        let lower = wanted.to_lowercase();
        let stemmed = stem(wanted);
        let direct = endpoints.iter().position(|endpoint| {
            let name = endpoint.name.to_lowercase();
            name == lower || stem(&endpoint.name) == stemmed
        });
        let partial = endpoints.iter().position(|endpoint| {
            let name = endpoint.name.to_lowercase();
            !lower.is_empty() && (name.contains(&lower) || lower.contains(&name))
        });
        if let Some(index) = direct.or(partial) {
            let endpoint = endpoints.into_iter().nth(index)?;
            return Some(Choice {
                endpoint,
                reason: "по имени из настроек",
                matched: true,
            });
        }
    }

    if endpoints.is_empty() {
        return None;
    }
    if as_default {
        let index = endpoints
            .iter()
            .position(|endpoint| is_default(endpoint))
            .unwrap_or(0);
        return Some(Choice {
            endpoint: endpoints.into_iter().nth(index)?,
            reason: "по умолчанию",
            matched: true,
        });
    }
    // The settings name is stale: the monitor was replaced, and HDMI outputs
    // are named after the display. Sound for the screen belongs to a display
    // endpoint, not to whatever Windows happens to list as default (often a
    // desktop speaker set that is muted).
    let display = endpoints.iter().position(|endpoint| endpoint.display);
    let index = display
        .or_else(|| endpoints.iter().position(|endpoint| is_default(endpoint)))
        .unwrap_or(0);
    let reason = if display.is_some() {
        "прежнего устройства нет, беру звук монитора (HDMI)"
    } else {
        "прежнего устройства нет"
    };
    Some(Choice {
        endpoint: endpoints.into_iter().nth(index)?,
        reason,
        matched: false,
    })
}

fn build(requested: &str, rate: u32, shared: &Arc<Shared>) -> io::Result<cpal::Stream> {
    let err = |error: &dyn std::fmt::Display| io::Error::other(format!("звук: {error}"));
    let host = cpal::default_host();
    let choice = choose_output(&host, requested)
        .ok_or_else(|| io::Error::other(format!("звук: нет устройства вывода «{requested}»")))?;
    let device = choice.endpoint.device;
    let name = choice.endpoint.name;
    if !choice.matched {
        // The name in the settings outlived the endpoint: the monitor was
        // replaced or renamed, and Windows lists it under a new name. Sound
        // must go on, and the log must say which device got it.
        warn!(
            requested = %requested,
            device = %name,
            reason = choice.reason,
            "звук: устройства из настроек нет в системе, играю в другое"
        );
    }
    if let Ok(mut slot) = shared.resolved.lock() {
        *slot = name.clone();
    }
    // The Windows endpoint id: the stable name of this output, unlike the
    // friendly name that Windows renumbers ("1 - ...").
    let id = device
        .id()
        .map(|id| id.id().to_string())
        .unwrap_or_default();
    if let Ok(mut slot) = shared.endpoint.lock() {
        *slot = id.clone();
    }

    info!(
        device = %name,
        device_id = %id,
        requested = %requested,
        reason = choice.reason,
        "звук: выбранное устройство"
    );

    let supported = device.default_output_config().map_err(|error| err(&error))?;
    let out_channels = supported.channels() as usize;
    let device_rate = supported.sample_rate();
    let sample_format = supported.sample_format();
    let config: cpal::StreamConfig = supported.into();
    let step = rate as f64 / device_rate.max(1) as f64;
    let state = endpoint_state(&id);
    info!(
        device = %name,
        device_rate,
        device_channels = out_channels,
        device_format = ?sample_format,
        source_rate = rate,
        mode = "shared",
        display_audio = endpoint_form_factor(&id) == Some(DISPLAY_FORM_FACTOR),
        endpoint_volume_percent = state.map(|(volume, _)| (volume * 100.0).round()),
        endpoint_mute = state.map(|(_, muted)| muted),
        "звук: формат устройства"
    );

    let mut pos = 0f64;
    let mut prev = [0f32; CHANNELS];
    let mut next = [0f32; CHANNELS];
    let callback_shared = shared.clone();
    let error_shared = shared.clone();
    let stream = device
        .build_output_stream::<f32, _, _>(
            config,
            move |out: &mut [f32], _| {
                let frames = out.len() / out_channels;
                callback_shared
                    .device_frames
                    .store(frames as u32, Ordering::Relaxed);
                let mut queue = callback_shared
                    .queue
                    .lock()
                    .unwrap_or_else(|error| error.into_inner());
                for frame in out.chunks_exact_mut(out_channels) {
                    while pos >= 1.0 {
                        pos -= 1.0;
                        prev = next;
                        if queue.len() >= CHANNELS {
                            for slot in &mut next {
                                *slot = queue.pop_front().unwrap_or(0) as f32 / 32768.0;
                            }
                        } else {
                            // The decoder is behind: the card plays a zero
                            // frame, and the counter says how often.
                            next = [0.0; CHANNELS];
                            callback_shared.underruns.fetch_add(1, Ordering::Relaxed);
                        }
                    }
                    let blend = pos as f32;
                    for (channel, sample) in frame.iter_mut().enumerate() {
                        *sample = if channel < CHANNELS {
                            prev[channel] + (next[channel] - prev[channel]) * blend
                        } else {
                            0.0
                        };
                    }
                    pos += step;
                }
                drop(queue);
                callback_shared.space.notify_all();
            },
            move |error| {
                if let Ok(mut slot) = error_shared.error.lock() {
                    *slot = Some(format!("{error}"));
                }
                error_shared.rebuild.store(true, Ordering::Relaxed);
            },
            None,
        )
        .map_err(|error| err(&error))?;
    stream.play().map_err(|error| err(&error))?;
    Ok(stream)
}

/// Every output endpoint cpal sees, with the system default first. The owner
/// needs this list when the default endpoint is not the speakers.
pub fn outputs() -> Vec<String> {
    let host = cpal::default_host();
    let default = host.default_output_device().and_then(|device| {
        device
            .description()
            .map(|description| description.name().to_string())
            .ok()
    });
    let mut listed = Vec::new();
    if let Some(default) = &default {
        listed.push(format!("{default} (по умолчанию)"));
    }
    if let Ok(devices) = host.output_devices() {
        for device in devices {
            if let Ok(description) = device.description() {
                let name = description.name().to_string();
                if Some(&name) == default.as_ref() || listed.iter().any(|item| item == &name) {
                    continue;
                }
                listed.push(name);
            }
        }
    }
    listed
}

/// The endpoint's own volume and mute as Windows shows them, read from WASAPI
/// by endpoint id. `None` means this build cannot read it or the id was not
/// found.
#[cfg(windows)]
fn endpoint_state(id: &str) -> Option<(f32, bool)> {
    if id.is_empty() {
        return None;
    }
    use windows::Win32::Media::Audio::Endpoints::IAudioEndpointVolume;
    use windows::Win32::Media::Audio::{
        eRender, IMMDeviceEnumerator, MMDeviceEnumerator, DEVICE_STATEMASK_ALL,
    };
    use windows::Win32::System::Com::{
        CoCreateInstance, CoInitializeEx, CoTaskMemFree, CLSCTX_ALL,
        COINIT_MULTITHREADED,
    };
    unsafe {
        let _ = CoInitializeEx(None, COINIT_MULTITHREADED);
        let enumerator: IMMDeviceEnumerator =
            CoCreateInstance(&MMDeviceEnumerator, None, CLSCTX_ALL).ok()?;
        let collection = enumerator
            .EnumAudioEndpoints(eRender, windows::Win32::Media::Audio::DEVICE_STATE(DEVICE_STATEMASK_ALL))
            .ok()?;
        let count = collection.GetCount().ok()?;
        for index in 0..count {
            let Ok(device) = collection.Item(index) else {
                continue;
            };
            let Ok(wide) = device.GetId() else {
                continue;
            };
            let text = wide.to_string().unwrap_or_default();
            CoTaskMemFree(Some(wide.0 as *const core::ffi::c_void));
            if !text.eq_ignore_ascii_case(id) {
                continue;
            }
            let control: IAudioEndpointVolume = device.Activate(CLSCTX_ALL, None).ok()?;
            let volume = control.GetMasterVolumeLevelScalar().ok()?;
            let muted = control.GetMute().ok()?.as_bool();
            return Some((volume, muted));
        }
    }
    None
}

#[cfg(not(windows))]
fn endpoint_state(_id: &str) -> Option<(f32, bool)> {
    None
}

/// `DigitalAudioDisplayDevice`: звук идёт по HDMI или DisplayPort в монитор.
const DISPLAY_FORM_FACTOR: u32 = 9;

/// Форма-фактор выходного устройства из Windows. По нему видно, какой
/// выход ведёт в монитор, а какой — в колонки на столе.
#[cfg(windows)]
fn endpoint_form_factor(id: &str) -> Option<u32> {
    if id.is_empty() {
        return None;
    }
    use windows::Win32::Media::Audio::{
        eRender, IMMDeviceEnumerator, MMDeviceEnumerator, DEVICE_STATEMASK_ALL,
        PKEY_AudioEndpoint_FormFactor,
    };
    use windows::Win32::System::Com::StructuredStorage::PROPVARIANT;
    use windows::Win32::System::Com::{
        CoCreateInstance, CoInitializeEx, CoTaskMemFree, CLSCTX_ALL, COINIT_MULTITHREADED, STGM_READ,
    };
    use windows::Win32::UI::Shell::PropertiesSystem::IPropertyStore;
    unsafe {
        let _ = CoInitializeEx(None, COINIT_MULTITHREADED);
        let enumerator: IMMDeviceEnumerator =
            CoCreateInstance(&MMDeviceEnumerator, None, CLSCTX_ALL).ok()?;
        let collection = enumerator
            .EnumAudioEndpoints(
                eRender,
                windows::Win32::Media::Audio::DEVICE_STATE(DEVICE_STATEMASK_ALL),
            )
            .ok()?;
        let count = collection.GetCount().ok()?;
        for index in 0..count {
            let Ok(device) = collection.Item(index) else {
                continue;
            };
            let Ok(wide) = device.GetId() else {
                continue;
            };
            let text = wide.to_string().unwrap_or_default();
            CoTaskMemFree(Some(wide.0 as *const core::ffi::c_void));
            if !text.eq_ignore_ascii_case(id) {
                continue;
            }
            let store: IPropertyStore = device.OpenPropertyStore(STGM_READ).ok()?;
            let value: PROPVARIANT = store.GetValue(&PKEY_AudioEndpoint_FormFactor).ok()?;
            return Some(value.Anonymous.Anonymous.Anonymous.ulVal);
        }
    }
    None
}

#[cfg(not(windows))]
fn endpoint_form_factor(_id: &str) -> Option<u32> {
    None
}

/// Plays a two-second tone and reports what happened. Used by
/// `apple-ecosystem.exe --audio-probe` to check the output path without a
/// phone.
pub fn probe(device: &str) -> Result<String, String> {
    let rate = 44_100;
    let mut sink = Output::open(device, rate, Duration::from_millis(100))
        .map_err(|error| format!("{error}"))?;
    let name = sink.device.clone();
    let total = rate as usize * 2;
    let mut tone = Vec::with_capacity(total * CHANNELS);
    for index in 0..total {
        let phase = 2.0 * std::f64::consts::PI * 440.0 * index as f64 / rate as f64;
        let value = (phase.sin() * 0.25 * 32767.0) as i16;
        tone.extend_from_slice(&[value, value]);
    }
    let mut written = 0usize;
    for chunk in tone.chunks(480 * CHANNELS) {
        sink.write(chunk).map_err(|error| format!("{error}"))?;
        written += chunk.len() / CHANNELS;
    }
    // Let the card drain what is already queued.
    std::thread::sleep(Duration::from_millis(300));
    let peak = sink.shared.peak.load(Ordering::Relaxed);
    let rebuilds = sink.shared.rebuilds.load(Ordering::Relaxed);
    let id = sink.device_id.clone();
    let state = endpoint_state(&id);
    let result = format!(
        "AUDIO PROBE ok device={name} device_id={id} rate={rate} frames={written} seconds={} peak={peak} rebuilds={rebuilds} endpoint_read={} endpoint_volume_percent={} endpoint_mute={} devices=[{}]",
        written / rate as usize,
        state.is_some(),
        state.map_or("-".to_string(), |(volume, _)| format!("{:.0}", volume * 100.0)),
        state.map_or("-".to_string(), |(_, muted)| muted.to_string()),
        outputs().join("; ")
    );
    drop(sink);
    Ok(result)
}
