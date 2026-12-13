//! Dumps the distance field the glass digits are cut from, so the counters of
//! a digit can be looked at without a GPU:
//!
//! ```text
//! cargo run -p wallpaper --example glyph_atlas -- 0698 180 atlas.png
//! ```

use std::env;
use std::path::PathBuf;

use rust_glass::GlyphAtlas;

fn main() {
    let args: Vec<String> = env::args().collect();
    let text = args.get(1).cloned().unwrap_or_else(|| "0698".into());
    let size: f32 = args.get(2).and_then(|s| s.parse().ok()).unwrap_or(180.0);
    let path = args.get(3).map(PathBuf::from).unwrap_or_else(|| "atlas.png".into());

    let mut atlas = GlyphAtlas::new();
    if let Err(e) = atlas.set_font(include_bytes!("../assets/ClockDigits.ttf")) {
        eprintln!("font: {e}");
        return;
    }
    let side = atlas.size() as usize;
    let cells: Vec<(char, [f32; 4])> = text
        .chars()
        .filter_map(|ch| atlas.glyph(ch, size, 1.0).map(|q| (ch, q.uv)))
        .collect();
    let pixels = atlas.pixels();

    let scale = 2usize;
    let gap = 8usize;
    let mut sheet_w = gap;
    for (_, uv) in &cells {
        sheet_w += uv[2] as usize * scale + gap;
    }
    let sheet_h = cells.iter().map(|(_, uv)| uv[3] as usize).max().unwrap_or(1) * scale + 2 * gap;
    let mut sheet = vec![32u8; sheet_w * sheet_h * 4];
    let mut x0 = gap;
    for (ch, uv) in &cells {
        let (cx, cy, cw, chh) = (uv[0] as usize, uv[1] as usize, uv[2] as usize, uv[3] as usize);
        for y in 0..chh * scale {
            for x in 0..cw * scale {
                let value = pixels[(cy + y / scale) * side + cx + x / scale];
                let dst = ((gap + y) * sheet_w + x0 + x) * 4;
                sheet[dst] = value;
                sheet[dst + 1] = value;
                sheet[dst + 2] = value;
                sheet[dst + 3] = 255;
            }
        }
        // The outline is where the field is 0.5; mark it in blue.
        for y in 0..chh * scale {
            for x in 0..cw * scale {
                let value = pixels[(cy + y / scale) * side + cx + x / scale];
                if value.abs_diff(128) <= 8 {
                    let dst = ((gap + y) * sheet_w + x0 + x) * 4;
                    sheet[dst] = 64;
                    sheet[dst + 1] = 128;
                    sheet[dst + 2] = 255;
                }
            }
        }
        println!("{ch}: {}x{} at {cx},{cy}", cw, chh);
        x0 += cw * scale + gap;
    }
    match image::save_buffer(&path, &sheet, sheet_w as u32, sheet_h as u32, image::ExtendedColorType::Rgba8) {
        Ok(()) => println!("atlas in {}", path.display()),
        Err(e) => eprintln!("atlas: {e}"),
    }
}
