//! Safe wrappers over the vendored C device layer.
//!
//! `native/video.c`, `native/still.c` and `native/http.c` come from the
//! Wallpaper prototype. They own the GStreamer compositor, the WIC still
//! compositor and the WinHTTP transfer; no engine state or scenario lives
//! there. Everything above them is Rust and the shared core.

use std::ffi::{c_char, c_double, c_int, c_ulonglong, c_void, CStr, CString};
use std::path::{Path, PathBuf};
use std::ptr;

use windows::Win32::Foundation::HWND;

#[repr(C)]
pub struct VideoOpaque {
    _private: [u8; 0],
}

#[repr(C)]
pub struct StillOpaque {
    _private: [u8; 0],
}

pub type ProgressCallback =
    extern "C" fn(user: *mut c_void, received: c_double, total: c_double) -> c_int;

extern "C" {
    pub fn gst_init(argc: *mut c_int, argv: *mut *mut *mut c_char);

    pub fn video_new(
        desktop: *mut c_void,
        saver: *mut c_void,
        width: c_int,
        height: c_int,
        error: *mut c_char,
        cap: c_int,
    ) -> *mut VideoOpaque;
    pub fn video_saver_enabled(video: *mut VideoOpaque, enabled: c_int);
    pub fn video_saver_ready(video: *const VideoOpaque) -> c_int;
    pub fn video_drop_desktop(video: *mut VideoOpaque);
    pub fn video_present_still(
        video: *mut VideoOpaque,
        bgra: *const u8,
        width: c_int,
        height: c_int,
    ) -> c_int;
    pub fn video_presented(video: *const VideoOpaque) -> c_int;
    pub fn video_free(video: *mut VideoOpaque);
    pub fn video_open(
        video: *mut VideoOpaque,
        slot: c_int,
        path: *const c_char,
        align: c_int,
        error: *mut c_char,
        cap: c_int,
    ) -> c_int;
    pub fn video_close(video: *mut VideoOpaque, slot: c_int);
    pub fn video_set_alpha(video: *mut VideoOpaque, slot: c_int, alpha: c_double);
    pub fn video_play(video: *mut VideoOpaque) -> c_int;
    pub fn video_pause(video: *mut VideoOpaque) -> c_int;
    pub fn video_set_rate(video: *mut VideoOpaque, rate: c_double) -> c_int;
    pub fn video_step(video: *mut VideoOpaque, frames: c_int) -> c_int;
    pub fn video_seek_ms(video: *mut VideoOpaque, ms: c_double) -> c_int;
    pub fn video_frame_ms(video: *const VideoOpaque) -> c_double;
    pub fn video_duration_ms(video: *const VideoOpaque) -> c_double;
    pub fn video_slot_frame_ms(video: *const VideoOpaque, slot: c_int) -> c_double;
    pub fn video_slot_fps(video: *const VideoOpaque, slot: c_int) -> c_double;
    pub fn video_slot_presented(video: *const VideoOpaque, slot: c_int) -> c_ulonglong;
    pub fn video_set_active(video: *mut VideoOpaque, slot: c_int);
    pub fn video_pump(video: *mut VideoOpaque) -> c_int;
    pub fn video_clear_eos(video: *mut VideoOpaque);
    pub fn video_error(video: *const VideoOpaque) -> *const c_char;
    pub fn video_stats(video: *const VideoOpaque, out: *mut c_char, cap: c_int);
    pub fn video_set_loop(video: *mut VideoOpaque, looping: c_int);
    pub fn video_redraw(video: *mut VideoOpaque);
    pub fn video_state(video: *const VideoOpaque) -> c_int;

    pub fn http_last_route() -> *const c_char;

    pub fn http_stream_open(url: *const c_char, error: *mut c_char, cap: c_int) -> *mut c_void;
    pub fn http_stream_open_at(
        url: *const c_char,
        offset: c_double,
        error: *mut c_char,
        cap: c_int,
    ) -> *mut c_void;
    pub fn http_stream_total(stream: *mut c_void) -> c_double;
    pub fn http_stream_read(
        stream: *mut c_void,
        buffer: *mut c_void,
        capacity: c_int,
        error: *mut c_char,
        cap: c_int,
    ) -> c_int;
    pub fn http_stream_close(stream: *mut c_void);

    pub fn still_new(
        window: *mut c_void,
        width: c_int,
        height: c_int,
        error: *mut c_char,
        cap: c_int,
    ) -> *mut StillOpaque;
    pub fn still_free(still: *mut StillOpaque);
    pub fn still_set(
        still: *mut StillOpaque,
        base: *const c_char,
        over: *const c_char,
        error: *mut c_char,
        cap: c_int,
    ) -> c_int;
    pub fn still_render(still: *mut StillOpaque, weight: c_double);
    pub fn still_compose(still: *mut StillOpaque, weight: c_double);
    pub fn still_pixels(
        still: *const StillOpaque,
        width: *mut c_int,
        height: *mut c_int,
    ) -> *const u8;
    pub fn still_ready(still: *const StillOpaque) -> c_int;
    pub fn still_base(still: *const StillOpaque) -> *const c_char;

    pub fn http_download(
        url: *const c_char,
        destination: *const c_char,
        progress: Option<ProgressCallback>,
        user: *mut c_void,
        cancel: *mut i32,
        sha256_hex: *mut c_char,
        bytes: *mut c_double,
        error: *mut c_char,
        error_cap: c_int,
    ) -> c_int;
    pub fn http_fetch(
        url: *const c_char,
        out: *mut *mut c_char,
        out_size: *mut c_int,
        error: *mut c_char,
        error_cap: c_int,
    ) -> c_int;

    fn free(pointer: *mut c_void);
}

