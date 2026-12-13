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

/// Registers the bundled faces the clock is set in: Clock Digits, the
/// hand-drawn face the digits have always been drawn with, and Inter for the
/// date. The digits are glass glyphs built from a distance field of that face,
/// so it has to be the font GDI finds before the face is first laid out.
fn load_clock_font() {
    static FONTS: std::sync::OnceLock<(usize, usize)> = std::sync::OnceLock::new();
    FONTS.get_or_init(|| {
        static DIGITS: &[u8] = include_bytes!("../assets/ClockDigits.ttf");
        static DATE: &[u8] = include_bytes!("../assets/Inter.ttf");
        let mut count = 0u32;
        let digits = unsafe {
            windows::Win32::Graphics::Gdi::AddFontMemResourceEx(
                DIGITS.as_ptr().cast(),
                DIGITS.len() as u32,
                None,
                &mut count,
            )
        };
        let date = unsafe {
            windows::Win32::Graphics::Gdi::AddFontMemResourceEx(
                DATE.as_ptr().cast(),
                DATE.len() as u32,
                None,
                &mut count,
            )
        };
        (digits.0 as usize, date.0 as usize)
    });
}

extern "C" {
    /// The clock face is an overlay of the video output: it is drawn into the
    /// saver's frame, on the decoder's device, over the picture it refracts.
    fn clock_create(video: isize) -> isize;
    fn clock_attach(clock: isize, video: isize);
    fn clock_show(clock: isize, show: i32);
    /// Builds the face before the saver opens: its first frame compiles the
    /// glass shaders, and that work must not land on the frame that opens it.
    fn clock_warm(clock: isize, width: i32, height: i32);
    fn clock_draws(clock: isize) -> u64;
    fn clock_set_probe(clock: isize, bgra: *const u8, width: i32, height: i32);
    fn clock_video_gone(clock: isize);
    fn clock_destroy(clock: isize);
}
extern "C" {
    fn overlay_create(owner: isize, x: i32, y: i32, width: i32, height: i32, context: i32) -> isize;
    fn overlay_show(hwnd: isize, show: i32);
    fn overlay_destroy(hwnd: isize);
    fn overlay_clock_gpu_active(saver: isize, active: i32);
    fn presentation_message(saver: isize, message: u32, media: isize) -> i32;
    fn presentation_active(saver: isize) -> i32;
    fn presentation_saver_state(saver: isize, active: i32);
    fn presentation_reap(saver: isize);
    fn overlay_set_context(hwnd: isize, context: i32);
    fn overlay_wants_music(hwnd: isize) -> i32;
}

