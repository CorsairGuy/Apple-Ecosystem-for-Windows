//! The saver's clock face, drawn by the rust-glass engine inside the saver's
//! own frame.
//!
//! The host already has the wallpaper frame in D3D11 when it asks for the
//! clock. Two bands are handed over — the line of digits and the date under it
//! — and only those bands are touched: the pixels of a band come in, the
//! engine draws the glass digits over them and the band goes back into the
//! same frame before it is presented. There is no second window, no second
//! swap chain and no copy of the whole frame.
//!
//! What keeps it cheap:
//!
//! - A band is a fraction of the frame: about a fifth of it for the time and a
//!   few percent for the date, not the whole surface.
//! - The engine keeps its own damage and glyph atlas between frames, so a
//!   still picture costs one band read and one band write, and the date band
//!   only when the day changes.
//! - The roll of a changed digit is driven by the frame's time, so it moves
//!   with the same pacing as the picture it is drawn on.

use std::ffi::c_void;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::thread::JoinHandle;

use rust_glass::headless::Headless;
use rust_glass::prelude::{App, TextStyle, Weight};
use rust_glass::paint::Feather;
use rust_glass::{
    Color, Context, FrameInfo, Glass, GlassShape, GlyphQuad, Id, ImageId, Material, Order, Rect,
    rect, vec2,
};

/// The face the clock is set in, monospaced by hand.
const FONT: &[u8] = include_bytes!("../assets/ClockDigits.ttf");

/// The preview's 960x540 layout, as fractions of the surface height.
const TIME_CENTER: f32 = 0.4370;
const DATE_CENTER: f32 = 0.7540;
const TIME_FONT: f32 = 0.2500;
const DATE_FONT: f32 = 0.0556;

/// How long a changed digit takes to roll out and the new one in.
const ROLL_SECONDS: f64 = 0.42;

/// Which band of the frame a call draws.
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Band {
    /// The line of digits: `HH:MM`.
    Time = 0,
    /// The date under it.
    Date = 1,
}

/// A band of the surface, in pixels, with its top left corner at `x`, `y`.
#[derive(Clone, Copy, Debug)]
pub struct Region {
    /// Left edge of the band on the surface.
    pub x: i32,
    /// Top edge of the band on the surface.
    pub y: i32,
    /// Width of the band.
    pub width: i32,
    /// Height of the band.
    pub height: i32,
}

impl Band {
    /// The band of a `width` by `height` surface, as fractions of its height so
    /// the face keeps its proportions at every resolution.
    pub fn region(self, width: i32, height: i32) -> Region {
        let h = height as f32;
        let (wanted, centre, tall) = match self {
            Band::Time => (0.98 * h, TIME_CENTER, 0.250 * h),
            Band::Date => (0.62 * h, DATE_CENTER, 0.085 * h),
        };
        let band_width = (wanted as i32).clamp(2, width.max(2));
        let band_height = (tall as i32).clamp(2, height.max(2));
        Region {
            x: (width - band_width) / 2,
            y: ((centre * h) as i32 - band_height / 2).clamp(0, (height - band_height).max(0)),
            width: band_width,
            height: band_height,
        }
    }
}

/// One band of one frame, waiting for the worker.
struct Request {
    band: Band,
    region: Region,
    surface: (i32, i32),
    time: f64,
    /// The band's pixels of the frame, in BGRA order.
    pixels: Vec<u8>,
    number: u64,
    /// A practice frame: it builds the device and compiles the shaders, and its
    /// pixels are thrown away. It is never shown, so the face a saver opens on
    /// is its own frame and not a picture drawn over a blank band.
    warm: bool,
}

/// A composited band, ready for the host to copy into its frame.
struct Done {
    pixels: Vec<u8>,
    number: u64,
}

/// What the host thread and the worker share. The host only ever replaces the
/// newest request of a band and reads the newest result, so a frame that
/// arrives while the worker is busy replaces the one it has not started.
///
/// Each band has its own pending request: a date frame must never push the
/// digits' request out of the queue, or the digits wait a whole extra frame.
struct Shared {
    requests: [Mutex<Option<Request>>; 2],
    wake: Condvar,
    /// The newest composite of each band, by band.
    done: [Mutex<Option<Done>>; 2],
    /// Signalled when a band has a new composite; lets the host wait for the
    /// frame it just handed over without polling.
    finished: Condvar,
    closed: AtomicBool,
    number: std::sync::atomic::AtomicU64,
    /// Why the last frame could not be drawn, for the host's log.
    error: Mutex<String>,
}

