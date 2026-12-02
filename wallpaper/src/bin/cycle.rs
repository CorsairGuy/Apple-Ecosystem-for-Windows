//! Drives real enter/leave cycles of the wallpaper host and records what the
//! transition actually did: whether the foreground window changed, how long the
//! saver surface took to appear with a decoded frame, and how fast it went away.
//!
//! `cargo run --release -p wallpaper --bin cycle -- <clip> [cycles]`
//!
//! The clip must be local so the run measures the surfaces, not the network.

use std::fs;
use std::path::PathBuf;
use std::time::{Duration, Instant};

use windows::Win32::Foundation::HWND;
use windows::Win32::UI::WindowsAndMessaging::{
    GetClassNameW, GetForegroundWindow, GetWindowTextW,
};

use wallpaper::host::{HostHandle, HostOptions};
use wallpaper_core::control::ControlCommand;
use wallpaper_core::engine::EngineConfig;

fn foreground() -> String {
    unsafe {
        let window: HWND = GetForegroundWindow();
        if window.0 == 0 {
            return "none".to_string();
        }
        let mut class = [0u16; 128];
        let mut title = [0u16; 128];
        let class_len = GetClassNameW(window, &mut class).max(0) as usize;
        let title_len = GetWindowTextW(window, &mut title).max(0) as usize;
        format!(
            "{} / {}",
            String::from_utf16_lossy(&class[..class_len]),
            String::from_utf16_lossy(&title[..title_len])
        )
    }
}

fn read_log(path: &PathBuf) -> String {
    fs::read_to_string(path).unwrap_or_default()
}

/// Waits until the log contains `needle` past `from`, or the timeout expires.
fn wait_for(path: &PathBuf, from: usize, needle: &str, timeout: Duration) -> Option<usize> {
    let started = Instant::now();
    while started.elapsed() < timeout {
        let text = read_log(path);
        if let Some(at) = text[from.min(text.len())..].find(needle) {
            return Some(from.min(text.len()) + at);
        }
        std::thread::sleep(Duration::from_millis(5));
    }
    None
}

fn value(line: &str, key: &str) -> Option<f64> {
    let at = line.find(key)? + key.len();
    let rest = &line[at..];
    let end = rest
        .find(|c: char| !c.is_ascii_digit() && c != '.' && c != '-')
        .unwrap_or(rest.len());
    rest[..end].parse().ok()
}

