//! The settings window, laid out like a macOS System Settings pane: a sidebar
//! with sections, rounded cards of rows, switches and an accent button. Every
//! widget is drawn here with GDI; only text fields are child windows, placed
//! inside the drawn field boxes.

use std::sync::{Mutex, OnceLock};

use wallpaper_core::control::ControlCommand;

use windows::core::{w, PCWSTR};
use windows::Win32::Foundation::{COLORREF, HINSTANCE, HWND, LPARAM, LRESULT, POINT, RECT, WPARAM};
use windows::Win32::Graphics::Gdi::{
    BeginPaint, BitBlt, CreateCompatibleBitmap, CreateCompatibleDC, CreateFontW, CreatePen,
    CreateSolidBrush, DeleteDC, DeleteObject, DrawTextW, EndPaint, FillRect, InvalidateRect,
    RoundRect, SelectObject, SetBkMode, SetTextColor, CLEARTYPE_QUALITY, DEFAULT_CHARSET,
    DRAW_TEXT_FORMAT, PS_SOLID, DT_CENTER, DT_END_ELLIPSIS, DT_LEFT, DT_NOPREFIX, DT_SINGLELINE, DT_VCENTER,
    DT_WORDBREAK, FF_DONTCARE, FW_BOLD, FW_NORMAL, HDC, HGDIOBJ, PAINTSTRUCT, SRCCOPY, TRANSPARENT,
};
use windows::Win32::Graphics::Gdi::ScreenToClient;
use windows::Win32::System::LibraryLoader::GetModuleHandleW;
use windows::Win32::UI::WindowsAndMessaging::{
    BringWindowToTop, CreateWindowExW, DefWindowProcW, DestroyWindow, FindWindowW, GetClientRect,
    GetCursorPos, GetWindowTextLengthW, GetWindowTextW, IsWindow, LoadCursorW, RegisterClassW,
    SendMessageW, SetCursor, SetForegroundWindow, SetTimer, ShowWindow, HMENU, ICON_BIG, ICON_SMALL,
    IDC_ARROW, IDC_HAND, SW_SHOW, WINDOW_STYLE, WNDCLASSW, WS_CHILD, WS_CLIPCHILDREN,
    WS_OVERLAPPEDWINDOW, WS_VISIBLE,
};

use crate::config::Config;
use crate::icon;
use crate::{app, apply_config, config_snapshot, current_status};

const CLASS: &str = "WallpaperSettings";
const WM_CREATE: u32 = 0x0001;
const WM_COMMAND: u32 = 0x0111;
const WM_CLOSE: u32 = 0x0010;
const WM_DESTROY: u32 = 0x0002;
const WM_PAINT: u32 = 0x000F;
const WM_SIZE: u32 = 0x0005;
const WM_TIMER: u32 = 0x0113;
const WM_LBUTTONUP: u32 = 0x0202;
const WM_LBUTTONDOWN: u32 = 0x0201;
const WM_SETCURSOR: u32 = 0x0020;
const WM_SETICON: u32 = 0x0080;
const WM_CTLCOLOREDIT: u32 = 0x0133;

/// The window and taskbar glyph is one and the same HICON, kept for the life of
/// the process so the class and the title bar keep drawing it.
static WINDOW_ICON: std::sync::atomic::AtomicIsize = std::sync::atomic::AtomicIsize::new(0);

const ID_NAME: usize = 1001;
const ID_PORT: usize = 1002;
const ID_AUDIO: usize = 1003;
const ID_ITEM: usize = 1004;
const ID_CATALOG: usize = 1005;
const ID_IDLE: usize = 1006;
const ID_CACHE: usize = 1007;

const ID_APPLY: usize = 2001;
const ID_RELAUNCH: usize = 2002;
const ID_PAUSE: usize = 2003;
const ID_SAVER: usize = 2004;

// Geometry, in the units macOS uses: a 900 px window, a 220 px sidebar, cards
// with 10 px corners and 44 px rows.
const SIDEBAR: i32 = 220;
// The sidebar is only its rows: no heading above them, equal margins on every
// side, one shared step between the items.
const SIDEBAR_ITEM_TOP: i32 = 20;
const SIDEBAR_ITEM_STEP: i32 = 36;
const SIDEBAR_ITEM_HEIGHT: i32 = 30;
const CARD_RADIUS: i32 = 10;
const ROW: i32 = 44;
const FIELD_WIDTH: i32 = 300;
const FIELD_HEIGHT: i32 = 24;

