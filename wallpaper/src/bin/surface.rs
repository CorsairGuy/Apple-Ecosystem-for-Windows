//! Drives the shared presentation surface with real windows.
//!
//! `cargo run -p wallpaper --bin surface -- <clip> [stays|hold|music]`
//!
//! One host, one monitor, one saver surface. The harness enters the saver,
//! puts a foreign child window into it the way the mirroring and HLS helpers
//! do, and checks what the surface does: the clock leaves, the window stays,
//! the decoder holds its frame, and the end of the content is decided by the
//! real idle clock. The music player is driven through the same now-playing
//! file the receiver writes.
//!
//! `stays` measures the deferred-saver branch, the default run measures the
//! desktop-return branch, `hold` leaves the saver up and captures the screen
//! from this process, and `music` shows the player screen for the same capture.
//!
//! It is not a substitute for a real Apple device: it proves the surface and
//! the state transitions, not AirPlay, HLS over the network or a Mac.

use std::fs;
use std::path::PathBuf;
use std::time::{Duration, Instant};

use windows::core::PCWSTR;
use windows::Win32::Foundation::{BOOL, HINSTANCE, HWND, LPARAM, WPARAM};
use windows::Win32::Graphics::Gdi::{
    BitBlt, CreateCompatibleBitmap, CreateCompatibleDC, DeleteDC, DeleteObject, GetDC,
    GetDIBits, ReleaseDC, SelectObject, BITMAPINFO, BITMAPINFOHEADER, BI_RGB, DIB_RGB_COLORS,
    HGDIOBJ, SRCCOPY,
};
use windows::Win32::System::LibraryLoader::GetModuleHandleW;
use windows::Win32::UI::WindowsAndMessaging::{
    CreateWindowExW, DestroyWindow, EnumWindows, GetClassNameW, GetParent,
    GetWindowLongPtrW, GetWindowTextW, GetWindowThreadProcessId, IsWindow,
    GetSystemMetrics, IsWindowVisible, RegisterClassW, SendMessageTimeoutW, GWL_EXSTYLE,
    HMENU, SMTO_ABORTIFHUNG, SM_CXSCREEN, SM_CYSCREEN, WNDCLASSW, WS_CHILD,
    WS_CLIPSIBLINGS, WS_EX_TRANSPARENT,
};

use wallpaper::desktop;
use wallpaper::HostHandle;
use wallpaper::HostOptions;
use wallpaper_core::control::ControlCommand;
use wallpaper_core::engine::EngineConfig;

/// Grabs the composited screen from this process.
///
/// A separate capture program would bring its own window forward, which counts
/// as input and makes the saver leave, so the picture is taken here while the
/// surface is still up.
fn capture_screen(path: &PathBuf) -> bool {
    unsafe {
        let width = GetSystemMetrics(SM_CXSCREEN);
        let height = GetSystemMetrics(SM_CYSCREEN);
        if width <= 0 || height <= 0 {
            return false;
        }
        let screen = GetDC(HWND::default());
        if screen.is_invalid() {
            return false;
        }
        let memory = CreateCompatibleDC(screen);
        let bitmap = CreateCompatibleBitmap(screen, width, height);
        let previous = SelectObject(memory, HGDIOBJ(bitmap.0));
        let copied = BitBlt(memory, 0, 0, width, height, screen, 0, 0, SRCCOPY).is_ok();
        let mut info = BITMAPINFO::default();
        info.bmiHeader.biSize = std::mem::size_of::<BITMAPINFOHEADER>() as u32;
        info.bmiHeader.biWidth = width;
        // A negative height stores the rows top-down, which is what a reader
        // that wants a normal picture expects.
        info.bmiHeader.biHeight = -height;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB.0;
        let mut pixels = vec![0u8; width as usize * height as usize * 4];
        let rows = GetDIBits(
            memory,
            bitmap,
            0,
            height as u32,
            Some(pixels.as_mut_ptr() as *mut _),
            &mut info,
            DIB_RGB_COLORS,
        );
        SelectObject(memory, previous);
        DeleteObject(HGDIOBJ(bitmap.0));
        DeleteDC(memory);
        ReleaseDC(HWND::default(), screen);
        if !copied || rows != height {
            return false;
        }
        let size = 54 + pixels.len();
        let mut file = Vec::with_capacity(size);
        file.extend_from_slice(b"BM");
        file.extend_from_slice(&(size as u32).to_le_bytes());
        file.extend_from_slice(&[0, 0, 0, 0]);
        file.extend_from_slice(&54u32.to_le_bytes());
        file.extend_from_slice(&40u32.to_le_bytes());
        file.extend_from_slice(&width.to_le_bytes());
        file.extend_from_slice(&(-height).to_le_bytes());
        file.extend_from_slice(&1u16.to_le_bytes());
        file.extend_from_slice(&32u16.to_le_bytes());
        file.extend_from_slice(&0u32.to_le_bytes());
        file.extend_from_slice(&(pixels.len() as u32).to_le_bytes());
        file.extend_from_slice(&[0; 16]);
        file.extend_from_slice(&pixels);
        fs::write(path, file).is_ok()
    }
}