/// The face, drawn on its own thread while the host presents its frames.
///
/// [`submit`](Self::submit) hands over a band of the current frame and returns
/// at once; [`take`](Self::take) copies the newest composite, or nothing when
/// the worker has not finished one yet. The glass therefore costs the saver no
/// time at all: the face runs beside the picture, at its own pace.
pub struct Engine {
    shared: Arc<Shared>,
    worker: Option<JoinHandle<()>>,
    taken: [u64; 2],
}

impl Default for Engine {
    fn default() -> Self {
        Self::new()
    }
}

impl Engine {
    /// Starts the worker thread. It creates its own GPU device there, so
    /// nothing of the engine is shared with the host's D3D11 work.
    pub fn new() -> Self {
        let shared = Arc::new(Shared {
            requests: std::array::from_fn(|_| Mutex::new(None)),
            wake: Condvar::new(),
            done: std::array::from_fn(|_| Mutex::new(None)),
            finished: Condvar::new(),
            closed: AtomicBool::new(false),
            number: std::sync::atomic::AtomicU64::new(0),
            error: Mutex::new(String::new()),
        });
        let worker = {
            let shared = Arc::clone(&shared);
            std::thread::Builder::new()
                .name("clock face".into())
                .spawn(move || worker(shared))
                .ok()
        };
        Self { shared, worker, taken: [0; 2] }
    }

    /// Hands `backdrop` (the band's pixels of the frame, BGRA) to the worker
    /// and returns the number of that request at once. A request that has not
    /// been started is replaced.
    pub fn submit(
        &mut self,
        band: Band,
        backdrop: &[u8],
        region: Region,
        surface: (i32, i32),
        time: f64,
    ) -> u64 {
        let want = (region.width.max(1) as usize) * (region.height.max(1) as usize) * 4;
        if backdrop.len() < want {
            return 0;
        }
        let number = self.shared.number.fetch_add(1, Ordering::Relaxed) + 1;
        let request = Request {
            band,
            region,
            surface,
            time,
            pixels: backdrop[..want].to_vec(),
            number,
            warm: false,
        };
        if let Ok(mut slot) = self.shared.requests[band as usize].lock() {
            *slot = Some(request);
            self.shared.wake.notify_one();
        }
        number
    }

    /// Draws one frame of `band` over a blank band and throws the pixels away.
    /// The first frame of the face is the slow one — it creates the device and
    /// compiles the shaders — so it runs here, while the saver is still closed,
    /// and the saver opens on a face that is already built. The result is not
    /// kept: the first real frame must be drawn over its own picture.
    pub fn warm(&mut self, band: Band, region: Region, surface: (i32, i32), time: f64) -> u64 {
        let want = (region.width.max(1) as usize) * (region.height.max(1) as usize) * 4;
        let number = self.shared.number.fetch_add(1, Ordering::Relaxed) + 1;
        let request = Request {
            band,
            region,
            surface,
            time,
            pixels: vec![0u8; want],
            number,
            warm: true,
        };
        if let Ok(mut slot) = self.shared.requests[band as usize].lock() {
            *slot = Some(request);
            self.shared.wake.notify_one();
        }
        number
    }

    /// Copies the newest composite of `band` that the host has not seen yet
    /// into `out`, and returns `true` when it did. Never waits for the worker.
    pub fn take(&mut self, band: Band, out: &mut [u8]) -> bool {
        self.take_at_least(band, out, 0)
    }

    /// Takes the newest composite of `band` numbered at least `at_least`.
    fn take_at_least(&mut self, band: Band, out: &mut [u8], at_least: u64) -> bool {
        let index = band as usize;
        let done = match self.shared.done[index].lock() {
            Ok(done) => done,
            Err(_) => return false,
        };
        let Some(result) = done.as_ref() else {
            return false;
        };
        if result.number < at_least.max(self.taken[index] + 1) || out.len() < result.pixels.len() {
            return false;
        }
        out[..result.pixels.len()].copy_from_slice(&result.pixels);
        self.taken[index] = result.number;
        true
    }