// Light appearance, as in macOS: warm gray window, white cards, blue accent.
const C_WINDOW: u32 = 0x00F6F3F3;
const C_SIDEBAR: u32 = 0x00ECE9E9;
const C_CARD: u32 = 0x00FF_FFFF;
const C_BORDER: u32 = 0x00E0DCDF;
const C_SEPARATOR: u32 = 0x00F0EDEF;
const C_TEXT: u32 = 0x001D1D1F;
const C_SECONDARY: u32 = 0x0073736E;
const C_ACCENT: u32 = 0x00FF7A00;
const C_SWITCH_ON: u32 = 0x0059C334;
const C_SWITCH_OFF: u32 = 0x00E6E3E5;
const C_SELECTED: u32 = 0x00DEDADB;
const C_SECONDARY_BUTTON: u32 = 0x00E4E1E2;

#[derive(Clone, Copy, PartialEq, Eq)]
enum Section {
    General,
    AirPlay,
    Wallpaper,
}

impl Section {
    fn title(self) -> &'static str {
        match self {
            Section::General => "Общие",
            Section::AirPlay => "AirPlay",
            Section::Wallpaper => "Обои",
        }
    }
}

struct Fonts {
    title: isize,
    body: isize,
    small: isize,
}

fn fonts() -> &'static Fonts {
    static FONTS: OnceLock<Fonts> = OnceLock::new();
    FONTS.get_or_init(|| Fonts {
        title: font(22, FW_BOLD.0 as i32),
        body: font(13, FW_NORMAL.0 as i32),
        small: font(11, FW_NORMAL.0 as i32),
    })
}

fn font(size: i32, weight: i32) -> isize {
    let face = wide("Segoe UI Variable Text");
    let handle = unsafe {
        CreateFontW(
            -size,
            0,
            0,
            0,
            weight,
            0,
            0,
            0,
            DEFAULT_CHARSET.0 as u32,
            0,
            0,
            CLEARTYPE_QUALITY.0 as u32,
            FF_DONTCARE.0 as u32,
            PCWSTR(face.as_ptr()),
        )
    };
    handle.0
}

struct Ui {
    section: Section,
    name: String,
    port: String,
    audio: String,
    item: String,
    catalog: String,
    idle: String,
    airplay_on: bool,
    /// Video wallpaper: the clip keeps playing on the desktop. Off, the
    /// wallpaper is a still and only the saver plays the video.
    live: bool,
    primary_only: bool,
    offline: bool,
    status: String,
    edits: Vec<usize>,
}

fn ui() -> &'static Mutex<Option<Ui>> {
    static UI: OnceLock<Mutex<Option<Ui>>> = OnceLock::new();
    UI.get_or_init(|| Mutex::new(None))
}

fn wide(text: &str) -> Vec<u16> {
    text.encode_utf16().chain(std::iter::once(0)).collect()
}

