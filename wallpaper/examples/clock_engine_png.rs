//! Draws the saver's clock face over a synthetic picture and writes a PNG, so
//! the face can be looked at without a monitor, a saver or a video:
//!
//! ```text
//! cargo run -p wallpaper --example clock_engine_png -- clock.png
//! ```
//!
//! It exercises the same call the host makes: two bands of the surface go into
//! the engine and come back composited.

use std::env;
use std::path::PathBuf;

use wallpaper::clock_engine::{Band, Engine};

fn main() {
    let path = env::args().nth(1).map(PathBuf::from).unwrap_or_else(|| "clock-engine.png".into());
    if let Some(text) = env::var_os("CLOCK_ENGINE_TEXT") {
        wallpaper::clock_engine::force_time_text(Some(&text.to_string_lossy()));
    }
    let (w, h) = (1280u32, 720u32);
    let mut picture = vec![0u8; (w * h * 4) as usize];
    let (fw, fh) = (w as f32, h as f32);
    let blobs = [
        (fw * 0.22, fh * 0.32, fh * 0.30, [0.24f32, 0.48, 1.00]),
        (fw * 0.72, fh * 0.20, fh * 0.26, [1.00, 0.24, 0.48]),
        (fw * 0.52, fh * 0.72, fh * 0.34, [0.20, 0.88, 0.75]),
    ];
    for y in 0..h {
        for x in 0..w {
            let (px, py) = (x as f32, y as f32);
            let t = py / fh;
            let mut c = [0.04 + 0.10 * t, 0.05 + 0.02 * t, 0.12 + 0.03 * t];
            for (bx, by, br, colour) in blobs {
                let d = ((px - bx).powi(2) + (py - by).powi(2)).sqrt() / br;
                let a = (1.0 - d).clamp(0.0, 1.0) * 0.75;
                for i in 0..3 {
                    c[i] += colour[i] * a;
                }
            }
            let i = ((y * w + x) * 4) as usize;
            picture[i] = (c[2].clamp(0.0, 1.0) * 255.0) as u8;
            picture[i + 1] = (c[1].clamp(0.0, 1.0) * 255.0) as u8;
            picture[i + 2] = (c[0].clamp(0.0, 1.0) * 255.0) as u8;
            picture[i + 3] = 255;
        }
    }

    let mut engine = Engine::new();
    let started = std::time::Instant::now();
    for band in [Band::Time, Band::Date] {
        let region = band.region(w as i32, h as i32);
        let (rw, rh) = (region.width as u32, region.height as u32);
        let mut input = vec![0u8; (rw * rh * 4) as usize];
        for y in 0..rh {
            let src = (((region.y as u32 + y) * w + region.x as u32) * 4) as usize;
            let dst = (y * rw * 4) as usize;
            input[dst..dst + (rw * 4) as usize].copy_from_slice(&picture[src..src + (rw * 4) as usize]);
        }
        let mut out = vec![0u8; input.len()];
        let face_time = started.elapsed().as_secs_f64();
        if let Err(e) = engine.draw(band, &input, region, (w as i32, h as i32), face_time, &mut out) {
            eprintln!("clock face: {e}");
            return;
        }
        for y in 0..rh {
            let dst = (((region.y as u32 + y) * w + region.x as u32) * 4) as usize;
            let src = (y * rw * 4) as usize;
            picture[dst..dst + (rw * 4) as usize].copy_from_slice(&out[src..src + (rw * 4) as usize]);
        }
        println!(
            "{band:?} band {}x{} at {},{}",
            region.width, region.height, region.x, region.y
        );
    }
    println!("face drawn in {:.1} ms", started.elapsed().as_secs_f64() * 1000.0);

    if let Some(zoom) = env::var("CLOCK_ENGINE_ZOOM").ok().and_then(|z| z.parse::<u32>().ok()) {
        // The digits, blown up so their counters can be looked at closely.
        let band = Band::Time.region(w as i32, h as i32);
        let (bw, bh) = (band.width as u32, band.height as u32);
        let (zw, zh) = (bw * zoom, bh * zoom);
        let mut big = vec![0u8; (zw * zh * 4) as usize];
        for y in 0..zh {
            for x in 0..zw {
                let sx = band.x as u32 + x / zoom;
                let sy = band.y as u32 + y / zoom;
                let src = ((sy * w + sx) * 4) as usize;
                let dst = ((y * zw + x) * 4) as usize;
                big[dst..dst + 4].copy_from_slice(&picture[src..src + 4]);
            }
        }
        let zoomed = path.with_file_name(format!(
            "{}-zoom.png",
            path.file_stem().map(|s| s.to_string_lossy()).unwrap_or_default()
        ));
        if let Err(e) = image::save_buffer(&zoomed, &big, zw, zh, image::ExtendedColorType::Rgba8) {
            eprintln!("clock face: {e}");
        }
        println!("zoom in {}", zoomed.display());
    }

    // Steady state: the same band, drawn again the way the host does every
    // frame of the saver.
    let region = Band::Time.region(w as i32, h as i32);
    let (rw, rh) = (region.width as u32, region.height as u32);
    let mut input = vec![0u8; (rw * rh * 4) as usize];
    let mut out = vec![0u8; input.len()];
    for y in 0..rh {
        let src = (((region.y as u32 + y) * w + region.x as u32) * 4) as usize;
        let dst = (y * rw * 4) as usize;
        input[dst..dst + (rw * 4) as usize].copy_from_slice(&picture[src..src + (rw * 4) as usize]);
    }
    // What the host pays per presented frame: hand the band over, look for a
    // finished one. It never waits for the face.
    let rounds = 200;
    let steady = std::time::Instant::now();
    let mut taken = 0;
    for i in 0..rounds {
        let t = started.elapsed().as_secs_f64() + i as f64 / 60.0;
        engine.submit(Band::Time, &input, region, (w as i32, h as i32), t);
        if engine.take(Band::Time, &mut out) {
            taken += 1;
        }
    }
    println!(
        "host: {:.3} ms a frame over {rounds} frames, {taken} composites taken",
        steady.elapsed().as_secs_f64() * 1000.0 / rounds as f64
    );

    let engine_frame = std::time::Instant::now();
    let warm = 10;
    for _ in 0..warm {
        engine.draw(Band::Time, &input, region, (w as i32, h as i32), 0.0, &mut out).unwrap();
    }
    println!(
        "engine: {:.2} ms for one band",
        engine_frame.elapsed().as_secs_f64() * 1000.0 / warm as f64
    );

    save(&path, &picture, w, h);

    if env::var_os("CLOCK_ENGINE_ROLL").is_some() {
        // A roll in the middle: the minute is forced, so a tool can look at
        // the half of it where the old digit is leaving and the new arrives.
        // Each frame starts from the same pristine picture, as every frame the
        // host hands over does.
        let mut rolled = picture.clone();
        for (text, face_time) in [("10:59", 1.0), ("11:00", 1.0), ("11:00", 1.21)] {
            wallpaper::clock_engine::force_time_text(Some(text));
            rolled.copy_from_slice(&picture);
            draw_into(&mut engine, &mut rolled, w, h, face_time);
        }
        wallpaper::clock_engine::force_time_text(None);
        let roll = path.with_file_name(format!(
            "{}-roll.png",
            path.file_stem().map(|s| s.to_string_lossy()).unwrap_or_default()
        ));
        save(&roll, &rolled, w, h);
        println!("roll frame in {}", roll.display());
    }
}

