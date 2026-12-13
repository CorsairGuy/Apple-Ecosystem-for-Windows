#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

//! Apple Ecosystem for Windows: one tray application for the AirPlay receiver
//! and the wallpaper engine. Both run in their own threads; this process owns
//! the tray icon, the settings window and their lifetimes.

mod certs;
mod config;
mod icon;
mod settings;

use std::path::PathBuf;
use std::sync::atomic::{AtomicIsize, AtomicU32, Ordering};
use std::sync::{Mutex, OnceLock};

use apple_airplay::receiver::{self_test as receiver_self_test, AirplayConfig, AirplayHandle};
use wallpaper::HostHandle;
use wallpaper_core::control::ControlCommand;
use wallpaper_core::session::Mode;

use windows::core::{w, PCWSTR};
use windows::Win32::Foundation::{GetLastError, ERROR_ALREADY_EXISTS, HINSTANCE, HWND, LPARAM, LRESULT, POINT, WPARAM};
use windows::Win32::System::LibraryLoader::GetModuleHandleW;
use windows::Win32::System::Threading::CreateMutexW;
use windows::Win32::UI::Shell::{
    Shell_NotifyIconW, NIF_ICON, NIF_MESSAGE, NIF_TIP, NIM_ADD, NIM_DELETE, NIM_MODIFY,
    NOTIFYICONDATAW,
};
use windows::Win32::UI::WindowsAndMessaging::{
    AppendMenuW, CreatePopupMenu, CreateWindowExW, DefWindowProcW, DestroyMenu, DestroyWindow,
    DispatchMessageW, FindWindowW, GetCursorPos, GetMessageW, PostMessageW, PostQuitMessage,
    RegisterClassW, RegisterWindowMessageW, SendMessageW, SetForegroundWindow, SetTimer,
    TrackPopupMenu, TranslateMessage, HICON, HMENU, MF_GRAYED, MF_STRING, MSG, TPM_BOTTOMALIGN,
    TPM_RIGHTBUTTON, WNDCLASSW,
};

use config::Config;

pub struct App {
    pub config: Config,
    pub config_path: PathBuf,
    pub host: Option<HostHandle>,
    pub airplay: Option<AirplayHandle>,
    pub airplay_error: Option<String>,
    pub settings: HWND,
    pub tray: HWND,
    pub status: String,
}

static APP: OnceLock<Mutex<App>> = OnceLock::new();
static TASKBAR_CREATED: AtomicU32 = AtomicU32::new(0);
/// The theme the current tray glyph was drawn for; `u32::MAX` before the first
/// icon exists.
static TRAY_LIGHT: AtomicU32 = AtomicU32::new(u32::MAX);
static TRAY_ICON: AtomicIsize = AtomicIsize::new(0);

pub fn app() -> &'static Mutex<App> {
    APP.get().expect("application state is initialized first")
}

const TRAY_CLASS: &str = "WallpaperTray";
const WM_TRAY: u32 = 0x8001;
const WM_COMMAND: u32 = 0x0111;
const WM_DESTROY: u32 = 0x0002;
const WM_CLOSE: u32 = 0x0010;
const WM_TIMER: u32 = 0x0113;
const WM_SETTINGCHANGE: u32 = 0x001A;
const WM_RBUTTONUP: usize = 0x0205;
const WM_LBUTTONUP: usize = 0x0202;
const WM_LBUTTONDBLCLK: usize = 0x0203;

fn wide(text: &str) -> Vec<u16> {
    text.encode_utf16().chain(std::iter::once(0)).collect()
}

/// libsoup, the source behind GStreamer's remote playback, reads its proxy from
/// the environment rather than from WinHTTP, so the browser's proxy is copied
/// there once, before any pipeline starts.
fn share_proxy_with_gstreamer() {
    let Some(server) = system_proxy() else {
        return;
    };
    let url = format!("http://{server}");
    for name in ["http_proxy", "https_proxy", "HTTP_PROXY", "HTTPS_PROXY"] {
        std::env::set_var(name, &url);
    }
}