fn text_of(hwnd: HWND) -> String {
    let length = unsafe { GetWindowTextLengthW(hwnd) }.max(0) as usize;
    let mut buffer = vec![0u16; length + 1];
    let written = unsafe { GetWindowTextW(hwnd, &mut buffer) }.max(0) as usize;
    String::from_utf16_lossy(&buffer[..written])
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
    let window_icon = icon::apple_icon(icon::taskbar_uses_light_theme());
    WINDOW_ICON.store(window_icon.0, std::sync::atomic::Ordering::Relaxed);
    let window_class = WNDCLASSW {
        lpfnWndProc: Some(settings_proc),
        hInstance: instance,
        hIcon: window_icon,
        // Without a class cursor the arrow stays whatever the last resize left
        // behind, which reads as a window stuck in drag mode.
        hCursor: unsafe { LoadCursorW(None, IDC_ARROW) }.unwrap_or_default(),
        hbrBackground: unsafe { CreateSolidBrush(COLORREF(C_WINDOW)) },
        lpszClassName: PCWSTR(class_name.as_ptr()),
        ..Default::default()
    };
    let _ = unsafe { RegisterClassW(&window_class) };

    let title = wide("Apple Ecosystem");
    let hwnd = unsafe {
        CreateWindowExW(
            Default::default(),
            PCWSTR(class_name.as_ptr()),
            PCWSTR(title.as_ptr()),
            WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN | WS_VISIBLE,
            200,
            120,
            940,
            680,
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
        let _ = BringWindowToTop(hwnd);
        let _ = SetForegroundWindow(hwnd);
    }
}

pub fn refresh_status(hwnd: HWND) {
    if hwnd.0 == 0 || unsafe { !IsWindow(hwnd) }.as_bool() {
        return;
    }
    let status = current_status();
    let changed = {
        let mut guard = ui().lock().expect("ui lock");
        match guard.as_mut() {
            Some(state) if state.status != status => {
                state.status = status;
                true
            }
            _ => false,
        }
    };
    if changed {
        unsafe {
            let _ = InvalidateRect(hwnd, None, false);
        }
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
            let window_icon = WINDOW_ICON.load(std::sync::atomic::Ordering::Relaxed);
            if window_icon != 0 {
                unsafe {
                    let _ = SendMessageW(
                        hwnd,
                        WM_SETICON,
                        WPARAM(ICON_BIG as usize),
                        LPARAM(window_icon),
                    );
                    let _ = SendMessageW(
                        hwnd,
                        WM_SETICON,
                        WPARAM(ICON_SMALL as usize),
                        LPARAM(window_icon),
                    );
                }
            }
            let (config, _) = config_snapshot();
            *ui().lock().expect("ui lock") = Some(Ui {
                section: Section::General,
                name: if config.airplay_name.is_empty() {
                    "DEXP".to_string()
                } else {
                    config.airplay_name.clone()
                },
                port: format!("{}", config.airplay_port),
                audio: config.airplay_audio.clone(),
                item: config.item.clone(),
                catalog: config.catalog.clone(),
                idle: format!("{}", config.idle_seconds),
                airplay_on: config.airplay_enabled,
                live: config.mode == "live",
                primary_only: config.primary_only,
                offline: config.offline,
                status: current_status(),
                edits: Vec::new(),
            });
            build_fields(hwnd);
            unsafe {
                let _ = SetTimer(hwnd, 1, 1000, None);
            }
            refresh_status(hwnd);
            LRESULT(0)
        }
        WM_SIZE => {
            build_fields(hwnd);
            unsafe {
                let _ = InvalidateRect(hwnd, None, false);
            }
            LRESULT(0)
        }
        WM_TIMER => {
            refresh_status(hwnd);
            LRESULT(0)
        }
        WM_PAINT => {
            paint(hwnd);
            LRESULT(0)
        }
        WM_LBUTTONDOWN => {
            let x = (lparam.0 & 0xFFFF) as i16 as i32;
            let y = ((lparam.0 >> 16) & 0xFFFF) as i16 as i32;
            clicked(hwnd, x, y);
            LRESULT(0)
        }
        WM_LBUTTONUP => LRESULT(0),
        WM_SETCURSOR => {
            // The rows are drawn, not child controls, so the pointer shape is
            // chosen here: a hand over anything that reacts to a click.
            if (lparam.0 & 0xFFFF) == 1 {
                let arrow = if pointer_on_control(hwnd) {
                    IDC_HAND
                } else {
                    IDC_ARROW
                };
                unsafe {
                    SetCursor(LoadCursorW(None, arrow).unwrap_or_default());
                }
                return LRESULT(1);
            }
            DefWindowProcW(hwnd, message, wparam, lparam)
        }
        WM_COMMAND => {
            let control = (wparam.0 & 0xFFFF) as usize;
            match control {
                ID_APPLY => apply(hwnd),
                ID_RELAUNCH => crate::restart_host(),
                ID_PAUSE => {
                    if let Some(host) = &app().lock().expect("app lock").host {
                        host.control(ControlCommand::Toggle);
                    }
                }
                ID_SAVER => {
                    if let Some(host) = &app().lock().expect("app lock").host {
                        host.control(ControlCommand::Enter);
                    }
                }
                _ => {}
            }
            LRESULT(0)
        }
        WM_CTLCOLOREDIT => {
            // A field's own background is the card, so the edit blends into it.
            let hdc = HDC(wparam.0 as isize);
            unsafe {
                SetBkMode(hdc, TRANSPARENT);
                SetTextColor(hdc, COLORREF(C_TEXT));
            }
            LRESULT(brush(COLORREF(C_CARD)).0 as isize)
        }
        WM_CLOSE => {
            unsafe {
                let _ = DestroyWindow(hwnd);
            }
            LRESULT(0)
        }
        WM_DESTROY => {
            app().lock().expect("app lock").settings = HWND(0);
            *ui().lock().expect("ui lock") = None;
            LRESULT(0)
        }
        _ => DefWindowProcW(hwnd, message, wparam, lparam),
    }
}

