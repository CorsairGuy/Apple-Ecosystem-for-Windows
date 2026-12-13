//! The clock face, drawn with the engine as it comes: the time as glass
//! glyphs, the date under it as text, over a wallpaper with something to bend.
//!
//! ```text
//! cargo run --release -p clock
//! ```
//!
//! The digits are the glass: their outline comes from `ClockDigits.ttf` as a
//! distance field, so refraction, the rim and the shadow follow the stroke
//! instead of a rounded rectangle. There are no plates behind them.

#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

use std::time::Duration;

use rust_glass::prelude::*;
use rust_glass::{
    App, Color, Context, Corner, FrameInfo, Glass, Id, Material, Options, Order, rect, run, vec2,
};

/// The face the clock is set in: monospaced digits with the holes drawn by
/// hand.
const FONT: &[u8] =
    include_bytes!(concat!(env!("CARGO_MANIFEST_DIR"), "/../../../../wallpaper/assets/ClockDigits.ttf"));

/// Size of the digits, in points.
const DIGIT_SIZE: f32 = 210.0;

struct Clock;

impl App for Clock {
    fn setup(&mut self, ctx: &mut Context) {
        if let Err(e) = ctx.glyphs.set_font(FONT) {
            eprintln!("clock: {e}");
        }
    }

    fn update(&mut self, ctx: &mut Context, _info: &FrameInfo) {
        let screen = ctx.screen;
        let (w, h) = (screen.width(), screen.height());

        // The wallpaper: a night gradient and a few lit patches to refract.
        let mut painter = ctx.painter(0, screen);
        painter.gradient(
            screen,
            0.0,
            Color::hex(0x090F24),
            Color::hex(0x2A0B24),
            vec2(0.25, 1.0),
        );
        painter.fill(
            rect(w * 0.10, h * 0.30, 420.0, 420.0),
            Corner::Capsule,
            Color::hex(0x3D7BFF).alpha(0.50),
        );
        painter.fill(
            rect(w * 0.56, h * 0.12, 380.0, 380.0),
            Corner::Capsule,
            Color::hex(0xFF3D7B).alpha(0.42),
        );
        painter.fill(
            rect(w * 0.38, h * 0.55, 520.0, 520.0),
            Corner::Capsule,
            Color::hex(0x33E0C0).alpha(0.36),
        );

        let (time, date) = now();
        let ppp = ctx.pixels_per_point;
        let width = ctx.glyphs.measure(&time, DIGIT_SIZE, ppp);
        // The reference centres the time at 43.7 % of the height, the date
        // below it: the baseline sits half a cap height under that centre.
        let baseline = h * 0.437 + DIGIT_SIZE * 0.34;
        let pen = vec2((w - width) * 0.5, baseline);
        let shapes = ctx.glyphs.shapes(&time, DIGIT_SIZE, ppp, pen);

        let layer = ctx.layer(Id::new("clock"), Order::Content);
        let mut glass = Glass::group(shapes, clock_material());
        // Adapts the digits to how bright the wallpaper behind them is.
        ctx.prepare_glass(Id::new("clock digits"), &mut glass, true);

        let label = ctx.text.layout(&date, &TextStyle::new(28.0).weight(Weight::Medium));
        let mut painter = ctx.painter(layer, screen);
        painter.glass(&glass);
        let line = rect(0.0, h * 0.754 - 20.0, w, 40.0);
        painter.text_centered(line, &label, Color::white(0.82), 1.0);

        // Nothing animates yet, but the minute has to arrive on time.
        ctx.request_repaint_after(Duration::from_millis(250));
    }
}

/// The material of the digits: clear glass with a tight bend and a bright rim,
/// the way the reference tunes it for letter strokes rather than for cards.
fn clock_material() -> Material {
    Material {
        refraction: 16.0,
        depth: 7.0,
        outer_refraction: 3.0,
        outer_depth: 3.0,
        dispersion: 0.10,
        // The digits stay clear: the backdrop is not compressed towards a
        // light face, only saturated a little.
        blur: 0.25,
        magnify: 1.0,
        light_range: (0.0, 1.0),
        dark_range: (0.0, 1.0),
        saturation: 1.35,
        rim: 0.75,
        rim_width: 0.55,
        rim_base: 0.18,
        dark_edge: 0.18,
        light_spill: 0.12,
        inner_glow: 0.10,
        inner_shadow: 0.04,
        shadow: 0.0,
        tint: None,
        ..Material::CLEAR
    }
}

/// Local time as `HH:MM` and the date under it.
fn now() -> (String, String) {
    let (month, day, hour, minute, weekday) = local_parts();
    let date = format!("{weekday}, {day} {month}");
    (format!("{hour:02}:{minute:02}"), date)
}

#[cfg(windows)]
fn local_parts() -> (String, u32, u32, u32, String) {
    use windows_sys::Win32::System::SystemInformation::GetLocalTime;
    let mut t = unsafe { std::mem::zeroed::<windows_sys::Win32::Foundation::SYSTEMTIME>() };
    unsafe { GetLocalTime(&mut t) };
    const MONTHS: [&str; 12] = [
        "January", "February", "March", "April", "May", "June", "July", "August", "September",
        "October", "November", "December",
    ];
    const DAYS: [&str; 7] =
        ["Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"];
    let month = MONTHS[(t.wMonth as usize).clamp(1, 12) - 1];
    let weekday = DAYS[(t.wDayOfWeek as usize).min(6)];
    (month.to_string(), t.wDay as u32, t.wHour as u32, t.wMinute as u32, weekday.to_string())
}

/// Without a platform clock the face shows UTC, so the window still tells the
/// time.
#[cfg(not(windows))]
fn local_parts() -> (String, u32, u32, u32, String) {
    let secs = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);
    let days = (secs / 86_400) as i64;
    let hour = (secs % 86_400 / 3600) as u32;
    let minute = (secs % 3600 / 60) as u32;
    // Days since 1970-01-01 to a civil date.
    let z = days + 719_468;
    let era = z.div_euclid(146_097);
    let doe = z - era * 146_097;
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
    let y = yoe + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let day = (doy - (153 * mp + 2) / 5 + 1) as u32;
    let month = (if mp < 10 { mp + 3 } else { mp - 9 }) as u32;
    let _ = y;
    let weekday = ["Thursday", "Friday", "Saturday", "Sunday", "Monday", "Tuesday", "Wednesday"]
        [(days.rem_euclid(7)) as usize];
    (format!("{month}"), day, hour, minute, weekday.to_string())
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if let Some(i) = args.iter().position(|a| a == "--png") {
        let path = args.get(i + 1).cloned().unwrap_or_else(|| "clock.png".into());
        if let Err(e) = capture(&path) {
            eprintln!("clock: {e}");
        }
        return;
    }
    let options = Options {
        title: "Clock".into(),
        size: (960.0, 540.0),
        min_size: (480.0, 270.0),
        ..Options::default()
    };
    if let Err(e) = run(options, Clock) {
        eprintln!("clock: {e}");
    }
}

/// Draws one frame without a window and writes it to `path`. Used to check the
/// face without opening it.
fn capture(path: &str) -> Result<(), String> {
    let (w, h) = (960u32, 540u32);
    let mut headless = rust_glass::headless::Headless::new(w, h, 1.0)?;
    headless.ctx.glyphs.set_font(FONT)?;
    let mut app = Clock;
    headless.step(&mut app, 0.0, &[]);
    let pixels = headless.pixels();
    image::save_buffer(path, &pixels, w, h, image::ColorType::Rgba8).map_err(|e| e.to_string())
}