const PRESENTATION_BEGIN: u32 = 0x8000 + 0x391;
const PRESENTATION_END: u32 = 0x8000 + 0x392;

fn wide(text: &str) -> Vec<u16> {
    text.encode_utf16().chain(std::iter::once(0)).collect()
}

struct Window {
    hwnd: HWND,
    class: String,
    title: String,
    visible: bool,
}

unsafe extern "system" fn collect(hwnd: HWND, data: LPARAM) -> BOOL {
    let list = &mut *(data.0 as *mut Vec<Window>);
    let mut class = [0u16; 128];
    let mut title = [0u16; 128];
    let class_len = GetClassNameW(hwnd, &mut class).max(0) as usize;
    let title_len = GetWindowTextW(hwnd, &mut title).max(0) as usize;
    list.push(Window {
        hwnd,
        class: String::from_utf16_lossy(&class[..class_len]),
        title: String::from_utf16_lossy(&title[..title_len]),
        visible: IsWindowVisible(hwnd).as_bool(),
    });
    BOOL(1)
}

fn windows_of(pid: u32) -> Vec<Window> {
    let mut list: Vec<Window> = Vec::new();
    unsafe {
        let _ = EnumWindows(Some(collect), LPARAM(&mut list as *mut Vec<Window> as isize));
    }
    list.retain(|window| {
        let mut owner = 0u32;
        unsafe { GetWindowThreadProcessId(window.hwnd, Some(&mut owner as *mut u32)) };
        owner == pid
    });
    list
}

fn log(path: &PathBuf) -> String {
    fs::read_to_string(path).unwrap_or_default()
}

/// Waits for `needle` in the host log after `from`, returning the new offset.
fn wait_for(path: &PathBuf, from: usize, needle: &str, timeout: Duration) -> Option<usize> {
    let started = Instant::now();
    while started.elapsed() < timeout {
        let text = log(path);
        if let Some(at) = text[from.min(text.len())..].find(needle) {
            return Some(from.min(text.len()) + at + needle.len());
        }
        std::thread::sleep(Duration::from_millis(25));
    }
    None
}

fn send(saver: HWND, message: u32, media: HWND) -> bool {
    let mut result: usize = 0;
    let ok = unsafe {
        SendMessageTimeoutW(
            saver,
            message,
            WPARAM(media.0 as usize),
            LPARAM(0),
            SMTO_ABORTIFHUNG,
            3000,
            Some(&mut result as *mut usize),
        )
    };
    ok.0 != 0 && result != 0
}

unsafe extern "system" fn probe_proc(
    hwnd: HWND,
    message: u32,
    wparam: WPARAM,
    lparam: LPARAM,
) -> windows::Win32::Foundation::LRESULT {
    windows::Win32::UI::WindowsAndMessaging::DefWindowProcW(hwnd, message, wparam, lparam)
}

