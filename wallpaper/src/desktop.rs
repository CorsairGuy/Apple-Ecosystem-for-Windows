//! Desktop plumbing: monitors, the wallpaper layer, surface windows, input
//! and the local clock.
//!
//! The layer rules are the ones measured on Windows 11 24H2+: after
//! `SendMessageTimeout(Progman, 0x052C, 0xD, 0x1)` the wallpaper `WorkerW`
//! lives *inside* `Progman`, below the layered `SHELLDLL_DefView` that draws
//! the icons; older builds use a sibling `WorkerW`.

use std::ffi::c_void;
use std::mem::size_of;

use windows::core::{w, PCWSTR};
use windows::Win32::Foundation::{BOOL, HINSTANCE, HWND, LPARAM, RECT, SYSTEMTIME, TRUE, WPARAM};
use windows::Win32::Graphics::Dwm::{DwmFlush, DwmGetWindowAttribute, DWMWA_CLOAKED};
use windows::Win32::Graphics::Gdi::{
    EnumDisplayMonitors, GetMonitorInfoW, HDC, HMONITOR, MONITORINFO,
};
use windows::Win32::System::SystemInformation::{GetLocalTime, GetSystemTime, GetTickCount};
use windows::Win32::UI::Input::KeyboardAndMouse::{GetLastInputInfo, LASTINPUTINFO};
use windows::Win32::UI::WindowsAndMessaging::{
    CreateWindowExW, FindWindowExW, FindWindowW, GetClassNameW, GetForegroundWindow,
    GetParent, GetWindowTextW,
    GetWindow, GetWindowLongPtrW, GetWindowRect, IsWindow, IsWindowVisible, RegisterClassW,
    SendMessageTimeoutW,
    SetParent, SetWindowLongPtrW, SetWindowPos, ShowWindow, GWL_STYLE, GW_CHILD, GW_HWNDFIRST,
    GW_HWNDNEXT, HCURSOR, HMENU, HWND_TOP, HWND_TOPMOST, SMTO_NORMAL, SWP_NOACTIVATE,
    SWP_SHOWWINDOW, SW_HIDE, SW_SHOWNOACTIVATE, WNDCLASSW, WS_CHILD,
    WS_EX_NOACTIVATE, WS_EX_TOOLWINDOW, WS_POPUP,
};

use wallpaper_core::dynamic::daycycle::LocalDate;
use wallpaper_core::monitor::MonitorRect;

extern "C" {
    fn presentation_active(saver: isize) -> i32;
    fn presentation_saver_state(saver: isize, active: i32);
}

pub fn wide(text: &str) -> Vec<u16> {
    text.encode_utf16().chain(std::iter::once(0)).collect()
}

pub fn register_class(
    instance: HINSTANCE,
    name: &str,
    proc: windows::Win32::UI::WindowsAndMessaging::WNDPROC,
) -> Result<(), String> {
    let class_name = wide(name);
    let window = WNDCLASSW {
        lpfnWndProc: proc,
        hInstance: instance,
        lpszClassName: PCWSTR(class_name.as_ptr()),
        ..Default::default()
    };
    // A restarted host registers the same classes in the same process, so a
    // zero atom is not an error here; a genuinely bad class fails when the
    // first window is created.
    let _ = unsafe { RegisterClassW(&window) };
    Ok(())
}

pub fn create_surface(instance: HINSTANCE, class: &str, rect: MonitorRect) -> HWND {
    let class_name = wide(class);
    let title = wide("Wallpaper surface");
    unsafe {
        CreateWindowExW(
            WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
            PCWSTR(class_name.as_ptr()),
            PCWSTR(title.as_ptr()),
            WS_POPUP,
            rect.x,
            rect.y,
            rect.w,
            rect.h,
            HWND(0),
            HMENU(0),
            instance,
            None,
        )
    }
}