/// The browser's proxy from HKCU Internet Settings, honouring the
/// `http=host:port;https=host:port` form.
fn system_proxy() -> Option<String> {
    use windows::Win32::System::Registry::{RegGetValueW, HKEY_CURRENT_USER, RRF_RT_REG_DWORD, RRF_RT_REG_SZ};

    let enabled = |key: PCWSTR, name: PCWSTR| -> bool {
        let mut value = 0u32;
        let mut size = std::mem::size_of::<u32>() as u32;
        let result = unsafe {
            RegGetValueW(
                HKEY_CURRENT_USER,
                key,
                name,
                RRF_RT_REG_DWORD,
                None,
                Some((&mut value as *mut u32).cast()),
                Some(&mut size),
            )
        };
        result.is_ok() && value == 1
    };

    let key = wide("Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings");
    if !enabled(PCWSTR(key.as_ptr()), PCWSTR(wide("ProxyEnable").as_ptr())) {
        return None;
    }
    let name = wide("ProxyServer");
    let mut buffer = [0u16; 512];
    let mut size = std::mem::size_of_val(&buffer) as u32;
    let result = unsafe {
        RegGetValueW(
            HKEY_CURRENT_USER,
            PCWSTR(key.as_ptr()),
            PCWSTR(name.as_ptr()),
            RRF_RT_REG_SZ,
            None,
            Some(buffer.as_mut_ptr().cast()),
            Some(&mut size),
        )
    };
    if result.is_err() {
        return None;
    }
    let raw: String = buffer
        .iter()
        .take_while(|value| **value != 0)
        .map(|value| char::from_u32(*value as u32).unwrap_or(' '))
        .collect();
    let entry = raw
        .split(';')
        .find_map(|part| match part.split_once('=') {
            Some((scheme, server)) if scheme.eq_ignore_ascii_case("http") || scheme.eq_ignore_ascii_case("https") => Some(server),
            Some(_) => None,
            None => Some(part),
        })?
        .trim();
    let entry = entry.trim_start_matches("http://").trim_start_matches("https://");
    (!entry.is_empty()).then(|| entry.to_string())
}

