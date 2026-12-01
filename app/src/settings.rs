//! The settings window: a handful of paths and timings, applied to the host.
//!
//! The composition is provisional; it is not the final settings design.

use wallpaper_core::control::ControlCommand;

use windows::core::{w, PCWSTR};
use windows::Win32::Foundation::{HINSTANCE, HWND, LPARAM, LRESULT, WPARAM};
use windows::Win32::System::LibraryLoader::GetModuleHandleW;
use windows::Win32::UI::WindowsAndMessaging::{
    CreateWindowExW, DefWindowProcW, DestroyWindow, FindWindowW, GetWindowTextLengthW,
    GetWindowTextW, IsWindow, RegisterClassW, SetForegroundWindow, SetTimer, SetWindowTextW,
    ShowWindow, HMENU, SW_SHOW, WNDCLASSW, WS_BORDER, WS_CHILD, WS_CLIPCHILDREN,
    WS_OVERLAPPEDWINDOW, WS_VISIBLE,
};

use crate::config::Config;
use crate::{app, apply_config, config_snapshot, current_status};

const CLASS: &str = "WallpaperSettings";
const WM_CREATE: u32 = 0x0001;
const WM_COMMAND: u32 = 0x0111;
const WM_CLOSE: u32 = 0x0010;
const WM_DESTROY: u32 = 0x0002;
const WM_TIMER: u32 = 0x0113;

const ID_ITEM: usize = 1001;
const ID_SAVER: usize = 1002;
const ID_DAY: usize = 1003;
const ID_CATALOG: usize = 1004;
const ID_IDLE: usize = 1005;
const ID_CACHE: usize = 1006;
const ID_MODE: usize = 1007;
const ID_AIRPLAY_ENABLED: usize = 1008;
const ID_AIRPLAY_PORT: usize = 1009;
const ID_AIRPLAY_AUDIO: usize = 1010;
const ID_STATUS: usize = 1100;

const ID_APPLY: usize = 2001;
const ID_PAUSE: usize = 2002;
const ID_SAVER_NOW: usize = 2003;
const ID_RESTART: usize = 2004;
const ID_CLOSE: usize = 2005;

fn wide(text: &str) -> Vec<u16> {
    text.encode_utf16().chain(std::iter::once(0)).collect()
}

fn text_of(hwnd: HWND) -> String {
    let length = unsafe { GetWindowTextLengthW(hwnd) }.max(0) as usize;
    let mut buffer = vec![0u16; length + 1];
    let written = unsafe { GetWindowTextW(hwnd, &mut buffer) }.max(0) as usize;
    String::from_utf16_lossy(&buffer[..written])
}

fn set_text(hwnd: HWND, text: &str) {
    let value = wide(text);
    unsafe {
        let _ = SetWindowTextW(hwnd, PCWSTR(value.as_ptr()));
    }
}

pub fn show() {
    let existing = unsafe { FindWindowW(w!("WallpaperSettings"), PCWSTR::null()) };
    if existing.0 != 0 {
        unsafe {
            let _ = ShowWindow(existing, SW_SHOW);
            let _ = SetForegroundWindow(existing);
        }
        return;
    }

    let module = unsafe { GetModuleHandleW(PCWSTR::null()) }.expect("module handle");
    let instance = HINSTANCE(module.0);
    let class_name = wide(CLASS);
    let window_class = WNDCLASSW {
        lpfnWndProc: Some(settings_proc),
        hInstance: instance,
        lpszClassName: PCWSTR(class_name.as_ptr()),
        ..Default::default()
    };
    let _ = unsafe { RegisterClassW(&window_class) };

    let title = wide("Apple Ecosystem — настройки");
    let hwnd = unsafe {
        CreateWindowExW(
            Default::default(),
            PCWSTR(class_name.as_ptr()),
            PCWSTR(title.as_ptr()),
            WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_CLIPCHILDREN,
            220,
            160,
            680,
            560,
            HWND(0),
            HMENU(0),
            instance,
            None,
        )
    };
    if hwnd.0 == 0 {
        return;
    }
    app().lock().expect("app lock").settings = hwnd;
    unsafe {
        let _ = ShowWindow(hwnd, SW_SHOW);
        let _ = SetForegroundWindow(hwnd);
    }
}