    /// Waits up to `timeout` for the composite of `band` numbered at least
    /// `at_least`, and copies it into `out`. Returns `false` when the face
    /// needs longer than that: the caller then keeps the band it has and the
    /// picture is never held up by the glass.
    pub fn wait_for(
        &mut self,
        band: Band,
        out: &mut [u8],
        at_least: u64,
        timeout: std::time::Duration,
    ) -> bool {
        let index = band as usize;
        let deadline = std::time::Instant::now() + timeout;
        let mut done = match self.shared.done[index].lock() {
            Ok(done) => done,
            Err(_) => return false,
        };
        loop {
            if done
                .as_ref()
                .is_some_and(|result| result.number >= at_least && out.len() >= result.pixels.len())
            {
                break;
            }
            let now = std::time::Instant::now();
            if now >= deadline {
                return false;
            }
            done = match self.shared.finished.wait_timeout(done, deadline - now) {
                Ok((done, _)) => done,
                Err(_) => return false,
            };
        }
        let Some(result) = done.as_ref() else {
            return false;
        };
        out[..result.pixels.len()].copy_from_slice(&result.pixels);
        self.taken[index] = result.number;
        true
    }

    /// Draws one band and waits for it. For tools and tests; the host uses
    /// [`submit`](Self::submit) and [`take`](Self::take).
    pub fn draw(
        &mut self,
        band: Band,
        backdrop: &[u8],
        region: Region,
        surface: (i32, i32),
        time: f64,
        out: &mut [u8],
    ) -> Result<(), String> {
        let wanted = self.submit(band, backdrop, region, surface, time);
        // The worker builds its GPU device on the first request, which takes a
        // moment; after that a band is a few milliseconds.
        for _ in 0..2000 {
            if self.take_at_least(band, out, wanted) {
                return Ok(());
            }
            std::thread::sleep(std::time::Duration::from_millis(5));
        }
        let why = self.shared.error.lock().map(|e| e.clone()).unwrap_or_default();
        if why.is_empty() {
            Err("the clock face did not finish a frame".into())
        } else {
            Err(why)
        }
    }

    /// Why the worker could not draw, when it could not.
    pub fn error(&self) -> String {
        self.shared.error.lock().map(|e| e.clone()).unwrap_or_default()
    }
}

impl Drop for Engine {
    fn drop(&mut self) {
        self.shared.closed.store(true, Ordering::Relaxed);
        self.shared.wake.notify_all();
        if let Some(worker) = self.worker.take() {
            let _ = worker.join();
        }
    }
}

/// State of one band inside the worker.
struct BandState {
    headless: Option<Headless>,
    size: (u32, u32),
    image: Option<ImageId>,
    text: String,
    from: String,
    roll_start: Option<f64>,
    /// How much the engine darkens a picture handed to it, measured once.
    gain: Option<f32>,
}

impl BandState {
    const fn new() -> Self {
        Self {
            headless: None,
            size: (0, 0),
            image: None,
            text: String::new(),
            from: String::new(),
            roll_start: None,
            gain: None,
        }
    }

