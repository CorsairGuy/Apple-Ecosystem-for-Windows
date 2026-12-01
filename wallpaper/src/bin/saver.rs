//! The `.scr` entry point.
//!
//! Windows starts this process when the configured screensaver is due. The
//! picture itself belongs to the running host, so this stub only asks it to
//! enter the saver and stays alive until the host leaves it. Preview (`/p`)
//! and configuration (`/c`) are handled by the tray application.

use std::time::Duration;

use windows::core::PCWSTR;
use windows::Win32::Foundation::HANDLE;

/// `SYNCHRONIZE`, needed by `WaitForSingleObject`.
const SYNCHRONIZE: u32 = 0x0010_0000;
use windows::Win32::System::Threading::{
    OpenEventW, SetEvent, WaitForSingleObject, EVENT_MODIFY_STATE, SYNCHRONIZATION_ACCESS_RIGHTS,
};

fn open(name: &str) -> HANDLE {
    let name: Vec<u16> = name.encode_utf16().chain(std::iter::once(0)).collect();
    unsafe {
        OpenEventW(
            EVENT_MODIFY_STATE | SYNCHRONIZATION_ACCESS_RIGHTS(SYNCHRONIZE),
            false,
            PCWSTR(name.as_ptr()),
        )
        .unwrap_or(HANDLE(0))
    }
}

fn signaled(handle: HANDLE) -> bool {
    handle.0 != 0 && unsafe { WaitForSingleObject(handle, 0).0 == 0 }
}

fn main() {
    let mode = std::env::args()
        .nth(1)
        .unwrap_or_else(|| "/s".to_string())
        .to_lowercase();
    if mode.starts_with("/c") || mode.starts_with("/p") {
        return;
    }

    let enter = open("Local\\WallpaperEnterSaver");
    let active = open("Local\\WallpaperSaverActive");
    let host = open("Local\\WallpaperHostReady");
    if enter.0 == 0 || active.0 == 0 || host.0 == 0 {
        // The engine is not running; a black fullscreen window is worse than
        // doing nothing.
        return;
    }

    unsafe {
        let _ = SetEvent(enter);
    }

    // Stay until the host finishes the fade and returns to the desktop, or
    // until the host process is gone. The host publishes `active` on its next
    // tick, so give it a moment before requiring the signal.
    let started = std::time::Instant::now();
    let mut seen = false;
    loop {
        if !signaled(host) {
            break;
        }
        if signaled(active) {
            seen = true;
        } else if seen || started.elapsed() > Duration::from_secs(3) {
            break;
        }
        std::thread::sleep(Duration::from_millis(150));
    }
}