fn field_ids(section: Section) -> Vec<(usize, &'static str)> {
    match section {
        Section::General => vec![(ID_NAME, "Имя устройства")],
        Section::AirPlay => vec![
            (ID_PORT, "Порт"),
            (ID_AUDIO, "Аудиоустройство"),
        ],
        Section::Wallpaper => vec![
            (ID_ITEM, "Видео/кадр обоев"),
            (ID_CATALOG, "Каталог"),
            (ID_IDLE, "Простой до заставки, с"),
            (ID_CACHE, "Кэш, МБ"),
        ],
    }
}

/// Where a row's field box sits: the same arithmetic the painter uses, so the
/// child edit lands inside the drawn box.
fn field_rect(hwnd: HWND, index: usize, rows_before: usize) -> RECT {
    let width = client_width(hwnd);
    let right = width - 32;
    let top = content_top(rows_before) + index as i32 * ROW;
    RECT {
        left: right - FIELD_WIDTH - 14,
        top: top + (ROW - FIELD_HEIGHT) / 2,
        right: right - 14,
        bottom: top + (ROW - FIELD_HEIGHT) / 2 + FIELD_HEIGHT,
    }
}

fn content_top(rows: usize) -> i32 {
    118 + rows as i32
}

/// The switch card sits under the field card, the way a second group does.
fn switches_top(section: Section) -> i32 {
    content_top(0) + field_ids(section).len() as i32 * ROW + 12 + 22
}

fn client_width(hwnd: HWND) -> i32 {
    let mut rect = RECT::default();
    unsafe {
        let _ = GetClientRect(hwnd, &mut rect);
    }
    rect.right
}

fn client_height(hwnd: HWND) -> i32 {
    let mut rect = RECT::default();
    unsafe {
        let _ = GetClientRect(hwnd, &mut rect);
    }
    rect.bottom
}

fn build_fields(hwnd: HWND) {
    let section = {
        let guard = ui().lock().expect("ui lock");
        match guard.as_ref() {
            Some(state) => state.section,
            None => return,
        }
    };
    // Drop the previous section's fields, keeping what was typed in the draft.
    save_fields(hwnd);
    for id in field_ids(Section::General)
        .into_iter()
        .chain(field_ids(Section::AirPlay))
        .chain(field_ids(Section::Wallpaper))
    {
        if let Some(control) = child(hwnd, id.0) {
            unsafe {
                let _ = DestroyWindow(control);
            }
        }
    }

    let (values, _) = {
        let guard = ui().lock().expect("ui lock");
        let state = guard.as_ref().expect("ui");
        let mut values: Vec<(usize, String)> = Vec::new();
        for (id, _) in field_ids(section) {
            let value = match id {
                ID_NAME => state.name.clone(),
                ID_PORT => state.port.clone(),
                ID_AUDIO => state.audio.clone(),
                ID_ITEM => state.item.clone(),
                ID_CATALOG => state.catalog.clone(),
                ID_IDLE => state.idle.clone(),
                ID_CACHE => format!("{:.0}", 4096.0),
                _ => String::new(),
            };
            values.push((id, value));
        }
        (values, ())
    };

    let mut created = Vec::new();
    for (index, (id, value)) in values.iter().enumerate() {
        let rect = field_rect(hwnd, index, 0);
        let class = wide("EDIT");
        let text = wide(value);
        let edit = unsafe {
            CreateWindowExW(
                Default::default(),
                PCWSTR(class.as_ptr()),
                PCWSTR(text.as_ptr()),
                WS_CHILD | WS_VISIBLE | WINDOW_STYLE(0x0080), // ES_AUTOHSCROLL
                rect.left + 10,
                rect.top,
                rect.right - rect.left - 20,
                rect.bottom - rect.top,
                hwnd,
                HMENU(*id as isize),
                HINSTANCE(0),
                None,
            )
        };
        let _ = &rect;
        if edit.0 != 0 {
            let font_handle = fonts().body;
            unsafe {
                let _ = SendMessageW(
                    edit,
                    0x0030, // WM_SETFONT
                    WPARAM(font_handle as usize),
                    LPARAM(1),
                );
            }
            created.push(*id);
        }
    }
    if let Some(state) = ui().lock().expect("ui lock").as_mut() {
        state.edits = created;
    }
}

fn save_fields(hwnd: HWND) {
    let Some(mut state) = ui().lock().expect("ui lock").take() else {
        return;
    };
    for id in state.edits.clone() {
        if let Some(control) = child(hwnd, id) {
            let value = text_of(control);
            match id {
                ID_NAME => state.name = value,
                ID_PORT => state.port = value,
                ID_AUDIO => state.audio = value,
                ID_ITEM => state.item = value,
                ID_CATALOG => state.catalog = value,
                ID_IDLE => state.idle = value,
                _ => {}
            }
        }
    }
    state.edits.clear();
    *ui().lock().expect("ui lock") = Some(state);
}