/// `overlay.h` context for the saver surface.
const OVERLAY_SAVER: i32 = 1;
/// `overlay.h` context for the fullscreen music player.
const OVERLAY_MUSIC: i32 = 4;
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
    if message == 0x8000 + 0x391 || message == 0x8000 + 0x392 {
        return LRESULT(presentation_message(hwnd.0, message, wparam.0 as isize) as isize);
    }
    if WM_INPUT_MESSAGES.contains(&message) {
        if message == 0x0200 {
            // Windows can send WM_MOUSEMOVE merely because the topmost
            // window appeared under a stationary cursor. It is not input and
            // must not dismiss the saver. A real move refreshes the system's
            // last-input clock; this also works on the very first entry,
            // when POINTER_POS has not yet been initialized.
            if desktop::idle_ms() >= 250 {
                return LRESULT(0);
            }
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

/// Used to space single-frame steps only until the stream reports its own
/// rate: a 240 fps clip steps eight times more often than a 30 fps one.
const DEFAULT_STEP_FPS: f64 = 30.0;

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
    fn step(&mut self, now: Instant, fps: f64) -> Pace {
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
        let fps = if fps > 1.0 { fps } else { DEFAULT_STEP_FPS };
        let interval = 1000.0 / (fps * rate);
        let elapsed = now.saturating_duration_since(self.cycle_start).as_secs_f64() * 1000.0;
        if elapsed >= interval {
            self.cycle_start = now;
            Pace::Advance
        } else {
            Pace::Still
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn prefetch_follows_shuffle_and_never_guesses_next_pass() {
        let urls = ["first".into(), "second".into(), "third".into()];
        assert_eq!(next_prefetch(&urls, &[2, 0, 1], 2), Some("first"));
        assert_eq!(next_prefetch(&urls, &[2, 0, 1], 0), Some("second"));
        assert_eq!(next_prefetch(&urls, &[2, 0, 1], 1), None);
        assert_eq!(next_prefetch(&urls, &[2, 0, 1], 3), None);
    }

    #[test]
    fn content_end_follows_the_real_idle_clock() {
        // Used during playback: the desktop and the wallpaper timer come back.
        assert!(!stays_after_content(45_000, 300.0, false));
        assert!(!stays_after_content(0, 0.0, false));
        // Away from the keyboard: the held saver frame and its clock return.
        assert!(stays_after_content(300_000, 300.0, false));
        assert!(stays_after_content(1_500, 1.0, false));
        // A configuration that ignores input never lets this path leave.
        assert!(stays_after_content(10, 300.0, true));
    }

    /// A 240 fps clip must be stepped eight times more often than a 30 fps one
    /// for the same eased speed; the old fixed 30 fps cadence ran the ease
    /// eight times too slowly on Apple's high-frame-rate clips.
    fn advance_within(fps: f64, after_ms: u64) -> bool {
        let mut ease = Ease::new();
        ease.rate = 0.5;
        ease.target = 0.5;
        ease.ease = None;
        ease.step_ok = true;
        let start = Instant::now();
        ease.cycle_start = start;
        matches!(
            ease.step(start + Duration::from_micros(after_ms * 1000), fps),
            Pace::Advance
        )
    }

    #[test]
    fn a_240fps_clip_steps_on_its_own_frame_interval() {
        // Half speed at 240 fps: one step every 8.33 ms.
        assert!(advance_within(240.0, 9));
        assert!(!advance_within(240.0, 4));
        // Half speed at 30 fps: one step every 66.7 ms.
        assert!(advance_within(30.0, 67));
        assert!(!advance_within(30.0, 9));
    }

    /// Full speed always plays the pipeline; a settled ramp holds the frame.
    #[test]
    fn full_speed_plays_and_a_finished_ramp_holds() {
        let mut ease = Ease::new();
        let now = Instant::now();
        ease.cycle_start = now;
        assert!(matches!(ease.step(now, 240.0), Pace::Play));
        ease.hold();
        assert!(matches!(ease.step(now, 240.0), Pace::Still));
    }
}

struct Surface {
    /// The wallpaper window. It lives in the wallpaper layer for the whole
    /// life of the host and is never reparented.
    hwnd: HWND,
    /// The saver window for this monitor: created once, topmost, never
    /// activated, and only ever shown or hidden.
    saver: HWND,
    /// The clock face overlay (see `native/clock.c`); it draws into the saver's
    /// frame, so it is attached to the decoder rather than to a window.
    clock: isize,
    overlay: HWND,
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
    /// Frame rate of the clip on this surface, read from the stream.
    fps: f64,
    still_pair: Option<(PathBuf, PathBuf)>,
    still_weight: f64,
    /// Still pictures painted on the saver window for day packs. Video needs
    /// no second surface state: the saver shows the wallpaper's own frame.
    saver_still: Option<Still>,
    saver_prepared: bool,
    saver_shown: bool,
}

impl Surface {
    fn new(instance: HINSTANCE, rect: MonitorRect) -> Surface {
        let hwnd = desktop::create_surface(instance, SURFACE_CLASS, rect);
        let saver = if hwnd.0 != 0 {
            desktop::create_saver_window(instance, SURFACE_CLASS, rect)
        } else {
            HWND(0)
        };
        let overlay = HWND(unsafe {
            overlay_create(saver.0, rect.x, rect.y, rect.w, rect.h, OVERLAY_SAVER)
        });
        // One decoder for both surfaces: the desktop window and the saver
        // window present the same decoded frame, so the saver is never ahead
        // of or behind the wallpaper.
        let video = if hwnd.0 != 0 {
            Video::new(hwnd, saver, rect.w, rect.h).ok()
        } else {
            None
        };
        load_clock_font();
        unsafe { overlay_clock_gpu_active(saver.0, 1); }
        let clock = unsafe {
            clock_create(video.as_ref().map_or(0, |video| video.raw() as isize))
        };
        if clock != 0 {
            unsafe { clock_warm(clock, rect.w, rect.h) };
        }
        Surface {
            hwnd,
            saver,
            clock,
            overlay,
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
            fps: 0.0,
            still_pair: None,
            still_weight: 0.0,
            saver_still: None,
            saver_prepared: false,
            saver_shown: false,
        }
    }

    /// Applies the core's crossfade weights.
    fn push_alpha(&mut self) {
        let weights = self.alpha;
        if let Some(video) = &mut self.video {
            for slot in 0..2 {
                video.set_alpha(slot as u8, weights[slot]);
            }
        }
    }

    fn usable(&self) -> bool {
        self.hwnd.0 != 0 && desktop::is_alive(self.hwnd)
    }

    fn ensure_video(&mut self) -> Result<&mut Video, String> {
        if self.video.is_none() {
            let video = Video::new(self.hwnd, self.saver, self.rect.w, self.rect.h)?;
            // A rebuilt decoder gets the face back, so the clock survives a
            // pipeline that had to be reopened.
            unsafe { clock_attach(self.clock, video.raw() as isize) };
            self.video = Some(video);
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

    fn place(&self, worker: HWND, show: bool) {
        desktop::place_surface(self.hwnd, self.rect, worker, show);
    }

    /// The saver is the wallpaper's own frame on a second surface. There is
    /// nothing to decode, seek or pre-roll: the frame is already presented on
    /// the saver surface, because that surface is fed from the same decoder
    /// while its window is hidden.
    fn prepare_saver(&mut self) -> Result<(), String> {
        self.video
            .as_ref()
            .ok_or_else(|| "the shared video output is unavailable".to_string())?;
        self.saver_prepared = true;
        Ok(())
    }

    /// Whether the saver surface already holds a presented frame.
    fn saver_ready(&self) -> bool {
        self.video.as_ref().is_some_and(|video| video.saver_ready())
    }

    /// Puts the saver surface on screen without activation. Its window is
    /// shown only after the frame has been presented there, and the shared
    /// picture is held still until the composition is on screen.
    fn reveal_saver(&mut self) {
        if self.saver.0 == 0 || self.saver_shown {
            return;
        }
        if !desktop::show_saver(self.saver, self.rect, true) {
            return;
        }
        self.saver_shown = true;
        unsafe {
            if presentation_active(self.saver.0) == 0 {
                overlay_show(self.overlay.0, 1);
            }
        }
        unsafe { clock_show(self.clock, 1); }
        if let Some(video) = &mut self.video {
            video.saver_enabled(true);
        }
        // Wait for the frame that is already in the saver surface to be
        // composed, so motion resumes on a picture the screen really shows.
        desktop::flush_composition();
    }

    /// Paints the saver surface of a still pack.
    ///
    /// The picture is composed by the still surface, then presented through the
    /// video output's saver chain instead of GDI, which is what lets the glass
    /// clock draw on it: the face is an overlay of that chain, so a GDI-painted
    /// saver would have no clock at all. The composed pixels are handed to the
    /// face as its light probe too, because a still presents too few frames for
    /// the engine's own readback to settle.
    fn paint_saver_still(&mut self) {
        if self.saver.0 == 0 {
            return;
        }
        let Some((base, over)) = self.still_pair.clone() else {
            return;
        };
        if self.saver_still.is_none() {
            self.saver_still = Still::new(self.saver, self.rect.w, self.rect.h).ok();
        }
        let weight = self.still_weight;
        let Some(still) = &mut self.saver_still else {
            return;
        };
        if still.set(&base, Some(&over)).is_err() {
            return;
        }
        let (pixels, width, height) = still.compose(weight);
        let presented = match &mut self.video {
            Some(video) => {
                // The face is part of this frame, so the saver has to be
                // marked as on screen before the frame is presented.
                video.saver_enabled(true);
                unsafe { clock_set_probe(self.clock, pixels, width, height) };
                video.present_still(pixels, width, height)
            }
            None => false,
        };
        if !presented {
            if let Some(video) = &mut self.video {
                video.saver_enabled(false);
            }
            still.render(weight);
        }
    }

    fn show_saver_still(&mut self) {
        if self.saver.0 == 0 {
            return;
        }
        // Shown before the first paint: that frame is the only one a still
        // presents, and it has to carry the face.
        unsafe { clock_show(self.clock, 1); }
        self.paint_saver_still();
        desktop::show_saver(self.saver, self.rect, true);
        self.saver_shown = true;
        unsafe {
            if presentation_active(self.saver.0) == 0 {
                overlay_show(self.overlay.0, 1);
            }
        }
    }

    /// Hides the saver. Nothing is reparented and the wallpaper window keeps
    /// the frame it already shows, so the desktop and the pointer come back on
    /// this message instead of waiting for a seek or a repaint.
    fn conceal_saver(&mut self) -> Option<f64> {
        let at = self
            .video
            .as_ref()
            .map(|video| video.frame_ms())
            .filter(|at| *at > 0.0);
        if self.saver_shown {
            unsafe {
                overlay_show(self.overlay.0, 0);
                clock_show(self.clock, 0);
            }
            desktop::show_saver(self.saver, self.rect, false);
            self.saver_shown = false;
        }
        if let Some(video) = &mut self.video {
            video.saver_enabled(false);
        }
        // The desktop surface keeps the same frame; the picture then settles
        // into its stop there, so hiding the saver reveals no older picture.
        self.saver_prepared = false;
        at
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
    /// The transition's last frame has landed; heavy surface maintenance is
    /// deferred until the desktop has settled, like the host agent defers
    /// desktop-effects calculations until its 2 s animation completes.
    transition_until: Option<Instant>,
    /// When the last pace tick ran.
    last_tick: Instant,
    /// Last download failure already reported, so a broken clip is not logged
    /// on every retry.
    last_download_log: String,
    /// The saver surface is prepared and waiting for its first decoded frame.
    saver_pending: bool,
    saver_pending_since: Instant,
    /// A child window from the mirroring or HLS process owns the surface.
    media_active: bool,
    /// The core asked for the saver while content owned the window; the frame
    /// is held and the clock waits for the content to end.
    saver_deferred: bool,
    /// The fullscreen music player is the current content of the surface.
    music: bool,
    /// Idle threshold from the engine configuration, used to decide what the
    /// surface shows when content ends.
    idle_seconds: f64,
    /// The configuration forbids input from leaving the saver; the surface then
    /// keeps the clock after content even when the machine was just used.
    ignore_input: bool,
    /// Enter/leave cycles since the host started, for the activation check.
    cycles: u32,
    /// Foreground window class from the moment the cycle began.
    focus_before: String,
}

impl Host {
    fn new(config: &EngineConfig, monitors: Vec<MonitorRect>) -> Result<Host, String> {
        // The clip cache lives on the drive: a clip downloaded once is read
        // from there on the next start, without a network request.
        crate::memory::configure(&config.cache_dir, config.cache_limit_mb);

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
            transition_until: None,
            last_tick: Instant::now(),
            last_download_log: String::new(),
            saver_pending: false,
            saver_pending_since: Instant::now(),
            media_active: false,
            saver_deferred: false,
            music: false,
            idle_seconds: config.idle_seconds,
            ignore_input: config.ignore_input,
            cycles: 0,
            focus_before: String::new(),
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

    /// Whether a media surface or the music player owns the shared window.
    fn content_active(&self) -> bool {
        self.media_active || self.music
    }

    /// Stops the shared decoder on the frame that is on screen. The saver and
    /// the wallpaper window present the same texture, so holding it freezes the
    /// desktop wallpaper too, without a seek or a second decoder.
    fn hold_decoder(&mut self) {
        for surface in &mut self.surfaces {
            if let Some(video) = &mut surface.video {
                video.pause();
            }
            surface.throttle.hold();
            surface.pace = Some(Pace::Still);
        }
    }

    /// Continues the shared clip where it stopped. Both surfaces still hold the
    /// same frame, so the first new picture is the next one in the stream.
    fn resume_decoder(&mut self) {
        for surface in &mut self.surfaces {
            if surface.kind == SurfaceKind::Video && surface.play {
                if let Some(video) = &mut surface.video {
                    video.play();
                }
                surface.throttle.play();
                surface.pace = Some(Pace::Play);
            }
        }
    }

    /// Reveals the saver on the held frame after content finished while the
    /// machine was still idle: the clock comes back and the decoder continues.
    fn reveal_deferred_saver(&mut self) {
        self.saver_deferred = false;
        self.saver_pending = false;
        for surface in &mut self.surfaces {
            if surface.kind == SurfaceKind::Video && !surface.item.as_os_str().is_empty() {
                surface.prepare_saver().ok();
                surface.reveal_saver();
                if let Some(video) = &mut surface.video {
                    video.play();
                }
                surface.throttle.play();
                surface.pace = Some(Pace::Play);
            } else if surface.kind == SurfaceKind::Still {
                surface.show_saver_still();
            }
        }
    }

    /// Watches the presentation children and the music state, and keeps the
    /// shared surface consistent with them.
    fn sync_content(&mut self, log: &mut Option<std::fs::File>) {
        let media = self
            .surfaces
            .iter()
            .any(|surface| unsafe { presentation_active(surface.saver.0) } != 0);
        if media != self.media_active {
            self.media_active = media;
            if media {
                // The surface appears on the frame that is already there; the
                // decoder stops so both screens stay on that frame.
                self.hold_decoder();
                if self.saver {
                    for surface in &self.surfaces {
                        unsafe { presentation_saver_state(surface.saver.0, 1); }
                    }
                }
                // The mirroring child draws into the saver window. The host's
                // own composition visual sits above that window's content, so
                // it is detached while the child owns the screen; otherwise a
                // healthy decoded frame can still be hidden behind the
                // wallpaper picture (or behind nothing at all) and the screen
                // reads as black.
                for surface in &mut self.surfaces {
                    if let Some(video) = &mut surface.video {
                        video.saver_suspend(true);
                    }
                }
                debug(log, "CONTENT media start");
            } else {
                debug(log, "CONTENT media end");
                for surface in &mut self.surfaces {
                    if let Some(video) = &mut surface.video {
                        video.saver_suspend(false);
                    }
                }
                self.content_finished("media", log);
            }
        }
        self.sync_music(log);
    }

    /// Decides what the surface shows after mirroring, HLS or the player ends.
    fn content_finished(&mut self, kind: &str, log: &mut Option<std::fs::File>) {
        let idle = desktop::idle_ms();
        let idle_ready = self.stays_after_content(idle);
        if self.saver {
            if idle_ready {
                // Away from the keyboard: the saved frame comes back with the
                // clock and the decoder continues from that exact frame.
                self.reveal_deferred_saver();
            } else {
                // Used while it played: the desktop comes back and the wallpaper
                // continues; the core leaves the saver on this event.
                self.saver_deferred = false;
                push_event(Event::Input);
            }
        } else {
            self.resume_decoder();
        }
        debug(
            log,
            &format!("CONTENT {kind} end idle_ms={idle} saver={} ready={idle_ready}", self.saver),
        );
    }

    /// Whether the held saver frame (with its clock) comes back rather than the
    /// desktop. `ignore_input` is a configuration promise that input never
    /// leaves the saver, so it also forbids this path from taking it down.
    fn stays_after_content(&self, idle_ms: u64) -> bool {
        stays_after_content(idle_ms, self.idle_seconds, self.ignore_input)
    }

    /// Switches the shared surface between the clock and the fullscreen music
    /// player. The player is a mode of this window, never a window of its own.
    fn sync_music(&mut self, log: &mut Option<std::fs::File>) {
        if self.media_active {
            if self.music {
                self.music = false;
                for surface in &self.surfaces {
                    unsafe { overlay_set_context(surface.overlay.0, OVERLAY_SAVER); }
                }
                debug(log, "CONTENT music=false (media owns the surface)");
            }
            return;
        }
        let wanted = self
            .surfaces
            .iter()
            .any(|surface| unsafe { overlay_wants_music(surface.overlay.0) } != 0);
        if wanted == self.music {
            return;
        }
        self.music = wanted;
        if wanted {
            self.hold_decoder();
        }
        for surface in &mut self.surfaces {
            unsafe {
                overlay_set_context(surface.overlay.0, if wanted { OVERLAY_MUSIC } else { OVERLAY_SAVER });
            }
            if wanted {
                if !surface.saver_shown {
                    if surface.kind == SurfaceKind::Video && !surface.item.as_os_str().is_empty() {
                        surface.prepare_saver().ok();
                        surface.reveal_saver();
                    } else {
                        surface.show_saver_still();
                    }
                }
                unsafe { overlay_show(surface.overlay.0, 1); }
            } else if self.saver {
                unsafe { overlay_show(surface.overlay.0, 1); }
            } else {
                unsafe { overlay_show(surface.overlay.0, 0); }
                surface.conceal_saver();
            }
        }
        if !wanted && !self.saver {
            self.resume_decoder();
        }
        debug(log, &format!("CONTENT music={}", self.music));
    }

    /// Applies the eased pace of every surface: full speed, still, or a
    /// single-frame advance.
    fn throttle_tick(&mut self, log_file: &mut Option<std::fs::File>) {
        let now = Instant::now();
        self.last_tick = now;
        // A child that died without saying goodbye must not leave the surface
        // owned by a window that no longer exists.
        for surface in &self.surfaces {
            unsafe { presentation_reap(surface.saver.0); }
        }
        self.sync_content(log_file);
        if self.saver_pending && !self.content_active() {
            // The saver surface is fed from the shared decoder, so it holds a
            // presented frame as soon as the pipeline paints. A still surface
            // paints its own picture before its window appears.
            if self
                .surfaces
                .iter()
                .all(|surface| surface.kind != SurfaceKind::Video || surface.saver_ready())
            {
                self.saver_pending = false;
                for surface in &mut self.surfaces {
                    surface.reveal_saver();
                    if surface.saver_shown {
                        // appsink can accept a STEP and then stall forever
                        // after the ramp. Start continuous playback directly.
                        if let Some(video) = &mut surface.video { video.play(); }
                        surface.throttle.play();
                        surface.pace = Some(Pace::Play);
                    }
                }
                let after = desktop::foreground_note();
                debug(
                    log_file,
                    &format!(
                        "SAVER show cycle={} wait_ms={:.0} presented={} focus_before={} focus_after={}",
                        self.cycles,
                        self.saver_pending_since.elapsed().as_secs_f64() * 1000.0,
                        self.surfaces
                            .iter()
                            .filter_map(|surface| surface.video.as_ref().map(|video| video.presented()))
                            .max()
                            .unwrap_or(0),
                        self.focus_before,
                        after
                    ),
                );
            } else if self.saver_pending_since.elapsed() > Duration::from_millis(2_500) {
                // A surface that never receives a frame must not leave the
                // saver window up in front of an empty picture.
                self.saver_pending = false;
                note(
                    log_file,
                    "SAVER not shown: no frame was presented in 2500 ms",
                );
            }
        }
        let content = self.content_active();
        for surface in &mut self.surfaces {
            if let Some(video) = &surface.video {
                let fps = video.slot_fps(0);
                if fps > 1.0 {
                    surface.fps = fps;
                }
            }
            // Content owns the picture: the decoder stays on the held frame,
            // whatever the core's pace asks for.
            if content {
                if surface.pace != Some(Pace::Still) {
                    if let Some(video) = &mut surface.video {
                        video.pause();
                    }
                    surface.pace = Some(Pace::Still);
                }
                continue;
            }
            let pace = surface.throttle.step(now, surface.fps);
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

    /// Moves the windows to the layer the core asked for, at once. The desktop
    /// layer is returned before the picture settles, so the desktop and the
    /// pointer are never held behind a fade.
    /// Prepares the saver surface from the frame the wallpaper is showing.
    ///
    /// There is no second decoder to start: the saver surface already holds
    /// the same decoded frame, so the transition only has to hold the picture
    /// still, show the window and let it move again once it is composed. The
    /// wallpaper window is never moved, so leaving costs no seek, no reparent
    /// and no repaint, and the desktop never falls back to an older frame.
    fn begin_saver(&mut self, log: &mut Option<std::fs::File>) {
        self.cycles += 1;
        self.focus_before = desktop::foreground_note();
        if self.content_active() {
            // The idle threshold passed while mirroring, HLS or the player owns
            // the screen. The saver waits on the held frame instead of covering
            // the content or showing the clock over it.
            self.saver_deferred = true;
            self.saver_pending = false;
            self.hold_decoder();
            for surface in &self.surfaces {
                unsafe { presentation_saver_state(surface.saver.0, 1); }
            }
            debug(
                log,
                &format!("SAVER deferred cycle={} content=1", self.cycles),
            );
            return;
        }
        let mut prepared: Option<i32> = Some(0);
        for surface in &mut self.surfaces {
            surface.step_probe = None;
            if surface.kind == SurfaceKind::Still && surface.still_pair.is_some() {
                // A still has no frames to wait for: its saver picture is
                // painted before the window appears.
                surface.show_saver_still();
                continue;
            }
            if surface.kind == SurfaceKind::Video && !surface.item.as_os_str().is_empty() {
                // Stop on the frame both surfaces already show. The saver
                // window appears on that picture, and motion continues after
                // it has been composed.
                if let Some(video) = &mut surface.video {
                    video.pause();
                    surface.pace = Some(Pace::Still);
                }
                surface.throttle.hold();
                surface.throttle.prime();
                match surface.prepare_saver() {
                    Ok(()) => {
                        if let Some(count) = prepared.as_mut() {
                            *count += 1;
                        }
                    }
                    Err(error) => {
                        prepared = None;
                        self.video_error = error;
                    }
                }
            }
        }
        debug(
            log,
            &format!(
                "SAVER prepare cycle={} prepared={} focus={}",
                self.cycles,
                prepared.unwrap_or(-1),
                self.focus_before
            ),
        );
        self.saver_pending = prepared.unwrap_or(0) > 0;
        self.saver_pending_since = Instant::now();
    }

    /// Takes the saver surface down on the first input. The desktop and the
    /// pointer are back on this message; the wallpaper keeps its frame and only
    /// the pace settles.
    fn end_saver(&mut self, log: &mut Option<std::fs::File>) {
        let mut reached = 0.0;
        let content = self.content_active();
        for surface in &mut self.surfaces {
            if content {
                // Content still owns the window: only the clock goes. Hiding
                // the window here would take the mirroring or HLS picture with
                // it, because that picture is a child of this window.
                unsafe { overlay_show(surface.overlay.0, 0); }
                continue;
            }
            if let Some(at) = surface.conceal_saver() {
                reached = at;
            }
            // The desktop already holds the same frame the saver stopped on;
            // the picture eases to its stop there, so revealing it shows no
            // jump and needs no repaint.
            surface.pace = Some(Pace::Play);
            surface.throttle.ease_to(0.0);
            surface.throttle.prime();
        }
        self.saver_pending = false;
        self.place_all();
        let after = desktop::foreground_note();
        // Frames the face was drawn on: zero means the saver ran without a
        // clock, which a log line is the only way to notice.
        let clock_frames: u64 = self
            .surfaces
            .iter()
            .map(|surface| unsafe { clock_draws(surface.clock) })
            .sum();
        debug(
            log,
            &format!(
                "SAVER hide cycle={} saver_ms={reached:.1} focus_before={} focus_after={} clock_frames={}",
                self.cycles,
                self.focus_before,
                after,
                clock_frames
            ),
        );
    }

    fn place_all(&mut self) {
        for surface in &mut self.surfaces {
            surface.place(self.worker, self.visible);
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
                .map_or(true, |video| video.presented() <= 0)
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
            desktop::hide_cursor_on(surface.saver, !show && self.saver);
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
                    if self.still_downloading(&path, log) {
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
                    if self.still_downloading(&path, log) {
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
                        if alpha >= 0.999 {
                            self.transition_until =
                                Some(Instant::now() + Duration::from_secs(5));
                        }
                    }
                }
                Command::Seek { position_ms } => {
                    let content = self.content_active();
                    for surface in &mut self.surfaces {
                        // Entering the saver reuses the already displayed
                        // frame. Seeking the same clip here makes the shared
                        // surface jump immediately before it is revealed.
                        if !self.saver_pending && !content {
                            if let Some(video) = &mut surface.video {
                                video.seek_ms(position_ms);
                            }
                            surface.position_ms = position_ms;
                        }
                    }
                }
                Command::Play => {
                    let content = self.content_active();
                    for surface in &mut self.surfaces {
                        surface.play = true;
                        // Mirroring, HLS or the player is on screen: the
                        // decoder keeps the held frame until it ends.
                        if content {
                            continue;
                        }
                        // Desktop shows a still; only a visible saver may
                        // start the shared timeline.
                        if self.saver && surface.saver_shown && !self.saver_pending {
                            if let Some(video) = &mut surface.video {
                                video.play();
                            }
                            surface.throttle.resume();
                            surface.pace = Some(Pace::Play);
                        }
                    }
                }
                Command::Pause => {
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
                    let entering = layer == Layer::Fullscreen && !self.saver;
                    let leaving = layer != Layer::Fullscreen && self.saver;
                    self.saver = layer == Layer::Fullscreen;
                    if entering {
                        self.begin_saver(log);
                    } else if leaving {
                        self.end_saver(log);
                    }
                }
                Command::Cursor(show) => self.set_cursor(show),
                Command::Still { base, over } => {
                    let mut failure = None;
                    for surface in &mut self.surfaces {
                        // A pack of pictures paints the wallpaper window with
                        // GDI, which a leftover video swap chain would hide.
                        if let Some(video) = &mut surface.video {
                            video.drop_desktop();
                        }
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
                        if surface.saver_shown {
                            surface.paint_saver_still();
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
                        if surface.saver_shown {
                            surface.paint_saver_still();
                        }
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
    fn still_downloading(&mut self, path: &std::path::Path, log: &mut Option<std::fs::File>) -> bool {
        if !crate::memory::is_remote(path) {
            return false;
        }
        let url = path.to_string_lossy().to_string();
        crate::memory::prefetch(&url);
        match crate::memory::state(&url) {
            crate::memory::Load::Downloading => true,
            crate::memory::Load::Ready => false,
            crate::memory::Load::Failed => {
                // The decoder would only report "not a video" for the loopback
                // endpoint; the transfer's own reason is what explains it.
                if self.last_download_log != url {
                    self.last_download_log = url.clone();
                    let reason = crate::memory::failure(&url).unwrap_or_default();
                    note(log, &format!("DOWNLOAD failed {url}: {reason}"));
                }
                true
            }
        }
    }

    /// Opens a clip on every surface: a catalog address comes from memory
    /// through the loopback endpoint, a local file straight from the drive.
    fn open_clip(&mut self, path: PathBuf, position_ms: f64, play: bool, looping: bool) {
        let path = crate::memory::locate(&path);
        self.awaiting = Some(0);
        let mut failure = None;
        for surface in &mut self.surfaces {
            let saver_playing = self.saver && surface.saver_shown && !self.saver_pending;
            let start_ms = if self.saver { position_ms } else { 0.0 };
            if let Err(error) = surface.open_video(&path, start_ms, play && saver_playing, looping) {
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
    fn advance_pending(&mut self, log: &mut Option<std::fs::File>) {
        let Some(pending) = self.pending.as_ref() else {
            return;
        };
        let path = match pending {
            Pending::Open { path, .. } => path,
            Pending::Crossfade { path, .. } => path,
        };
        let url = path.to_string_lossy().to_string();
        match crate::memory::state(&url) {
            crate::memory::Load::Downloading => return,
            crate::memory::Load::Ready => {
                if self.last_download_log != url {
                    self.last_download_log = url.clone();
                    debug(
                        log,
                        &format!("DOWNLOAD ok {url} route={}", crate::memory::route(&url)),
                    );
                }
            }
            crate::memory::Load::Failed => {
                // The decoder only sees an empty loopback body; the transfer's
                // own reason is what names the real problem.
                if self.last_download_log != url {
                    self.last_download_log = url.clone();
                    let reason = crate::memory::failure(&url).unwrap_or_default();
                    note(log, &format!("DOWNLOAD failed {url}: {reason}"));
                }
                let reason = crate::memory::failure(&url).unwrap_or_else(|| "download failed".into());
                self.pending = None;
                crate::memory::forget_failed(&url);
                push_event(Event::Failed(reason));
                return;
            }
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
        if let Some(until) = self.transition_until {
            if Instant::now() < until {
                return None;
            }
            self.transition_until = None;
        }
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

        if self.worker.0 != 0 {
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
            surface.saver_still = None;
            unsafe {
                clock_video_gone(surface.clock);
                clock_destroy(surface.clock);
            }
            unsafe { overlay_destroy(surface.overlay.0); }
            desktop::destroy(surface.saver);
            desktop::destroy(surface.hwnd);
        }
        self.surfaces.clear();
        for rect in monitors {
            let surface = Surface::new(self.instance, rect);
            if surface.usable() {
                self.surfaces.push(surface);
            }
        }
        self.worker = {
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
        if self.saver {
            self.begin_saver(&mut None);
        }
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
            surface.saver_still = None;
            unsafe {
                clock_video_gone(surface.clock);
                clock_destroy(surface.clock);
            }
            unsafe { overlay_destroy(surface.overlay.0); }
            desktop::destroy(surface.saver);
            desktop::destroy(surface.hwnd);
        }
        self.surfaces.clear();
        desktop::destroy(self.notify);
    }
}

/// Whether the surface keeps the held saver frame once content ends.
///
/// Away from the keyboard the saver belongs on screen; if the machine was used
/// while the content played, the desktop comes back and the wallpaper timer
/// continues. A configuration that ignores input keeps the saver either way.
fn stays_after_content(idle_ms: u64, idle_seconds: f64, ignore_input: bool) -> bool {
    ignore_input || (idle_seconds > 0.0 && idle_ms as f64 >= idle_seconds * 1000.0)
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

// The engine reshuffles at the end of a pass; until it does so there is no
// known successor. Never guess from catalog order and evict the current clip.
fn next_prefetch<'a>(urls: &'a [String], order: &[usize], current: usize) -> Option<&'a str> {
    let position = order.iter().position(|&index| index == current)?;
    let next = *order.get(position + 1)?;
    if next == current { return None; }
    urls.get(next).map(String::as_str)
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
        host.advance_pending(&mut log_file);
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
                if let Some(next) = next_prefetch(&urls, engine.playlist_order(), index) {
                    crate::memory::prefetch(next);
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