fn buffer(cap: usize) -> Vec<c_char> {
    vec![0 as c_char; cap]
}

fn error_text(buffer: &[c_char]) -> String {
    let text = unsafe { CStr::from_ptr(buffer.as_ptr()) }
        .to_string_lossy()
        .into_owned();
    text.trim_end_matches('\0').to_string()
}

fn c_path(path: &Path) -> CString {
    // The engine hands local items a verbatim long-path prefix, which is the
    // four bytes `\`, `\`, `?`, `\`. GStreamer's file source builds an invalid
    // file:// URI from it, so the plain path is passed instead. The prefix is
    // matched byte by byte: a string literal here is easy to get wrong by one
    // backslash, and that silently produced `file://///?/C:/...`.
    let text = path.to_string_lossy();
    let bytes = text.as_bytes();
    let verbatim = bytes.len() > 4
        && bytes[0] == b'\\'
        && bytes[1] == b'\\'
        && bytes[2] == b'?'
        && bytes[3] == b'\\';
    let start = if verbatim { 4 } else { 0 };
    CString::new(&bytes[start..]).unwrap_or_default()
}

/// The route the last successful transfer used, for the journal: a forced
/// proxy, the system proxy, or a direct connection.
pub fn last_route() -> String {
    let text = unsafe { CStr::from_ptr(http_last_route()) };
    text.to_string_lossy().into_owned()
}

/// One two-slot video surface for a display window.
pub struct Video {
    raw: *mut VideoOpaque,
}

unsafe impl Send for Video {}

impl Video {
    /// The opaque handle, for native code that registers itself with the
    /// output (the clock face draws into the saver's frame).
    pub fn raw(&self) -> *mut VideoOpaque {
        self.raw
    }

    /// One decoder per monitor: the wallpaper window and the saver window are
    /// two surfaces of the same decoded frame.
    pub fn new(window: HWND, saver: HWND, width: i32, height: i32) -> Result<Video, String> {
        let mut error = buffer(512);
        let raw = unsafe {
            video_new(
                window.0 as *mut c_void,
                saver.0 as *mut c_void,
                width,
                height,
                error.as_mut_ptr(),
                error.len() as c_int,
            )
        };
        if raw.is_null() {
            return Err(non_empty(error_text(&error), "no video sink available"));
        }
        Ok(Video { raw })
    }

