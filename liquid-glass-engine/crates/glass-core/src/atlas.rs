//! CPU-side glyph SDF atlas generation (fontsdf-backed) for `Shape::GlyphMask`.

use fontsdf::Font as SdfFont;

/// A single-channel SDF atlas (8-bit, distance offset 128) plus its grid layout.
#[derive(Clone, Debug)]
pub struct GlyphAtlas {
    /// Atlas width in pixels.
    pub width: u32,
    /// Atlas height in pixels.
    pub height: u32,
    /// Number of glyph cells per row.
    pub cols: u32,
    /// Number of glyph cells per column.
    pub rows: u32,
    /// Cell width in pixels.
    pub cell_w: u32,
    /// Cell height in pixels.
    pub cell_h: u32,
    /// Single-channel (R8) pixel data, row-major.
    pub pixels: Vec<u8>,
    /// Number of glyphs stored.
    pub count: u32,
}

/// Build an SDF atlas from a font's bytes for the given characters at `px` size.
pub fn build_atlas(font_bytes: &[u8], glyphs: &[char], px: f32) -> Result<GlyphAtlas, &'static str> {
    let sdf_font = SdfFont::from_bytes(font_bytes).map_err(|_| "font parse")?;
    // Rasterize each glyph.
    let mut cells: Vec<(fontsdf::Metrics, Vec<u8>)> = Vec::with_capacity(glyphs.len());
    let mut max_w = 0u32;
    let mut max_h = 0u32;
    for &ch in glyphs {
        let (m, img) = sdf_font.rasterize_sdf(ch, px);
        max_w = max_w.max(m.width as u32);
        max_h = max_h.max(m.height as u32);
        cells.push((m, img));
    }
    if max_w == 0 || max_h == 0 {
        return Err("empty glyphs");
    }
    let count = cells.len() as u32;
    let cols = (count as f32).sqrt().ceil().max(1.0) as u32;
    let rows = (count + cols - 1) / cols;
    let width = max_w * cols;
    let height = max_h * rows;
    let mut pixels = vec![128u8; (width * height) as usize];
    for (i, (m, img)) in cells.iter().enumerate() {
        let col = (i as u32) % cols;
        let row = (i as u32) / cols;
        let ox = col * max_w;
        let oy = row * max_h;
        for y in 0..m.height {
            for x in 0..m.width {
                let src = y * m.width + x;
                let dst = ((oy + y as u32) * width + (ox + x as u32)) as usize;
                if src < img.len() && dst < pixels.len() {
                    pixels[dst] = img[src];
                }
            }
        }
    }
    Ok(GlyphAtlas {
        width,
        height,
        cols,
        rows,
        cell_w: max_w,
        cell_h: max_h,
        pixels,
        count,
    })
}