    /// Draws `request` and returns the composited band in BGRA order.
    fn draw(&mut self, request: &Request) -> Result<Vec<u8>, String> {
        let region = request.region;
        let (w, h) = (region.width.max(1) as u32, region.height.max(1) as u32);
        let debug = std::env::var_os("CLOCK_ENGINE_DEBUG").is_some();
        if self.size != (w, h) || self.headless.is_none() {
            if debug {
                eprintln!("clock engine: creating a {w}x{h} device");
            }
            let mut headless = Headless::new(w, h, 1.0)?;
            // Every band arrives as a whole fresh picture, so nothing may be
            // kept from the last frame: a skipped pixel is a stale one.
            headless.set_full_redraw(true);
            if std::env::var_os("CLOCK_ENGINE_LOW").is_some() {
                headless.ctx.quality = rust_glass::Quality::Low;
            }
            self.headless = Some(headless);
            self.size = (w, h);
            self.image = None;
            if debug {
                eprintln!("clock engine: device ready");
            }
        }
        let headless = self.headless.as_mut().expect("headless was just created");
        if !headless.ctx.glyphs.has_font() {
            headless.ctx.glyphs.set_font(FONT)?;
        }
        // The pixels of the frame become the picture the glass bends; the
        // texture is reused, so a moving picture costs one upload.
        let rgba = bgra_to_rgba(&request.pixels);
        let image = match self.image {
            Some(id) => {
                headless.ctx.update_image(id, w, h, rgba);
                id
            }
            None => {
                let id = headless.ctx.add_image(w, h, rgba);
                self.image = Some(id);
                id
            }
        };
        let mut face = Face {
            image,
            band: request.band,
            region,
            surface: request.surface,
            time: request.time,
            text: &mut self.text,
            from: &mut self.from,
            roll_start: &mut self.roll_start,
        };
        let encode = std::time::Instant::now();
        headless.step(&mut face, 1.0 / 60.0, &[]);
        let encoded = encode.elapsed();
        let read = std::time::Instant::now();
        let pixels = headless.pixels();
        if debug {
            eprintln!(
                "clock engine: {w}x{h} encode {:.2} ms, readback {:.2} ms",
                encoded.as_secs_f64() * 1000.0,
                read.elapsed().as_secs_f64() * 1000.0
            );
        }
        let mut out = vec![0u8; (w * h * 4) as usize];
        for (dst, src) in out.chunks_exact_mut(4).zip(pixels.chunks_exact(4)) {
            dst[0] = src[2];
            dst[1] = src[1];
            dst[2] = src[0];
            dst[3] = 255;
        }
        if self.gain.is_none() {
            self.gain = Some(measure_gain(&out, &request.pixels));
        }
        if let Some(gain) = self.gain.filter(|gain| (*gain - 1.0).abs() > 0.002) {
            let lut = gain_lut(gain);
            for pixel in out.chunks_exact_mut(4) {
                pixel[0] = lut[pixel[0] as usize];
                pixel[1] = lut[pixel[1] as usize];
                pixel[2] = lut[pixel[2] as usize];
            }
        }
        feather(&mut out, &request.pixels, w as usize, h as usize);
        Ok(out)
    }
}

/// The worker: draws whatever request the host last left, as fast as it can.
fn worker(shared: Arc<Shared>) {
    if std::env::var_os("CLOCK_ENGINE_DEBUG").is_some() {
        eprintln!("clock engine: worker started on {:?}", std::thread::current().name());
    }
    let mut bands = [BandState::new(), BandState::new()];
    loop {
        let request = loop {
            if shared.closed.load(Ordering::Relaxed) {
                return;
            }
            /* The digits go first: the saver waits for that band on the frame
             * it draws, and the date can wait a frame without being seen. */
            let mut picked = None;
            for index in 0..2 {
                if let Ok(mut slot) = shared.requests[index].lock() {
                    if slot.is_some() {
                        picked = slot.take();
                        break;
                    }
                }
            }
            if let Some(request) = picked {
                break request;
            }
            /* Waits for either band, with a short limit so a missed wakeup
             * cannot park the face forever. */
            match shared.requests[0].lock() {
                Ok(slot) => {
                    let _ = shared
                        .wake
                        .wait_timeout(slot, std::time::Duration::from_millis(50));
                }
                Err(_) => return,
            }
        };
        let index = request.band as usize;
        if std::env::var_os("CLOCK_ENGINE_DEBUG").is_some() {
            eprintln!("clock engine: band {index} {}x{}", request.region.width, request.region.height);
        }
        match bands[index].draw(&request) {
            Ok(pixels) => {
                /* A practice frame is never handed to the host. */
                if request.warm {
                    continue;
                }
                if let Ok(mut done) = shared.done[index].lock() {
                    *done = Some(Done { pixels, number: request.number });
                }
                shared.finished.notify_all();
            }
            Err(why) => {
                if let Ok(mut error) = shared.error.lock() {
                    *error = why;
                }
            }
        }
    }
}

/// One frame of one band.
struct Face<'a> {
    image: ImageId,
    band: Band,
    region: Region,
    surface: (i32, i32),
    time: f64,
    text: &'a mut String,
    from: &'a mut String,
    roll_start: &'a mut Option<f64>,
}

