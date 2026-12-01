//! The external HLS player is a separate GStreamer process. The core decides
//! what to open and sends pause/seek/volume over stdin; this module supplies
//! the Windows-only process settings and reveals the window the Direct3D sink
//! creates.

use std::path::PathBuf;
use std::sync::Arc;

use media::hls::{Control, ExternalOptions};

pub fn external_options(program: PathBuf, audio_device: &str) -> ExternalOptions {
    let mut args = Vec::new();
    // `default` means the system endpoint: passing it as a wasapisink device
    // id would fail, so leave the sink's own default in place.
    if !audio_device.is_empty() && !audio_device.eq_ignore_ascii_case("default") {
        args.push(format!("--audio-device={audio_device}"));
    }
    ExternalOptions {
        program: program.to_string_lossy().into_owned(),
        args,
        url_flag: None,
        start_flag: None,
        control: Control::Gst,
        prepare: Some(Arc::new(|command: &mut std::process::Command| {
            // The player loads GStreamer from the MSYS2 runtime; the receiver
            // itself does not need it on PATH.
            let bin = std::env::var("APPLE_GST_BIN")
                .unwrap_or_else(|_| r"C:\msys64\ucrt64\bin".to_string());
            let path = std::env::var("PATH").unwrap_or_default();
            command.env("PATH", format!("{bin};{path}"));
            command.env("GST_DEBUG", "2");
            use std::os::windows::process::CommandExt;
            const CREATE_NO_WINDOW: u32 = 0x0800_0000;
            command.creation_flags(CREATE_NO_WINDOW);
        })),
        started: Some(Arc::new(reveal_window)),
    }
}

/// A hidden parent can make the player create its video window hidden too.
/// Windows keeps the requested show state in STARTUPINFO, and the Direct3D
/// sink creates its top-level window without explicitly showing it.
fn reveal_window(pid: u32) {
    use std::ffi::c_void;
    use std::sync::atomic::{AtomicBool, Ordering};
    type Hwnd = *mut c_void;
    const SW_SHOWNORMAL: i32 = 1;
    static REVEALED: AtomicBool = AtomicBool::new(false);

    #[link(name = "user32")]
    unsafe extern "system" {
        fn EnumWindows(callback: unsafe extern "system" fn(Hwnd, isize) -> i32, lparam: isize)
        -> i32;
        fn GetWindowThreadProcessId(window: Hwnd, pid: *mut u32) -> u32;
        fn GetClassNameW(window: Hwnd, text: *mut u16, len: i32) -> i32;
        fn GetWindowTextW(window: Hwnd, text: *mut u16, len: i32) -> i32;
        fn ShowWindow(window: Hwnd, command: i32) -> i32;
    }

    unsafe extern "system" fn show(window: Hwnd, lparam: isize) -> i32 {
        let target = lparam as u32;
        let mut owner = 0_u32;
        unsafe { GetWindowThreadProcessId(window, &mut owner) };
        if owner != target {
            return 1;
        }
        let mut class = [0_u16; 256];
        let class_len = unsafe { GetClassNameW(window, class.as_mut_ptr(), class.len() as i32) };
        let class = String::from_utf16_lossy(&class[..class_len.max(0) as usize]);
        if class.contains("Console") || class.starts_with("IME") || class.starts_with("MSCTF") {
            unsafe { ShowWindow(window, 0) };
            return 1;
        }
        let mut title = [0_u16; 256];
        let len = unsafe { GetWindowTextW(window, title.as_mut_ptr(), title.len() as i32) };
        if len <= 0 {
            return 1;
        }
        unsafe { ShowWindow(window, SW_SHOWNORMAL) };
        if !REVEALED.swap(true, Ordering::Relaxed) {
            tracing::info!(
                target: "hls::external",
                class,
                title = %String::from_utf16_lossy(&title[..len.max(0) as usize]),
                "player window revealed"
            );
        }
        1
    }

    std::thread::spawn(move || {
        // The window appears after preroll and a hidden startup state can
        // hide it again.
        for _ in 0..600 {
            unsafe { EnumWindows(show, pid as isize) };
            std::thread::sleep(std::time::Duration::from_millis(50));
        }
    });
}
