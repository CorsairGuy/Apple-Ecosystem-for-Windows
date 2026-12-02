//! The Windows host: it creates the surfaces, executes the core's commands and
//! feeds system facts back into it.
//!
//! Nothing here chooses what to show. The core decides; this module owns the
//! wallpaper layer, the decoders, the saver hand-off, power/session events and
//! Explorer recovery.

use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, AtomicI64, Ordering};
use std::sync::mpsc::{self, Receiver, Sender, TryRecvError};
use std::sync::{Arc, Mutex, OnceLock};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

use wallpaper_core::control::ControlCommand;
use wallpaper_core::engine::{Command, Engine, EngineConfig, Event, HostState, Layer, SAVER_EASE_MS};
use wallpaper_core::session::Mode;
use wallpaper_core::monitor::MonitorRect;
use wallpaper_core::status::EngineStatus;

use windows::core::PCWSTR;
use windows::Win32::Foundation::{BOOL, HANDLE, HINSTANCE, HWND, LPARAM, LRESULT, WPARAM};
use windows::Win32::System::LibraryLoader::GetModuleHandleW;
use windows::Win32::System::RemoteDesktop::{
    WTSRegisterSessionNotification, NOTIFY_FOR_THIS_SESSION,
};
use windows::Win32::System::Threading::{CreateEventW, ResetEvent, SetEvent, WaitForSingleObject};
use windows::Win32::UI::WindowsAndMessaging::{
    CreateWindowExW, DefWindowProcW, DispatchMessageW, GetMessagePos, PeekMessageW, SetCursor,
    TranslateMessage, HCURSOR, HMENU, MSG, PM_REMOVE,
};

use crate::desktop;
use crate::devices::{self, Still, Video};
use crate::transport::HttpTransport;

const SURFACE_CLASS: &str = "WallpaperSurface";
const NOTIFY_CLASS: &str = "WallpaperNotify";
const WM_POWERBROADCAST: u32 = 0x0218;
const WM_WTSSESSION_CHANGE: u32 = 0x02B1;
const WM_ENDSESSION: u32 = 0x0016;
const PBT_APMSUSPEND: usize = 0x0004;
const PBT_APMRESUMESUSPEND: usize = 0x0007;
const PBT_APMRESUMEAUTOMATIC: usize = 0x0012;
const WTS_SESSION_LOCK: usize = 0x7;
const WTS_SESSION_UNLOCK: usize = 0x8;
const WM_INPUT_MESSAGES: [u32; 5] = [0x0200, 0x0201, 0x0204, 0x0100, 0x0104];
const WM_SETCURSOR: u32 = 0x0020;

/// The saver owns the screen and hides the pointer; the desktop layer must
/// keep the shell's arrow, so the flag lives with the surface windows instead
/// of in the process-wide `ShowCursor` counter.
static CURSOR_HIDDEN: AtomicBool = AtomicBool::new(false);

/// The screen position of the last pointer message. Showing the fullscreen
/// surface under a still pointer makes Windows deliver a move at the same
/// coordinates; without this the saver would leave the moment it appeared.
static POINTER_POS: AtomicI64 = AtomicI64::new(i64::MIN);

/// Configuration handed to a new host thread.
#[derive(Clone, Debug)]
pub struct HostOptions {
    pub config: EngineConfig,
    pub log_path: Option<PathBuf>,
}

/// Owns the running host thread.
pub struct HostHandle {
    control: Sender<ControlCommand>,
    status: Arc<Mutex<Option<EngineStatus>>>,
    logs: Arc<Mutex<Vec<String>>>,
    error: Arc<Mutex<Option<String>>>,
    join: Option<JoinHandle<()>>,
}

impl HostHandle {
    pub fn spawn(options: HostOptions) -> HostHandle {
        let (control, receiver) = mpsc::channel();
        let status = Arc::new(Mutex::new(None));
        let logs = Arc::new(Mutex::new(Vec::new()));
        let error = Arc::new(Mutex::new(None));
        let thread_status = Arc::clone(&status);
        let thread_logs = Arc::clone(&logs);
        let thread_error = Arc::clone(&error);
        let join = std::thread::Builder::new()
            .name("wallpaper-host".to_string())
            .spawn(move || {
                if let Err(failure) = run(
                    options,
                    receiver,
                    thread_status,
                    thread_logs,
                    Arc::clone(&thread_error),
                ) {
                    if let Ok(mut slot) = thread_error.lock() {
                        *slot = Some(failure);
                    }
                }
            })
            .ok();
        HostHandle {
            control,
            status,
            logs,
            error,
            join,
        }
    }

    pub fn control(&self, command: ControlCommand) {
        let _ = self.control.send(command);
    }

    pub fn status(&self) -> Option<EngineStatus> {
        self.status.lock().ok().and_then(|status| status.clone())
    }

    pub fn error(&self) -> Option<String> {
        self.error.lock().ok().and_then(|error| error.clone())
    }

    pub fn take_logs(&self) -> Vec<String> {
        self.logs
            .lock()
            .map(|mut logs| std::mem::take(&mut *logs))
            .unwrap_or_default()
    }

    pub fn stop(&mut self) {
        let _ = self.control.send(ControlCommand::Quit);
        if let Some(join) = self.join.take() {
            let _ = join.join();
        }
    }
}

impl Drop for HostHandle {
    fn drop(&mut self) {
        let _ = self.control.send(ControlCommand::Quit);
    }
}

fn event_queue() -> &'static Mutex<Vec<Event>> {
    static QUEUE: OnceLock<Mutex<Vec<Event>>> = OnceLock::new();
    QUEUE.get_or_init(|| Mutex::new(Vec::new()))
}

fn push_event(event: Event) {
    if let Ok(mut queue) = event_queue().lock() {
        queue.push(event);
    }
}