    pub fn saver_enabled(&mut self, enabled: bool) {
        unsafe { video_saver_enabled(self.raw, enabled as c_int) }
    }

    /// The saver surface already holds a presented frame.
    pub fn saver_ready(&self) -> bool {
        unsafe { video_saver_ready(self.raw) != 0 }
    }

    /// Releases the swap chain that owns the wallpaper window's client area,
    /// so a still can be painted there with GDI again.
    pub fn drop_desktop(&mut self) {
        unsafe { video_drop_desktop(self.raw) }
    }

    /// Presents a still pack's composed picture on the saver surface, so the
    /// clock face has a frame to draw on and refract.
    pub fn present_still(&mut self, pixels: *const u8, width: i32, height: i32) -> bool {
        unsafe { video_present_still(self.raw, pixels, width, height) != 0 }
    }

    /// Frames presented to the desktop surface.
    pub fn presented(&self) -> i32 {
        unsafe { video_presented(self.raw) }
    }

    pub fn open(&mut self, slot: u8, path: &Path, align: bool) -> Result<(), String> {
        let path = c_path(path);
        let mut error = buffer(512);
        let ok = unsafe {
            video_open(
                self.raw,
                slot as c_int,
                path.as_ptr(),
                align as c_int,
                error.as_mut_ptr(),
                error.len() as c_int,
            )
        };
        if ok == 0 {
            return Err(non_empty(error_text(&error), "cannot open the item"));
        }
        Ok(())
    }

    pub fn close(&mut self, slot: u8) {
        unsafe { video_close(self.raw, slot as c_int) }
    }

    pub fn set_alpha(&mut self, slot: u8, alpha: f64) {
        unsafe { video_set_alpha(self.raw, slot as c_int, alpha) }
    }

    pub fn play(&mut self) {
        unsafe { video_play(self.raw) };
    }

    pub fn pause(&mut self) {
        unsafe { video_pause(self.raw) };
    }

    pub fn set_rate(&mut self, rate: f64) {
        unsafe { video_set_rate(self.raw, rate) };
    }

    /// Paints the next decoded frame while the pipeline is paused.
    /// Paints the next decoded frame while the pipeline is paused. False means
    /// the pipeline refused the step event, so the sink cannot step frames and
    /// the caller has to pace the picture another way.
    pub fn step(&mut self, frames: u32) -> bool {
        unsafe { video_step(self.raw, frames as c_int) != 0 }
    }

    pub fn seek_ms(&mut self, ms: f64) {
        unsafe { video_seek_ms(self.raw, ms) };
    }

    pub fn set_active(&mut self, slot: u8) {
        unsafe { video_set_active(self.raw, slot as c_int) }
    }

    pub fn set_loop(&mut self, looping: bool) {
        unsafe { video_set_loop(self.raw, looping as c_int) }
    }

    pub fn frame_ms(&self) -> f64 {
        unsafe { video_frame_ms(self.raw) }
    }

    /// Frame rate of a decoded slot; 0 while the stream has not reported one.
    pub fn slot_fps(&self, slot: u8) -> f64 {
        unsafe { video_slot_fps(self.raw, slot as c_int) }
    }

    /// Pictures this slot has produced, for cadence diagnostics.
    pub fn slot_presented(&self, slot: u8) -> u64 {
        unsafe { video_slot_presented(self.raw, slot as c_int) as u64 }
    }

    /// Repaints the last frame after the window was moved, restacked or
    /// uncovered; a Direct3D swap chain does not do that by itself.
    pub fn redraw(&mut self) {
        unsafe { video_redraw(self.raw) }
    }

    pub fn duration_ms(&self) -> f64 {
        unsafe { video_duration_ms(self.raw) }
    }