fn main() {
    if std::env::var_os("APPLE_GLASS_LAYER").is_none() {
        let glass = helper_path("rust_glass_layer.dll", "APPLE_GLASS_LAYER");
        if let Ok(glass) = glass.canonicalize() {
            std::env::set_var("APPLE_GLASS_LAYER", glass);
        }
    }
    init_logs();
    certs::install();
    share_proxy_with_gstreamer();
    let config_path = config::default_path();
    let config = Config::load(&config_path);

    if std::env::args().any(|argument| argument == "--airplay-self-test") {
        std::process::exit(self_test(&config));
    }
    if std::env::args().any(|argument| argument == "--audio-probe") {
        std::process::exit(audio_probe(&config));
    }

    // One process per session: a second copy would add a second tray icon and
    // fight for the AirPlay port and the wallpaper layer.
    if running_instance() {
        return;
    }

    let _ = APP.set(Mutex::new(App {
        config,
        config_path: config_path.clone(),
        host: None,
        airplay: None,
        airplay_error: None,
        settings: HWND(0),
        tray: HWND(0),
        status: String::new(),
    }));

    let module = unsafe { GetModuleHandleW(PCWSTR::null()) }.expect("module handle");
    let instance = HINSTANCE(module.0);

    let class_name = wide(TRAY_CLASS);
    let window_class = WNDCLASSW {
        lpfnWndProc: Some(tray_proc),
        hInstance: instance,
        lpszClassName: PCWSTR(class_name.as_ptr()),
        ..Default::default()
    };
    if unsafe { RegisterClassW(&window_class) } == 0 {
        eprintln!("cannot register the tray window class");
        return;
    }

    let title = wide("Apple Ecosystem");
    let tray = unsafe {
        CreateWindowExW(
            Default::default(),
            PCWSTR(class_name.as_ptr()),
            PCWSTR(title.as_ptr()),
            Default::default(),
            0,
            0,
            0,
            0,
            HWND(0),
            HMENU(0),
            instance,
            None,
        )
    };
    if tray.0 == 0 {
        eprintln!("cannot create the tray window");
        return;
    }
    {
        let mut state = app().lock().expect("app lock");
        state.tray = tray;
    }
    add_icon(tray);
    unsafe {
        let _ = SetTimer(tray, 1, 1000, None);
        // Transport clicks in the shared music player are local files; poll
        // them faster than the status tooltip so a pause feels immediate.
        let _ = SetTimer(tray, 2, 200, None);
    }
    TASKBAR_CREATED.store(
        unsafe { RegisterWindowMessageW(w!("TaskbarCreated")) },
        Ordering::Relaxed,
    );
    // AirPlay first: mirroring and casting should be available at once, while
    // the wallpaper host may still be loading its catalog.
    restart_airplay();
    restart_host();
    update_tooltip();

    if !config_path.exists() {
        settings::show();
    }

    let mut message = MSG::default();
    while unsafe { GetMessageW(&mut message, HWND(0), 0, 0) }.as_bool() {
        unsafe {
            let _ = TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }

    remove_icon(tray);
    if let Some(mut host) = app().lock().expect("app lock").host.take() {
        host.stop();
    }
    if let Some(mut airplay) = app().lock().expect("app lock").airplay.take() {
        airplay.stop();
    }
}

/// Claims the session's single-instance name. When another copy already holds
/// it, that copy is asked to show its settings window and this one exits.
fn running_instance() -> bool {
    let name = wide("Local\\AppleEcosystem.SingleInstance");
    let mutex = unsafe { CreateMutexW(None, false, PCWSTR(name.as_ptr())) };
    // windows-rs reports the last error as a `Result`; a named mutex that
    // already exists succeeds and leaves ERROR_ALREADY_EXISTS behind.
    let taken = unsafe { GetLastError() }
        .err()
        .map(|error| (error.code().0 as u32 & 0xFFFF) == ERROR_ALREADY_EXISTS.0)
        .unwrap_or(false);
    if !taken {
        // Held for the rest of the process's life; release on exit is implicit.
        std::mem::forget(mutex);
        return false;
    }
    // The other copy may still be creating its window at logon.
    let class = wide(TRAY_CLASS);
    for _ in 0..30 {
        let window = unsafe { FindWindowW(PCWSTR(class.as_ptr()), PCWSTR::null()) };
        if window.0 != 0 {
            unsafe {
                let _ = SendMessageW(window, WM_COMMAND, WPARAM(1), LPARAM(0));
            }
            break;
        }
        std::thread::sleep(std::time::Duration::from_millis(100));
    }
    true
}

pub(crate) fn restart_host() {
    let mut state = app().lock().expect("app lock");
    if let Some(mut host) = state.host.take() {
        host.stop();
    }
    let options = wallpaper::HostOptions {
        config: state.config.engine(),
        log_path: Some(state.config.state_dir.join("host.log")),
    };
    state.host = Some(HostHandle::spawn(options));
}

fn init_logs() {
    let directory = config::app_dir().join("logs");
    let _ = std::fs::create_dir_all(&directory);
    let writer = tracing_appender::rolling::never(&directory, "airplay.log");
    // Звук объясняет себя без отдельного запуска: конфиг декодера, первый
    // кадр, сводка пакетов и декодера раз в секунду идут на уровне info.
    // `APPLE_LOG` остаётся для более подробного разбора.
    let filter = std::env::var("APPLE_LOG").unwrap_or_else(|_| "info".to_string());
    let _ = tracing_subscriber::fmt()
        .with_writer(writer)
        .with_ansi(false)
        .with_env_filter(tracing_subscriber::EnvFilter::new(filter))
        .try_init();
}

fn airplay_config(config: &Config) -> AirplayConfig {
    AirplayConfig {
        enabled: config.airplay_enabled,
        name: config.airplay_name.clone(),
        port: config.airplay_port,
        audio_device: config.airplay_audio.clone(),
        state_dir: config.state_dir.join("airplay"),
    }
}

fn helper_path(file: &str, variable: &str) -> PathBuf {
    if let Ok(path) = std::env::var(variable) {
        return PathBuf::from(path);
    }
    let exe_dir = std::env::current_exe()
        .ok()
        .and_then(|path| path.parent().map(PathBuf::from))
        .unwrap_or_default();
    let candidates = [
        exe_dir.join(file),
        exe_dir.join("airplay").join(file),
        PathBuf::from(env!("CARGO_MANIFEST_DIR"))
            .join("..")
            .join("airplay")
            .join("bin")
            .join(file),
        config::default_dir().join("bin").join(file),
    ];
    candidates
        .into_iter()
        .find(|candidate| candidate.is_file())
        .unwrap_or_else(|| exe_dir.join(file))
}

pub(crate) fn restart_airplay() {
    let mut state = app().lock().expect("app lock");
    if let Some(mut airplay) = state.airplay.take() {
        airplay.stop();
    }
    state.airplay_error = None;
    if !state.config.airplay_enabled {
        return;
    }
    let config = airplay_config(&state.config);
    let player = helper_path("dexp-gst-player.exe", "APPLE_AIRPLAY_PLAYER");
    let viewer = helper_path("video-viewer.exe", "APPLE_AIRPLAY_VIDEO_VIEWER");
    let photo = helper_path("photo-viewer.exe", "APPLE_AIRPLAY_PHOTO_VIEWER");
    match AirplayHandle::start(&config, player, viewer, photo) {
        Ok(airplay) => state.airplay = Some(airplay),
        Err(error) => {
            tracing::error!(%error, "AirPlay did not start");
            state.airplay_error = Some(error);
        }
    }
}

fn airplay_line(state: &App) -> String {
    if let Some(error) = &state.airplay_error {
        return format!("AirPlay: ошибка — {error}");
    }
    if let Some(airplay) = &state.airplay {
        return format!("AirPlay DEXP · порт {}", airplay.port());
    }
    if state.config.airplay_enabled {
        "AirPlay: запуск…".to_string()
    } else {
        "AirPlay: выключен".to_string()
    }
}

fn self_test(config: &Config) -> i32 {
    let airplay = airplay_config(config);
    let player = helper_path("dexp-gst-player.exe", "APPLE_AIRPLAY_PLAYER");
    let viewer = helper_path("video-viewer.exe", "APPLE_AIRPLAY_VIDEO_VIEWER");
    let photo = helper_path("photo-viewer.exe", "APPLE_AIRPLAY_PHOTO_VIEWER");
    match receiver_self_test(&airplay, player, viewer, photo) {
        Ok(report) => {
            report_self_test(&report);
            0
        }
        Err(error) => {
            report_self_test(&format!("AIRPLAY SELF-TEST failed: {error}"));
            1
        }
    }
}

/// The release build has no console, so the self-test leaves its report beside
/// the logs; a debug run also writes it to the terminal.
/// Plays a short tone on the configured output and writes the report beside
/// the logs, so sound can be checked without an iPhone.
fn audio_probe(config: &Config) -> i32 {
    let text = match apple_airplay::audio_out::probe(&config.airplay_audio) {
        Ok(report) => report,
        Err(error) => format!("AUDIO PROBE failed: {error}"),
    };
    tracing::info!("{text}");
    report_file("audio-probe.log", &text);
    #[cfg(debug_assertions)]
    println!("{text}");
    if text.starts_with("AUDIO PROBE ok") {
        0
    } else {
        1
    }
}

fn report_self_test(text: &str) {
    report_file("self-test.log", text);
    #[cfg(debug_assertions)]
    println!("{text}");
}

/// Writes a one-shot report beside the logs; the release build has no console.
fn report_file(name: &str, text: &str) {
    let directory = config::app_dir().join("logs");
    let _ = std::fs::create_dir_all(&directory);
    let _ = std::fs::write(directory.join(name), format!("{text}\n"));
}

/// Forwards one transport action written by the music player in the shared
/// surface. The file is removed before it is sent, so a repeated click is a new
/// action rather than the same one replayed.
fn forward_music_command() {
    let path = config::app_dir().join("overlay").join("music-command.ini");
    let Ok(text) = std::fs::read_to_string(&path) else {
        return;
    };
    let _ = std::fs::remove_file(&path);
    let action = text.trim();
    if action.is_empty() {
        return;
    }
    let state = app().lock().expect("app lock");
    let Some(airplay) = &state.airplay else {
        return;
    };
    match airplay.send_music(action) {
        true => tracing::info!(action, "music command forwarded"),
        false => tracing::debug!(action, "music command ignored: no sender"),
    }
}

fn toggle_pause() {
    let state = app().lock().expect("app lock");
    if let Some(host) = &state.host {
        host.control(ControlCommand::Toggle);
    }
}

fn enter_saver() {
    let state = app().lock().expect("app lock");
    if let Some(host) = &state.host {
        host.control(ControlCommand::Enter);
    }
}

fn quit() {
    remove_icon(app().lock().expect("app lock").tray);
    if let Some(mut host) = app().lock().expect("app lock").host.take() {
        host.stop();
    }
    if let Some(mut airplay) = app().lock().expect("app lock").airplay.take() {
        airplay.stop();
    }
    let tray = app().lock().expect("app lock").tray;
    unsafe {
        let _ = DestroyWindow(tray);
    }
}

fn set_status(text: String) {
    let mut state = app().lock().expect("app lock");
    state.status = text;
    if state.settings.0 != 0 {
        let settings = state.settings;
        drop(state);
        settings::refresh_status(settings);
    }
}

fn status_line(host: &HostHandle) -> String {
    if let Some(error) = host.error() {
        return format!("Ошибка ядра: {error}");
    }
    match host.status() {
        None => "Запуск ядра…".to_string(),
        Some(status) => {
            let phase = if status.saver_active {
                "заставка"
            } else if status.playing {
                "живые обои"
            } else {
                "пауза"
            };
            let mode = match status.mode {
                Mode::Static => "кадр",
                Mode::Live => "видео",
                Mode::Saver => "заставка",
            };
            let mut line = format!(
                "{phase} · {mode} · {:.1} c · мониторов {}",
                status.position_ms / 1000.0,
                status.monitors
            );
            if !status.current_item.is_empty() {
                line.push_str(" · ");
                line.push_str(&status.current_item);
            } else if !status.day_mode && status.catalog_kind.is_empty() {
                line.push_str(" · не настроено: укажите видео или каталог в настройках");
            }
            if !status.last_error.is_empty() {
                line.push_str(" · ");
                line.push_str(&status.last_error);
            }
            line
        }
    }
}

fn update_tooltip() {
    let (tray, text) = {
        let state = app().lock().expect("app lock");
        let wall = match &state.host {
            Some(host) => status_line(host),
            None => "Обои: не запущены".to_string(),
        };
        (state.tray, format!("{wall} · {}", airplay_line(&state)))
    };
    set_status(text.clone());
    let mut icon = NOTIFYICONDATAW {
        cbSize: std::mem::size_of::<NOTIFYICONDATAW>() as u32,
        hWnd: tray,
        uID: 1,
        uFlags: NIF_TIP,
        ..Default::default()
    };
    copy_tip(&mut icon, &text);
    unsafe {
        let _ = Shell_NotifyIconW(NIM_MODIFY, &icon);
    }
}

fn copy_tip(icon: &mut NOTIFYICONDATAW, text: &str) {
    for (slot, value) in icon.szTip.iter_mut().zip(text.encode_utf16()) {
        *slot = value;
    }
}

fn add_icon(tray: HWND) {
    let light = icon::taskbar_uses_light_theme();
    let handle = icon::apple_icon(light);
    let mut data = NOTIFYICONDATAW {
        cbSize: std::mem::size_of::<NOTIFYICONDATAW>() as u32,
        hWnd: tray,
        uID: 1,
        uFlags: NIF_MESSAGE | NIF_ICON | NIF_TIP,
        uCallbackMessage: WM_TRAY,
        hIcon: handle,
        ..Default::default()
    };
    copy_tip(&mut data, "Apple Ecosystem");
    unsafe {
        let _ = Shell_NotifyIconW(NIM_ADD, &data);
    }
    TRAY_LIGHT.store(light as u32, Ordering::Relaxed);
    keep_icon(handle);
}

/// Redraws the glyph when the taskbar switches between its light and dark
/// themes; the notification area keeps drawing the handle it was given, so the
/// shell is told about the new one.
fn sync_icon(tray: HWND) {
    let light = icon::taskbar_uses_light_theme();
    if TRAY_LIGHT.swap(light as u32, Ordering::Relaxed) == light as u32 {
        return;
    }
    let handle = icon::apple_icon(light);
    let data = NOTIFYICONDATAW {
        cbSize: std::mem::size_of::<NOTIFYICONDATAW>() as u32,
        hWnd: tray,
        uID: 1,
        uFlags: NIF_ICON,
        hIcon: handle,
        ..Default::default()
    };
    unsafe {
        let _ = Shell_NotifyIconW(NIM_MODIFY, &data);
    }
    keep_icon(handle);
}

fn keep_icon(handle: HICON) {
    let previous = TRAY_ICON.swap(handle.0, Ordering::Relaxed);
    if previous != 0 {
        icon::release(HICON(previous));
    }
}

fn remove_icon(tray: HWND) {
    let data = NOTIFYICONDATAW {
        cbSize: std::mem::size_of::<NOTIFYICONDATAW>() as u32,
        hWnd: tray,
        uID: 1,
        ..Default::default()
    };
    unsafe {
        let _ = Shell_NotifyIconW(NIM_DELETE, &data);
    }
    keep_icon(HICON(0));
}

fn show_menu(tray: HWND) {
    let Ok(menu) = (unsafe { CreatePopupMenu() }) else {
        return;
    };
    let airplay = {
        let state = app().lock().expect("app lock");
        airplay_line(&state)
    };
    let airplay_text = wide(&airplay);
    unsafe {
        let _ = AppendMenuW(menu, MF_STRING | MF_GRAYED, 10, PCWSTR(airplay_text.as_ptr()));
        let _ = AppendMenuW(menu, MF_STRING, 1, w!("Настройки…"));
        let _ = AppendMenuW(menu, MF_STRING, 6, w!("Перезапустить AirPlay"));
        let _ = AppendMenuW(menu, MF_STRING, 4, w!("Перезапустить обои"));
        let _ = AppendMenuW(menu, MF_STRING, 2, w!("Обои: пауза / продолжить"));
        let _ = AppendMenuW(menu, MF_STRING, 3, w!("Обои: заставка"));
        let _ = AppendMenuW(menu, MF_STRING, 5, w!("Выход"));
    }
    let mut point = POINT::default();
    unsafe {
        let _ = GetCursorPos(&mut point);
        let _ = SetForegroundWindow(tray);
        let _ = TrackPopupMenu(
            menu,
            TPM_RIGHTBUTTON | TPM_BOTTOMALIGN,
            point.x,
            point.y,
            0,
            tray,
            None,
        );
        let _ = PostMessageW(tray, 0, WPARAM(0), LPARAM(0));
        let _ = DestroyMenu(menu);
    }
}

unsafe extern "system" fn tray_proc(
    hwnd: HWND,
    message: u32,
    wparam: WPARAM,
    lparam: LPARAM,
) -> LRESULT {
    if message == TASKBAR_CREATED.load(Ordering::Relaxed) && message != 0 {
        // Explorer restarted: its notification area is new and empty.
        add_icon(hwnd);
        return LRESULT(0);
    }
    match message {
        WM_TRAY => {
            let event = (lparam.0 & 0xFFFF) as usize;
            if event == WM_RBUTTONUP || event == WM_LBUTTONUP {
                show_menu(hwnd);
            } else if event == WM_LBUTTONDBLCLK {
                settings::show();
            }
            LRESULT(0)
        }
        WM_COMMAND => {
            match (wparam.0 & 0xFFFF) as usize {
                1 => settings::show(),
                2 => toggle_pause(),
                3 => enter_saver(),
                4 => restart_host(),
                5 => quit(),
                6 => restart_airplay(),
                _ => {}
            }
            LRESULT(0)
        }
        WM_TIMER => {
            if wparam.0 == 2 {
                forward_music_command();
            } else {
                update_tooltip();
                sync_icon(hwnd);
            }
            LRESULT(0)
        }
        WM_SETTINGCHANGE => {
            sync_icon(hwnd);
            LRESULT(0)
        }
        WM_CLOSE => {
            unsafe {
                let _ = DestroyWindow(hwnd);
            }
            LRESULT(0)
        }
        WM_DESTROY => {
            unsafe { PostQuitMessage(0) };
            LRESULT(0)
        }
        _ => DefWindowProcW(hwnd, message, wparam, lparam),
    }
}

pub fn config_snapshot() -> (Config, PathBuf) {
    let state = app().lock().expect("app lock");
    (state.config.clone(), state.config_path.clone())
}

pub fn apply_config(config: Config, path: PathBuf) {
    {
        let mut state = app().lock().expect("app lock");
        state.config = config.clone();
        state.config_path = path.clone();
    }
    if let Err(error) = config.save(&path) {
        set_status(format!("Не удалось сохранить настройки: {error}"));
        return;
    }
    restart_airplay();
    restart_host();
    let settings = app().lock().expect("app lock").settings;
    settings::refresh_status(settings);
}

pub fn current_status() -> String {
    let state = app().lock().expect("app lock");
    let wall = match &state.host {
        Some(host) => status_line(host),
        None => "Обои: не запущены".to_string(),
    };
    format!("{wall} · {}", airplay_line(&state))
}