impl App for Face<'_> {
    fn update(&mut self, ctx: &mut Context, _info: &FrameInfo) {
        let region = self.region;
        let local = rect(0.0, 0.0, region.width as f32, region.height as f32);
        {
            // The picture fills the band; a spare ring of it covers the soft
            // edge of the rectangle, so the band has no seam against the frame
            // around it.
            let mut painter = ctx.painter(0, local);
            let (w, h) = (local.width(), local.height());
            let spill = rect(-2.0, -2.0, w + 4.0, h + 4.0);
            // The picture keeps its own scale: the ring past the edge is the
            // same pixels, so the band blends into the frame around it.
            let uv = rect(-2.0 / w, -2.0 / h, 1.0 + 2.0 / w, 1.0 + 2.0 / h);
            painter.image(spill, 0.0, self.image, uv, Color::WHITE);
        }
        let layer = ctx.layer(Id::new("clock face"), Order::Content);
        match self.band {
            Band::Time => self.time_band(ctx, layer, local),
            Band::Date => self.date_band(ctx, layer, local),
        }
    }
}

impl Face<'_> {
    /// The line of digits, with a changed one rolling out and its replacement
    /// rolling in.
    fn time_band(&mut self, ctx: &mut Context, layer: usize, local: Rect) {
        let (hour, minute, _, _, _) = local_time();
        let now = forced_time_text().unwrap_or_else(|| format!("{hour:02}:{minute:02}"));
        self.advance(&now);
        let progress = match *self.roll_start {
            Some(start) => (((self.time - start) / ROLL_SECONDS).clamp(0.0, 1.0)) as f32,
            None => 1.0,
        };
        let ease = progress * progress * (3.0 - 2.0 * progress);
        if std::env::var_os("CLOCK_ENGINE_DEBUG").is_some() {
            eprintln!("clock engine: digits {now} at {:.2}, roll {progress:.2}", self.time);
        }

        let font = (TIME_FONT * self.surface.1 as f32).max(8.0);
        let (run, total) = glyph_run(ctx, &now, font);
        if run.is_empty() {
            return;
        }
        let origin_x = self.surface.0 as f32 * 0.5 - total * 0.5 - self.region.x as f32;
        let mut pen = origin_x;
        let mut top = f32::MAX;
        let mut bottom = f32::MIN;
        let mut pens = Vec::with_capacity(run.len());
        for (_, quad) in &run {
            pens.push(pen);
            top = top.min(quad.offset.y);
            bottom = bottom.max(quad.offset.y + quad.size.y);
            pen += quad.advance;
        }
        let centre = TIME_CENTER * self.surface.1 as f32 - self.region.y as f32;
        let baseline = centre - (top + bottom) * 0.5;

        let cell = font;
        let mut shapes = Vec::with_capacity(run.len() + 2);
        let old = self.from.clone();
        let old_run: Vec<char> = old.chars().collect();
        let same_length = old_run.len() == run.len() && progress < 1.0;
        for (i, (ch, quad)) in run.iter().enumerate() {
            let changed = same_length && old_run.get(i) != Some(ch);
            if changed {
                // The outgoing digit leaves upwards, the new one arrives from
                // below, the same 420 ms the reference takes.
                if let Some(previous) = old_run.get(i).and_then(|c| ctx.glyphs.glyph(*c, font, 1.0)) {
                    let y = baseline - ease * cell;
                    shapes.push(GlassShape::glyph(vec2(pens[i], y), &previous));
                }
                let y = baseline + (1.0 - ease) * cell;
                shapes.push(GlassShape::glyph(vec2(pens[i], y), quad));
            } else {
                shapes.push(GlassShape::glyph(vec2(pens[i], baseline), quad));
            }
        }
        let mut glass = Glass::group(shapes, clock_material());
        // Digits stay apart: the roll must not fuse the two into a drop.
        glass.fuse = 0.0;
        ctx.prepare_glass(Id::new("clock digits"), &mut glass, true);
        let band = rect(0.0, 0.0, local.width(), local.height());
        let mut painter = ctx.painter(layer, band);
        let mask = painter.add_mask(band, 0.0, false, Feather::default());
        painter.with_mask(mask, |painter| painter.glass(&glass));
    }

    /// The text of the digits, or `None` for the local clock. Tests use it to
    /// capture a frame in the middle of a roll.
    /// The date under the clock, as plain text.
    fn date_band(&mut self, ctx: &mut Context, layer: usize, local: Rect) {
        let (_, _, weekday, day, month) = local_time();
        let text = format!("{}, {} {}", weekday_name(weekday), day, month_name(month));
        let font = (DATE_FONT * self.surface.1 as f32).max(6.0);
        let label = ctx.text.layout(&text, &TextStyle::new(font).weight(Weight::Medium));
        let mut painter = ctx.painter(layer, local);
        let centre = DATE_CENTER * self.surface.1 as f32 - self.region.y as f32;
        let line = rect(0.0, centre - local.height() * 0.5, local.width(), local.height());
        painter.text_centered(line, &label, Color::white(0.82), 1.0);
    }

    /// Starts a roll when the time text changed by whole digits.
    fn advance(&mut self, now: &str) {
        if *self.text == now {
            return;
        }
        let rolling = self.roll_start.is_some_and(|start| self.time - start < ROLL_SECONDS);
        if rolling {
            return;
        }
        if self.text.chars().count() == now.chars().count() && !self.text.is_empty() {
            *self.from = std::mem::replace(self.text, now.to_string());
            *self.roll_start = Some(self.time);
        } else {
            *self.text = now.to_string();
            *self.from = now.to_string();
            *self.roll_start = None;
        }
    }
}