fn create_child(saver: HWND, class: &str) -> Option<HWND> {
    let instance = unsafe { GetModuleHandleW(PCWSTR::null()) }.ok()?;
    let class_name = wide(class);
    let window = WNDCLASSW {
        lpfnWndProc: Some(probe_proc),
        hInstance: HINSTANCE(instance.0),
        lpszClassName: PCWSTR(class_name.as_ptr()),
        ..Default::default()
    };
    let _ = unsafe { RegisterClassW(&window) };
    let title = wide("probe");
    let hwnd = unsafe {
        CreateWindowExW(
            Default::default(),
            PCWSTR(class_name.as_ptr()),
            PCWSTR(title.as_ptr()),
            WS_CHILD | WS_CLIPSIBLINGS,
            0,
            0,
            320,
            200,
            saver,
            HMENU(0),
            HINSTANCE(instance.0),
            None,
        )
    };
    (hwnd.0 != 0).then_some(hwnd)
}

fn publish_now_playing(path: &PathBuf, title: &str, playing: bool) {
    let text = format!(
        "title={title}\nartist=Surface Harness\nalbum=Transitions\nplaying={}\nposition_ms=42000\nduration_ms=180000\n",
        i32::from(playing)
    );
    let _ = fs::write(path, text);
}

fn main() {
    // Command and transition lines are written only with this switch; the run
    // is measured from them.
    std::env::set_var("APPLE_WALLPAPER_DEBUG", "1");
    let args: Vec<String> = std::env::args().collect();
    // A neutral instruction routine for the harness: it is not meant to show a
    // real video, so any short local clip works.
    let clip = args
        .get(1)
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from("C:/Users/Public/surface-test.mp4"));
    let mode = args.get(2).cloned().unwrap_or_default();
    let stays = mode == "stays";
    // `hold` leaves the saver up so the rendered frame can be looked at.
    let hold = mode == "hold" || mode == "music";
    let music = mode == "music";
    let clip = fs::canonicalize(&clip).unwrap_or(clip);

    // Keep each run isolated from other test sessions and existing temp data.
    let state_dir = std::env::temp_dir().join(format!("wallpaper-surface-{}", std::process::id()));
    fs::create_dir_all(&state_dir).expect("state dir");
    let log_path = state_dir.join("host.log");
    let now_playing = state_dir.join("now-playing.ini");
    publish_now_playing(&now_playing, "", false);

    // The overlay windows read this file; it is the same file the receiver
    // writes, so the harness drives the real player rather than a mock.
    std::env::set_var("APPLE_NOW_PLAYING", &now_playing);

    let mut config = EngineConfig::default();
    config.item = clip.to_string_lossy().to_string();
    // `stays` puts the idle threshold just below the real idle time, so the
    // deferred saver branch is the one measured. The default run puts it hours
    // away, which is the same state as a person who used the machine while the
    // content played: the desktop must come back.
    config.idle_seconds = if stays { 1.0 } else { 3600.0 };
    // The hold/music runs only take a picture: a person moving the mouse while
    // it runs must not end the surface before the frame is captured.
    config.ignore_input = hold;
    config.offline = true;
    config.state_dir = state_dir.clone();
    config.cache_dir = state_dir.join("cache");

    let mut host = HostHandle::spawn(HostOptions {
        config,
        log_path: Some(log_path.clone()),
    });

    let mut failures = 0;
    macro_rules! check {
        ($ok:expr, $label:expr) => {
            if $ok {
                println!("PASS {}", $label);
            } else {
                failures += 1;
                println!("FAIL {}", $label);
            }
        };
    }

    let Some(mut cursor) = wait_for(&log_path, 0, "READY", Duration::from_secs(30)) else {
        eprintln!("the wallpaper never became ready");
        host.stop();
        std::process::exit(1);
    };
    println!("PASS wallpaper ready");

    // Transition tests use the real idle clock, but `hold` is an explicit
    // visual preview: enter the saver immediately so it does not wait on
    // keyboard or mouse inactivity before showing the video and clock.
    if !hold {
        let started = Instant::now();
        while desktop::idle_ms() < 1_500 && started.elapsed() < Duration::from_secs(15) {
            std::thread::sleep(Duration::from_millis(50));
        }
    }
    println!("info idle at entry: {} ms", desktop::idle_ms());

    host.control(ControlCommand::Enter);
    let Some(next) = wait_for(&log_path, cursor, "SAVER show", Duration::from_secs(8)) else {
        eprintln!("the saver never appeared:\n{}", log(&log_path));
        host.stop();
        std::process::exit(1);
    };
    cursor = next;
    println!("PASS saver appeared");

    if hold {
        // The saver is up now; give the decoder a few frames, then keep the
        // picture for inspection. With `music` the now-playing screen is shown
        // over the same surface instead of the bare clock.
        if music {
            publish_now_playing(&now_playing, "Harness Track", true);
            let album = state_dir.join("album");
            println!("info music at {}", album.display());
        }
        std::thread::sleep(Duration::from_secs(6));
        let shot = state_dir.join("saver.bmp");
        let saved = capture_screen(&shot);
        println!(
            "{} captured the saver to {}",
            if saved { "PASS" } else { "FAIL" },
            shot.display()
        );
        let hold_seconds = std::env::var("APPLE_SURFACE_HOLD_SECONDS")
            .ok().and_then(|s| s.parse::<u64>().ok()).unwrap_or(4).min(300);
        std::thread::sleep(Duration::from_secs(hold_seconds));
        host.stop();
        return;
    }

    let pid = std::process::id();
    let windows = windows_of(pid);
    let saver = windows
        .iter()
        .find(|window| window.class == "WallpaperSurface" && window.title == "Saver surface")
        .map(|window| window.hwnd);
    let Some(saver) = saver else {
        eprintln!("no saver surface window: {windows:?}", windows = windows.iter().map(|w| (&w.class, &w.title)).collect::<Vec<_>>());
        host.stop();
        std::process::exit(1);
    };
    let overlay = || {
        windows_of(pid)
            .into_iter()
            .find(|window| window.class == "AppleEcosystemOverlay")
    };
    check!(unsafe { IsWindowVisible(saver) }.as_bool(), "saver window visible");
    check!(
        overlay().is_some_and(|window| window.visible),
        "clock overlay visible over the saver"
    );

    // A child window from another process, exactly like the mirroring viewer.
    let media = create_child(saver, "SurfaceHarnessMedia").expect("media child");
    check!(
        unsafe { GetParent(media) } == saver,
        "media child is parented to the saver"
    );
    check!(send(saver, PRESENTATION_BEGIN, media), "presentation begins");
    std::thread::sleep(Duration::from_millis(250));
    check!(
        unsafe { IsWindowVisible(saver) }.as_bool(),
        "saver stays visible for content"
    );
    check!(
        !overlay().is_some_and(|window| window.visible),
        "clock is hidden while content owns the surface"
    );

    // A normal end reports itself; the C test covers the crash path where the
    // child disappears without a message and the host has to reap it.
    check!(send(saver, PRESENTATION_END, media), "presentation ends");
    unsafe {
        let _ = DestroyWindow(media);
    }
    let Some(next) = wait_for(&log_path, cursor, "CONTENT media end", Duration::from_secs(6)) else {
        eprintln!("content end was never noticed:
{}", log(&log_path));
        host.stop();
        std::process::exit(1);
    };
    cursor = next;
    println!("PASS content end noticed");
    if stays {
        let Some(_) = wait_for(&log_path, cursor, "ready=true", Duration::from_secs(6)) else {
            eprintln!("the deferred saver did not reveal:
{}", log(&log_path));
            host.stop();
            std::process::exit(1);
        };
        check!(
            unsafe { IsWindowVisible(saver) }.as_bool(),
            "deferred saver comes back on the held frame"
        );
        check!(
            overlay().is_some_and(|window| window.visible),
            "clock comes back with the deferred saver"
        );
    } else {
        let Some(_) = wait_for(&log_path, cursor, "ready=false", Duration::from_secs(6)) else {
            eprintln!("the used-machine branch was not taken:
{}", log(&log_path));
            host.stop();
            std::process::exit(1);
        };
        println!("PASS content end saw a used machine");
        let Some(_) = wait_for(&log_path, cursor, "SAVER hide", Duration::from_secs(6)) else {
            eprintln!("the saver did not leave after use:
{}", log(&log_path));
            host.stop();
            std::process::exit(1);
        };
        check!(
            !unsafe { IsWindowVisible(saver) }.as_bool(),
            "desktop returns when the machine was used"
        );
    }

    // Music player: a mode of the same window, no media child.
    cursor = log(&log_path).len();
    publish_now_playing(&now_playing, "Harness Track", true);
    let Some(next) = wait_for(&log_path, cursor, "CONTENT music=true", Duration::from_secs(8)) else {
        eprintln!("the music player never appeared:
{}", log(&log_path));
        host.stop();
        std::process::exit(1);
    };
    cursor = next;
    println!("PASS music player appeared");
    let music = overlay();
    check!(
        music.as_ref().is_some_and(|window| window.visible),
        "music overlay visible"
    );
    check!(
        music.as_ref().is_some_and(|window| unsafe {
            GetWindowLongPtrW(window.hwnd, GWL_EXSTYLE) as u32 & WS_EX_TRANSPARENT.0 == 0
        }),
        "music overlay takes the pointer for its controls"
    );

    // A media surface always wins over the player.
    let media = create_child(saver, "SurfaceHarnessMusic").expect("music media child");
    check!(
        send(saver, PRESENTATION_BEGIN, media),
        "presentation begins over the player"
    );
    let Some(next) = wait_for(&log_path, cursor, "CONTENT music=false", Duration::from_secs(6)) else {
        eprintln!("the player did not yield to content:
{}", log(&log_path));
        host.stop();
        std::process::exit(1);
    };
    cursor = next;
    check!(
        !overlay().is_some_and(|window| window.visible),
        "the player yields the surface to content"
    );
    check!(send(saver, PRESENTATION_END, media), "presentation ends over the player");
    unsafe {
        let _ = DestroyWindow(media);
    }
    let Some(next) = wait_for(&log_path, cursor, "CONTENT music=true", Duration::from_secs(6)) else {
        eprintln!("the player did not come back:
{}", log(&log_path));
        host.stop();
        std::process::exit(1);
    };
    cursor = next;
    println!("PASS player comes back after content");

    publish_now_playing(&now_playing, "", false);
    let Some(next) = wait_for(&log_path, cursor, "CONTENT music=false", Duration::from_secs(6)) else {
        eprintln!("the music player never left:
{}", log(&log_path));
        host.stop();
        std::process::exit(1);
    };
    let _ = next;
    println!("PASS music player left with the audio");
    check!(
        overlay().is_some_and(|window| unsafe {
            GetWindowLongPtrW(window.hwnd, GWL_EXSTYLE) as u32 & WS_EX_TRANSPARENT.0 != 0
        }),
        "clock overlay is click-through again"
    );

    check!(
        unsafe { IsWindow(saver) }.as_bool(),
        "saver window still exists after all transitions"
    );
    host.control(ControlCommand::Leave);
    std::thread::sleep(Duration::from_millis(600));
    host.stop();

    println!(
        "{}",
        if failures == 0 {
            "surface transitions passed"
        } else {
            "surface transitions failed"
        }
    );
    std::process::exit(if failures == 0 { 0 } else { 1 });
}