    pub fn slot_frame_ms(&self, slot: u8) -> f64 {
        unsafe { video_slot_frame_ms(self.raw, slot as c_int) }
    }

    pub fn pump(&mut self) -> bool {
        unsafe { video_pump(self.raw) != 0 }
    }

    pub fn clear_eos(&mut self) {
        unsafe { video_clear_eos(self.raw) }
    }

    pub fn error(&self) -> String {
        let text = unsafe { CStr::from_ptr(video_error(self.raw)) }
            .to_string_lossy()
            .into_owned();
        text
    }

    /// The pipeline clock, the queue probe and the element state on one line.
    pub fn stats(&self) -> String {
        let mut buffer = [0i8; 256];
        unsafe { video_stats(self.raw, buffer.as_mut_ptr(), buffer.len() as c_int) };
        unsafe { CStr::from_ptr(buffer.as_ptr()) }
            .to_string_lossy()
            .into_owned()
    }

    /// `0` NULL, `1` READY, `2` PAUSED, `3` PLAYING; `-1` without a pipeline.
    pub fn state(&self) -> i32 {
        unsafe { video_state(self.raw) }
    }
}

impl Drop for Video {
    fn drop(&mut self) {
        unsafe { video_free(self.raw) }
    }
}

/// Two WIC-decoded stills blended into one surface.
pub struct Still {
    raw: *mut StillOpaque,
}

unsafe impl Send for Still {}

impl Still {
    pub fn new(window: HWND, width: i32, height: i32) -> Result<Still, String> {
        let mut error = buffer(512);
        let raw = unsafe {
            still_new(
                window.0 as *mut c_void,
                width,
                height,
                error.as_mut_ptr(),
                error.len() as c_int,
            )
        };
        if raw.is_null() {
            return Err(non_empty(
                error_text(&error),
                "cannot create the still surface",
            ));
        }
        Ok(Still { raw })
    }

    pub fn set(&mut self, base: &Path, over: Option<&Path>) -> Result<(), String> {
        let base = c_path(base);
        let over = over.map(c_path);
        let over_ptr = over.as_ref().map_or(ptr::null(), |value| value.as_ptr());
        let mut error = buffer(512);
        let ok = unsafe {
            still_set(
                self.raw,
                base.as_ptr(),
                over_ptr,
                error.as_mut_ptr(),
                error.len() as c_int,
            )
        };
        if ok == 0 {
            return Err(non_empty(error_text(&error), "cannot load the day frame"));
        }
        Ok(())
    }

    pub fn render(&mut self, weight: f64) {
        unsafe { still_render(self.raw, weight) }
    }

    /// Composes base with over at `weight` without painting a window, and
    /// returns the composed BGRA pixels with their size. The pixels stay valid
    /// until the still is changed or dropped.
    pub fn compose(&mut self, weight: f64) -> (*const u8, i32, i32) {
        unsafe { still_compose(self.raw, weight) };
        let mut width = 0;
        let mut height = 0;
        let pixels = unsafe { still_pixels(self.raw, &mut width, &mut height) };
        (pixels, width, height)
    }

    pub fn ready(&self) -> bool {
        unsafe { still_ready(self.raw) != 0 }
    }

    pub fn base(&self) -> String {
        unsafe { CStr::from_ptr(still_base(self.raw)) }
            .to_string_lossy()
            .into_owned()
    }
}

impl Drop for Still {
    fn drop(&mut self) {
        unsafe { still_free(self.raw) }
    }
}

