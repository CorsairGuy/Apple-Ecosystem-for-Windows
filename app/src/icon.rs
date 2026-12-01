//! The notification-area artwork.
//!
//! macOS draws a single apple glyph on the menu bar: white on a dark bar, black
//! on a light one. Windows gets the same treatment. The shape is taken from the
//! embedded favicon, but only its ink survives, so the white plate the favicon
//! carries never reaches the notification area; the glyph is then recoloured to
//! the taskbar theme and rendered at the size the shell asks for.

use std::sync::OnceLock;

use windows::core::PCWSTR;
use windows::Win32::Foundation::BOOL;
use windows::Win32::System::Registry::{RegGetValueW, HKEY_CURRENT_USER, RRF_RT_REG_DWORD};
use windows::Win32::UI::WindowsAndMessaging::{
    CreateIconFromResourceEx, DestroyIcon, GetSystemMetrics, LoadIconW, HICON, IDI_APPLICATION,
    LR_DEFAULTCOLOR, SM_CXSMICON,
};

const SOURCE_ICO: &[u8] = include_bytes!("../assets/apple.ico");

/// The glyph keeps this share of the slot (14 px at 16 px, 28 px at 32 px), the
/// same air the menu bar leaves around the wide body of the apple.
const GLYPH_SHARE: f32 = 0.875;

/// Where Windows keeps the taskbar theme.
const PERSONALIZE: &str = "Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize";
const SYSTEM_THEME: &str = "SystemUsesLightTheme";

/// Supersampling steps per rendered pixel when the favicon is scaled down.
const SUPERSAMPLES: usize = 4;

/// The taskbar follows the system theme, not the app theme: a dark taskbar
/// needs a white glyph, a light one a black glyph. A missing value falls back
/// to the dark taskbar that ships with Windows 11.
pub fn taskbar_uses_light_theme() -> bool {
    let key = wide(PERSONALIZE);
    let name = wide(SYSTEM_THEME);
    let mut value = 1u32;
    let mut size = std::mem::size_of::<u32>() as u32;
    let result = unsafe {
        RegGetValueW(
            HKEY_CURRENT_USER,
            PCWSTR(key.as_ptr()),
            PCWSTR(name.as_ptr()),
            RRF_RT_REG_DWORD,
            None,
            Some((&mut value as *mut u32).cast()),
            Some(&mut size),
        )
    };
    result.is_ok() && size == std::mem::size_of::<u32>() as u32 && value == 1
}

/// The icon slot the notification area uses at the current display scaling.
pub fn tray_size() -> usize {
    let metric = unsafe { GetSystemMetrics(SM_CXSMICON) };
    usize::try_from(metric).unwrap_or(16).clamp(16, 64)
}

pub fn apple_icon(light_taskbar: bool) -> HICON {
    if let Some(glyph) = glyph() {
        let size = tray_size();
        let resource = glyph.icon_resource(size, light_taskbar);
        let icon = unsafe {
            CreateIconFromResourceEx(
                &resource,
                BOOL(1),
                0x0003_0000,
                size as i32,
                size as i32,
                LR_DEFAULTCOLOR,
            )
        };
        if let Ok(icon) = icon {
            return icon;
        }
    }
    unsafe { LoadIconW(None, IDI_APPLICATION) }.unwrap_or_default()
}

pub fn release(icon: HICON) {
    unsafe {
        let _ = DestroyIcon(icon);
    }
}

fn wide(text: &str) -> Vec<u16> {
    text.encode_utf16().chain(std::iter::once(0)).collect()
}

fn glyph() -> Option<&'static Glyph> {
    static GLYPH: OnceLock<Option<Glyph>> = OnceLock::new();
    GLYPH.get_or_init(|| Glyph::from_ico(SOURCE_ICO)).as_ref()
}

/// The monochrome silhouette of the apple, cropped to its ink.
struct Glyph {
    width: usize,
    height: usize,
    source_width: usize,
    coverage: Vec<f32>,
    left: usize,
    top: usize,
}