/// Text the digits are forced to show, for tools that capture a roll.
static FORCED_TIME: Mutex<Option<String>> = Mutex::new(None);

/// Forces the digits to `text` for every frame, or back to the clock with
/// `None`. A test and tool seam: the saver never calls it.
#[doc(hidden)]
pub fn force_time_text(text: Option<&str>) {
    if let Ok(mut forced) = FORCED_TIME.lock() {
        *forced = text.map(str::to_string);
    }
}

fn forced_time_text() -> Option<String> {
    FORCED_TIME.lock().ok().and_then(|forced| forced.clone())
}

/// The picture the engine gives back is a shade darker than the one handed to
/// it: its pipeline is not a straight copy. The middle of the ratio of the two
/// gives that shade, taken over a whole frame of a real picture so the glass
/// cannot pull it off.
fn measure_gain(out: &[u8], frame: &[u8]) -> f32 {
    let mut ratios = Vec::new();
    for (produced, handed) in out.chunks_exact(4).zip(frame.chunks_exact(4)) {
        let a = 0.114 * handed[0] as f32 + 0.587 * handed[1] as f32 + 0.299 * handed[2] as f32;
        if a < 40.0 {
            continue;
        }
        let b = 0.114 * produced[0] as f32 + 0.587 * produced[1] as f32 + 0.299 * produced[2] as f32;
        let ratio = b / a;
        if (0.5..1.6).contains(&ratio) {
            ratios.push(ratio);
        }
    }
    if ratios.len() < 1000 {
        return 1.0;
    }
    ratios.sort_by(|a, b| a.partial_cmp(b).unwrap_or(std::cmp::Ordering::Equal));
    let middle = ratios[ratios.len() / 2];
    middle.clamp(0.9, 1.1)
}

/// Undoes `gain` for every 8-bit value.
fn gain_lut(gain: f32) -> [u8; 256] {
    let mut lut = [0u8; 256];
    for (value, entry) in lut.iter_mut().enumerate() {
        *entry = (value as f32 / gain).round().clamp(0.0, 255.0) as u8;
    }
    lut
}

/// Blends the band into the frame it came from along its border, so the
/// rectangle has no visible edge even where the face is a shade off the rest of
/// the picture. The digits sit well inside, so they keep their own pixels.
fn feather(out: &mut [u8], frame: &[u8], w: usize, h: usize) {
    if w == 0 || h == 0 || frame.len() < out.len() {
        return;
    }
    const FEATHER: usize = 10;
    for y in 0..h {
        for x in 0..w {
            let edge = (x + 1).min(w - x).min(y + 1).min(h - y);
            if edge >= FEATHER {
                continue;
            }
            let t = (edge as f32 / FEATHER as f32).powi(2);
            let i = (y * w + x) * 4;
            for c in 0..3 {
                let near = frame[i + c] as f32;
                let far = out[i + c] as f32;
                out[i + c] = (near + (far - near) * t).round().clamp(0.0, 255.0) as u8;
            }
        }
    }
}