/// Creates the separate fullscreen saver surface. It is never reparented:
/// the wallpaper window stays in the wallpaper layer for its whole life, and
/// this one is created once, hidden, and only shown or hidden afterwards.
pub fn create_saver_window(instance: HINSTANCE, class: &str, rect: MonitorRect) -> HWND {
    let class_name = wide(class);
    let title = wide("Saver surface");
    unsafe {
        CreateWindowExW(
            WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
            PCWSTR(class_name.as_ptr()),
            PCWSTR(title.as_ptr()),
            WS_POPUP,
            rect.x,
            rect.y,
            rect.w,
            rect.h,
            HWND(0),
            HMENU(0),
            instance,
            None,
        )
    }
}

/// Shows or hides the saver surface without activating it. Returns whether the
/// window is on screen afterwards, so the caller can wait for the already
/// presented frame to be composed before motion resumes.
pub fn show_saver(hwnd: HWND, rect: MonitorRect, show: bool) -> bool {
    if hwnd.0 == 0 {
        return false;
    }
    unsafe {
        presentation_saver_state(hwnd.0, i32::from(show));
        if show {
            return SetWindowPos(
                hwnd,
                HWND_TOPMOST,
                rect.x,
                rect.y,
                rect.w,
                rect.h,
                SWP_NOACTIVATE | SWP_SHOWWINDOW,
            )
            .is_ok();
        } else if presentation_active(hwnd.0) == 0 && IsWindowVisible(hwnd).as_bool() {
            let _ = ShowWindow(hwnd, SW_HIDE);
        }
    }
    true
}

/// Waits for the next composed frame. Used after the saver window is shown so
/// motion is only resumed on a picture the screen already holds.
pub fn flush_composition() {
    unsafe {
        let _ = DwmFlush();
    }
}

/// Names the window that owns activation, so an enter/leave cycle can be
/// checked for a focus change rather than described from the code.
pub fn foreground_note() -> String {
    unsafe {
        let window = GetForegroundWindow();
        if window.0 == 0 {
            return "none".to_string();
        }
        let mut class = [0u16; 128];
        let mut title = [0u16; 128];
        let class_len = GetClassNameW(window, &mut class).max(0) as usize;
        let title_len = GetWindowTextW(window, &mut title).max(0) as usize;
        format!(
            "{} \"{}\" (0x{:x})",
            String::from_utf16_lossy(&class[..class_len]),
            String::from_utf16_lossy(&title[..title_len]),
            window.0
        )
    }
}

/// Places the wallpaper surface in the wallpaper layer. This never runs while
/// the saver is up: the saver has its own window.
pub fn place_surface(hwnd: HWND, rect: MonitorRect, worker: HWND, show: bool) {
    if hwnd.0 == 0 {
        return;
    }
    let mut style = unsafe { GetWindowLongPtrW(hwnd, GWL_STYLE) } as u32;
    style &= !WS_POPUP.0;
    style |= WS_CHILD.0;
    unsafe {
        SetWindowLongPtrW(hwnd, GWL_STYLE, style as isize);
    }
    if worker.0 != 0 && unsafe { GetParent(hwnd) } != worker {
        unsafe {
            SetParent(hwnd, worker);
        }
    }
    let flags = SWP_NOACTIVATE
        | if show {
            SWP_SHOWWINDOW
        } else {
            Default::default()
        };
    unsafe {
        let _ = SetWindowPos(hwnd, HWND_TOP, rect.x, rect.y, rect.w, rect.h, flags);
        let visible = IsWindowVisible(hwnd).as_bool();
        if show && !visible {
            let _ = ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        } else if !show && visible {
            let _ = ShowWindow(hwnd, SW_HIDE);
        }
    }
}

fn window_class(hwnd: HWND) -> String {
    let mut buffer = [0u16; 64];
    let length = unsafe { GetClassNameW(hwnd, &mut buffer) };
    String::from_utf16_lossy(&buffer[..length.max(0) as usize])
}

fn window_rect(hwnd: HWND) -> Option<RECT> {
    let mut rect = RECT::default();
    if unsafe { GetWindowRect(hwnd, &mut rect) }.is_ok() {
        Some(rect)
    } else {
        None
    }
}