fn child(hwnd: HWND, id: usize) -> Option<HWND> {
    let control = unsafe {
        windows::Win32::UI::WindowsAndMessaging::GetDlgItem(hwnd, id as i32)
    };
    (control.0 != 0).then_some(control)
}

/// Whether the pointer is over a sidebar row, a switch or a button.
fn pointer_on_control(hwnd: HWND) -> bool {
    let mut point = POINT::default();
    if unsafe { GetCursorPos(&mut point) }.is_err() {
        return false;
    }
    if !unsafe { ScreenToClient(hwnd, &mut point) }.as_bool() {
        return false;
    }
    for index in 0..3 {
        let top = SIDEBAR_ITEM_TOP + index * SIDEBAR_ITEM_STEP;
        if point.x >= 12
            && point.x <= SIDEBAR - 12
            && point.y >= top
            && point.y <= top + SIDEBAR_ITEM_HEIGHT
        {
            return true;
        }
    }
    elements(hwnd).iter().any(|element| {
        point.x >= element.rect.left
            && point.x <= element.rect.right
            && point.y >= element.rect.top
            && point.y <= element.rect.bottom
    })
}

fn clicked(hwnd: HWND, x: i32, y: i32) {
    // Sidebar.
    for (index, section) in [Section::General, Section::AirPlay, Section::Wallpaper]
        .into_iter()
        .enumerate()
    {
        let top = SIDEBAR_ITEM_TOP + index as i32 * SIDEBAR_ITEM_STEP;
        if x >= 12 && x <= SIDEBAR - 12 && y >= top && y <= top + SIDEBAR_ITEM_HEIGHT {
            let changed = {
                let mut guard = ui().lock().expect("ui lock");
                let state = guard.as_mut().expect("ui");
                if state.section != section {
                    state.section = section;
                    true
                } else {
                    false
                }
            };
            if changed {
                build_fields(hwnd);
                unsafe {
                    let _ = InvalidateRect(hwnd, None, false);
                }
            }
            return;
        }
    }

    // Switches and buttons.
    for element in elements(hwnd) {
        let inside = x >= element.rect.left
            && x <= element.rect.right
            && y >= element.rect.top
            && y <= element.rect.bottom;
        if !inside {
            continue;
        }
        match element.kind {
            Kind::Switch(switch) => {
                let mut guard = ui().lock().expect("ui lock");
                let state = guard.as_mut().expect("ui");
                match switch {
                    Switch::AirPlay => state.airplay_on = !state.airplay_on,
                    Switch::Primary => state.primary_only = !state.primary_only,
                    Switch::Offline => state.offline = !state.offline,
                    Switch::Live => state.live = !state.live,
                }
                drop(guard);
                unsafe {
                    let _ = InvalidateRect(hwnd, None, false);
                }
            }
            Kind::Button(id) => {
                if id == ID_APPLY {
                    apply(hwnd);
                } else if id == ID_RELAUNCH {
                    crate::restart_host();
                } else if id == ID_PAUSE {
                    if let Some(host) = &app().lock().expect("app lock").host {
                        host.control(ControlCommand::Toggle);
                    }
                } else if id == ID_SAVER {
                    if let Some(host) = &app().lock().expect("app lock").host {
                        host.control(ControlCommand::Enter);
                    }
                }
            }
        }
        return;
    }
}