/// Draws the time band over `picture`, the way the host composites a frame.
fn draw_into(engine: &mut Engine, picture: &mut [u8], w: u32, h: u32, face_time: f64) {
    let region = Band::Time.region(w as i32, h as i32);
    let (rw, rh) = (region.width as u32, region.height as u32);
    let mut input = vec![0u8; (rw * rh * 4) as usize];
    for y in 0..rh {
        let src = (((region.y as u32 + y) * w + region.x as u32) * 4) as usize;
        let dst = (y * rw * 4) as usize;
        input[dst..dst + (rw * 4) as usize].copy_from_slice(&picture[src..src + (rw * 4) as usize]);
    }
    let mut out = vec![0u8; input.len()];
    if env::var_os("CLOCK_ENGINE_FLAT").is_some() {
        // A flat picture shows how the band passes a plain colour through.
        for (i, byte) in input.iter_mut().enumerate() {
            *byte = [64u8, 96, 128, 192][(i / 4) % 4];
        }
    }
    engine
        .draw(Band::Time, &input, region, (w as i32, h as i32), face_time, &mut out)
        .unwrap();
    if env::var_os("CLOCK_ENGINE_FLAT").is_some() {
        let center = ((rh / 3 * rw + rw / 2) * 4) as usize;
        eprintln!("flat: in {:?} out {:?}", &input[center..center + 3], &out[center..center + 3]);
    }
    if env::var_os("CLOCK_ENGINE_DEBUG").is_some() {
        // How far the band drifts from the picture it was handed, in the spare
        // rows above the digits where no glass is drawn.
        let mut worst = 0i32;
        let mut sum = 0i64;
        let mut count = 0i64;
        for y in 0..(rh / 6) {
            for x in 0..rw {
                let i = ((y * rw + x) * 4) as usize;
                for c in 0..3 {
                    let d = (out[i + c] as i32 - input[i + c] as i32).abs();
                    worst = worst.max(d);
                    sum += d as i64;
                    count += 1;
                }
            }
        }
        if count > 0 {
            eprintln!(
                "band backdrop: mean {:.2}, worst {worst} over the empty rows",
                sum as f64 / count as f64
            );
        }
        for x in [2u32, 50, 350, 650, 703] {
            let i = ((4 * rw + x) * 4) as usize;
            eprintln!(
                "  {x}: in {:?} out {:?}",
                &input[i..i + 3],
                &out[i..i + 3]
            );
        }
    }
    for y in 0..rh {
        let dst = (((region.y as u32 + y) * w + region.x as u32) * 4) as usize;
        let src = (y * rw * 4) as usize;
        picture[dst..dst + (rw * 4) as usize].copy_from_slice(&out[src..src + (rw * 4) as usize]);
    }
}

/// Writes a BGRA picture as a PNG.
fn save(path: &PathBuf, picture: &[u8], w: u32, h: u32) {
    let mut rgba = vec![0u8; picture.len()];
    for (dst, src) in rgba.chunks_exact_mut(4).zip(picture.chunks_exact(4)) {
        dst[0] = src[2];
        dst[1] = src[1];
        dst[2] = src[0];
        dst[3] = 255;
    }
    if let Err(e) = image::save_buffer(path, &rgba, w, h, image::ExtendedColorType::Rgba8) {
        eprintln!("clock face: {e}");
    }
}
