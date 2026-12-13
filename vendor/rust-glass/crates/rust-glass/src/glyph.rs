//! Glyphs as glass: a signed distance atlas of a font's outlines, so a letter
//! or a digit can be the shape of a glass element instead of paint.
//!
//! The shader reads the distance of the outline exactly where it reads the
//! distance of a rounded rectangle, so refraction, dispersion, the rim and the
//! shadow all follow the stroke. A texel holds, in 8 bits, the distance in
//! pixels: 0.5 is the outline, 0.5 plus [`SPREAD`] pixels is outside, 0.5 minus
//! [`SPREAD`] pixels is inside. Distances are computed from the glyph's
//! coverage mask, so the field is in the same pixels the glass is drawn in.
//!
//! ```no_run
//! # use rust_glass::{Context, prelude::*};
//! # fn draw(ctx: &mut Context, font: &[u8]) {
//! ctx.glyphs.set_font(font).unwrap();
//! let quad = ctx.glyphs.glyph('8', 200.0, ctx.pixels_per_point).unwrap();
//! let mut painter = ctx.painter(0, ctx.screen);
//! let shape = GlassShape::glyph(vec2(100.0, 300.0), &quad);
//! painter.glass(&Glass::group(vec![shape], Material::CLEAR));
//! # }
//! ```

use std::collections::HashMap;

use crate::geometry::{Rect, Vec2, vec2};

/// Distance, in pixels, that half of the atlas range covers.
pub const SPREAD: f32 = 8.0;

/// Side of the square atlas, in texels.
const ATLAS_SIZE: u32 = 1024;

/// Room kept around the outline so the sampled field has values past the edge.
const PAD: u32 = SPREAD as u32 + 2;

/// Where one glyph sits in the atlas and how it is placed on the baseline.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct GlyphQuad {
    /// Atlas rectangle in texels: `x`, `y`, `width`, `height`.
    pub uv: [f32; 4],
    /// Size of the glyph's distance image, in points.
    pub size: Vec2,
    /// Offset from the pen position (baseline, at the glyph's left) to the top
    /// left corner of the image, in points, y down.
    pub offset: Vec2,
    /// Advance to the next glyph, in points.
    pub advance: f32,
    /// Pixels that half of the distance range covers, in device pixels.
    pub spread: f32,
}

impl GlyphQuad {
    /// The rectangle the glass shape covers, for a pen at `pen`.
    pub fn rect(&self, pen: Vec2) -> Rect {
        Rect::from_min_size(pen + self.offset, self.size)
    }
}

/// A font's glyphs at the sizes they are used, turned into distance fields.
///
/// The atlas is filled on demand: ask for a glyph at a size and it is
/// rasterized once, then reused. One atlas holds a single font.
#[derive(Clone)]
pub struct GlyphAtlas {
    size: u32,
    pub(crate) pixels: Vec<u8>,
    pub(crate) generation: u64,
    font: Option<fontsdf::Font>,
    /// Next free texel: x, y, and the height of the current row.
    shelf: (u32, u32, u32),
    /// Quads by character and size, in quarter pixels of device size.
    cells: HashMap<(u32, i32), GlyphQuad>,
}

impl Default for GlyphAtlas {
    fn default() -> Self {
        Self::new()
    }
}

impl std::fmt::Debug for GlyphAtlas {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("GlyphAtlas")
            .field("font", &self.font.is_some())
            .field("glyphs", &self.cells.len())
            .finish()
    }
}

impl GlyphAtlas {
    /// An empty atlas, with no font: glyphs cannot be asked for until
    /// [`set_font`](Self::set_font) is called.
    pub fn new() -> Self {
        Self {
            size: ATLAS_SIZE,
            // The shader reads 0.5 as the outline, so 0 is far outside.
            pixels: vec![0; (ATLAS_SIZE * ATLAS_SIZE) as usize],
            generation: 0,
            font: None,
            shelf: (0, 0, 0),
            cells: HashMap::new(),
        }
    }

    /// Uses the font in `bytes` (a TTF or OTF file) for every glyph. Already
    /// rasterized glyphs are dropped, so the next frame draws the new font.
    pub fn set_font(&mut self, bytes: &[u8]) -> Result<(), String> {
        let font = fontsdf::Font::from_bytes(bytes).map_err(|e| format!("font: {e}"))?;
        self.font = Some(font);
        self.cells.clear();
        self.shelf = (0, 0, 0);
        self.pixels.fill(0);
        self.generation += 1;
        Ok(())
    }

    /// Returns `true` once a font is loaded.
    pub fn has_font(&self) -> bool {
        self.font.is_some()
    }

    /// Side of the square atlas, in texels.
    pub fn size(&self) -> u32 {
        self.size
    }

    /// The atlas itself, one byte per texel, row by row.
    pub fn pixels(&self) -> &[u8] {
        &self.pixels
    }

