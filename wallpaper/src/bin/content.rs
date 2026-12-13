//! Shows a real GStreamer decoder inside the shared presentation surface.
//!
//! `cargo run -p wallpaper --bin content -- <clip> [player.exe]`
//!
//! The wallpaper host runs a clip and stays on the desktop layer; the HLS
//! player is started the way the receiver starts it, with a file URI instead of
//! a network playlist. The harness then measures what the surface does: the
//! saver appears on the frame it already holds, the player window is a child of
//! that window, it stays hidden until the sink has a picture, and closing it
//! gives the desktop back.
//!
//! The decoder, the sink, the parenting and the state machine are real. The
//! stream is a local MP4, not Apple's HLS, and no AirPlay device is involved.

use std::fs;
use std::io::Write;
use std::path::PathBuf;
use std::process::{Child, Command, Stdio};
use std::time::{Duration, Instant};

use windows::Win32::Foundation::{BOOL, HWND, LPARAM};
use windows::Win32::UI::WindowsAndMessaging::{
    EnumChildWindows, EnumWindows, GetClassNameW, GetParent, GetWindowTextW,
    GetWindowThreadProcessId, IsWindow, IsWindowVisible,
};

use wallpaper::{HostHandle, HostOptions};
use wallpaper_core::engine::EngineConfig;

struct Window {
    hwnd: HWND,
    class: String,
    title: String,
    visible: bool,
    pid: u32,
}

unsafe extern "system" fn collect(hwnd: HWND, data: LPARAM) -> BOOL {
    let list = &mut *(data.0 as *mut Vec<Window>);
    let mut class = [0u16; 128];
    let mut title = [0u16; 128];
    let class_len = GetClassNameW(hwnd, &mut class).max(0) as usize;
    let title_len = GetWindowTextW(hwnd, &mut title).max(0) as usize;
    let mut pid = 0u32;
    GetWindowThreadProcessId(hwnd, Some(&mut pid as *mut u32));
    list.push(Window {
        hwnd,
        class: String::from_utf16_lossy(&class[..class_len]),
        title: String::from_utf16_lossy(&title[..title_len]),
        visible: IsWindowVisible(hwnd).as_bool(),
        pid,
    });
    BOOL(1)
}

fn windows() -> Vec<Window> {
    let mut list: Vec<Window> = Vec::new();
    unsafe {
        let _ = EnumWindows(Some(collect), LPARAM(&mut list as *mut Vec<Window> as isize));
    }
    list
}

/// Children of the shared surface: the media windows are children now, so the
/// top-level enumeration does not see them.
fn children(parent: HWND) -> Vec<Window> {
    let mut list: Vec<Window> = Vec::new();
    unsafe {
        let _ = EnumChildWindows(
            parent,
            Some(collect),
            LPARAM(&mut list as *mut Vec<Window> as isize),
        );
    }
    list
}

fn saver() -> Option<HWND> {
    windows()
        .into_iter()
        .find(|window| {
            window.pid == std::process::id()
                && window.class == "WallpaperSurface"
                && window.title == "Saver surface"
        })
        .map(|window| window.hwnd)
}

fn log_page(path: &PathBuf) -> String {
    fs::read_to_string(path).unwrap_or_default()
}

fn wait_log(path: &PathBuf, from: usize, needle: &str, timeout: Duration) -> Option<usize> {
    let started = Instant::now();
    while started.elapsed() < timeout {
        let text = log_page(path);
        if let Some(at) = text[from.min(text.len())..].find(needle) {
            return Some(from.min(text.len()) + at + needle.len());
        }
        std::thread::sleep(Duration::from_millis(25));
    }
    None
}

fn uri_for(path: &PathBuf) -> String {
    let text = path.to_string_lossy().replace('\\', "/");
    format!("file:///{}", text.trim_start_matches("//?/"))
}