pub fn refresh_status(hwnd: HWND) {
    if hwnd.0 == 0 || unsafe { !IsWindow(hwnd) }.as_bool() {
        return;
    }
    let status = current_status();
    let target =
        unsafe { windows::Win32::UI::WindowsAndMessaging::GetDlgItem(hwnd, ID_STATUS as i32) };
    // Rewriting an unchanged label repaints it every second for nothing.
    if target.0 != 0 && text_of(target) != status {
        set_text(target, &status);
    }
}

unsafe extern "system" fn settings_proc(
    hwnd: HWND,
    message: u32,
    wparam: WPARAM,
    lparam: LPARAM,
) -> LRESULT {
    match message {
        WM_CREATE => {
            create_controls(hwnd);
            unsafe {
                let _ = SetTimer(hwnd, 1, 1000, None);
            }
            refresh_status(hwnd);
            LRESULT(0)
        }
        WM_TIMER => {
            refresh_status(hwnd);
            LRESULT(0)
        }
        WM_COMMAND => {
            match (wparam.0 & 0xFFFF) as usize {
                ID_APPLY => apply(hwnd),
                ID_PAUSE => {
                    if let Some(host) = &app().lock().expect("app lock").host {
                        host.control(ControlCommand::Toggle);
                    }
                }
                ID_SAVER_NOW => {
                    if let Some(host) = &app().lock().expect("app lock").host {
                        host.control(ControlCommand::Enter);
                    }
                }
                ID_RESTART => crate::restart_host(),
                ID_CLOSE => {
                    let _ = DestroyWindow(hwnd);
                }
                _ => {}
            }
            LRESULT(0)
        }
        WM_CLOSE => {
            unsafe {
                let _ = DestroyWindow(hwnd);
            }
            LRESULT(0)
        }
        WM_DESTROY => {
            app().lock().expect("app lock").settings = HWND(0);
            LRESULT(0)
        }
        _ => DefWindowProcW(hwnd, message, wparam, lparam),
    }
}

fn create_controls(hwnd: HWND) {
    let (config, _) = config_snapshot();
    let rows: [(&str, usize, String); 10] = [
        ("Видео/кадр обоев", ID_ITEM, config.item.clone()),
        ("Элемент заставки", ID_SAVER, config.saver_item.clone()),
        ("Манифест суток", ID_DAY, config.day_manifest.clone()),
        ("Каталог", ID_CATALOG, config.catalog.clone()),
        (
            "Простой до заставки, с",
            ID_IDLE,
            format!("{}", config.idle_seconds),
        ),
        ("Кэш, МБ", ID_CACHE, format!("{}", config.cache_limit_mb)),
        ("Режим (live/static/saver)", ID_MODE, config.mode.clone()),
        (
            "AirPlay (1 — вкл)",
            ID_AIRPLAY_ENABLED,
            format!("{}", config.airplay_enabled as i32),
        ),
        (
            "AirPlay: порт",
            ID_AIRPLAY_PORT,
            format!("{}", config.airplay_port),
        ),
        ("AirPlay: WASAPI-устройство", ID_AIRPLAY_AUDIO, config.airplay_audio.clone()),
    ];
    for (index, (label, id, value)) in rows.iter().enumerate() {
        let y = 16 + index as i32 * 36;
        label_control(hwnd, label, 16, y + 4, 180, 22);
        edit_control(hwnd, *id, value, 200, y, 440, 24);
    }

    let buttons: [(&str, usize, i32, i32); 5] = [
        ("Применить", ID_APPLY, 16, 110),
        ("Пауза", ID_PAUSE, 134, 90),
        ("Заставка", ID_SAVER_NOW, 232, 100),
        ("Перезапустить", ID_RESTART, 340, 140),
        ("Закрыть", ID_CLOSE, 488, 90),
    ];
    for (label, id, x, width) in buttons {
        button_control(hwnd, label, id, x, 396, width, 30);
    }

    let hint = "Профиль AirPlay (DEXP, OLED55C4RLA.DRUQLJP, PIN 1111) зашит: это проверенная связка. Порт и звуковое устройство можно менять.";
    label_control(hwnd, hint, 16, 434, 630, 34);
    status_control(hwnd, ID_STATUS, 16, 472, 630, 60);
}