unsafe extern "system" fn surface_proc(
    hwnd: HWND,
    message: u32,
    wparam: WPARAM,
    lparam: LPARAM,
) -> LRESULT {
    if WM_INPUT_MESSAGES.contains(&message) {
        if message == 0x0200 {
            let position = unsafe { GetMessagePos() };
            let x = (position & 0xffff) as u16 as i16 as i64;
            let y = ((position >> 16) & 0xffff) as u16 as i16 as i64;
            let packed = (x << 32) | (y & 0xffff_ffff);
            if POINTER_POS.swap(packed, Ordering::Relaxed) == packed {
                return LRESULT(0);
            }
        }
        push_event(Event::Input);
        return LRESULT(0);
    }
    if message == 0x0014 {
        // WM_ERASEBKGND: the decoder owns every pixel.
        return LRESULT(1);
    }
    if message == WM_SETCURSOR {
        if CURSOR_HIDDEN.load(Ordering::Relaxed) {
            unsafe {
                SetCursor(HCURSOR(0));
            }
            return LRESULT(1);
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }
    DefWindowProcW(hwnd, message, wparam, lparam)
}

unsafe extern "system" fn notify_proc(
    hwnd: HWND,
    message: u32,
    wparam: WPARAM,
    lparam: LPARAM,
) -> LRESULT {
    match message {
        WM_POWERBROADCAST => match wparam.0 {
            PBT_APMSUSPEND => push_event(Event::Suspend),
            PBT_APMRESUMESUSPEND | PBT_APMRESUMEAUTOMATIC => push_event(Event::Resume),
            _ => {}
        },
        WM_WTSSESSION_CHANGE => match wparam.0 {
            WTS_SESSION_LOCK => push_event(Event::SessionLocked),
            WTS_SESSION_UNLOCK => push_event(Event::SessionUnlocked),
            _ => {}
        },
        WM_ENDSESSION => {
            if wparam.0 != 0 {
                push_event(Event::Stop);
            }
        }
        _ => {}
    }
    DefWindowProcW(hwnd, message, wparam, lparam)
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum SurfaceKind {
    Video,
    Still,
}

/// What the surface should do with the pipeline right now.
#[derive(Clone, Copy, PartialEq, Eq)]
enum Pace {
    /// Play at the pipeline's own 1.0 speed.
    Play,
    /// Keep the last painted frame on screen.
    Still,
    /// Present one more decoded frame now.
    Advance,
    /// Fallback (no frame stepping): play inside the duty-cycle window.
    Duty(bool),
}

/// Smooth motion for the saver transition.
///
/// The pipeline cannot re-time itself: an instant-rate seek stops it from
/// presenting frames, which looked like a hang and made the clip jump to a
/// later keyframe. Slow motion is built from whole frames instead: the
/// pipeline stays paused, and one frame at a time is painted on a cadence that
/// follows the eased speed. Pausing for a slice of every window (the previous
/// approach) produced uneven steps, and its ease always ran towards full speed,
/// so leaving the saver ended in an abrupt pause.
///
/// The ease belongs to the host, not to the core: the saver layer changes
/// instantly and the picture settles on the layer that is already visible.
struct Ease {
    rate: f64,
    target: f64,
    ease: Option<(Instant, f64)>,
    cycle_start: Instant,
    /// False once the sink refused a frame step: slow motion falls back to
    /// playing a slice of every window, which still moves but less evenly.
    step_ok: bool,
}

/// Decoded frames per second of the clips, used to space single-frame steps.
const STEP_FPS: f64 = 30.0;

impl Ease {
    fn new() -> Ease {
        Ease {
            rate: 1.0,
            target: 1.0,
            ease: None,
            cycle_start: Instant::now(),
            step_ok: true,
        }
    }

    /// Ease from the current speed towards `target` (0.0 still, 1.0 full).
    fn ease_to(&mut self, target: f64) {
        if (self.rate - target).abs() < 0.002 {
            self.rate = target;
            self.ease = None;
            return;
        }
        self.ease = Some((Instant::now(), self.rate));
        self.target = target;
    }

    /// Start the step interval now, so the frame painted at a layer change is
    /// not immediately followed by another step.
    fn prime(&mut self) {
        self.cycle_start = Instant::now();
    }

    fn rate(&self) -> f64 {
        self.rate
    }

    fn set_step_ok(&mut self, ok: bool) {
        self.step_ok = ok;
    }

    fn step_ok(&self) -> bool {
        self.step_ok
    }

    fn play(&mut self) {
        self.ease = None;
        self.rate = 1.0;
        self.target = 1.0;
    }

    /// The core asked for playback. A ramp towards full speed that a layer
    /// change just started is kept; only a plain start jumps to 1.0.
    fn resume(&mut self) {
        if self.ease.is_some() && self.target >= 0.99 {
            return;
        }
        self.play();
    }

    fn hold(&mut self) {
        self.ease = None;
        self.rate = 0.0;
        self.target = 0.0;
    }

    /// The action for this moment. Full speed plays the pipeline; slower
    /// speeds pause it and step one frame per interval, so the picture moves
    /// evenly instead of in duty-cycle bursts.
    fn step(&mut self, now: Instant) -> Pace {
        if let Some((start, from)) = self.ease {
            let t = (now.saturating_duration_since(start).as_secs_f64() * 1000.0
                / SAVER_EASE_MS)
                .clamp(0.0, 1.0);
            let eased = t * t * (3.0 - 2.0 * t);
            self.rate = from + (self.target - from) * eased;
            if t >= 1.0 {
                self.ease = None;
                self.rate = self.target;
            }
        }
        let rate = self.rate.clamp(0.0, 1.0);
        if rate >= 0.98 {
            return Pace::Play;
        }
        if !self.step_ok {
            // The sink cannot step frames. Play a slice of every window
            // instead, so the picture still slows down and never freezes for
            // the whole ease while waiting for a frame that never comes.
            const WINDOW_MS: f64 = 120.0;
            let play_ms = rate * WINDOW_MS;
            if play_ms < 12.0 {
                return Pace::Still;
            }
            let mut elapsed = now.saturating_duration_since(self.cycle_start).as_secs_f64() * 1000.0;
            if elapsed >= WINDOW_MS {
                self.cycle_start = now;
                elapsed = 0.0;
            }
            return Pace::Duty(elapsed < play_ms);
        }
        if rate <= 0.01 {
            return Pace::Still;
        }
        let interval = 1000.0 / (STEP_FPS * rate);
        let elapsed = now.saturating_duration_since(self.cycle_start).as_secs_f64() * 1000.0;
        if elapsed >= interval {
            self.cycle_start = now;
            Pace::Advance
        } else {
            Pace::Still
        }
    }
}

struct Surface {
    hwnd: HWND,
    rect: MonitorRect,
    video: Option<Video>,
    still: Option<Still>,
    kind: SurfaceKind,
    throttle: Ease,
    pace: Option<Pace>,
    /// First advance of a ramp, with the media position it started from: a
    /// step that never moves the picture is the sign that stepping does not
    /// work and the fallback has to take over.
    step_probe: Option<(Instant, f64)>,
    item: PathBuf,
    position_ms: f64,
    play: bool,
    looping: bool,
    alpha: [f64; 2],
    /// Dimming used by a layer change: the picture fades to black before the
    /// window moves between the desktop and the saver layer, and back in after
    /// it has moved. The reparent then happens while the screen is black, so
    /// no empty or stale frame is ever visible.
    fade: f64,
    fade_target: f64,
    /// The layer the window is physically in, as opposed to the layer the core
    /// asked for: they differ while the fade is running.
    placed_saver: bool,
    still_pair: Option<(PathBuf, PathBuf)>,
    still_weight: f64,
}

impl Surface {
    fn new(instance: HINSTANCE, rect: MonitorRect) -> Surface {
        let hwnd = desktop::create_surface(instance, SURFACE_CLASS, rect);
        let video = if hwnd.0 != 0 {
            Video::new(hwnd).ok()
        } else {
            None
        };
        Surface {
            hwnd,
            rect,
            video,
            still: None,
            kind: SurfaceKind::Video,
            throttle: Ease::new(),
            pace: None,
            step_probe: None,
            item: PathBuf::new(),
            position_ms: 0.0,
            play: false,
            looping: true,
            alpha: [1.0, 0.0],
            fade: 1.0,
            fade_target: 1.0,
            placed_saver: false,
            still_pair: None,
            still_weight: 0.0,
        }
    }

    /// Applies the core's crossfade weights on top of the layer fade.
    fn push_alpha(&mut self) {
        let fade = self.fade;
        let weights = self.alpha;
        if let Some(video) = &mut self.video {
            for slot in 0..2 {
                video.set_alpha(slot as u8, weights[slot] * fade);
            }
        }
    }

    fn usable(&self) -> bool {
        self.hwnd.0 != 0 && desktop::is_alive(self.hwnd)
    }

    fn ensure_video(&mut self) -> Result<&mut Video, String> {
        if self.video.is_none() {
            self.video = Some(Video::new(self.hwnd)?);
        }
        self.video
            .as_mut()
            .ok_or_else(|| "the video surface is unavailable".to_string())
    }

    fn open_video(
        &mut self,
        path: &PathBuf,
        position_ms: f64,
        play: bool,
        looping: bool,
    ) -> Result<(), String> {
        let video = self.ensure_video()?;
        video.close(1);
        video.close(0);
        video.open(0, path, false)?;
        video.set_active(0);
        video.set_loop(looping);
        video.set_alpha(0, 1.0);
        video.set_alpha(1, 0.0);
        if position_ms > 0.0 {
            video.seek_ms(position_ms);
        }
        if play {
            video.play();
        } else {
            video.pause();
        }
        self.kind = SurfaceKind::Video;
        self.item = path.clone();
        self.position_ms = position_ms;
        self.play = play;
        self.looping = looping;
        self.alpha = [1.0, 0.0];
        if play {
            self.throttle.play();
        } else {
            self.throttle.hold();
        }
        Ok(())
    }

    fn crossfade(&mut self, path: &PathBuf, slot: u8) -> Result<(), String> {
        let video = self.ensure_video()?;
        video.close(slot);
        video.open(slot, path, true)?;
        video.set_loop(false);
        video.set_alpha(slot, 0.0);
        video.play();
        self.alpha[slot as usize] = 0.0;
        Ok(())
    }

    fn ensure_still(&mut self) -> Result<&mut Still, String> {
        if self.still.is_none() {
            self.still = Some(Still::new(self.hwnd, self.rect.w, self.rect.h)?);
        }
        self.still
            .as_mut()
            .ok_or_else(|| "the still surface is unavailable".to_string())
    }

    fn place(&self, saver: bool, worker: HWND, show: bool) {
        desktop::place_surface(self.hwnd, self.rect, saver, worker, show);
    }

    fn restore(&mut self) -> Result<(), String> {
        match self.kind {
            SurfaceKind::Video if !self.item.as_os_str().is_empty() => {
                let item = self.item.clone();
                self.open_video(&item, self.position_ms, self.play, self.looping)
            }
            SurfaceKind::Still => {
                if let Some((base, over)) = self.still_pair.clone() {
                    let weight = self.still_weight;
                    let still = self.ensure_still()?;
                    still.set(&base, Some(&over))?;
                    still.render(weight);
                }
                Ok(())
            }
            _ => Ok(()),
        }
    }
}

/// A clip the core asked for whose bytes are still being fetched into memory.
/// The decoder is opened only once the whole file is there: opening it earlier
/// gives a pipeline that never paints, which the core reports as a failure.
enum Pending {
    Open {
        path: PathBuf,
        position_ms: f64,
        play: bool,
        looping: bool,
    },
    Crossfade {
        path: PathBuf,
        slot: u8,
    },
}

struct Host {
    instance: HINSTANCE,
    notify: HWND,
    worker: HWND,
    surfaces: Vec<Surface>,
    visible: bool,
    saver: bool,
    /// Live wallpaper: the clip keeps running on the desktop after the saver.
    live: bool,
    /// While set, the core's saver settle pause is skipped, so a live
    /// wallpaper never stops for the freeze the core performs on the way out.
    linger_until: Option<Instant>,
    cursor_hidden: bool,
    pending: Option<Pending>,
    awaiting: Option<u8>,
    awaiting_since: Option<Instant>,
    video_runnable_logged: bool,
    video_error: String,
    state_dir: PathBuf,
    enter_saver: HANDLE,
    saver_active: HANDLE,
    host_ready: HANDLE,
    since_maintain: Instant,
    /// When the last fade/pace tick ran, for the layer fade step.
    last_tick: Instant,
    /// A layer change waits for the fade to black before the window moves.
    pending_place: bool,
    /// Keeps the saver above windows that are themselves topmost.
    raised_at: Instant,
}

impl Host {
    fn new(config: &EngineConfig, monitors: Vec<MonitorRect>) -> Result<Host, String> {
        let module = unsafe { GetModuleHandleW(PCWSTR::null()) }
            .map_err(|error| format!("cannot read the module handle: {error}"))?;
        let instance = HINSTANCE(module.0);
        desktop::register_class(instance, SURFACE_CLASS, Some(surface_proc))?;
        desktop::register_class(instance, NOTIFY_CLASS, Some(notify_proc))?;

        let class = desktop::wide(NOTIFY_CLASS);
        let title = desktop::wide("Wallpaper host");
        let notify = unsafe {
            CreateWindowExW(
                Default::default(),
                PCWSTR(class.as_ptr()),
                PCWSTR(title.as_ptr()),
                Default::default(),
                0,
                0,
                0,
                0,
                HWND(0),
                HMENU(0),
                instance,
                None,
            )
        };
        if notify.0 == 0 {
            return Err("cannot create the host window".to_string());
        }
        unsafe {
            let _ = WTSRegisterSessionNotification(notify, NOTIFY_FOR_THIS_SESSION);
        }

        let enter_saver = create_event("Local\\WallpaperEnterSaver", false);
        let host_ready = create_event("Local\\WallpaperHostReady", true);
        let saver_active = create_event("Local\\WallpaperSaverActive", true);

        let mut worker = desktop::request_worker().0;
        if worker.0 == 0 {
            worker = desktop::fallback_worker();
        }
        let mut surfaces = Vec::with_capacity(monitors.len());
        for rect in monitors {
            let surface = Surface::new(instance, rect);
            if !surface.usable() {
                return Err("cannot create a wallpaper surface".to_string());
            }
            surfaces.push(surface);
        }
        if surfaces.is_empty() {
            return Err("no monitors were found".to_string());
        }

        // A single item is revealed at once, like the prototype did: the D3D
        // sink does not deliver frames to a hidden window, so waiting for the
        // first one would keep the surface hidden for good. A catalog or day
        // pack still waits, because their first pick takes time to prepare.
        let deferred = !config.catalog.is_empty() || !config.day_manifest.as_os_str().is_empty();
        let mut host = Host {
            instance,
            notify,
            worker,
            surfaces,
            visible: !deferred && !config.item.is_empty(),
            saver: false,
            live: config.mode == Mode::Live,
            linger_until: None,
            cursor_hidden: false,
            pending: None,
            awaiting: None,
            awaiting_since: None,
            video_runnable_logged: false,
            video_error: String::new(),
            state_dir: config.state_dir.clone(),
            enter_saver,
            saver_active,
            host_ready,
            since_maintain: Instant::now(),
            last_tick: Instant::now(),
            pending_place: false,
            raised_at: Instant::now(),
        };
        host.place_all();
        Ok(host)
    }

    fn host_state(&self) -> HostState {
        let (_, minutes) = desktop::local_clock();
        let position = self
            .surfaces
            .iter()
            .find_map(|surface| surface.video.as_ref().map(|video| video.frame_ms()))
            .unwrap_or(0.0);
        let duration = self
            .surfaces
            .iter()
            .find_map(|surface| surface.video.as_ref().map(|video| video.duration_ms()))
            .unwrap_or(0.0);
        HostState {
            idle_ms: desktop::idle_ms(),
            fullscreen: self
                .surfaces
                .iter()
                .any(|surface| desktop::foreground_covers(surface.rect)),
            local_minutes: minutes,
            position_ms: position,
            duration_ms: duration,
        }
    }

    /// Applies the eased pace of every surface: full speed, still, or a
    /// single-frame advance.
    fn throttle_tick(&mut self, log_file: &mut Option<std::fs::File>) {
        let now = Instant::now();
        let dt = now
            .saturating_duration_since(self.last_tick)
            .as_secs_f64()
            .min(0.1);
        self.last_tick = now;
        // The layer change is a dissolve: the picture goes to black, the window
        // moves while nothing is visible, then the picture comes back.
        const FADE_SECONDS: f64 = 0.30;
        for surface in &mut self.surfaces {
            if (surface.fade - surface.fade_target).abs() > 0.001 {
                let step = dt / FADE_SECONDS;
                // Never fully zero: a compositor with nothing to mix stops
                // producing frames and the next Open would wait for a picture
                // that never comes. Four percent is visually black.
                const FADE_FLOOR: f64 = 0.04;
                surface.fade = if surface.fade_target > surface.fade {
                    (surface.fade + step).min(1.0)
                } else {
                    (surface.fade - step).max(FADE_FLOOR)
                };
                surface.push_alpha();
            }
        }
        if self.pending_place
            && self
                .surfaces
                .iter()
                .all(|surface| surface.fade <= 0.041)
        {
            self.settle_place(log_file);
        }
        // A saver has to stay above everything, including windows that are
        // topmost themselves and windows opened after it appeared.
        if self.saver && self.raised_at.elapsed() > Duration::from_millis(1_000) {
            self.raised_at = now;
            for surface in &self.surfaces {
                desktop::raise_topmost(surface.hwnd);
            }
        }
        for surface in &mut self.surfaces {
            let pace = surface.throttle.step(now);
            let Some(video) = &mut surface.video else {
                continue;
            };
            match pace {
                Pace::Play => {
                    if surface.pace != Some(Pace::Play) {
                        video.play();
                        surface.pace = Some(Pace::Play);
                    }
                }
                Pace::Still => {
                    if surface.pace != Some(Pace::Still) {
                        video.pause();
                        surface.pace = Some(Pace::Still);
                    }
                }
                Pace::Duty(play) => {
                    let target = if play { Pace::Play } else { Pace::Still };
                    if surface.pace != Some(target) {
                        if play {
                            video.play();
                        } else {
                            video.pause();
                        }
                        surface.pace = Some(target);
                    }
                }
                Pace::Advance => {
                    if surface.pace != Some(Pace::Still) {
                        video.pause();
                        surface.pace = Some(Pace::Still);
                    }
                    let rate = surface.throttle.rate();
                    let started = surface.step_probe.map(|(at, _)| at);
                    let before = surface.step_probe.map(|(_, ms)| ms).unwrap_or(0.0);
                    let stepped = video.step(1);
                    let media_ms = video.frame_ms();
                    if !stepped {
                        surface.throttle.set_step_ok(false);
                        surface.step_probe = None;
                        debug(log_file, "STEP refused by the sink; using the duty-cycle fallback");
                    } else {
                        // A pipeline that has not reported a position yet says
                        // nothing about the sink's ability to present frames, so
                        // such a step is never used to judge it.
                        if media_ms > 0.0 && surface.step_probe.is_none() {
                            surface.step_probe = Some((Instant::now(), media_ms));
                        } else if started.is_some_and(|at| at.elapsed() > Duration::from_millis(1_500))
                            && media_ms > 0.0
                            && media_ms <= before + 5.0
                        {
                            // The sink accepted the events but no picture ever
                            // appeared: the same freeze the fallback exists for.
                            surface.throttle.set_step_ok(false);
                            surface.step_probe = None;
                            debug(
                                log_file,
                                &format!(
                                    "STEP moved nothing (from {before:.1} ms at {media_ms:.1} ms); using the duty-cycle fallback"
                                ),
                            );
                        }
                        debug(
                            log_file,
                            &format!("STEP rate={rate:.2} ms={media_ms:.1}"),
                        );
                    }
                }
            }
        }
    }

    /// Moves the windows to the layer the core asked for. Called once the
    /// picture has faded to black, so the reparent is never seen.
    fn settle_place(&mut self, log_file: &mut Option<std::fs::File>) {
        self.pending_place = false;
        if !self.saver {
            let (worker, _) = desktop::request_worker();
            self.worker = if worker.0 != 0 {
                worker
            } else {
                desktop::fallback_worker()
            };
            if self.live {
                self.linger_until = Some(Instant::now() + Duration::from_millis(3_000));
            }
        }
        self.place_all();
        for surface in &mut self.surfaces {
            surface.placed_saver = self.saver;
            surface.fade_target = 1.0;
            surface.throttle.prime();
        }
        self.raised_at = Instant::now();
        debug(
            log_file,
            if self.saver {
                "LAYER fullscreen"
            } else {
                "LAYER desktop"
            },
        );
    }

    fn place_all(&mut self) {
        for surface in &mut self.surfaces {
            surface.place(self.saver, self.worker, self.visible);
            // A swap chain keeps the picture it had when the window was
            // restacked; repaint so the saver does not start on stale pixels.
            if let Some(video) = &mut surface.video {
                video.redraw();
            }
        }
    }

    /// A surface revealed before its first frame has nothing to paint; when the
    /// clip fails there is no reason to keep it over the desktop.
    fn hide_if_blank(&mut self) {
        if self.saver || !self.visible {
            return;
        }
        let blank = self.surfaces.iter().all(|surface| {
            surface
                .video
                .as_ref()
                .map_or(true, |video| video.slot_frame_ms(0) <= 0.0)
        });
        if blank {
            self.visible = false;
            self.place_all();
        }
    }

    fn set_cursor(&mut self, show: bool) {
        if self.cursor_hidden == !show {
            return;
        }
        self.cursor_hidden = !show;
        CURSOR_HIDDEN.store(!show, Ordering::Relaxed);
        for surface in &self.surfaces {
            desktop::hide_cursor_on(surface.hwnd, !show && self.saver);
        }
    }

    fn apply(&mut self, commands: Vec<Command>, log: &mut Option<std::fs::File>) {
        for command in commands {
            // A state change on the pipeline and a window restack both run on
            // this thread; anything slow here delays input and the pointer.
            let started = Instant::now();
            let label = format!("{command:?}");
            let short: String = label.chars().take(60).collect();
            if std::env::var_os("APPLE_WALLPAPER_DEBUG").is_some() {
                note(log, &format!("CMD {short}"));
            }
            match command {
                Command::Open {
                    path,
                    position_ms,
                    play,
                    looping,
                } => {
                    if self.still_downloading(&path) {
                        self.pending = Some(Pending::Open {
                            path,
                            position_ms,
                            play,
                            looping,
                        });
                    } else {
                        self.open_clip(path, position_ms, play, looping);
                    }
                }
                Command::Crossfade { path, slot, .. } => {
                    if self.still_downloading(&path) {
                        self.pending = Some(Pending::Crossfade { path, slot });
                    } else {
                        self.crossfade_clip(path, slot);
                    }
                }
                Command::CancelCrossfade { slot } => {
                    for surface in &mut self.surfaces {
                        if let Some(video) = &mut surface.video {
                            video.close(slot);
                        }
                        surface.alpha[slot as usize] = 0.0;
                    }
                }
                Command::Alpha { slot, alpha } => {
                    for surface in &mut self.surfaces {
                        if let Some(video) = &mut surface.video {
                            if alpha >= 0.999 {
                                video.set_active(slot);
                            }
                        }
                        surface.alpha[slot as usize] = alpha;
                        // The core's crossfade mixes on top of the layer fade.
                        surface.push_alpha();
                    }
                }
                Command::Seek { position_ms } => {
                    for surface in &mut self.surfaces {
                        if let Some(video) = &mut surface.video {
                            video.seek_ms(position_ms);
                        }
                        surface.position_ms = position_ms;
                    }
                }
                Command::Play => {
                    for surface in &mut self.surfaces {
                        if let Some(video) = &mut surface.video {
                            video.play();
                        }
                        surface.throttle.resume();
                        surface.pace = Some(Pace::Play);
                        surface.play = true;
                    }
                }
                Command::Pause => {
                    if self.live && self.linger_until.is_some_and(|until| Instant::now() < until)
                    {
                        // The core freezes the picture for the hand-off even
                        // when the wallpaper is live; there the saver should
                        // just disappear and the clip keep playing. Only the
                        // first pause of the hand-off is dropped, so a later
                        // fullscreen pause still reaches the pipeline.
                        self.linger_until = None;
                        continue;
                    }
                    for surface in &mut self.surfaces {
                        if let Some(video) = &mut surface.video {
                            video.pause();
                        }
                        surface.throttle.hold();
                        surface.pace = Some(Pace::Still);
                        surface.play = false;
                    }
                }
                Command::Loop(looping) => {
                    for surface in &mut self.surfaces {
                        if let Some(video) = &mut surface.video {
                            video.set_loop(looping);
                        }
                        surface.looping = looping;
                    }
                }
                Command::Show => {
                    self.visible = true;
                    self.place_all();
                }
                Command::Hide => {
                    self.visible = false;
                    self.place_all();
                }
                Command::Place(layer) => {
                    self.saver = layer == Layer::Fullscreen;
                    if self.saver {
                        self.linger_until = None;
                    }
                    // Paint the frame that is already decoded before the
                    // surface changes parent. A window that is shown with an
                    // empty swap chain flashes its bare surface for a frame,
                    // which read as a flicker at the start of the saver.
                    for surface in &mut self.surfaces {
                        surface.step_probe = None;
                        let Some(video) = &mut surface.video else {
                            continue;
                        };
                        video.pause();
                        let stepped = video.step(1);
                        surface.pace = Some(Pace::Still);
                        if !stepped {
                            surface.throttle.set_step_ok(false);
                            debug(
                                log,
                                "STEP refused by the sink; using the duty-cycle fallback",
                            );
                        } else if !surface.throttle.step_ok() {
                            surface.throttle.set_step_ok(true);
                            debug(log, "STEP accepted again; using frame stepping");
                        }
                    }
                    // The layer is already on screen when the picture starts
                    // settling: from still after the saver appears, to still
                    // after it disappears. A live wallpaper has nothing to
                    // settle: the saver disappears and the clip keeps running.
                    for surface in &mut self.surfaces {
                        if self.saver {
                            surface.throttle.ease_to(1.0);
                        } else if self.live {
                            surface.throttle.play();
                        } else {
                            surface.throttle.ease_to(0.0);
                        }
                    }
                    // The move itself waits for the picture to fade to black:
                    // a visible window reparented between the desktop and the
                    // fullscreen layer paints at least one frame from the wrong
                    // layer, which is the flicker the saver used to show. A
                    // Place for the layer the window is already in changes
                    // nothing and must not black out the screen.
                    let same_layer = self
                        .surfaces
                        .iter()
                        .all(|surface| surface.placed_saver == self.saver);
                    for surface in &mut self.surfaces {
                        surface.throttle.prime();
                        if !same_layer {
                            surface.fade_target = 0.0;
                        }
                    }
                    self.pending_place = !same_layer;
                }
                Command::Cursor(show) => self.set_cursor(show),
                Command::Still { base, over } => {
                    let mut failure = None;
                    for surface in &mut self.surfaces {
                        match surface.ensure_still() {
                            Ok(still) => {
                                if let Err(error) = still.set(&base, Some(&over)) {
                                    failure = Some(error);
                                }
                            }
                            Err(error) => failure = Some(error),
                        }
                        surface.kind = SurfaceKind::Still;
                        surface.still_pair = Some((base.clone(), over.clone()));
                        surface.still_weight = 0.0;
                        if let Some(still) = &mut surface.still {
                            still.render(0.0);
                        }
                    }
                    if let Some(error) = failure {
                        self.video_error = error.clone();
                        push_event(Event::Failed(error));
                    }
                }
                Command::StillWeight(weight) => {
                    for surface in &mut self.surfaces {
                        if let Some(still) = &mut surface.still {
                            still.render(weight);
                        }
                        surface.still_weight = weight;
                    }
                }
                Command::SaveStore(store) => {
                    let _ = store.save(self.state_dir.join("state.ini"));
                }
                Command::Shutdown => {}
            }
            let spent = started.elapsed().as_millis();
            if spent >= 250 {
                note(log, &format!("SLOW {spent} ms {short}"));
            }
        }
    }

    /// Whether the clip has to be downloaded before the decoder may open it.
    fn still_downloading(&self, path: &std::path::Path) -> bool {
        if !crate::memory::is_remote(path) {
            return false;
        }
        let url = path.to_string_lossy().to_string();
        crate::memory::prefetch(&url);
        crate::memory::state(&url) == crate::memory::Load::Downloading
    }

    /// Opens a clip on every surface: a catalog address comes from memory
    /// through the loopback endpoint, a local file straight from the drive.
    fn open_clip(&mut self, path: PathBuf, position_ms: f64, play: bool, looping: bool) {
        let path = crate::memory::locate(&path);
        self.awaiting = Some(0);
        let mut failure = None;
        for surface in &mut self.surfaces {
            if let Err(error) = surface.open_video(&path, position_ms, play, looping) {
                failure = Some(error);
            }
        }
        match failure {
            Some(error) => {
                self.awaiting = None;
                self.video_error = error.clone();
                self.hide_if_blank();
                push_event(Event::Failed(error));
            }
            None => push_event(Event::Opened {
                ok: true,
                error: String::new(),
            }),
        }
    }

    fn crossfade_clip(&mut self, path: PathBuf, slot: u8) {
        let path = crate::memory::locate(&path);
        self.awaiting = Some(slot);
        let mut failure = None;
        for surface in &mut self.surfaces {
            if let Err(error) = surface.crossfade(&path, slot) {
                failure = Some(error);
            }
        }
        if let Some(error) = failure {
            self.awaiting = None;
            self.video_error = error.clone();
            push_event(Event::Failed(error));
        }
    }

    /// Starts a deferred open or cross-fade as soon as its clip is in memory.
    fn advance_pending(&mut self) {
        let Some(pending) = self.pending.as_ref() else {
            return;
        };
        let path = match pending {
            Pending::Open { path, .. } => path,
            Pending::Crossfade { path, .. } => path,
        };
        if crate::memory::state(&path.to_string_lossy()) == crate::memory::Load::Downloading {
            return;
        }
        match self.pending.take().expect("pending command") {
            Pending::Open {
                path,
                position_ms,
                play,
                looping,
            } => self.open_clip(path, position_ms, play, looping),
            Pending::Crossfade { path, slot } => self.crossfade_clip(path, slot),
        }
    }

    fn poll_devices(&mut self) {
        if let Some(slot) = self.awaiting {
            let ready = self.surfaces.iter().any(|surface| {
                surface
                    .video
                    .as_ref()
                    .map(|video| video.slot_frame_ms(slot) > 0.0)
                    .unwrap_or(false)
            });
            if ready {
                self.awaiting = None;
                self.awaiting_since = None;
                push_event(Event::FirstFrame { slot });
            } else if let Some(since) = self.awaiting_since {
                // A clip that opened but stays at PAUSED never paints; say so
                // with the state instead of leaving a quiet black surface.
                if since.elapsed() > Duration::from_secs(3) && !self.video_runnable_logged {
                    self.video_runnable_logged = true;
                    let states = self
                        .surfaces
                        .iter()
                        .filter_map(|surface| surface.video.as_ref())
                        .map(|video| video.state().to_string())
                        .collect::<Vec<_>>()
                        .join(",");
                    push_event(Event::Failed(format!(
                        "the clip opened but presented no frame (pipeline state {states}; 0 null, 1 ready, 2 paused, 3 playing)"
                    )));
                }
            } else {
                self.awaiting_since = Some(Instant::now());
                self.video_runnable_logged = false;
            }
        }

        let mut failures = Vec::new();
        let mut eos = false;
        for surface in &mut self.surfaces {
            if let Some(video) = &mut surface.video {
                if video.pump() {
                    eos = true;
                }
                let error = video.error();
                if !error.is_empty() && error != self.video_error {
                    failures.push(error);
                }
                surface.position_ms = video.frame_ms();
            }
        }
        if eos {
            push_event(Event::Eos);
        }
        if !failures.is_empty() {
            self.hide_if_blank();
        }
        for error in failures {
            self.video_error = error.clone();
            push_event(Event::Failed(error));
        }
    }

    /// Explorer restarts destroy the child windows; displays come and go.
    fn maintain(&mut self, config: &EngineConfig) -> Option<String> {
        if self.since_maintain.elapsed() < Duration::from_millis(1500) {
            return None;
        }
        self.since_maintain = Instant::now();

        let monitors = desktop::enumerate_monitors(config.primary_only);
        let layout_changed = monitors.len() != self.surfaces.len()
            || monitors
                .iter()
                .zip(&self.surfaces)
                .any(|(monitor, surface)| *monitor != surface.rect);
        let dead = self.surfaces.iter().any(|surface| !surface.usable());
        if layout_changed || dead {
            if !monitors.is_empty() {
                let note = format!(
                    "REBUILD monitors={} surfaces={} layout={} dead={} saver={}",
                    monitors.len(),
                    self.surfaces.len(),
                    layout_changed,
                    dead,
                    self.saver
                );
                self.rebuild(monitors.clone());
                push_event(Event::Displays(monitors));
                return Some(note);
            }
            return None;
        }

        if !self.saver && self.worker.0 != 0 {
            let detached = self
                .surfaces
                .iter()
                .any(|surface| desktop::parent_of(surface.hwnd) != self.worker);
            if detached {
                let (worker, _) = desktop::request_worker();
                if worker.0 != 0 {
                    self.worker = worker;
                    self.place_all();
                }
            }
        }
        None
    }

    fn rebuild(&mut self, monitors: Vec<MonitorRect>) {
        for surface in &mut self.surfaces {
            surface.video = None;
            surface.still = None;
            desktop::destroy(surface.hwnd);
        }
        self.surfaces.clear();
        for rect in monitors {
            let surface = Surface::new(self.instance, rect);
            if surface.usable() {
                self.surfaces.push(surface);
            }
        }
        self.worker = if self.saver {
            HWND(0)
        } else {
            let (worker, _) = desktop::request_worker();
            if worker.0 != 0 {
                worker
            } else {
                desktop::fallback_worker()
            }
        };
        for surface in &mut self.surfaces {
            if let Err(error) = surface.restore() {
                self.video_error = error;
            }
        }
        // A surface recreated before its first frame must report it again so
        // the core can reveal the hidden wallpaper layer.
        if self.surfaces.iter().any(|surface| {
            surface.kind == SurfaceKind::Video && !surface.item.as_os_str().is_empty()
        }) {
            self.awaiting = Some(0);
        }
        self.place_all();
    }

    fn saver_requested(&self) -> bool {
        unsafe { WaitForSingleObject(self.enter_saver, 0).0 == 0 }
    }

    fn publish_saver(&self, active: bool) {
        unsafe {
            if active {
                let _ = SetEvent(self.saver_active);
            } else {
                let _ = ResetEvent(self.saver_active);
            }
        }
    }

    fn announce_ready(&self) {
        unsafe {
            let _ = SetEvent(self.host_ready);
        }
    }

    fn shutdown(&mut self) {
        self.set_cursor(true);
        self.publish_saver(false);
        unsafe {
            let _ = ResetEvent(self.host_ready);
        }
        for surface in &mut self.surfaces {
            surface.video = None;
            surface.still = None;
            desktop::destroy(surface.hwnd);
        }
        self.surfaces.clear();
        desktop::destroy(self.notify);
    }
}

fn create_event(name: &str, manual: bool) -> HANDLE {
    let name = desktop::wide(name);
    unsafe {
        CreateEventW(None, BOOL(manual as i32), BOOL(0), PCWSTR(name.as_ptr())).unwrap_or(HANDLE(0))
    }
}

fn pump_messages() -> bool {
    let mut message = MSG::default();
    while unsafe { PeekMessageW(&mut message, HWND(0), 0, 0, PM_REMOVE) }.as_bool() {
        if message.message == 0x0012 {
            return false;
        }
        unsafe {
            let _ = TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    true
}

/// True when `APPLE_WALLPAPER_DEBUG=1` is set for this host.
fn debug_enabled() -> bool {
    static ENABLED: OnceLock<bool> = OnceLock::new();
    *ENABLED.get_or_init(|| std::env::var_os("APPLE_WALLPAPER_DEBUG").is_some())
}

/// A diagnostic line that is only written in a debug run.
fn debug(log_file: &mut Option<std::fs::File>, text: &str) {
    if debug_enabled() {
        note(log_file, text);
    }
}

/// Writes one line to the host log when it could be opened.
fn note(log_file: &mut Option<std::fs::File>, text: &str) {
    use std::io::Write;
    if let Some(file) = log_file.as_mut() {
        let _ = writeln!(file, "{text}");
    }
}

fn run(
    options: HostOptions,
    control: Receiver<ControlCommand>,
    status: Arc<Mutex<Option<EngineStatus>>>,
    logs: Arc<Mutex<Vec<String>>>,
    error: Arc<Mutex<Option<String>>>,
) -> Result<(), String> {
    unsafe {
        devices::gst_init(std::ptr::null_mut(), std::ptr::null_mut());
    }

    let config = options.config;
    // The log opens first: a host that cannot start leaves a reason behind
    // instead of a silent tray icon.
    let mut log_file = options.log_path.and_then(|path| {
        if let Some(parent) = path.parent() {
            let _ = std::fs::create_dir_all(parent);
        }
        std::fs::OpenOptions::new()
            .create(true)
            .append(true)
            .open(path)
            .ok()
    });
    let (date, _) = desktop::local_clock();
    let transport: Arc<dyn wallpaper_core::aerials::http::Transport> = Arc::new(HttpTransport);
    let mut engine = match Engine::new(config.clone(), date, transport) {
        Ok(engine) => engine,
        Err(error) => {
            note(&mut log_file, &format!("ERROR engine: {error}"));
            return Err(error);
        }
    };
    let monitors = desktop::enumerate_monitors(config.primary_only);
    if monitors.is_empty() {
        let error = "no monitors were found".to_string();
        note(&mut log_file, &format!("ERROR host: {error}"));
        return Err(error);
    }
    engine.set_monitors(monitors.clone());

    let mut prefetched_at = Instant::now() - std::time::Duration::from_secs(10);
    let mut frame_at = Instant::now() - std::time::Duration::from_secs(10);
    // `APPLE_WALLPAPER_DEBUG=1` reports the media clock outside the saver too,
    // which is what tells a fast clip apart from a fast deceleration ramp.
    let debug_frames = std::env::var_os("APPLE_WALLPAPER_DEBUG").is_some();
    let mut host = match Host::new(&config, monitors) {
        Ok(host) => host,
        Err(error) => {
            note(&mut log_file, &format!("ERROR host: {error}"));
            return Err(error);
        }
    };

    let initial = engine.start(&host.host_state());
    host.apply(initial, &mut log_file);
    host.announce_ready();
    let mut last = Instant::now();

    loop {
        if !pump_messages() {
            engine.stop();
        }

        if host.saver_requested() {
            let commands = engine.control(ControlCommand::Enter);
            host.apply(commands, &mut log_file);
        }

        loop {
            match control.try_recv() {
                Ok(ControlCommand::Quit) => engine.stop(),
                Ok(command) => {
                    let commands = engine.control(command);
                    host.apply(commands, &mut log_file);
                }
                Err(TryRecvError::Empty) => break,
                Err(TryRecvError::Disconnected) => engine.stop(),
            }
        }

        let pending: Vec<Event> = event_queue()
            .lock()
            .map(|mut queue| std::mem::take(&mut *queue))
            .unwrap_or_default();
        for event in pending {
            let commands = engine.handle(event);
            host.apply(commands, &mut log_file);
        }

        host.throttle_tick(&mut log_file);

        let dt = last.elapsed().as_secs_f64() * 1000.0;
        last = Instant::now();
        let state = host.host_state();
        let commands = engine.tick(dt, &state);
        host.apply(commands, &mut log_file);
        host.advance_pending();
        host.poll_devices();
        if let Some(text) = host.maintain(&config) {
            note(&mut log_file, &text);
        }

        // The clip after the current one is fetched while this one plays, so a
        // slow link does not sit idle during playback.
        if prefetched_at.elapsed().as_millis() >= 1500 {
            prefetched_at = Instant::now();
            let urls = engine.catalog_urls();
            if urls.len() > 1 {
                let index = engine.playlist_index();
                if let Some(next) = urls.get(index + 1).or_else(|| urls.first()) {
                    if next != urls.get(index).unwrap_or(next) {
                        crate::memory::prefetch(next);
                    }
                }
            }
        }

        let snapshot = engine.status(&state);
        // A slow line makes "the clip runs too fast" and "the clip stalls" look
        // alike; the saver writes the media clock next to the wall clock.
        let frame_every = if debug_frames { 1 } else { 5 };
        if (snapshot.saver_active || debug_frames) && frame_at.elapsed().as_secs() >= frame_every {
            frame_at = Instant::now();
            if let Some(file) = log_file.as_mut() {
                use std::io::Write;
                let _ = writeln!(
                    file,
                    "FRAME ms={:.1} duration={:.1} rate={:.3}",
                    snapshot.position_ms, state.duration_ms, snapshot.rate
                );
                for surface in &host.surfaces {
                    if let Some(video) = surface.video.as_ref() {
                        let _ = writeln!(file, "VIDEO {}", video.stats());
                    }
                }
            }
        }
        host.publish_saver(snapshot.saver_active);
        if let Ok(mut slot) = status.lock() {
            *slot = Some(snapshot);
        }
        let lines = engine.take_log();
        if !lines.is_empty() {
            if let Ok(mut buffer) = logs.lock() {
                buffer.extend(lines.iter().cloned());
                if buffer.len() > 400 {
                    let cut = buffer.len() - 400;
                    buffer.drain(..cut);
                }
            }
            if let Some(file) = &mut log_file {
                use std::io::Write;
                for line in &lines {
                    let _ = writeln!(file, "{line}");
                }
                let _ = file.flush();
            }
        }

        if !engine.is_running() {
            break;
        }
        std::thread::sleep(Duration::from_millis(10));
    }

    host.shutdown();
    if let Ok(mut guard) = error.lock() {
        if guard.is_none() {
            *guard = None;
        }
    }
    Ok(())
}