/// The quads of `text` and its width, in device pixels.
fn glyph_run(ctx: &mut Context, text: &str, font: f32) -> (Vec<(char, GlyphQuad)>, f32) {
    let mut run = Vec::with_capacity(text.chars().count());
    let mut total = 0.0;
    for ch in text.chars() {
        if let Some(quad) = ctx.glyphs.glyph(ch, font, 1.0) {
            total += quad.advance;
            run.push((ch, quad));
        }
    }
    (run, total)
}

/// The material of the digits: the engine's own clear glass, unmodified. The
/// presets are `Material::CLEAR`, `REGULAR`, `THICK` and `LENS`; swap the one
/// here to see the same face in another glass.
fn clock_material() -> Material {
    Material::CLEAR
}

fn bgra_to_rgba(src: &[u8]) -> Vec<u8> {
    let mut out = vec![0u8; src.len()];
    for (dst, px) in out.chunks_exact_mut(4).zip(src.chunks_exact(4)) {
        dst[0] = px[2];
        dst[1] = px[1];
        dst[2] = px[0];
        dst[3] = 255;
    }
    out
}

const WEEKDAYS: [&str; 7] =
    ["Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"];
const MONTHS: [&str; 12] = [
    "January", "February", "March", "April", "May", "June", "July", "August", "September",
    "October", "November", "December",
];

fn weekday_name(day: u32) -> &'static str {
    WEEKDAYS[(day as usize).min(6)]
}

fn month_name(month: u32) -> &'static str {
    MONTHS[(month.clamp(1, 12) - 1) as usize]
}

/// Local time: hour, minute, weekday, day, month.
#[cfg(windows)]
fn local_time() -> (u32, u32, u32, u32, u32) {
    use windows::Win32::System::SystemInformation::GetLocalTime;
    let t = unsafe { GetLocalTime() };
    (t.wHour as u32, t.wMinute as u32, t.wDayOfWeek as u32, t.wDay as u32, t.wMonth as u32)
}

/// Without a platform clock the face shows UTC.
#[cfg(not(windows))]
fn local_time() -> (u32, u32, u32, u32, u32) {
    let secs = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);
    let days = (secs / 86_400) as i64;
    let hour = (secs % 86_400 / 3600) as u32;
    let minute = (secs % 3600 / 60) as u32;
    let z = days + 719_468;
    let era = z.div_euclid(146_097);
    let doe = z - era * 146_097;
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let day = (doy - (153 * mp + 2) / 5 + 1) as u32;
    let month = (if mp < 10 { mp + 3 } else { mp - 9 }) as u32;
    let weekday = (days + 4).rem_euclid(7) as u32;
    (hour, minute, weekday, day, month)
}

/// The band `band` of a `width` by `height` surface, in pixels, into `out`:
/// its left edge, top edge, width and height. Returns 1 on success.
///
/// # Safety
/// `out` must hold four `i32` values.
#[no_mangle]
pub unsafe extern "C" fn glass_rt_region(band: i32, width: i32, height: i32, out: *mut i32) -> i32 {
    if out.is_null() || width < 2 || height < 2 {
        return 0;
    }
    let band = if band == 1 { Band::Date } else { Band::Time };
    let region = band.region(width, height);
    std::ptr::copy_nonoverlapping(
        [region.x, region.y, region.width, region.height].as_ptr(),
        out,
        4,
    );
    1
}

/// The engine the C host owns, one per saver.
#[no_mangle]
pub extern "C" fn glass_rt_create() -> *mut c_void {
    Box::into_raw(Box::new(Engine::new())).cast()
}