/// Fetches a catalog manifest into memory through WinHTTP.
pub fn fetch_url(url: &str, limit: usize) -> Result<Vec<u8>, String> {
    let url = CString::new(url).map_err(|error| error.to_string())?;
    let mut out: *mut c_char = ptr::null_mut();
    let mut size: c_int = 0;
    let mut error = buffer(512);
    let ok = unsafe {
        http_fetch(
            url.as_ptr(),
            &mut out,
            &mut size,
            error.as_mut_ptr(),
            error.len() as c_int,
        )
    };
    if ok == 0 {
        return Err(non_empty(error_text(&error), "catalog fetch failed"));
    }
    let bytes =
        unsafe { std::slice::from_raw_parts(out as *const u8, size.max(0) as usize) }.to_vec();
    unsafe { free(out as *mut c_void) };
    if bytes.len() > limit {
        return Err(format!("body is larger than {limit} bytes"));
    }
    Ok(bytes)
}

/// Downloads a body to `destination`, keeping the prototype's certificate
/// policy and truncation checks.
pub fn download_url(url: &str, destination: &Path) -> Result<(String, u64), String> {
    let url = CString::new(url).map_err(|error| error.to_string())?;
    let destination = c_path(destination);
    let mut sha = buffer(65);
    let mut bytes: c_double = 0.0;
    let mut error = buffer(512);
    let mut cancel: i32 = 0;
    let ok = unsafe {
        http_download(
            url.as_ptr(),
            destination.as_ptr(),
            None,
            ptr::null_mut(),
            &mut cancel,
            sha.as_mut_ptr(),
            &mut bytes,
            error.as_mut_ptr(),
            error.len() as c_int,
        )
    };
    if ok == 0 {
        return Err(non_empty(error_text(&error), "download failed"));
    }
    let digest = unsafe { CStr::from_ptr(sha.as_ptr()) }
        .to_string_lossy()
        .into_owned();
    Ok((digest, bytes.max(0.0) as u64))
}

fn non_empty(value: String, fallback: &str) -> String {
    if value.is_empty() {
        fallback.to_string()
    } else {
        value
    }
}

/// A body read straight from WinHTTP. The core copies the chunks into its cache
/// file itself, so nothing of the same size is staged on disk first.
pub struct Stream {
    raw: *mut c_void,
}

unsafe impl Send for Stream {}

impl Stream {
    pub fn open(url: &str) -> Result<Stream, String> {
        Stream::open_at(url, 0.0)
    }

    /// Opens the body at `offset` bytes, so an interrupted transfer resumes
    /// where it stopped instead of downloading the whole clip again.
    pub fn open_at(url: &str, offset: f64) -> Result<Stream, String> {
        let url = CString::new(url).map_err(|error| error.to_string())?;
        let mut error = buffer(512);
        let raw = unsafe {
            http_stream_open_at(
                url.as_ptr(),
                offset,
                error.as_mut_ptr(),
                error.len() as c_int,
            )
        };
        if raw.is_null() {
            return Err(non_empty(error_text(&error), "download failed"));
        }
        Ok(Stream { raw })
    }

    pub fn total(&self) -> f64 {
        unsafe { http_stream_total(self.raw) }
    }

    pub fn read(&self, buffer: &mut [u8]) -> Result<usize, String> {
        let mut error = self::buffer(512);
        let read = unsafe {
            http_stream_read(
                self.raw,
                buffer.as_mut_ptr().cast(),
                buffer.len() as c_int,
                error.as_mut_ptr(),
                error.len() as c_int,
            )
        };
        if read < 0 {
            return Err(non_empty(error_text(&error), "read failed"));
        }
        Ok(read as usize)
    }
}

impl Drop for Stream {
    fn drop(&mut self) {
        unsafe { http_stream_close(self.raw) }
    }
}

/// Stable temp path for an HTTP body that the core reads as a stream.
pub fn temp_path(tag: &str) -> PathBuf {
    use std::sync::atomic::{AtomicU64, Ordering};
    static COUNTER: AtomicU64 = AtomicU64::new(0);
    let unique = COUNTER.fetch_add(1, Ordering::SeqCst);
    std::env::temp_dir().join(format!(
        "wallpaper-{tag}-{}-{}.part",
        std::process::id(),
        unique
    ))
}