impl Glyph {
    fn from_ico(bytes: &[u8]) -> Option<Glyph> {
        let (width, height, pixels) = decode_largest(bytes)?;
        // The favicon is an apple on a white plate inside a pale ring; only the
        // apple rises above the floor. Normalising by the darkest ink keeps the
        // body of the apple fully opaque instead of slightly transparent.
        let floor = 0.08;
        let ink: Vec<f32> = pixels
            .chunks_exact(4)
            .map(|pixel| {
                let blue = pixel[0] as f32 / 255.0;
                let green = pixel[1] as f32 / 255.0;
                let red = pixel[2] as f32 / 255.0;
                let alpha = pixel[3] as f32 / 255.0;
                let luminance = 0.299 * red + 0.587 * green + 0.114 * blue;
                (1.0 - luminance) * alpha
            })
            .collect();
        let peak = ink.iter().cloned().fold(0.0f32, f32::max);
        if peak <= floor {
            return None;
        }
        let coverage: Vec<f32> = ink
            .iter()
            .map(|value| ((value - floor) / (peak - floor)).clamp(0.0, 1.0))
            .collect();
        let mut left = width;
        let mut top = height;
        let mut right = 0;
        let mut bottom = 0;
        for y in 0..height {
            for x in 0..width {
                if coverage[y * width + x] > 0.15 {
                    left = left.min(x);
                    top = top.min(y);
                    right = right.max(x + 1);
                    bottom = bottom.max(y + 1);
                }
            }
        }
        if right <= left || bottom <= top {
            return None;
        }
        Some(Glyph {
            width: right - left,
            height: bottom - top,
            source_width: width,
            coverage,
            left,
            top,
        })
    }

    /// Coverage inside the cropped glyph, in glyph pixels.
    fn sample(&self, x: f32, y: f32) -> f32 {
        let x = (x - 0.5).clamp(0.0, (self.width - 1) as f32);
        let y = (y - 0.5).clamp(0.0, (self.height - 1) as f32);
        let x0 = x.floor() as usize;
        let y0 = y.floor() as usize;
        let x1 = (x0 + 1).min(self.width - 1);
        let y1 = (y0 + 1).min(self.height - 1);
        let fx = x - x0 as f32;
        let fy = y - y0 as f32;
        let at = |x: usize, y: usize| {
            self.coverage[(self.top + y) * self.source_width + self.left + x]
        };
        let top_left = at(x0, y0) * (1.0 - fx) * (1.0 - fy);
        let top_right = at(x1, y0) * fx * (1.0 - fy);
        let bottom_left = at(x0, y1) * (1.0 - fx) * fy;
        let bottom_right = at(x1, y1) * fx * fy;
        (top_left + top_right + bottom_left + bottom_right).clamp(0.0, 1.0)
    }

    /// The glyph rasterised into a `slot`-sized square, then centred by its own
    /// mass: the apple's body is far heavier than its leaf, so centring the
    /// bounding box would leave the silhouette low in the slot.
    fn canvas(&self, size: usize) -> Vec<f32> {
        let slot = (size as f32 * GLYPH_SHARE).round().max(1.0);
        let scale = slot / (self.width.max(self.height) as f32);
        let width = ((self.width as f32 * scale).round() as usize).clamp(1, size);
        let height = ((self.height as f32 * scale).round() as usize).clamp(1, size);
        let raster = self.raster(width, height);
        let (mass_x, mass_y) = centroid(&raster, width);
        let offset_x =
            (size as f32 / 2.0 - mass_x).round().clamp(0.0, (size - width) as f32) as usize;
        let offset_y =
            (size as f32 / 2.0 - mass_y).round().clamp(0.0, (size - height) as f32) as usize;
        let mut canvas = vec![0f32; size * size];
        for y in 0..height {
            for x in 0..width {
                canvas[(y + offset_y) * size + x + offset_x] = raster[y * width + x];
            }
        }
        canvas
    }

    fn raster(&self, width: usize, height: usize) -> Vec<f32> {
        let step_x = self.width as f32 / width as f32;
        let step_y = self.height as f32 / height as f32;
        let weight = 1.0 / (SUPERSAMPLES * SUPERSAMPLES) as f32;
        let mut out = vec![0f32; width * height];
        for y in 0..height {
            for x in 0..width {
                let mut sum = 0.0;
                for sub_y in 0..SUPERSAMPLES {
                    let source_y =
                        (y as f32 + (sub_y as f32 + 0.5) / SUPERSAMPLES as f32) * step_y;
                    for sub_x in 0..SUPERSAMPLES {
                        let source_x =
                            (x as f32 + (sub_x as f32 + 0.5) / SUPERSAMPLES as f32) * step_x;
                        sum += self.sample(source_x, source_y);
                    }
                }
                out[y * width + x] = sum * weight;
            }
        }
        out
    }