fn label_control(parent: HWND, text: &str, x: i32, y: i32, width: i32, height: i32) {
    let class = wide("STATIC");
    let value = wide(text);
    unsafe {
        CreateWindowExW(
            Default::default(),
            PCWSTR(class.as_ptr()),
            PCWSTR(value.as_ptr()),
            WS_CHILD | WS_VISIBLE,
            x,
            y,
            width,
            height,
            parent,
            HMENU(0),
            HINSTANCE(0),
            None,
        );
    }
}

fn status_control(parent: HWND, id: usize, x: i32, y: i32, width: i32, height: i32) {
    let class = wide("STATIC");
    unsafe {
        CreateWindowExW(
            Default::default(),
            PCWSTR(class.as_ptr()),
            PCWSTR(wide("").as_ptr()),
            WS_CHILD | WS_VISIBLE,
            x,
            y,
            width,
            height,
            parent,
            HMENU(id as isize),
            HINSTANCE(0),
            None,
        );
    }
}

fn edit_control(parent: HWND, id: usize, text: &str, x: i32, y: i32, width: i32, height: i32) {
    let class = wide("EDIT");
    let value = wide(text);
    unsafe {
        CreateWindowExW(
            Default::default(),
            PCWSTR(class.as_ptr()),
            PCWSTR(value.as_ptr()),
            WS_CHILD | WS_VISIBLE | WS_BORDER,
            x,
            y,
            width,
            height,
            parent,
            HMENU(id as isize),
            HINSTANCE(0),
            None,
        );
    }
}

fn button_control(parent: HWND, text: &str, id: usize, x: i32, y: i32, width: i32, height: i32) {
    let class = wide("BUTTON");
    let value = wide(text);
    unsafe {
        CreateWindowExW(
            Default::default(),
            PCWSTR(class.as_ptr()),
            PCWSTR(value.as_ptr()),
            WS_CHILD | WS_VISIBLE,
            x,
            y,
            width,
            height,
            parent,
            HMENU(id as isize),
            HINSTANCE(0),
            None,
        );
    }
}

fn apply(hwnd: HWND) {
    let (current, path) = config_snapshot();
    let mode = {
        let value = text_of(id(hwnd, ID_MODE)).to_lowercase();
        match value.as_str() {
            "static" | "saver" | "live" => value,
            _ => "live".to_string(),
        }
    };
    let config = Config {
        item: text_of(id(hwnd, ID_ITEM)),
        saver_item: text_of(id(hwnd, ID_SAVER)),
        mode,
        idle_seconds: text_of(id(hwnd, ID_IDLE))
            .parse()
            .unwrap_or(current.idle_seconds),
        catalog: text_of(id(hwnd, ID_CATALOG)),
        day_manifest: text_of(id(hwnd, ID_DAY)),
        state_dir: current.state_dir.clone(),
        cache_dir: current.cache_dir.clone(),
        cache_limit_mb: text_of(id(hwnd, ID_CACHE))
            .parse()
            .unwrap_or(current.cache_limit_mb),
        prefetch: current.prefetch,
        primary_only: current.primary_only,
        offline: current.offline,
        airplay_enabled: matches!(
            text_of(id(hwnd, ID_AIRPLAY_ENABLED)).trim(),
            "1" | "true" | "on" | "да"
        ),
        airplay_port: text_of(id(hwnd, ID_AIRPLAY_PORT))
            .trim()
            .parse()
            .unwrap_or(current.airplay_port),
        airplay_audio: {
            let value = text_of(id(hwnd, ID_AIRPLAY_AUDIO)).trim().to_string();
            if value.is_empty() {
                "default".to_string()
            } else {
                value
            }
        },
    };
    apply_config(config, path);
}

fn id(parent: HWND, control: usize) -> HWND {
    unsafe { windows::Win32::UI::WindowsAndMessaging::GetDlgItem(parent, control as i32) }
}