fn main() {
    std::env::set_var("APPLE_WALLPAPER_DEBUG", "1");
    let args: Vec<String> = std::env::args().collect();
    let clip = PathBuf::from(
        args.get(1)
            .cloned()
            .unwrap_or_else(|| "C:/Users/Public/surface-test.mp4".to_string()),
    );
    let clip = fs::canonicalize(&clip).unwrap_or(clip);
    let player = PathBuf::from(
        args.get(2)
            .cloned()
            .unwrap_or_else(|| "airplay/bin/dexp-gst-player.exe".to_string()),
    );
    if !player.is_file() {
        eprintln!("player not found: {}", player.display());
        std::process::exit(2);
    }

    let state_dir = std::env::temp_dir().join(format!("wallpaper-content-{}", std::process::id()));
    fs::create_dir_all(&state_dir).expect("state dir");
    let log_path = state_dir.join("host.log");
    // No music: the emulated receiver has not published a track.
    std::env::set_var("APPLE_NOW_PLAYING", state_dir.join("now-playing.ini"));

    let mut config = EngineConfig::default();
    config.item = clip.to_string_lossy().to_string();
    config.idle_seconds = 3600.0;
    config.ignore_input = true;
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

    let Some(mut cursor) = wait_log(&log_path, 0, "READY", Duration::from_secs(30)) else {
        eprintln!("wallpaper never became ready");
        host.stop();
        std::process::exit(1);
    };
    println!("PASS wallpaper ready");

    let saver = saver().expect("saver window");
    check!(
        !unsafe { IsWindowVisible(saver) }.as_bool(),
        "the shared surface starts hidden on the desktop"
    );

    let mut child: Child = Command::new(&player)
        .arg(uri_for(&clip))
        .stdin(Stdio::piped())
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .spawn()
        .expect("player process");

    let started = Instant::now();
    let mut saver_shown_at: Option<Duration> = None;
    let mut player_shown_at: Option<Duration> = None;
    let mut player_window: Option<HWND> = None;
    let mut clock_visible_while_playing = false;
    while started.elapsed() < Duration::from_secs(20) {
        let list = windows();
        if saver_shown_at.is_none() && unsafe { IsWindowVisible(saver) }.as_bool() {
            saver_shown_at = Some(started.elapsed());
        }
        let inside = children(saver);
        let window = inside
            .iter()
            .find(|window| window.class == "AirPlayPlayerWindow" && window.pid == child.id());
        if let Some(window) = window {
            player_window = Some(window.hwnd);
            if window.visible {
                player_shown_at.get_or_insert(started.elapsed());
                if list.iter().any(|other| {
                    other.class == "AppleEcosystemOverlay"
                        && other.pid == std::process::id()
                        && other.visible
                }) {
                    clock_visible_while_playing = true;
                }
            }
        }
        if player_shown_at.is_some() && saver_shown_at.is_some() {
            break;
        }
        std::thread::sleep(Duration::from_millis(40));
    }

    check!(saver_shown_at.is_some(), "the shared surface appeared for the player");
    check!(
        player_shown_at.is_some(),
        "the player window appeared after its first decoded picture"
    );
    check!(
        match (saver_shown_at, player_shown_at) {
            (Some(surface), Some(picture)) => surface <= picture,
            _ => false,
        },
        "the surface was already holding a frame when the player window appeared"
    );
    check!(
        player_window.is_some_and(|window| unsafe { GetParent(window) } == saver),
        "the player window is parented to the shared surface"
    );
    check!(
        !clock_visible_while_playing,
        "the clock never covered the video"
    );
    let Some(next) = wait_log(&log_path, cursor, "CONTENT media start", Duration::from_secs(4)) else {
        eprintln!("the host did not record the media surface:\n{}", log_page(&log_path));
        host.stop();
        std::process::exit(1);
    };
    cursor = next;
    println!("PASS host recorded the decoder hold");

    // Closing the player is the end of HLS from the surface's point of view.
    if let Some(stdin) = child.stdin.as_mut() {
        let _ = stdin.write_all(b"quit\n");
        let _ = stdin.flush();
    }
    let ended = Instant::now();
    let mut exited = false;
    while ended.elapsed() < Duration::from_secs(6) {
        if matches!(child.try_wait(), Ok(Some(_))) {
            exited = true;
            break;
        }
        std::thread::sleep(Duration::from_millis(50));
    }
    check!(exited, "the player process ended");
    let gone = Instant::now();
    while gone.elapsed() < Duration::from_secs(4) {
        if !unsafe { IsWindow(saver) }.as_bool()
            || !unsafe { IsWindowVisible(saver) }.as_bool()
        {
            break;
        }
        std::thread::sleep(Duration::from_millis(50));
    }
    check!(
        !unsafe { IsWindowVisible(saver) }.as_bool(),
        "the desktop came back after the player closed"
    );
    let Some(_) = wait_log(&log_path, cursor, "CONTENT media end", Duration::from_secs(4)) else {
        eprintln!("the host did not record the end:\n{}", log_page(&log_path));
        host.stop();
        std::process::exit(1);
    };
    println!("PASS host recorded the end");

    let _ = child.kill();
    let _ = child.wait();
    host.stop();

    println!(
        "{}",
        if failures == 0 {
            "content surface passed"
        } else {
            "content surface failed"
        }
    );
    std::process::exit(if failures == 0 { 0 } else { 1 });
}