    /// A single-entry icon resource: `BITMAPINFOHEADER`, 32-bit BGRA pixels and
    /// the 1-bit mask that keeps the notification area's background visible.
    fn icon_resource(&self, size: usize, light_taskbar: bool) -> Vec<u8> {
        let coverage = self.canvas(size);
        let mask_stride = size.div_ceil(32) * 4;
        let pixel_bytes = size * size * 4;
        let mut out = Vec::with_capacity(40 + pixel_bytes + mask_stride * size);
        out.extend_from_slice(&40u32.to_le_bytes());
        out.extend_from_slice(&(size as i32).to_le_bytes());
        out.extend_from_slice(&((size * 2) as i32).to_le_bytes());
        out.extend_from_slice(&1u16.to_le_bytes());
        out.extend_from_slice(&32u16.to_le_bytes());
        out.extend_from_slice(&0u32.to_le_bytes());
        out.extend_from_slice(&(pixel_bytes as u32).to_le_bytes());
        for _ in 0..4 {
            out.extend_from_slice(&0u32.to_le_bytes());
        }
        let ink = if light_taskbar { 0u8 } else { 255u8 };
        for y in (0..size).rev() {
            for x in 0..size {
                let alpha = (coverage[y * size + x].clamp(0.0, 1.0) * 255.0).round() as u8;
                out.extend_from_slice(&[ink, ink, ink, alpha]);
            }
        }
        for y in (0..size).rev() {
            let mut row = vec![0u8; mask_stride];
            for x in 0..size {
                if coverage[y * size + x] < 0.02 {
                    row[x / 8] |= 0x80 >> (x % 8);
                }
            }
            out.extend_from_slice(&row);
        }
        out
    }
}

fn centroid(values: &[f32], width: usize) -> (f32, f32) {
    let mut total = 0.0;
    let mut mass_x = 0.0;
    let mut mass_y = 0.0;
    for (index, value) in values.iter().enumerate() {
        let x = (index % width) as f32 + 0.5;
        let y = (index / width) as f32 + 0.5;
        total += value;
        mass_x += value * x;
        mass_y += value * y;
    }
    let height = values.len() / width.max(1);
    if total <= f32::EPSILON {
        return (width as f32 / 2.0, height as f32 / 2.0);
    }
    (mass_x / total, mass_y / total)
}

/// The largest 32-bit BGRA image of the ICO, top row first.
fn decode_largest(bytes: &[u8]) -> Option<(usize, usize, Vec<u8>)> {
    let image = largest_image(bytes)?;
    let header = u32::from_le_bytes(image[0..4].try_into().ok()?) as usize;
    if header < 40 {
        return None;
    }
    let width = i32::from_le_bytes(image[4..8].try_into().ok()?) as usize;
    let height = i32::from_le_bytes(image[8..12].try_into().ok()?) as usize / 2;
    let bit_count = u16::from_le_bytes(image[14..16].try_into().ok()?);
    let compression = u32::from_le_bytes(image[16..20].try_into().ok()?);
    if width == 0 || height == 0 || bit_count != 32 || compression != 0 {
        return None;
    }
    let stride = width * 4;
    if header + stride * height > image.len() {
        return None;
    }
    let mut pixels = vec![0u8; stride * height];
    for row in 0..height {
        let from = header + (height - 1 - row) * stride;
        pixels[row * stride..(row + 1) * stride].copy_from_slice(&image[from..from + stride]);
    }
    Some((width, height, pixels))
}

/// The largest 32-bit image in the ICO directory.
fn largest_image(bytes: &[u8]) -> Option<&[u8]> {
    if bytes.len() < 6 {
        return None;
    }
    let count = u16::from_le_bytes([bytes[4], bytes[5]]) as usize;
    let mut best: Option<(usize, usize, usize)> = None;
    for index in 0..count {
        let at = 6 + index * 16;
        if at + 16 > bytes.len() {
            break;
        }
        let width = if bytes[at] == 0 {
            256
        } else {
            bytes[at] as usize
        };
        let bit_count = u16::from_le_bytes([bytes[at + 6], bytes[at + 7]]);
        if bit_count != 32 {
            continue;
        }
        let length =
            u32::from_le_bytes([bytes[at + 8], bytes[at + 9], bytes[at + 10], bytes[at + 11]])
                as usize;
        let offset =
            u32::from_le_bytes([bytes[at + 12], bytes[at + 13], bytes[at + 14], bytes[at + 15]])
                as usize;
        if length < 40 || offset + length > bytes.len() {
            continue;
        }
        if best.is_none_or(|(best_width, _, _)| width > best_width) {
            best = Some((width, offset, length));
        }
    }
    best.map(|(_, offset, length)| &bytes[offset..offset + length])
}

#[cfg(test)]
mod tests {
    use super::*;

    fn canvas(size: usize) -> Vec<f32> {
        glyph().expect("the embedded icon decodes").canvas(size)
    }