fn find_progman_worker() -> Option<HWND> {
    let progman = unsafe { FindWindowW(w!("Progman"), PCWSTR::null()) };
    if progman.0 == 0 {
        return None;
    }
    let mut child = unsafe { GetWindow(progman, GW_CHILD) };
    while child.0 != 0 {
        if window_class(child) == "WorkerW" {
            if let Some(rect) = window_rect(child) {
                if rect.right - rect.left >= 320 && rect.bottom - rect.top >= 240 {
                    return Some(child);
                }
            }
        }
        child = unsafe { GetWindow(child, GW_HWNDNEXT) };
    }
    None
}

fn find_sibling_worker() -> Option<HWND> {
    let top = unsafe { GetWindow(HWND(0), GW_HWNDFIRST) };
    let mut shell_parent = HWND(0);
    let mut window = top;
    while window.0 != 0 {
        if unsafe { FindWindowExW(window, HWND(0), w!("SHELLDLL_DefView"), PCWSTR::null()) }.0 != 0
        {
            shell_parent = window;
            break;
        }
        window = unsafe { GetWindow(window, GW_HWNDNEXT) };
    }
    if shell_parent.0 == 0 {
        return None;
    }
    let worker = unsafe { FindWindowExW(HWND(0), shell_parent, w!("WorkerW"), PCWSTR::null()) };
    (worker.0 != 0).then_some(worker)
}

/// `Progman` is the last-resort parent when no `WorkerW` can be created.
pub fn fallback_worker() -> HWND {
    unsafe { FindWindowW(w!("Progman"), PCWSTR::null()) }
}

/// Current wallpaper layer without asking the shell to create it.
pub fn current_worker() -> HWND {
    find_progman_worker()
        .or_else(find_sibling_worker)
        .unwrap_or(HWND(0))
}

/// Asks the shell for a layer, creating one on 24H2+ when needed.
pub fn request_worker() -> (HWND, bool) {
    if let Some(worker) = find_progman_worker() {
        return (worker, false);
    }
    if let Some(progman) = unsafe { FindWindowW(w!("Progman"), PCWSTR::null()) }
        .0
        .ne(&0)
        .then(|| unsafe { FindWindowW(w!("Progman"), PCWSTR::null()) })
    {
        for _ in 0..4 {
            let mut result: usize = 0;
            unsafe {
                SendMessageTimeoutW(
                    progman,
                    0x052C,
                    WPARAM(0xD),
                    LPARAM(0x1),
                    SMTO_NORMAL,
                    2000,
                    Some(&mut result),
                );
            }
            for _ in 0..20 {
                std::thread::sleep(std::time::Duration::from_millis(50));
                if let Some(worker) = find_progman_worker() {
                    return (worker, true);
                }
            }
        }
    }
    if let Some(worker) = find_sibling_worker() {
        return (worker, true);
    }
    (HWND(0), false)
}

pub fn is_alive(hwnd: HWND) -> bool {
    hwnd.0 != 0 && unsafe { IsWindow(hwnd) }.as_bool()
}

pub fn parent_of(hwnd: HWND) -> HWND {
    unsafe { GetParent(hwnd) }
}

/// A maximized window leaves the taskbar visible; a fullscreen app does not.
/// 98% keeps maximized windows from pausing the wallpaper.
pub fn foreground_covers(rect: MonitorRect) -> bool {
    let foreground = unsafe { GetForegroundWindow() };
    if foreground.0 == 0 {
        return false;
    }
    match window_class(foreground).as_str() {
        "Progman" | "WorkerW" | "Shell_TrayWnd" | "WallpaperSurface" => return false,
        _ => {}
    }
    let mut cloaked: u32 = 0;
    let result = unsafe {
        DwmGetWindowAttribute(
            foreground,
            DWMWA_CLOAKED,
            &mut cloaked as *mut u32 as *mut c_void,
            size_of::<u32>() as u32,
        )
    };
    if result.is_ok() && cloaked != 0 {
        return false;
    }
    let Some(window) = window_rect(foreground) else {
        return false;
    };
    let covered_w = window.right - window.left;
    let covered_h = window.bottom - window.top;
    if covered_w * 100 < rect.w * 98 || covered_h * 100 < rect.h * 98 {
        return false;
    }
    window.left <= rect.x + rect.w / 40 && window.top <= rect.y + rect.h / 40
}

