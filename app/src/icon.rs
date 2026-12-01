//! The notification-area artwork.
//!
//! macOS draws a single apple glyph on the menu bar: white on a dark bar, black
//! on a light one. Windows gets the same treatment from two ready-made icons,
//! picked by the taskbar theme. Both files carry every size the shell can ask
//! for, so nothing has to be rendered or scaled at run time.

use windows::core::PCWSTR;
use windows::Win32::Foundation::BOOL;
use windows::Win32::System::Registry::{RegGetValueW, HKEY_CURRENT_USER, RRF_RT_REG_DWORD};
use windows::Win32::UI::WindowsAndMessaging::{
    CreateIconFromResourceEx, DestroyIcon, GetSystemMetrics, LoadIconW, HICON, IDI_APPLICATION,
    LR_DEFAULTCOLOR, SM_CXSMICON,
};

/// A white glyph for the dark taskbar and a black one for the light taskbar,
/// each drawn at 16, 20, 24, 32, 40, 48 and 64 px.
const WHITE_GLYPH: &[u8] = include_bytes!("../assets/apple-white.ico");
const BLACK_GLYPH: &[u8] = include_bytes!("../assets/apple-black.ico");

/// Where Windows keeps the taskbar theme.
const PERSONALIZE: &str = "Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize";
const SYSTEM_THEME: &str = "SystemUsesLightTheme";

/// The resource type `CreateIconFromResourceEx` wants for icons.
const ICON_RESOURCE_TYPE: u32 = 0x0003_0000;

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
    let ico = if light_taskbar { BLACK_GLYPH } else { WHITE_GLYPH };
    if let Some((image, size)) = best_image(ico, tray_size()) {
        let icon = unsafe {
            CreateIconFromResourceEx(
                image,
                BOOL(1),
                ICON_RESOURCE_TYPE,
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

/// The image closest to `want` pixels together with its size: the shell asks for
/// a 16, 20 or 24 px slot depending on the display scaling, and each size in the
/// file is drawn for its own slot rather than scaled down from a larger one.
fn best_image(ico: &'static [u8], want: usize) -> Option<(&'static [u8], usize)> {
    let count = u16::from_le_bytes([*ico.get(4)?, *ico.get(5)?]) as usize;
    let mut best: Option<(usize, &'static [u8])> = None;
    for index in 0..count {
        let entry = ico.get(6 + index * 16..6 + index * 16 + 16)?;
        let size = match entry[0] {
            0 => 256,
            width => width as usize,
        };
        let length = u32::from_le_bytes([entry[8], entry[9], entry[10], entry[11]]) as usize;
        let offset = u32::from_le_bytes([entry[12], entry[13], entry[14], entry[15]]) as usize;
        let image = ico.get(offset..offset + length)?;
        let closer = best.is_none_or(|(current, _)| size.abs_diff(want) < current.abs_diff(want));
        if closer {
            best = Some((size, image));
        }
    }
    best.map(|(size, image)| (image, size))
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Every size the shell can ask for is in the file, so `best_image` never has
    /// to fall back to a neighbour.
    #[test]
    fn both_glyphs_carry_the_tray_sizes() {
        for ico in [WHITE_GLYPH, BLACK_GLYPH] {
            for want in [16, 20, 24, 32, 40, 48, 64] {
                assert_eq!(best_image(ico, want).map(|(_, size)| size), Some(want));
            }
        }
    }

    /// The files are not swapped: the white glyph is opaque white ink and the
    /// black one is opaque black ink.
    #[test]
    fn each_glyph_carries_its_own_ink() {
        for (ico, ink) in [(WHITE_GLYPH, 0xff), (BLACK_GLYPH, 0x00)] {
            let (image, size) = best_image(ico, 16).expect("a 16 px image");
            let pixels = &image[40..40 + size * size * 4];
            let mut drawn = 0;
            for pixel in pixels.chunks_exact(4) {
                if pixel[3] > 200 {
                    assert!(pixel[..3].iter().all(|channel| *channel == ink));
                    drawn += 1;
                }
            }
            assert!(drawn > size * size / 4, "the glyph covers the slot");
        }
    }

    /// The shell rejects an icon it cannot parse, so ask it for both glyphs.
    #[test]
    fn the_shell_accepts_the_generated_resource() {
        let dark = apple_icon(false);
        let light = apple_icon(true);
        assert!(!dark.is_invalid());
        assert!(!light.is_invalid());
        release(dark);
        release(light);
    }
}