fn main() {
    // The transition log is written only in debug mode; the measurement is
    // built from those lines.
    std::env::set_var("APPLE_WALLPAPER_DEBUG", "1");
    let args: Vec<String> = std::env::args().collect();
    let clip = args
        .get(1)
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from("assets/test-a.mp4"));
    // canonicalize() returns a verbatim long path on Windows; the host strips
    // that prefix before building the file:// URI, so it is kept as it is.
    let clip = fs::canonicalize(&clip).unwrap_or(clip);
    let cycles: usize = args
        .get(2)
        .and_then(|value| value.parse().ok())
        .unwrap_or(20);

    let state_dir = std::env::temp_dir().join("wallpaper-cycle");
    let _ = fs::remove_dir_all(&state_dir);
    fs::create_dir_all(&state_dir).expect("state dir");
    let log_path = state_dir.join("host.log");

    let mut config = EngineConfig::default();
    config.item = clip.to_string_lossy().to_string();
    config.idle_seconds = 0.0;
    // The person at the keyboard would end every saver run within 60 ms; the
    // harness drives enter/leave itself and measures what the surfaces do.
    config.ignore_input = std::env::var_os("APPLE_CYCLE_REAL_INPUT").is_none();
    config.offline = true;
    config.state_dir = state_dir.clone();
    config.cache_dir = state_dir.join("cache");

    let mut host = HostHandle::spawn(HostOptions {
        config,
        log_path: Some(log_path.clone()),
    });

    // Let the wallpaper clip reach its first frame before the first cycle.
    let ready = wait_for(
        &log_path,
        0,
        "READY",
        Duration::from_secs(20),
    );
    if ready.is_none() {
        eprintln!("the wallpaper never became ready");
        host.stop();
        std::process::exit(1);
    }
    std::thread::sleep(Duration::from_millis(800));

    let baseline = foreground();
    println!("baseline foreground: {baseline}");

    let mut changed = 0;
    let mut entry_ms = Vec::new();
    let mut hide_ms = Vec::new();
    let mut preroll_ms = Vec::new();
    let mut missing = 0;
    let mut cursor = read_log(&log_path).len();

    for cycle in 1..=cycles {
        if std::env::var_os("APPLE_CYCLE_REAL_INPUT").is_some() {
            let until = Instant::now() + Duration::from_secs(20);
            while wallpaper::desktop::idle_ms() < 1500 && Instant::now() < until {
                std::thread::sleep(Duration::from_millis(100));
            }
            if wallpaper::desktop::idle_ms() < 1500 {
                eprintln!("cycle {cycle}: cannot test while real input is active");
                missing += 1;
                continue;
            }
        }
        let fg_before = foreground();
        let entered = Instant::now();
        host.control(ControlCommand::Enter);
        let shown = wait_for(
            &log_path,
            cursor,
            "SAVER show",
            Duration::from_secs(5),
        );
        let Some(shown_at) = shown else {
            missing += 1;
            eprintln!("cycle {cycle}: the saver surface never appeared");
            cursor = read_log(&log_path).len();
            host.control(ControlCommand::Leave);
            std::thread::sleep(Duration::from_millis(1500));
            continue;
        };
        entry_ms.push(entered.elapsed().as_secs_f64() * 1000.0);
        let text = read_log(&log_path);
        let line = text[shown_at..].lines().next().unwrap_or("").to_string();
        if let Some(value) = value(&line, "wait_ms=") {
            preroll_ms.push(value);
        }
        let fg_after_show = foreground();
        if fg_after_show != fg_before {
            changed += 1;
            eprintln!(
                "cycle {cycle}: activation changed on enter: {fg_before} -> {fg_after_show}"
            );
        }

        std::thread::sleep(Duration::from_millis(4200));

        // A successful window show is insufficient: verify that the video
        // continues producing frames throughout the visible saver interval.
        let playback_log = read_log(&log_path);
        let presented_at_show = value(&line, "presented=").unwrap_or(0.0);
        let frame_counts: Vec<f64> = playback_log[shown_at.min(playback_log.len())..]
            .lines()
            .filter(|line| line.starts_with("VIDEO "))
            .filter_map(|line| value(line, "presented="))
            .collect();
        if frame_counts.last().is_none_or(|frames| *frames < presented_at_show + 90.0)
            || frame_counts.len() < 3
            || frame_counts.windows(2).any(|pair| pair[1] - pair[0] < 15.0) {
            missing += 1;
            eprintln!("cycle {cycle}: playback stalled or did not sustain the expected cadence: {frame_counts:?}");
        }

        if !config_ignore_input(&read_log(&log_path), shown_at) {
            missing += 1;
            eprintln!("cycle {cycle}: saver exited from input before the test requested it");
        }

        let left = Instant::now();
        host.control(ControlCommand::Leave);
        let hidden = wait_for(&log_path, shown_at, "SAVER hide", Duration::from_secs(5));
        if hidden.is_none() {
            missing += 1;
            eprintln!("cycle {cycle}: the saver surface never went away");
        } else {
            hide_ms.push(left.elapsed().as_secs_f64() * 1000.0);
        }
        let fg_after_hide = foreground();
        if fg_after_hide != fg_before {
            changed += 1;
            eprintln!(
                "cycle {cycle}: activation changed on leave: {fg_before} -> {fg_after_hide}"
            );
        }
        cursor = read_log(&log_path).len();
        // The core completes its 1200 ms exit transition before it accepts a
        // new entry; a shorter wait would measure a refused request.
        std::thread::sleep(Duration::from_millis(1700));
    }

    host.stop();

    let avg = |list: &Vec<f64>| {
        if list.is_empty() {
            0.0
        } else {
            list.iter().sum::<f64>() / list.len() as f64
        }
    };
    let max = |list: &Vec<f64>| list.iter().cloned().fold(0.0, f64::max);

    println!("\ncycles: {cycles} completed={} missing={}", cycles - missing, missing);
    println!("activation changes: {changed}");
    println!(
        "enter to visible: avg {:.0} ms, max {:.0} ms",
        avg(&entry_ms),
        max(&entry_ms)
    );
    println!(
        "saver preroll: avg {:.0} ms, max {:.0} ms",
        avg(&preroll_ms),
        max(&preroll_ms)
    );
    println!(
        "leave to hidden: avg {:.0} ms, max {:.0} ms",
        avg(&hide_ms),
        max(&hide_ms)
    );
    let final_fg = foreground();
    println!("final foreground: {final_fg}");
    println!("log: {}", log_path.display());

    if changed > 0 || missing > 0 || final_fg != baseline {
        std::process::exit(1);
    }
}

fn config_ignore_input(log: &str, from: usize) -> bool {
    !log[from.min(log.len())..].contains("SAVER leave reason=input")
}