pub fn idle_ms() -> u64 {
    let mut info = LASTINPUTINFO {
        cbSize: size_of::<LASTINPUTINFO>() as u32,
        dwTime: 0,
    };
    if unsafe { GetLastInputInfo(&mut info) }.as_bool() {
        unsafe { GetTickCount() }.wrapping_sub(info.dwTime) as u64
    } else {
        0
    }
}

fn system_minutes(time: SYSTEMTIME) -> i32 {
    time.wHour as i32 * 60 + time.wMinute as i32
}

/// Local date, UTC offset and minutes since midnight.
pub fn local_clock() -> (LocalDate, f64) {
    let (local, utc): (SYSTEMTIME, SYSTEMTIME) = unsafe { (GetLocalTime(), GetSystemTime()) };
    let mut offset = system_minutes(local) - system_minutes(utc);
    if local.wDay != utc.wDay && local.wYear == utc.wYear {
        if offset > 0 {
            offset -= 1440;
        } else {
            offset += 1440;
        }
    }
    let minutes = local.wHour as f64 * 60.0 + local.wMinute as f64 + local.wSecond as f64 / 60.0;
    (
        LocalDate {
            year: local.wYear as i32,
            month: local.wMonth as u32,
            day: local.wDay as u32,
            utc_offset_minutes: offset,
        },
        minutes,
    )
}

struct MonitorSink {
    list: Vec<MonitorRect>,
    primary_only: bool,
}

unsafe extern "system" fn monitor_callback(
    monitor: HMONITOR,
    _dc: HDC,
    _rect: *mut RECT,
    data: LPARAM,
) -> BOOL {
    let sink = &mut *(data.0 as *mut MonitorSink);
    let mut info = MONITORINFO {
        cbSize: size_of::<MONITORINFO>() as u32,
        ..Default::default()
    };
    if GetMonitorInfoW(monitor, &mut info).as_bool() {
        let primary = info.dwFlags & 1 != 0;
        if !sink.primary_only || primary {
            sink.list.push(MonitorRect {
                x: info.rcMonitor.left,
                y: info.rcMonitor.top,
                w: info.rcMonitor.right - info.rcMonitor.left,
                h: info.rcMonitor.bottom - info.rcMonitor.top,
                primary,
            });
        }
    }
    TRUE
}

pub fn enumerate_monitors(primary_only: bool) -> Vec<MonitorRect> {
    let mut sink = MonitorSink {
        list: Vec::new(),
        primary_only,
    };
    unsafe {
        EnumDisplayMonitors(
            HDC(0),
            None,
            Some(monitor_callback),
            LPARAM(&mut sink as *mut MonitorSink as isize),
        );
    }
    sink.list
}

/// Hides the pointer for the saver surface only. `ShowCursor` keeps one
/// counter for the whole thread, and this thread owns the desktop wallpaper
/// windows: a negative counter stays behind after the saver leaves and takes
/// the desktop pointer with it. The surface handles `WM_SETCURSOR` instead.
pub fn hide_cursor_on(hwnd: HWND, hide: bool) {
    if hwnd.0 == 0 {
        return;
    }
    unsafe {
        if hide {
            windows::Win32::UI::WindowsAndMessaging::SetCursor(HCURSOR(0));
        } else {
            let arrow = windows::Win32::UI::WindowsAndMessaging::LoadCursorW(
                HINSTANCE(0),
                windows::Win32::UI::WindowsAndMessaging::IDC_ARROW,
            )
            .unwrap_or_default();
            windows::Win32::UI::WindowsAndMessaging::SetCursor(arrow);
        }
    }
}

/// Puts the saver back at the top of the topmost band without touching its
/// position, size, visibility or focus state.

pub fn destroy(hwnd: HWND) {
    if hwnd.0 != 0 {
        unsafe {
            let _ = windows::Win32::UI::WindowsAndMessaging::DestroyWindow(hwnd);
        }
    }
}