    fn bounds(values: &[f32], size: usize) -> (usize, usize, usize, usize) {
        let (mut left, mut top, mut right, mut bottom) = (size, size, 0, 0);
        for y in 0..size {
            for x in 0..size {
                if values[y * size + x] > 0.02 {
                    left = left.min(x);
                    top = top.min(y);
                    right = right.max(x + 1);
                    bottom = bottom.max(y + 1);
                }
            }
        }
        (left, top, right, bottom)
    }

    #[test]
    fn the_favicon_plate_never_reaches_the_glyph() {
        let source = glyph().expect("the embedded icon decodes");
        // The plate and its pale ring surround the apple; the crop starts
        // inside them, so neither a white tile nor a halo is ever drawn.
        let corner = source.coverage[0];
        let ring = source.coverage[source.top * source.source_width + source.left / 2];
        assert!(corner < 0.1, "plate corner {corner}");
        assert!(ring < 0.1, "ring above the apple {ring}");
        assert!(source.coverage.iter().any(|value| *value > 0.99));
        // The crop is tighter than the 64 px source it came from.
        assert!(source.width < 56 && source.height < 56);
    }

    #[test]
    fn the_glyph_keeps_its_slot_and_sits_on_its_mass() {
        for size in [16usize, 20, 24, 32, 40, 48] {
            let values = canvas(size);
            let (left, top, right, bottom) = bounds(&values, size);
            let (mass_x, mass_y) = centroid(&values, size);
            assert!(left < right && top < bottom);
            assert!(right - left <= size && bottom - top <= size);
            assert!((mass_x - size as f32 / 2.0).abs() <= 1.0, "x {mass_x} at {size}");
            assert!((mass_y - size as f32 / 2.0).abs() <= 1.0, "y {mass_y} at {size}");
        }
        // 14 px in a 16 px slot and 28 px in a 32 px slot, like the menu bar.
        let (_, top, _, bottom) = bounds(&canvas(16), 16);
        assert_eq!(bottom - top, 14);
        let (_, top, _, bottom) = bounds(&canvas(32), 32);
        assert_eq!(bottom - top, 28);
    }

    #[test]
    fn the_icon_resource_is_a_32_bit_dib() {
        let source = glyph().expect("the embedded icon decodes");
        for (size, light) in [(16usize, true), (16, false), (24, true), (32, false)] {
            let resource = source.icon_resource(size, light);
            assert_eq!(u32::from_le_bytes(resource[0..4].try_into().unwrap()), 40);
            assert_eq!(i32::from_le_bytes(resource[4..8].try_into().unwrap()), size as i32);
            assert_eq!(i32::from_le_bytes(resource[8..12].try_into().unwrap()), size as i32 * 2);
            assert_eq!(u16::from_le_bytes(resource[14..16].try_into().unwrap()), 32);
            let pixels = &resource[40..40 + size * size * 4];
            let ink = if light { 0 } else { 255 };
            assert!(pixels.chunks_exact(4).all(|pixel| pixel[0] == ink));
            assert!(pixels.chunks_exact(4).any(|pixel| pixel[3] == 255));
            assert!(pixels.chunks_exact(4).any(|pixel| pixel[3] == 0));
            // The mask marks the transparent pixels the shell must not paint.
            let mask = &resource[40 + size * size * 4..];
            assert!(mask.iter().any(|byte| *byte != 0));
        }
    }

    #[test]
    fn the_shell_accepts_the_generated_resource() {
        for light in [true, false] {
            let icon = apple_icon(light);
            assert!(icon.0 != 0, "no icon for light={light}");
            release(icon);
        }
    }

    /// Not an assertion: writes the glyphs where a human can look at them when
    /// `APPLE_ICON_PREVIEW` is set.
    #[test]
    fn preview() {
        let Some(directory) = std::env::var_os("APPLE_ICON_PREVIEW") else {
            return;
        };
        let directory = std::path::PathBuf::from(directory);
        std::fs::create_dir_all(&directory).expect("preview directory");
        for size in [16usize, 32, 48] {
            for light in [true, false] {
                let values = canvas(size);
                let mut ppm = format!("P6\n{size} {size}\n255\n").into_bytes();
                let (background, ink) = if light { (255u8, 0u8) } else { (20u8, 255u8) };
                for value in &values {
                    let blend = |channel: u8| {
                        (channel as f32 + (ink as f32 - channel as f32) * value).round() as u8
                    };
                    ppm.extend_from_slice(&[blend(background), blend(background), blend(background)]);
                }
                let name = format!("glyph-{size}-{}.ppm", if light { "light" } else { "dark" });
                std::fs::write(directory.join(name), ppm).expect("preview image");
            }
        }
        println!("previews in {}", directory.display());
    }
}