fn apply(hwnd: HWND) {
    save_fields(hwnd);
    let (current, path) = config_snapshot();
    let state = ui().lock().expect("ui lock").take().expect("ui");
    let config = Config {
        item: state.item.trim().to_string(),
        saver_item: current.saver_item.clone(),
        mode: if state.live {
            "live".to_string()
        } else {
            // Without the switch the wallpaper keeps its own picture and only
            // the saver plays the clip; a static wallpaper never has a clip
            // prepared for the saver and would postpone it.
            "saver".to_string()
        },
        idle_seconds: state.idle.parse().unwrap_or(current.idle_seconds),
        catalog: state.catalog.trim().to_string(),
        day_manifest: current.day_manifest.clone(),
        state_dir: current.state_dir.clone(),
        cache_dir: current.cache_dir.clone(),
        cache_limit_mb: current.cache_limit_mb,
        prefetch: current.prefetch,
        primary_only: state.primary_only,
        offline: state.offline,
        airplay_enabled: state.airplay_on,
        airplay_port: state.port.trim().parse().unwrap_or(current.airplay_port),
        airplay_audio: {
            let value = state.audio.trim().to_string();
            if value.is_empty() {
                "default".to_string()
            } else {
                value
            }
        },
        airplay_name: {
            let value = state.name.trim().to_string();
            if value.is_empty() {
                "DEXP".to_string()
            } else {
                value
            }
        },
    };
    *ui().lock().expect("ui lock") = Some(state);
    build_fields(hwnd);
    apply_config(config, path);
    unsafe {
        let _ = InvalidateRect(hwnd, None, false);
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Switch {
    AirPlay,
    Primary,
    Offline,
    Live,
}

#[derive(Clone, Copy)]
enum Kind {
    Switch(Switch),
    Button(usize),
}

struct Element {
    rect: RECT,
    kind: Kind,
    label: String,
    on: bool,
}

fn elements(hwnd: HWND) -> Vec<Element> {
    let width = client_width(hwnd);
    let left = SIDEBAR + 32;
    let right = width - 32;
    let mut out = Vec::new();
    let section = {
        let guard = ui().lock().expect("ui lock");
        match guard.as_ref() {
            Some(state) => state.section,
            None => return out,
        }
    };
    let mut top = switches_top(section) + 12;

    // Switch rows.
    let rows: Vec<(Kind, &str, &str, bool)> = match section {
        Section::General => vec![(Kind::Switch(Switch::AirPlay), "Приёмник AirPlay", "", false)],
        Section::AirPlay => vec![
            (Kind::Switch(Switch::AirPlay), "Приёмник AirPlay", "", false),
            (Kind::Switch(Switch::Primary), "Только основной монитор", "", false),
        ],
        Section::Wallpaper => vec![
            (Kind::Switch(Switch::Live), "Видео на рабочем столе", "", false),
            (Kind::Switch(Switch::Primary), "Только основной монитор", "", false),
            (Kind::Switch(Switch::Offline), "Автономно, без сети", "", false),
        ],
    };
    let (airplay_on, primary, offline, live) = {
        let guard = ui().lock().expect("ui lock");
        let state = guard.as_ref().expect("ui");
        (
            state.airplay_on,
            state.primary_only,
            state.offline,
            state.live,
        )
    };
    for (kind, label, _value, on) in rows.iter() {
        let switch_on = match kind {
            Kind::Switch(Switch::AirPlay) => airplay_on,
            Kind::Switch(Switch::Primary) => primary,
            Kind::Switch(Switch::Offline) => offline,
            Kind::Switch(Switch::Live) => live,
            _ => *on,
        };
        out.push(Element {
            rect: RECT {
                left,
                top,
                right,
                bottom: top + ROW,
            },
            kind: *kind,
            label: label.to_string(),
            on: switch_on,
        });
        top += ROW;
    }

    // Footer buttons.
    let bottom = client_height(hwnd) - 56;
    out.push(Element {
        rect: RECT {
            left: right - 108,
            top: bottom,
            right,
            bottom: bottom + 30,
        },
        kind: Kind::Button(ID_APPLY),
        label: "Применить".to_string(),
        on: false,
    });
    let mut x = right - 108 - 12;
    for (id, label, width) in [
        (ID_PAUSE, "Пауза", 78),
        (ID_SAVER, "Заставка", 96),
        (ID_RELAUNCH, "Перезапустить", 124),
    ] {
        x -= width;
        out.push(Element {
            rect: RECT {
                left: x,
                top: bottom,
                right: x + width,
                bottom: bottom + 30,
            },
            kind: Kind::Button(id),
            label: label.to_string(),
                on: false,
        });
        x -= 8;
    }
    out
}

fn paint(hwnd: HWND) {
    let mut paint_struct = PAINTSTRUCT::default();
    let hdc = unsafe { BeginPaint(hwnd, &mut paint_struct) };
    let width = client_width(hwnd);
    let height = client_height(hwnd);
    let memory = unsafe { CreateCompatibleDC(hdc) };
    let bitmap = unsafe { CreateCompatibleBitmap(hdc, width.max(1), height.max(1)) };
    let previous = unsafe { SelectObject(memory, HGDIOBJ(bitmap.0)) };

    unsafe {
        let window = RECT {
            left: 0,
            top: 0,
            right: width,
            bottom: height,
        };
        FillRect(memory, &window, brush(COLORREF(C_WINDOW)));
        let sidebar = RECT {
            left: 0,
            top: 0,
            right: SIDEBAR,
            bottom: height,
        };
        FillRect(memory, &sidebar, brush(COLORREF(C_SIDEBAR)));
    }

    let state = {
        let guard = ui().lock().expect("ui lock");
        match guard.as_ref() {
            Some(state) => (
                state.section,
                state.status.clone(),
                state.airplay_on,
                state.primary_only,
                state.offline,
            ),
            None => (Section::General, String::new(), false, false, false),
        }
    };

    for (index, section) in [Section::General, Section::AirPlay, Section::Wallpaper]
        .into_iter()
        .enumerate()
    {
        let top = SIDEBAR_ITEM_TOP + index as i32 * SIDEBAR_ITEM_STEP;
        let rect = RECT {
            left: 12,
            top,
            right: SIDEBAR - 12,
            bottom: top + SIDEBAR_ITEM_HEIGHT,
        };
        if state.0 == section {
            fill_round(memory, rect, COLORREF(C_SELECTED), CARD_RADIUS - 2);
        }
        draw_text(
            memory,
            section.title(),
            RECT {
                left: rect.left + 14,
                top,
                right: rect.right - 14,
                bottom: top + SIDEBAR_ITEM_HEIGHT,
            },
            fonts().body,
            COLORREF(C_TEXT),
            DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX,
        );
    }

    draw_text(
        memory,
        state.0.title(),
        RECT {
            left: SIDEBAR + 32,
            top: 30,
            right: width - 32,
            bottom: 62,
        },
        fonts().title,
        COLORREF(C_TEXT),
        DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX,
    );

    // Cards: one behind the text fields, one behind the switches.
    let fields = field_ids(state.0);
    let card_top = content_top(0) - 12;
    let card_bottom = content_top(0) + fields.len() as i32 * ROW + 12;
    let card = RECT {
        left: SIDEBAR + 20,
        top: card_top,
        right: width - 20,
        bottom: card_bottom,
    };
    fill_round(memory, card, COLORREF(C_CARD), CARD_RADIUS);

    for (index, (_, label)) in fields.iter().enumerate() {
        let top = content_top(0) + index as i32 * ROW;
        if index > 0 {
            separator(memory, SIDEBAR + 32, width - 32, top);
        }
        draw_text(
            memory,
            label,
            RECT {
                left: SIDEBAR + 44,
                top,
                right: width - FIELD_WIDTH - 40,
                bottom: top + ROW,
            },
            fonts().body,
            COLORREF(C_TEXT),
            DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX | DT_END_ELLIPSIS,
        );
        let field = field_rect(hwnd, index, 0);
        fill_round(memory, field, COLORREF(C_CARD), 6);
        let pen = unsafe { CreatePen(PS_SOLID, 1, COLORREF(C_BORDER)) };
        let previous_pen = unsafe { SelectObject(memory, HGDIOBJ(pen.0)) };
        let previous_brush = unsafe { SelectObject(memory, HGDIOBJ(bg_brush().0)) };
        unsafe {
            let _ = RoundRect(memory, field.left, field.top, field.right, field.bottom, 12, 12);
            SelectObject(memory, previous_brush);
            SelectObject(memory, previous_pen);
            let _ = DeleteObject(HGDIOBJ(pen.0));
        }
    }

    let switches: Vec<Element> = elements(hwnd)
        .into_iter()
        .filter(|element| matches!(element.kind, Kind::Switch(_)))
        .collect();
    if !switches.is_empty() {
        let top = switches_top(state.0);
        let card = RECT {
            left: SIDEBAR + 20,
            top,
            right: width - 20,
            bottom: top + switches.len() as i32 * ROW + 12,
        };
        fill_round(memory, card, COLORREF(C_CARD), CARD_RADIUS);
        for (index, element) in switches.iter().enumerate() {
            let row_top = top + 12 + index as i32 * ROW;
            if index > 0 {
                separator(memory, SIDEBAR + 32, width - 32, row_top);
            }
            draw_text(
                memory,
                &element.label,
                RECT {
                    left: SIDEBAR + 44,
                    top: row_top,
                    right: width - 96,
                    bottom: row_top + ROW,
                },
                fonts().body,
                COLORREF(C_TEXT),
                DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX,
            );
            draw_switch(
                memory,
                RECT {
                    left: width - 84,
                    top: row_top + (ROW - 24) / 2,
                    right: width - 44,
                    bottom: row_top + (ROW - 24) / 2 + 24,
                },
                element.on,
            );
        }
    }

    // Footer note and the live status line.
    draw_text(
        memory,
        "Имя устройства — так приёмник виден на iPhone и в AirPlay.",
        RECT {
            left: SIDEBAR + 32,
            top: client_height(hwnd) - 118,
            right: width - 32,
            bottom: client_height(hwnd) - 96,
        },
        fonts().small,
        COLORREF(C_SECONDARY),
        DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX | DT_END_ELLIPSIS,
    );
    draw_text(
        memory,
        &state.1,
        RECT {
            left: SIDEBAR + 32,
            top: client_height(hwnd) - 92,
            right: width - 32,
            bottom: client_height(hwnd) - 66,
        },
        fonts().small,
        COLORREF(C_SECONDARY),
        DT_WORDBREAK | DT_LEFT | DT_NOPREFIX | DT_END_ELLIPSIS,
    );

    for element in elements(hwnd) {
        match element.kind {
            Kind::Button(id) => {
                let primary = id == ID_APPLY;
                fill_round(
                    memory,
                    element.rect,
                    COLORREF(if primary { C_ACCENT } else { C_SECONDARY_BUTTON }),
                    7,
                );
                draw_text(
                    memory,
                    &element.label,
                    element.rect,
                    fonts().body,
                    COLORREF(if primary { 0x00FF_FFFF } else { C_TEXT }),
                    DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_NOPREFIX,
                );
            }
            Kind::Switch(_) => {}
        }
    }

    unsafe {
        let _ = BitBlt(hdc, 0, 0, width, height, memory, 0, 0, SRCCOPY);
        SelectObject(memory, previous);
        let _ = DeleteObject(HGDIOBJ(bitmap.0));
        let _ = DeleteDC(memory);
    }
    unsafe {
        let _ = EndPaint(hwnd, &paint_struct);
    }
}

fn draw_switch(hdc: HDC, rect: RECT, on: bool) {
    fill_round(
        hdc,
        rect,
        COLORREF(if on { C_SWITCH_ON } else { C_SWITCH_OFF }),
        12,
    );
    let inset = 2;
    let diameter = rect.bottom - rect.top - inset * 2;
    let knob_left = if on {
        rect.right - inset - diameter
    } else {
        rect.left + inset
    };
    let knob = RECT {
        left: knob_left,
        top: rect.top + inset,
        right: knob_left + diameter,
        bottom: rect.bottom - inset,
    };
    round_shape(hdc, knob, COLORREF(0x00FF_FFFF), 12);
}

fn fill_round(hdc: HDC, rect: RECT, color: COLORREF, radius: i32) {
    round_shape(hdc, rect, color, radius);
}

fn round_shape(hdc: HDC, rect: RECT, color: COLORREF, radius: i32) {
    let fill = brush(color);
    let pen = unsafe { CreatePen(PS_SOLID, 1, color) };
    unsafe {
        let previous_pen = SelectObject(hdc, HGDIOBJ(pen.0));
        let previous_brush = SelectObject(hdc, HGDIOBJ(fill.0));
        let _ = RoundRect(
            hdc,
            rect.left,
            rect.top,
            rect.right + 1,
            rect.bottom + 1,
            radius * 2,
            radius * 2,
        );
        SelectObject(hdc, previous_brush);
        SelectObject(hdc, previous_pen);
        let _ = DeleteObject(HGDIOBJ(pen.0));
        let _ = DeleteObject(HGDIOBJ(fill.0));
    }
}

fn separator(hdc: HDC, left: i32, right: i32, top: i32) {
    let line = RECT {
        left,
        top,
        right,
        bottom: top + 1,
    };
    unsafe {
        FillRect(hdc, &line, brush(COLORREF(C_SEPARATOR)));
    }
}

fn draw_text(
    hdc: HDC,
    text: &str,
    rect: RECT,
    font: isize,
    color: COLORREF,
    format: DRAW_TEXT_FORMAT,
) {
    let mut buffer: Vec<u16> = text.encode_utf16().collect();
    let mut rect = rect;
    unsafe {
        SelectObject(hdc, HGDIOBJ(font));
        SetTextColor(hdc, color);
        SetBkMode(hdc, TRANSPARENT);
        let _ = DrawTextW(hdc, &mut buffer, &mut rect, format);
    }
}

fn brush(color: COLORREF) -> windows::Win32::Graphics::Gdi::HBRUSH {
    unsafe { CreateSolidBrush(color) }
}

fn bg_brush() -> windows::Win32::Graphics::Gdi::HBRUSH {
    unsafe { CreateSolidBrush(COLORREF(C_CARD)) }
}
