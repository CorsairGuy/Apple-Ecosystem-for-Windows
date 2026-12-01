//! The tray artwork: Apple's favicon, embedded at build time.
//!
//! The .ico carries 16, 32 and 64 px 32-bit images. Windows accepts an ICO
//! image entry directly as icon resource data, so no temporary file or icon
//! painting is needed.

use windows::Win32::Foundation::BOOL;
use windows::Win32::UI::WindowsAndMessaging::{
    CreateIconFromResourceEx, LoadIconW, HICON, IDI_APPLICATION, LR_DEFAULTCOLOR,
};

const APPLE_ICO: &[u8] = include_bytes!("../assets/apple.ico");

pub fn apple_icon() -> HICON {
    if let Some(image) = largest_image(APPLE_ICO) {
        let icon = unsafe {
            CreateIconFromResourceEx(image, BOOL(1), 0x0003_0000, 0, 0, LR_DEFAULTCOLOR)
        };
        if let Ok(icon) = icon {
            return icon;
        }
    }
    unsafe { LoadIconW(None, IDI_APPLICATION) }.unwrap_or_default()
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