    /// The distance image of `ch`, set at `size` points on a display of `ppp`
    /// pixels per point. Returns `None` without a font, for a blank glyph, or
    /// when the atlas is full.
    pub fn glyph(&mut self, ch: char, size: f32, ppp: f32) -> Option<GlyphQuad> {
        let device = (size * ppp * 4.0).round().max(1.0) / 4.0;
        let key = (ch as u32, (device * 4.0) as i32);
        if let Some(q) = self.cells.get(&key) {
            return Some(*q);
        }
        let font = self.font.as_ref()?;
        // The coverage mask, in device pixels.
        let (m, coverage) = font.inner().rasterize(ch, device);
        if m.width == 0 || m.height == 0 {
            return None;
        }
        let (mw, mh) = (m.width, m.height);
        let pad = PAD as usize;
        let (w, h) = (mw + 2 * pad, mh + 2 * pad);
        if w > self.size as usize || h > self.size as usize {
            return None;
        }
        let mut inside = vec![false; w * h];
        for y in 0..mh {
            for x in 0..mw {
                inside[(y + pad) * w + (x + pad)] = coverage[y * mw + x] >= 127;
            }
        }
        let field = signed_distance(&inside, w, h);
        if self.shelf.0 + w as u32 > self.size {
            self.shelf = (0, self.shelf.1 + self.shelf.2 + 1, 0);
        }
        if self.shelf.1 + h as u32 > self.size {
            return None;
        }
        let (ox, oy) = (self.shelf.0, self.shelf.1);
        self.shelf = (ox + w as u32 + 1, oy, self.shelf.2.max(h as u32));
        let range = 2.0 * SPREAD;
        for y in 0..h {
            for x in 0..w {
                let v = 0.5 - field[y * w + x] / range;
                let dst = ((oy as usize + y) * self.size as usize + (ox as usize + x)) as usize;
                self.pixels[dst] = (v.clamp(0.0, 1.0) * 255.0).round() as u8;
            }
        }
        self.generation += 1;
        let axis = 1.0 / ppp.max(0.01);
        let quad = GlyphQuad {
            uv: [ox as f32, oy as f32, w as f32, h as f32],
            size: vec2(w as f32 * axis, h as f32 * axis),
            offset: vec2(
                (m.xmin as f32 - pad as f32) * axis,
                -(m.ymin + mh as i32 + pad as i32) as f32 * axis,
            ),
            advance: m.advance_width * axis,
            spread: SPREAD,
        };
        self.cells.insert(key, quad);
        Some(quad)
    }

    /// Width of `text` at `size` points, in points.
    pub fn measure(&mut self, text: &str, size: f32, ppp: f32) -> f32 {
        text.chars().filter_map(|ch| self.glyph(ch, size, ppp)).map(|q| q.advance).sum()
    }

    /// Lays `text` out from `pen` and returns one shape per glyph that the
    /// atlas could hold. The pen moves along the baseline.
    pub fn shapes(
        &mut self,
        text: &str,
        size: f32,
        ppp: f32,
        pen: Vec2,
    ) -> Vec<crate::material::GlassShape> {
        let mut x = pen.x;
        let mut out = Vec::new();
        for ch in text.chars() {
            if let Some(q) = self.glyph(ch, size, ppp) {
                out.push(crate::material::GlassShape::glyph(vec2(x, pen.y), &q));
                x += q.advance;
            }
        }
        out
    }
}

/// Distance to the outline in pixels, positive outside and negative inside,
/// from the coverage mask. A two-pass propagation of the nearest texel on the
/// other side of the outline, which is exact for the euclidean distance.
fn signed_distance(inside: &[bool], w: usize, h: usize) -> Vec<f32> {
    let mut to_inside = vec![Seed::FAR; w * h];
    let mut to_outside = vec![Seed::FAR; w * h];
    for i in 0..w * h {
        if inside[i] {
            to_inside[i] = Seed::HERE;
        } else {
            to_outside[i] = Seed::HERE;
        }
    }
    propagate(&mut to_inside, w, h);
    propagate(&mut to_outside, w, h);
    let mut out = vec![0.0f32; w * h];
    for i in 0..w * h {
        out[i] = if inside[i] {
            -sqrt(to_outside[i].dist2())
        } else {
            sqrt(to_inside[i].dist2())
        };
    }
    out
}

fn sqrt(v: i32) -> f32 {
    (v as f32).sqrt()
}

/// Vector to the nearest seed on the other side of the outline.
#[derive(Clone, Copy)]
struct Seed {
    dx: i16,
    dy: i16,
}

impl Seed {
    const FAR: Seed = Seed { dx: 2048, dy: 2048 };
    const HERE: Seed = Seed { dx: 0, dy: 0 };

    fn dist2(self) -> i32 {
        let (dx, dy) = (self.dx as i32, self.dy as i32);
        dx * dx + dy * dy
    }
}

fn propagate(grid: &mut [Seed], w: usize, h: usize) {
    for y in 0..h {
        for x in 0..w {
            relax(grid, w, h, x, y, -1, 0);
            relax(grid, w, h, x, y, 0, -1);
            relax(grid, w, h, x, y, -1, -1);
            relax(grid, w, h, x, y, 1, -1);
        }
    }
    for y in (0..h).rev() {
        for x in (0..w).rev() {
            relax(grid, w, h, x, y, 1, 0);
            relax(grid, w, h, x, y, 0, 1);
            relax(grid, w, h, x, y, 1, 1);
            relax(grid, w, h, x, y, -1, 1);
        }
    }
}

fn relax(grid: &mut [Seed], w: usize, h: usize, x: usize, y: usize, ox: i16, oy: i16) {
    let nx = x as i32 + ox as i32;
    let ny = y as i32 + oy as i32;
    if nx < 0 || ny < 0 || nx >= w as i32 || ny >= h as i32 {
        return;
    }
    let n = grid[ny as usize * w + nx as usize];
    if n.dx.abs() >= 2048 {
        return;
    }
    let cand = Seed { dx: n.dx + ox, dy: n.dy + oy };
    let i = y * w + x;
    if cand.dist2() < grid[i].dist2() {
        grid[i] = cand;
    }
}