/// Hands one band to the worker and returns at once with the number of that
/// request, or 0 when it was not accepted.
///
/// # Safety
/// `handle` must come from [`glass_rt_create`]; `backdrop` must hold
/// `region[2] * region[3] * 4` bytes.
#[no_mangle]
pub unsafe extern "C" fn glass_rt_submit(
    handle: *mut c_void,
    band: i32,
    backdrop: *const u8,
    region: *const i32,
    surface: *const i32,
    time: f64,
) -> u64 {
    if handle.is_null() || backdrop.is_null() {
        return 0;
    }
    let Some(engine) = (handle as *mut Engine).as_mut() else {
        return 0;
    };
    let Some(region) = region.cast::<[i32; 4]>().as_ref() else {
        return 0;
    };
    let Some(surface) = surface.cast::<[i32; 2]>().as_ref() else {
        return 0;
    };
    let band = match band {
        1 => Band::Date,
        _ => Band::Time,
    };
    let area = Region { x: region[0], y: region[1], width: region[2], height: region[3] };
    let count = (area.width.max(1) as usize) * (area.height.max(1) as usize) * 4;
    let backdrop = std::slice::from_raw_parts(backdrop, count);
    engine.submit(band, backdrop, area, (surface[0], surface[1]), time)
}

/// Waits up to `timeout_ms` for the composite of `band` numbered at least
/// `at_least` and copies it into `out`. Returns 1 when it did, 0 when the face
/// needs longer than that.
///
/// # Safety
/// `handle` must come from [`glass_rt_create`]; `out` must hold `len` bytes.
#[no_mangle]
pub unsafe extern "C" fn glass_rt_wait(
    handle: *mut c_void,
    band: i32,
    out: *mut u8,
    len: i32,
    at_least: u64,
    timeout_ms: i32,
) -> i32 {
    if handle.is_null() || out.is_null() || len <= 0 || timeout_ms <= 0 {
        return 0;
    }
    let Some(engine) = (handle as *mut Engine).as_mut() else {
        return 0;
    };
    let out = std::slice::from_raw_parts_mut(out, len as usize);
    let band = if band == 1 { Band::Date } else { Band::Time };
    let timeout = std::time::Duration::from_millis(timeout_ms as u64);
    if engine.wait_for(band, out, at_least, timeout) {
        1
    } else {
        0
    }
}

/// Draws one practice frame of `band` over a blank band and throws the pixels
/// away: it builds the face's device and shaders before the saver opens.
/// Returns 1 when the request was accepted.
///
/// # Safety
/// `handle` must come from [`glass_rt_create`]; `region` must hold four `i32`
/// values and `surface` two.
#[no_mangle]
pub unsafe extern "C" fn glass_rt_warm(
    handle: *mut c_void,
    band: i32,
    region: *const i32,
    surface: *const i32,
    time: f64,
) -> i32 {
    if handle.is_null() {
        return 0;
    }
    let Some(engine) = (handle as *mut Engine).as_mut() else {
        return 0;
    };
    let Some(region) = region.cast::<[i32; 4]>().as_ref() else {
        return 0;
    };
    let Some(surface) = surface.cast::<[i32; 2]>().as_ref() else {
        return 0;
    };
    let band = match band {
        1 => Band::Date,
        _ => Band::Time,
    };
    let area = Region { x: region[0], y: region[1], width: region[2], height: region[3] };
    engine.warm(band, area, (surface[0], surface[1]), time);
    1
}

/// Copies the newest composite the host has not seen into `out` and returns 1
/// when it did, 0 when there is nothing new. Never waits.
///
/// # Safety
/// `handle` must come from [`glass_rt_create`]; `out` must hold `len` bytes.
#[no_mangle]
pub unsafe extern "C" fn glass_rt_take(handle: *mut c_void, band: i32, out: *mut u8, len: i32) -> i32 {
    if handle.is_null() || out.is_null() || len <= 0 {
        return 0;
    }
    let Some(engine) = (handle as *mut Engine).as_mut() else {
        return 0;
    };
    let out = std::slice::from_raw_parts_mut(out, len as usize);
    let band = if band == 1 { Band::Date } else { Band::Time };
    if engine.take(band, out) {
        1
    } else {
        0
    }
}

/// Frees an engine made by [`glass_rt_create`].
///
/// # Safety
/// `handle` must come from [`glass_rt_create`] and not be used afterwards.
#[no_mangle]
pub unsafe extern "C" fn glass_rt_destroy(handle: *mut c_void) {
    if !handle.is_null() {
        drop(Box::from_raw(handle as *mut Engine));
    }
}
