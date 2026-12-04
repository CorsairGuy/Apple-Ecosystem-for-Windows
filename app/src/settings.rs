//! The settings window, drawn like a macOS System Settings pane inside a
//! standard Windows frame: a translucent sidebar with search and coloured
//! icons, a content pane with back/forward navigation, rounded cards of rows,
//! blue switches and a modal sheet for the device name. Every widget is painted
//! here with GDI; only text fields are child windows placed inside the drawn
//! field boxes.

use std::sync::{Mutex, OnceLock};

use wallpaper_core::control::ControlCommand;

use windows::core::{w, PCWSTR};
use windows::Win32::Foundation::{
    COLORREF, HINSTANCE, HWND, LPARAM, LRESULT, POINT, RECT, WPARAM,
};
use windows::Win32::Graphics::Gdi::{
    AlphaBlend, BeginPaint, BitBlt, CreateCompatibleBitmap, CreateCompatibleDC, CreateFontW,
    CreatePen, CreateRoundRectRgn, CreateSolidBrush, DeleteDC, DeleteObject, DrawTextW,     Ellipse,
    EndPaint, FillRect, GetStockObject, InvalidateRect, LineTo, MoveToEx, Polygon, RoundRect,
    ScreenToClient, SelectClipRgn, SelectObject, SetBkMode, SetTextColor, BLENDFUNCTION,
    CLEARTYPE_QUALITY, DEFAULT_CHARSET, DRAW_TEXT_FORMAT, FF_DONTCARE, FW_NORMAL, FW_SEMIBOLD,
    HDC, HGDIOBJ, PAINTSTRUCT, PS_SOLID, SRCCOPY, TRANSPARENT, WHITE_BRUSH,
    DT_CENTER, DT_END_ELLIPSIS, DT_LEFT, DT_NOPREFIX, DT_RIGHT, DT_SINGLELINE, DT_VCENTER,
};
use windows::Win32::System::LibraryLoader::GetModuleHandleW;
use windows::Win32::UI::WindowsAndMessaging::{
    BringWindowToTop, CreateWindowExW, DefWindowProcW, DestroyWindow, FindWindowW, GetClientRect,
    GetCursorPos, GetDlgCtrlID, GetDlgItem, GetWindowTextLengthW, GetWindowTextW, IsWindow,
    LoadCursorW,
    MoveWindow,     RegisterClassW, SendMessageW, SetCursor, SetForegroundWindow, SetTimer, SetWindowTextW,
    ShowWindow,
    HMENU,
    ICON_BIG, ICON_SMALL, IDC_ARROW, IDC_HAND, SW_SHOW, WINDOW_STYLE, WNDCLASSW, WS_CHILD,
    WS_CLIPCHILDREN, WS_OVERLAPPEDWINDOW, WS_VISIBLE,
};
use windows::Win32::UI::Input::KeyboardAndMouse::SetFocus;

use crate::config::Config;
use crate::icon;
use crate::{app, apply_config, config_snapshot, current_status};

const CLASS: &str = "WallpaperSettings";
const WM_CREATE: u32 = 0x0001;
const WM_COMMAND: u32 = 0x0111;
const WM_CLOSE: u32 = 0x0010;
const WM_DESTROY: u32 = 0x0002;
const WM_KEYDOWN: u32 = 0x0100;
const WM_PAINT: u32 = 0x000F;
const WM_SIZE: u32 = 0x0005;
const WM_TIMER: u32 = 0x0113;
const WM_LBUTTONDOWN: u32 = 0x0201;
const WM_SETCURSOR: u32 = 0x0020;
const WM_SETICON: u32 = 0x0080;
const WM_CTLCOLOREDIT: u32 = 0x0133;
const EM_SETSEL: u32 = 0x00B1;
const WM_SETFONT: u32 = 0x0030;
const EN_CHANGE: usize = 0x0300;
const EN_SETFOCUS: usize = 0x0100;
const EN_KILLFOCUS: usize = 0x0200;
const SEARCH_HINT: &str = "Поиск";
const VK_ESCAPE: usize = 0x1B;

/// The window and taskbar glyph is one and the same HICON, kept for the life of
/// the process so the class and the title bar keep drawing it.
static WINDOW_ICON: std::sync::atomic::AtomicIsize = std::sync::atomic::AtomicIsize::new(0);

const ID_PORT: usize = 1002;
const ID_AUDIO: usize = 1003;
const ID_ITEM: usize = 1004;
const ID_CATALOG: usize = 1005;
const ID_IDLE: usize = 1006;
const ID_CACHE: usize = 1007;
const ID_SEARCH: usize = 1008;
const ID_SHEET_NAME: usize = 1009;
const ID_PREFETCH: usize = 1010;

const ID_RELAUNCH: usize = 2002;
const ID_PAUSE: usize = 2003;
const ID_SAVER: usize = 2004;
const ID_AIRPLAY_RESTART: usize = 2005;
const ID_OPEN_SHEET: usize = 2006;

// Geometry, in the units macOS uses: a 1000 px window, a 250 px sidebar, cards
// with 10 px corners and 46 px rows.
const WINDOW_WIDTH: i32 = 1000;
const WINDOW_HEIGHT: i32 = 700;
const SIDEBAR: i32 = 250;
const SEARCH_TOP: i32 = 20;
const SEARCH_HEIGHT: i32 = 28;
const SIDEBAR_TOP: i32 = 66;
const SIDEBAR_ITEM_HEIGHT: i32 = 30;
const SIDEBAR_ITEM_STEP: i32 = 32;
const CARD_RADIUS: i32 = 10;
const HEADER_BOTTOM: i32 = 84;
const CAPTION_HEIGHT: i32 = 26;
const ROW: i32 = 46;
const CARD_PAD: i32 = 8;
const FIELD_WIDTH: i32 = 280;
const FIELD_HEIGHT: i32 = 26;
const PREVIEW_WIDTH: i32 = 250;
const PREVIEW_HEIGHT: i32 = 140;

// Light appearance, as in macOS: warm gray window, near-white cards, blue
// accent for the selection, switches and the primary button.
const C_WINDOW: u32 = 0x00F6F5F7;
const C_SIDEBAR: u32 = 0x00EAE9EB;
const C_CARD: u32 = 0x00FF_FFFF;
const C_BORDER: u32 = 0x00E2E0E3;
const C_SEPARATOR: u32 = 0x00EEECEF;
const C_TEXT: u32 = 0x001F1D1D;
const C_SECONDARY: u32 = 0x00807D80;
const C_ACCENT: u32 = 0x00FF840A;
const C_SWITCH_ON: u32 = 0x00FF840A;
const C_SWITCH_OFF: u32 = 0x00DAD8DB;
const C_SEARCH: u32 = 0x00E2E0E4;
const C_SECONDARY_BUTTON: u32 = 0x00EFEDEF;

#[derive(Clone, Copy, PartialEq, Eq)]
enum Section {
    General,
    AirPlay,
    Wallpaper,
    Saver,
    Overlay,
    Monitors,
    Memory,
    Network,
    Diagnostics,
}

impl Section {
    /// The order of the sidebar, top to bottom.
    const ALL: [Section; 9] = [
        Section::General,
        Section::AirPlay,
        Section::Wallpaper,
        Section::Saver,
        Section::Overlay,
        Section::Monitors,
        Section::Memory,
        Section::Network,
        Section::Diagnostics,
    ];

    fn title(self) -> &'static str {
        match self {
            Section::General => "Общие",
            Section::AirPlay => "AirPlay",
            Section::Wallpaper => "Обои Aerial",
            Section::Saver => "Экранная заставка",
            Section::Overlay => "Экран",
            Section::Monitors => "Мониторы",
            Section::Memory => "Память и кэш",
            Section::Network => "Сеть",
            Section::Diagnostics => "Диагностика",
        }
    }

    fn icon(self) -> Icon {
        match self {
            Section::General => Icon::Gear,
            Section::AirPlay => Icon::AirPlay,
            Section::Wallpaper => Icon::Photo,
            Section::Saver => Icon::Clock,
            Section::Overlay => Icon::Clock,
            Section::Monitors => Icon::Screen,
            Section::Memory => Icon::Chip,
            Section::Network => Icon::Globe,
            Section::Diagnostics => Icon::Sliders,
        }
    }

    fn tone(self) -> u32 {
        match self {
            Section::General => 0x00938E8E,
            Section::AirPlay => C_ACCENT,
            Section::Wallpaper => 0x000A9FFF,
            Section::Saver => 0x00F25ABF,
            Section::Overlay => 0x00AF52DE,
            Section::Monitors => 0x003D8BFF,
            Section::Memory => 0x00FF9F0A,
            Section::Network => 0x00C7B030,
            Section::Diagnostics => 0x007C7C84,
        }
    }

}

#[derive(Clone, Copy)]
enum Icon {
    Gear,
    AirPlay,
    Photo,
    Clock,
    Screen,
    Chip,
    Globe,
    Sliders,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum SwitchKind {
    AirPlay,
    Live,
    Primary,
    Offline,
    OverlayClock,
    OverlayDate,
    OverlayMusic,
    OverlayProgress,
    OverlaySaver,
    OverlayMirror,
    OverlayPlayer,
}

#[derive(Clone)]
enum Control {
    Switch(SwitchKind),
    Field(usize),
    /// Read-only information drawn at the trailing edge of the row.
    Value(String),
    /// A row that runs an action (ID_*) when clicked.
    Action(usize),
    /// A row that opens the name sheet.
    OpenSheet,
}

#[derive(Clone)]
struct Row {
    label: &'static str,
    control: Control,
}

struct Group {
    caption: &'static str,
    rows: Vec<Row>,
}

struct Fonts {
    title: isize,
    body: isize,
    small: isize,
    caption: isize,
}

fn fonts() -> &'static Fonts {
    static FONTS: OnceLock<Fonts> = OnceLock::new();
    FONTS.get_or_init(|| Fonts {
        title: font("Segoe UI Variable Display", 21, FW_SEMIBOLD.0 as i32),
        body: font("Segoe UI Variable Text", 13, FW_NORMAL.0 as i32),
        small: font("Segoe UI Variable Text", 11, FW_NORMAL.0 as i32),
        caption: font("Segoe UI Variable Text", 11, FW_SEMIBOLD.0 as i32),
    })
}

fn font(face: &str, size: i32, weight: i32) -> isize {
    let face = wide(face);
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
    history: Vec<Section>,
    cursor: usize,
    query: String,
    name: String,
    port: String,
    audio: String,
    item: String,
    catalog: String,
    idle: String,
    cache: String,
    prefetch: String,
    cache_dir: String,
    airplay_on: bool,
    live: bool,
    primary_only: bool,
    offline: bool,
    overlay_clock: bool,
    overlay_date: bool,
    overlay_music: bool,
    overlay_progress: bool,
    overlay_saver: bool,
    overlay_mirroring: bool,
    overlay_player: bool,
    sheet: bool,
    /// The search field currently shows the grey "Поиск" hint instead of an
    /// empty value; typing replaces it.
    search_hint: bool,
    status: String,
}

impl Ui {
    /// The draft text of a field, addressed by its control ID.
    fn field(&self, id: usize) -> Option<&String> {
        match id {
            ID_PORT => Some(&self.port),
            ID_AUDIO => Some(&self.audio),
            ID_ITEM => Some(&self.item),
            ID_CATALOG => Some(&self.catalog),
            ID_IDLE => Some(&self.idle),
            ID_CACHE => Some(&self.cache),
            ID_PREFETCH => Some(&self.prefetch),
            _ => None,
        }
    }

    fn field_mut(&mut self, id: usize) -> Option<&mut String> {
        match id {
            ID_PORT => Some(&mut self.port),
            ID_AUDIO => Some(&mut self.audio),
            ID_ITEM => Some(&mut self.item),
            ID_CATALOG => Some(&mut self.catalog),
            ID_IDLE => Some(&mut self.idle),
            ID_CACHE => Some(&mut self.cache),
            ID_PREFETCH => Some(&mut self.prefetch),
            _ => None,
        }
    }
}

impl SwitchKind {
    fn value(self, state: &Ui) -> bool {
        match self {
            SwitchKind::AirPlay => state.airplay_on,
            SwitchKind::Live => state.live,
            SwitchKind::Primary => state.primary_only,
            SwitchKind::Offline => state.offline,
            SwitchKind::OverlayClock => state.overlay_clock,
            SwitchKind::OverlayDate => state.overlay_date,
            SwitchKind::OverlayMusic => state.overlay_music,
            SwitchKind::OverlayProgress => state.overlay_progress,
            SwitchKind::OverlaySaver => state.overlay_saver,
            SwitchKind::OverlayMirror => state.overlay_mirroring,
            SwitchKind::OverlayPlayer => state.overlay_player,
        }
    }

    fn toggle(self, state: &mut Ui) {
        match self {
            SwitchKind::AirPlay => state.airplay_on = !state.airplay_on,
            SwitchKind::Live => state.live = !state.live,
            SwitchKind::Primary => state.primary_only = !state.primary_only,
            SwitchKind::Offline => state.offline = !state.offline,
            SwitchKind::OverlayClock => state.overlay_clock = !state.overlay_clock,
            SwitchKind::OverlayDate => state.overlay_date = !state.overlay_date,
            SwitchKind::OverlayMusic => state.overlay_music = !state.overlay_music,
            SwitchKind::OverlayProgress => state.overlay_progress = !state.overlay_progress,
            SwitchKind::OverlaySaver => state.overlay_saver = !state.overlay_saver,
            SwitchKind::OverlayMirror => state.overlay_mirroring = !state.overlay_mirroring,
            SwitchKind::OverlayPlayer => state.overlay_player = !state.overlay_player,
        }
    }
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
        // Without a class cursor the arrow stays whatever the last move left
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
            WINDOW_WIDTH,
            WINDOW_HEIGHT,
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
                history: vec![Section::General],
                cursor: 0,
                query: String::new(),
                name: if config.airplay_name.is_empty() {
                    "DEXP".to_string()
                } else {
                    config.airplay_name.clone()
                },
                port: format!("{}", config.airplay_port),
                audio: config.airplay_audio.clone(),
                item: config.item.clone(),
                catalog: config.catalog.clone(),
                idle: format!("{:.0}", config.idle_seconds),
                cache: format!("{:.0}", config.cache_limit_mb),
                prefetch: format!("{}", config.prefetch),
                cache_dir: config.cache_dir.display().to_string(),
                airplay_on: config.airplay_enabled,
                live: config.mode == "live",
                primary_only: config.primary_only,
                offline: config.offline,
                overlay_clock: config.overlay_clock,
                overlay_date: config.overlay_date,
                overlay_music: config.overlay_music,
                overlay_progress: config.overlay_progress,
                overlay_saver: config.overlay_saver,
                overlay_mirroring: config.overlay_mirroring,
                overlay_player: config.overlay_player,
                sheet: false,
                search_hint: false,
                status: current_status(),
            });
            sync_fields(hwnd);
            unsafe {
                let _ = SetTimer(hwnd, 1, 1000, None);
            }
            refresh_status(hwnd);
            LRESULT(0)
        }
        WM_COMMAND => {
            let control = (wparam.0 & 0xFFFF) as usize;
            let notification = ((wparam.0 >> 16) & 0xFFFF) as usize;
            if control == ID_SEARCH {
                if notification == EN_SETFOCUS {
                    let hint = {
                        let mut guard = ui().lock().expect("ui lock");
                        match guard.as_mut() {
                            Some(state) if state.search_hint => {
                                state.search_hint = false;
                                true
                            }
                            _ => false,
                        }
                    };
                    if hint {
                        if let Some(edit) = child(hwnd, ID_SEARCH) {
                            unsafe {
                                let _ = SetWindowTextW(edit, w!(""));
                            }
                        }
                    }
                    unsafe {
                        let _ = InvalidateRect(hwnd, None, false);
                    }
                } else if notification == EN_KILLFOCUS {
                    let empty = child(hwnd, ID_SEARCH)
                        .map(|edit| text_of(edit).is_empty())
                        .unwrap_or(false);
                    if empty {
                        if let Some(state) = ui().lock().expect("ui lock").as_mut() {
                            state.query.clear();
                            state.search_hint = true;
                        }
                        if let Some(edit) = child(hwnd, ID_SEARCH) {
                            let hint = wide(SEARCH_HINT);
                            unsafe {
                                let _ = SetWindowTextW(edit, PCWSTR(hint.as_ptr()));
                            }
                        }
                        unsafe {
                            let _ = InvalidateRect(hwnd, None, false);
                        }
                    }
                } else if notification == EN_CHANGE {
                    let hint = ui()
                        .lock()
                        .expect("ui lock")
                        .as_ref()
                        .map(|state| state.search_hint)
                        .unwrap_or(false);
                    if !hint {
                        if let Some(edit) = child(hwnd, ID_SEARCH) {
                            let text = text_of(edit);
                            if let Some(state) = ui().lock().expect("ui lock").as_mut() {
                                state.query = text;
                            }
                        }
                        unsafe {
                            let _ = InvalidateRect(hwnd, None, false);
                        }
                    }
                }
            }
            LRESULT(0)
        }
        WM_KEYDOWN => {
            if wparam.0 == VK_ESCAPE {
                if let Some(state) = ui().lock().expect("ui lock").as_mut() {
                    if state.sheet {
                        state.sheet = false;
                    }
                }
                sync_fields(hwnd);
                unsafe {
                    let _ = InvalidateRect(hwnd, None, false);
                }
            }
            LRESULT(0)
        }
        WM_SIZE => {
            // Only move the existing fields: recreating them here would steal
            // the focus and the caret from whatever the user is typing in.
            reposition_fields(hwnd);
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
        WM_SETCURSOR => {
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
        WM_CTLCOLOREDIT => {
            let hdc = HDC(wparam.0 as isize);
            let control = GetDlgCtrlID(HWND(lparam.0 as isize));
            let search = control == ID_SEARCH as i32;
            let hint = search
                && ui()
                    .lock()
                    .expect("ui lock")
                    .as_ref()
                    .map(|state| state.search_hint)
                    .unwrap_or(false);
            let background = if search { C_SEARCH } else { C_CARD };
            unsafe {
                SetBkMode(hdc, TRANSPARENT);
                SetTextColor(
                    hdc,
                    COLORREF(if hint { C_SECONDARY } else { C_TEXT }),
                );
            }
            LRESULT(static_brush(background).0 as isize)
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

fn static_brush(color: u32) -> windows::Win32::Graphics::Gdi::HBRUSH {
    if color == C_CARD {
        return unsafe { windows::Win32::Graphics::Gdi::HBRUSH(GetStockObject(WHITE_BRUSH).0) };
    }
    static SEARCH: OnceLock<isize> = OnceLock::new();
    let handle = *SEARCH.get_or_init(|| unsafe {
        CreateSolidBrush(COLORREF(C_SEARCH)).0
    });
    windows::Win32::Graphics::Gdi::HBRUSH(handle)
}

fn groups(section: Section) -> Vec<Group> {
    match section {
        Section::General => vec![
            Group {
                caption: "Устройство",
                rows: vec![
                    Row {
                        label: "Имя устройства",
                        control: Control::OpenSheet,
                    },
                    Row {
                        label: "Приёмник AirPlay",
                        control: Control::Switch(SwitchKind::AirPlay),
                    },
                ],
            },
            Group {
                caption: "Сведения",
                rows: vec![
                    Row {
                        label: "Версия",
                        control: Control::Value(concat!("AirPlay + Aerial · ", env!("CARGO_PKG_VERSION")).to_string()),
                    },
                    Row {
                        label: "Источник обоев",
                        control: Control::Value("Apple CDN".to_string()),
                    },
                ],
            },
        ],
        Section::AirPlay => vec![
            Group {
                caption: "Приём",
                rows: vec![
                    Row {
                        label: "Приёмник AirPlay",
                        control: Control::Switch(SwitchKind::AirPlay),
                    },
                    Row {
                        label: "Порт",
                        control: Control::Field(ID_PORT),
                    },
                    Row {
                        label: "Аудиоустройство",
                        control: Control::Field(ID_AUDIO),
                    },
                ],
            },
            Group {
                caption: "Обслуживание",
                rows: vec![
                    Row {
                        label: "Перезапустить AirPlay",
                        control: Control::Action(ID_AIRPLAY_RESTART),
                    },
                    Row {
                        label: "Профиль",
                        control: Control::Value("DEXP · OLED55C4RLA".to_string()),
                    },
                ],
            },
        ],
        Section::Wallpaper => vec![
            Group {
                caption: "Источник",
                rows: vec![
                    Row {
                        label: "Видео или кадр",
                        control: Control::Field(ID_ITEM),
                    },
                    Row {
                        label: "Каталог",
                        control: Control::Field(ID_CATALOG),
                    },
                ],
            },
        ],
        Section::Saver => vec![
            Group {
                caption: "Заставка",
                rows: vec![
                    Row {
                        label: "Экранная заставка",
                        control: Control::Value("Aerial".to_string()),
                    },
                    Row {
                        label: "Запуск по простою, с",
                        control: Control::Field(ID_IDLE),
                    },
                ],
            },
            Group {
                caption: "Управление",
                rows: vec![
                    Row {
                        label: "Показать заставку",
                        control: Control::Action(ID_SAVER),
                    },
                    Row {
                        label: "Пауза обоев",
                        control: Control::Action(ID_PAUSE),
                    },
                ],
            },
        ],
        Section::Overlay => vec![
            Group {
                caption: "Слои",
                rows: vec![
                    Row {
                        label: "Часы",
                        control: Control::Switch(SwitchKind::OverlayClock),
                    },
                    Row {
                        label: "Дата над временем",
                        control: Control::Switch(SwitchKind::OverlayDate),
                    },
                    Row {
                        label: "Текущая музыка",
                        control: Control::Switch(SwitchKind::OverlayMusic),
                    },
                    Row {
                        label: "Полоса прогресса",
                        control: Control::Switch(SwitchKind::OverlayProgress),
                    },
                ],
            },
            Group {
                caption: "Где показывать",
                rows: vec![
                    Row {
                        label: "Экранная заставка",
                        control: Control::Switch(SwitchKind::OverlaySaver),
                    },
                    Row {
                        label: "AirPlay-зеркалирование",
                        control: Control::Switch(SwitchKind::OverlayMirror),
                    },
                    Row {
                        label: "Видеоплеер",
                        control: Control::Switch(SwitchKind::OverlayPlayer),
                    },
                ],
            },
        ],
        Section::Monitors => vec![Group {
            caption: "Рабочий стол",
            rows: vec![
                Row {
                    label: "Видео на рабочем столе",
                    control: Control::Switch(SwitchKind::Live),
                },
                Row {
                    label: "Только основной монитор",
                    control: Control::Switch(SwitchKind::Primary),
                },
                Row {
                    label: "Подключено мониторов",
                    control: Control::Value(monitor_count()),
                },
            ],
        }],
        Section::Memory => vec![Group {
            caption: "Кэш и предзагрузка",
            rows: vec![
                Row {
                    label: "Размер кэша, МБ",
                    control: Control::Field(ID_CACHE),
                },
                Row {
                    label: "Предзагрузка, роликов",
                    control: Control::Field(ID_PREFETCH),
                },
                Row {
                    label: "Каталог кэша",
                    control: Control::Value(short_path(&cache_dir_value())),
                },
            ],
        }],
        Section::Network => vec![Group {
            caption: "Загрузка роликов",
            rows: vec![
                Row {
                    label: "Автономно, без сети",
                    control: Control::Switch(SwitchKind::Offline),
                },
                Row {
                    label: "Маршрут загрузки",
                    control: Control::Value(download_route()),
                },
                Row {
                    label: "Каталог Apple",
                    control: Control::Value("resources-16.tar".to_string()),
                },
            ],
        }],
        Section::Diagnostics => vec![
            Group {
                caption: "Управление",
                rows: vec![
                    Row {
                        label: "Перезапустить обои",
                        control: Control::Action(ID_RELAUNCH),
                    },
                    Row {
                        label: "Перезапустить AirPlay",
                        control: Control::Action(ID_AIRPLAY_RESTART),
                    },
                    Row {
                        label: "Пауза / продолжить",
                        control: Control::Action(ID_PAUSE),
                    },
                    Row {
                        label: "Показать заставку",
                        control: Control::Action(ID_SAVER),
                    },
                ],
            },
            Group {
                caption: "Журналы",
                rows: vec![
                    Row {
                        label: "Журнал обоев",
                        control: Control::Value("host.log".to_string()),
                    },
                    Row {
                        label: "Журнал AirPlay",
                        control: Control::Value("airplay.log".to_string()),
                    },
                ],
            },
        ],
    }
}

/// The card beside the preview: the current aerial and the two presentation
/// switches. It sits in the preview row, not among the section's groups.
fn preview_rows(section: Section) -> Vec<Row> {
    match section {
        Section::Wallpaper | Section::Saver => vec![
            Row {
                label: "Aerial",
                control: Control::Value(clip_name()),
            },
            Row {
                label: "Видео на рабочем столе",
                control: Control::Switch(SwitchKind::Live),
            },
            Row {
                label: "Только основной монитор",
                control: Control::Switch(SwitchKind::Primary),
            },
        ],
        _ => Vec::new(),
    }
}

fn monitor_count() -> String {
    let monitors = {
        let state = app().lock().expect("app lock");
        state
            .host
            .as_ref()
            .and_then(|host| host.status())
            .map(|status| status.monitors)
    };
    match monitors {
        Some(count) => count.to_string(),
        None => "—".to_string(),
    }
}

fn download_route() -> String {
    let route = wallpaper::devices::last_route();
    if route.is_empty() {
        "ещё не было".to_string()
    } else {
        route
    }
}

fn cache_dir_value() -> String {
    ui()
        .lock()
        .expect("ui lock")
        .as_ref()
        .map(|state| state.cache_dir.clone())
        .unwrap_or_default()
}

fn short_path(path: &str) -> String {
    let Some(name) = path
        .rsplit(|character| character == '\\' || character == '/')
        .next()
    else {
        return path.to_string();
    };
    if name.is_empty() || name.len() == path.len() {
        path.to_string()
    } else {
        format!("…\\{name}")
    }
}

fn clip_name() -> String {
    let name = {
        let state = app().lock().expect("app lock");
        state
            .host
            .as_ref()
            .and_then(|host| host.status())
            .map(|status| status.current_item.clone())
            .unwrap_or_default()
    };
    if name.is_empty() {
        return "Каталог Apple".to_string();
    }
    let file = name
        .rsplit(|character| character == '\\' || character == '/')
        .next()
        .unwrap_or(&name);
    file.to_string()
}

// ---------------------------------------------------------------------------
// Layout

struct RowOut {
    row: Row,
    rect: RECT,
}

struct CardOut {
    caption: &'static str,
    rect: RECT,
    rows: Vec<RowOut>,
}

struct Layout {
    preview: Option<RECT>,
    side: Option<CardOut>,
    cards: Vec<CardOut>,
    apply: RECT,
}

fn content_left() -> i32 {
    SIDEBAR + 28
}

fn content_right(hwnd: HWND) -> i32 {
    client_width(hwnd) - 28
}

fn layout(hwnd: HWND) -> Layout {
    let section = {
        let guard = ui().lock().expect("ui lock");
        match guard.as_ref() {
            Some(state) => state.section,
            None => Section::General,
        }
    };
    let left = content_left();
    let right = content_right(hwnd);
    let mut y = HEADER_BOTTOM;
    let mut preview = None;
    let mut side = None;

    let preview_rows = preview_rows(section);
    if !preview_rows.is_empty() {
        let rect = RECT {
            left,
            top: y,
            right: left + PREVIEW_WIDTH,
            bottom: y + PREVIEW_HEIGHT,
        };
        preview = Some(rect);
        let card = RECT {
            left: left + PREVIEW_WIDTH + 14,
            top: y,
            right,
            bottom: y + PREVIEW_HEIGHT,
        };
        side = Some(place_card("", card, preview_rows));
        y += PREVIEW_HEIGHT + 20;
    }

    let mut cards = Vec::new();
    for group in groups(section) {
        y += CAPTION_HEIGHT;
        let card = RECT {
            left,
            top: y,
            right,
            bottom: y + CARD_PAD * 2 + group.rows.len() as i32 * ROW,
        };
        cards.push(place_card(group.caption, card, group.rows));
        y = card.bottom + 18;
    }

    let height = client_height(hwnd);
    let apply = RECT {
        left: right - 116,
        top: height - 50,
        right,
        bottom: height - 20,
    };
    Layout {
        preview,
        side,
        cards,
        apply,
    }
}

fn place_card(caption: &'static str, rect: RECT, rows: Vec<Row>) -> CardOut {
    let mut placed = Vec::new();
    for (index, row) in rows.into_iter().enumerate() {
        let top = rect.top + CARD_PAD + index as i32 * ROW;
        placed.push(RowOut {
            row,
            rect: RECT {
                left: rect.left + 4,
                top,
                right: rect.right - 4,
                bottom: top + ROW,
            },
        });
    }
    CardOut {
        caption,
        rect,
        rows: placed,
    }
}

fn switch_rect(row: &RECT) -> RECT {
    RECT {
        left: row.right - 20 - 40,
        top: row.top + (ROW - 24) / 2,
        right: row.right - 20,
        bottom: row.top + (ROW - 24) / 2 + 24,
    }
}

fn field_rect(row: &RECT) -> RECT {
    RECT {
        left: row.right - 14 - FIELD_WIDTH,
        top: row.top + (ROW - FIELD_HEIGHT) / 2,
        right: row.right - 14,
        bottom: row.top + (ROW - FIELD_HEIGHT) / 2 + FIELD_HEIGHT,
    }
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

// ---------------------------------------------------------------------------
// Fields

fn known_ids() -> [usize; 9] {
    [
        ID_PORT,
        ID_AUDIO,
        ID_ITEM,
        ID_CATALOG,
        ID_IDLE,
        ID_CACHE,
        ID_PREFETCH,
        ID_SEARCH,
        ID_SHEET_NAME,
    ]
}

fn save_fields(hwnd: HWND) {
    let handles = known_ids().map(|id| child(hwnd, id));
    let mut guard = ui().lock().expect("ui lock");
    let Some(state) = guard.as_mut() else {
        return;
    };
    for (id, handle) in known_ids().into_iter().zip(handles) {
        let Some(handle) = handle else { continue };
        let value = text_of(handle);
        match id {
            ID_SHEET_NAME => state.name = value,
            ID_SEARCH => {
                // The hint is not a query; saving it would filter the sidebar
                // down to nothing.
                if !state.search_hint {
                    state.query = value;
                }
            }
            _ => {
                if let Some(field) = state.field_mut(id) {
                    *field = value;
                }
            }
        }
    }
}

/// Creates exactly the text fields the current section (or sheet) needs, with
/// the values from the draft. Called when the visible pane changes, never while
/// the pointer is in a field.
fn sync_fields(hwnd: HWND) {
    save_fields(hwnd);
    for id in known_ids() {
        if let Some(control) = child(hwnd, id) {
            unsafe {
                let _ = DestroyWindow(control);
            }
        }
    }

    let (sheet, query, name) = {
        let guard = ui().lock().expect("ui lock");
        let Some(state) = guard.as_ref() else {
            return;
        };
        (state.sheet, state.query.clone(), state.name.clone())
    };

    if !sheet {
        // An empty search shows the hint as its own text, in grey. The cue
        // banner needs comctl32 v6 and this process has no manifest for it.
        let hint = query.is_empty();
        // The flag has to be set before the field exists: creating it with the
        // hint text sends EN_CHANGE, and without the flag that hint would be
        // stored as the query and filter the sidebar down to one item.
        if let Some(state) = ui().lock().expect("ui lock").as_mut() {
            state.search_hint = hint;
            if hint {
                state.query.clear();
            }
        }
        create_edit(
            hwnd,
            ID_SEARCH,
            search_rect(),
            if hint { SEARCH_HINT } else { &query },
            fonts().body,
        );
    }

    if sheet {
        create_edit(
            hwnd,
            ID_SHEET_NAME,
            sheet_name_rect(hwnd),
            &name,
            fonts().body,
        );
        if let Some(edit) = child(hwnd, ID_SHEET_NAME) {
            unsafe {
                SetFocus(edit);
                let _ = SendMessageW(edit, EM_SETSEL, WPARAM(0), LPARAM(-1));
            }
        }
        return;
    }

    let fields: Vec<(usize, RECT)> = layout(hwnd)
        .cards
        .iter()
        .flat_map(|card| card.rows.iter())
        .filter_map(|row| match row.row.control {
            Control::Field(id) => Some((id, field_rect(&row.rect))),
            _ => None,
        })
        .collect();
    for (id, rect) in fields {
        let value = field_value(id);
        create_edit(hwnd, id, rect, &value, fonts().body);
    }
}

fn field_value(id: usize) -> String {
    ui()
        .lock()
        .expect("ui lock")
        .as_ref()
        .and_then(|state| state.field(id))
        .cloned()
        .unwrap_or_default()
}

fn create_edit(hwnd: HWND, id: usize, rect: RECT, value: &str, font_handle: isize) {
    let class = wide("EDIT");
    let text = wide(value);
    let edit = unsafe {
        CreateWindowExW(
            Default::default(),
            PCWSTR(class.as_ptr()),
            PCWSTR(text.as_ptr()),
            WS_CHILD | WS_VISIBLE | WINDOW_STYLE(0x0080), // ES_AUTOHSCROLL
            rect.left,
            rect.top,
            (rect.right - rect.left).max(10),
            (rect.bottom - rect.top).max(10),
            hwnd,
            HMENU(id as isize),
            HINSTANCE(0),
            None,
        )
    };
    if edit.0 == 0 {
        return;
    }
    unsafe {
        let _ = SendMessageW(
            edit,
            WM_SETFONT,
            WPARAM(font_handle as usize),
            LPARAM(1),
        );
    }
}

fn search_rect() -> RECT {
    RECT {
        // Leaves room for the magnifier drawn in the field's left edge.
        left: 44,
        top: SEARCH_TOP + 4,
        right: SIDEBAR - 18,
        bottom: SEARCH_TOP + SEARCH_HEIGHT - 4,
    }
}

/// Moves the fields that already exist to where the current layout puts them.
/// Used on a resize, where destroying them would drop the focus and the text
/// being typed.
fn reposition_fields(hwnd: HWND) {
    let sheet = {
        let guard = ui().lock().expect("ui lock");
        match guard.as_ref() {
            Some(state) => state.sheet,
            None => return,
        }
    };
    if sheet {
        if let Some(edit) = child(hwnd, ID_SHEET_NAME) {
            move_edit(edit, sheet_name_rect(hwnd));
        }
        return;
    }
    if let Some(edit) = child(hwnd, ID_SEARCH) {
        move_edit(edit, search_rect());
    }
    let fields: Vec<(usize, RECT)> = layout(hwnd)
        .cards
        .iter()
        .flat_map(|card| card.rows.iter())
        .filter_map(|row| match row.row.control {
            Control::Field(id) => Some((id, field_rect(&row.rect))),
            _ => None,
        })
        .collect();
    for (id, rect) in fields {
        if let Some(edit) = child(hwnd, id) {
            move_edit(edit, rect);
        }
    }
}

fn move_edit(edit: HWND, rect: RECT) {
    unsafe {
        let _ = MoveWindow(
            edit,
            rect.left,
            rect.top,
            (rect.right - rect.left).max(10),
            (rect.bottom - rect.top).max(10),
            true,
        );
    }
}

fn child(hwnd: HWND, id: usize) -> Option<HWND> {
    let control = unsafe { GetDlgItem(hwnd, id as i32) };
    (control.0 != 0).then_some(control)
}

// ---------------------------------------------------------------------------
// Sidebar

struct SidebarRow {
    section: Section,
    rect: RECT,
}

fn matches(section: Section, query: &str) -> bool {
    query.is_empty() || section.title().to_lowercase().contains(&query.to_lowercase())
}

fn sidebar_layout(current: Section, query: &str) -> Vec<SidebarRow> {
    let mut rows = Vec::new();
    let mut y = SIDEBAR_TOP;
    // One flat list in Section::ALL order: no category headings, just items.
    for section in Section::ALL {
        if !(matches(section, query) || section == current) {
            continue;
        }
        rows.push(SidebarRow {
            section,
            rect: RECT {
                left: 10,
                top: y,
                right: SIDEBAR - 10,
                bottom: y + SIDEBAR_ITEM_HEIGHT,
            },
        });
        y += SIDEBAR_ITEM_STEP;
    }
    rows
}

fn sidebar_state() -> (Section, String) {
    let guard = ui().lock().expect("ui lock");
    match guard.as_ref() {
        Some(state) => (state.section, state.query.clone()),
        None => (Section::General, String::new()),
    }
}

// ---------------------------------------------------------------------------
// Modal sheet

fn sheet_rect(hwnd: HWND) -> RECT {
    let width = 440;
    let height = 232;
    let x = (client_width(hwnd) - width) / 2;
    let y = (client_height(hwnd) - height) / 2;
    RECT {
        left: x,
        top: y,
        right: x + width,
        bottom: y + height,
    }
}

fn sheet_name_rect(hwnd: HWND) -> RECT {
    let card = sheet_rect(hwnd);
    RECT {
        left: card.right - 214,
        top: card.top + 52,
        right: card.right - 18,
        bottom: card.top + 78,
    }
}

fn sheet_reset_rect(hwnd: HWND) -> RECT {
    let card = sheet_rect(hwnd);
    RECT {
        left: card.right - 214,
        top: card.top + 96,
        right: card.right - 18,
        bottom: card.top + 126,
    }
}

fn sheet_done_rect(hwnd: HWND) -> RECT {
    let card = sheet_rect(hwnd);
    RECT {
        left: card.right - 96,
        top: card.bottom - 44,
        right: card.right - 18,
        bottom: card.bottom - 14,
    }
}

fn sheet_delete_rect(hwnd: HWND) -> RECT {
    let card = sheet_rect(hwnd);
    RECT {
        left: card.left + 18,
        top: card.bottom - 44,
        right: card.left + 118,
        bottom: card.bottom - 14,
    }
}

// ---------------------------------------------------------------------------
// Interaction

#[derive(Clone, Copy, PartialEq, Eq)]
enum Hit {
    Section(Section),
    Back,
    Forward,
    Switch(SwitchKind),
    Field(usize),
    Action(usize),
    Apply,
}

fn hotspots(hwnd: HWND) -> Vec<(RECT, Hit)> {
    let mut out = Vec::new();
    let (section, query) = sidebar_state();

    for row in sidebar_layout(section, &query) {
        out.push((row.rect, Hit::Section(row.section)));
    }

    let back = RECT {
        left: SIDEBAR + 20,
        top: 22,
        right: SIDEBAR + 46,
        bottom: 50,
    };
    let forward = RECT {
        left: SIDEBAR + 50,
        top: 22,
        right: SIDEBAR + 76,
        bottom: 50,
    };
    out.push((back, Hit::Back));
    out.push((forward, Hit::Forward));

    let layout = layout(hwnd);
    let mut cards = layout.cards;
    if let Some(side) = layout.side {
        cards.push(side);
    }
    for card in cards {
        for row in card.rows {
            match row.row.control {
                Control::Switch(kind) => out.push((switch_rect(&row.rect), Hit::Switch(kind))),
                Control::Field(id) => out.push((field_rect(&row.rect), Hit::Field(id))),
                Control::Action(id) => out.push((row.rect, Hit::Action(id))),
                Control::OpenSheet => out.push((row.rect, Hit::Action(ID_OPEN_SHEET))),
                Control::Value(_) => {}
            }
        }
    }
    out.push((layout.apply, Hit::Apply));
    out
}

fn pointer_on_control(hwnd: HWND) -> bool {
    let mut point = POINT::default();
    if unsafe { GetCursorPos(&mut point) }.is_err() {
        return false;
    }
    if !unsafe { ScreenToClient(hwnd, &mut point) }.as_bool() {
        return false;
    }
    if sheet_open() {
        let card = sheet_rect(hwnd);
        return inside(&card, point.x, point.y)
            && (inside(&sheet_name_rect(hwnd), point.x, point.y)
                || inside(&sheet_reset_rect(hwnd), point.x, point.y)
                || inside(&sheet_done_rect(hwnd), point.x, point.y)
                || inside(&sheet_delete_rect(hwnd), point.x, point.y));
    }
    hotspots(hwnd)
        .iter()
        .any(|(rect, _)| inside(rect, point.x, point.y))
}

fn sheet_open() -> bool {
    ui()
        .lock()
        .expect("ui lock")
        .as_ref()
        .map(|state| state.sheet)
        .unwrap_or(false)
}

fn inside(rect: &RECT, x: i32, y: i32) -> bool {
    x >= rect.left && x <= rect.right && y >= rect.top && y <= rect.bottom
}

fn clicked(hwnd: HWND, x: i32, y: i32) {
    if sheet_open() {
        let card = sheet_rect(hwnd);
        if inside(&sheet_done_rect(hwnd), x, y) {
            save_fields(hwnd);
            if let Some(state) = ui().lock().expect("ui lock").as_mut() {
                let name = state.name.trim().to_string();
                state.name = if name.is_empty() {
                    "DEXP".to_string()
                } else {
                    name
                };
                state.sheet = false;
            }
            sync_fields(hwnd);
            unsafe {
                let _ = InvalidateRect(hwnd, None, false);
            }
            return;
        }
        if inside(&sheet_delete_rect(hwnd), x, y) || inside(&sheet_reset_rect(hwnd), x, y) {
            if let Some(state) = ui().lock().expect("ui lock").as_mut() {
                state.name = "DEXP".to_string();
            }
            sync_fields(hwnd);
            unsafe {
                let _ = InvalidateRect(hwnd, None, false);
            }
            return;
        }
        if inside(&sheet_name_rect(hwnd), x, y) {
            if let Some(edit) = child(hwnd, ID_SHEET_NAME) {
                unsafe {
                    let _ = SetFocus(edit);
                    let _ = SendMessageW(edit, EM_SETSEL, WPARAM(0), LPARAM(-1));
                }
            }
            return;
        }
        if !inside(&card, x, y) {
            // Clicking the dimmed page dismisses the sheet, like a macOS sheet.
            if let Some(state) = ui().lock().expect("ui lock").as_mut() {
                state.sheet = false;
            }
            sync_fields(hwnd);
            unsafe {
                let _ = InvalidateRect(hwnd, None, false);
            }
        }
        return;
    }

    let hit = hotspots(hwnd)
        .into_iter()
        .find(|(rect, _)| inside(rect, x, y))
        .map(|(_, hit)| hit);
    let Some(hit) = hit else { return };
    match hit {
        Hit::Section(section) => open_section(hwnd, section),
        Hit::Back | Hit::Forward => {
            let mut target = None;
            if let Some(state) = ui().lock().expect("ui lock").as_mut() {
                let next = if hit == Hit::Back {
                    state.cursor.checked_sub(1)
                } else {
                    let candidate = state.cursor + 1;
                    (candidate < state.history.len()).then_some(candidate)
                };
                if let Some(index) = next {
                    state.cursor = index;
                    target = state.history.get(index).copied();
                }
            }
            if let Some(section) = target {
                if let Some(state) = ui().lock().expect("ui lock").as_mut() {
                    state.section = section;
                }
                sync_fields(hwnd);
                unsafe {
                    let _ = InvalidateRect(hwnd, None, false);
                }
            }
        }
        Hit::Switch(kind) => {
            if let Some(state) = ui().lock().expect("ui lock").as_mut() {
                kind.toggle(state);
            }
            unsafe {
                let _ = InvalidateRect(hwnd, None, false);
            }
        }
        Hit::Field(id) => {
            if let Some(edit) = child(hwnd, id) {
                unsafe {
                    let _ = SetFocus(edit);
                }
            }
        }
        Hit::Apply => apply(hwnd),
        Hit::Action(id) => run_action(hwnd, id),
    }
}

fn open_section(hwnd: HWND, section: Section) {
    let mut changed = false;
    if let Some(state) = ui().lock().expect("ui lock").as_mut() {
        if state.section != section {
            state.section = section;
            state.history.truncate(state.cursor + 1);
            state.history.push(section);
            state.cursor = state.history.len() - 1;
            changed = true;
        }
    }
    if changed {
        sync_fields(hwnd);
        unsafe {
            let _ = InvalidateRect(hwnd, None, false);
        }
    }
}

fn run_action(hwnd: HWND, id: usize) {
    match id {
        ID_OPEN_SHEET => {
            if let Some(state) = ui().lock().expect("ui lock").as_mut() {
                state.sheet = true;
            }
            sync_fields(hwnd);
            unsafe {
                let _ = InvalidateRect(hwnd, None, false);
            }
        }
        ID_RELAUNCH => crate::restart_host(),
        ID_AIRPLAY_RESTART => crate::restart_airplay(),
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
}

fn apply(hwnd: HWND) {
    save_fields(hwnd);
    let (current, path) = config_snapshot();
    let state = match ui().lock().expect("ui lock").take() {
        Some(state) => state,
        None => return,
    };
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
        cache_limit_mb: state.cache.trim().parse().unwrap_or(current.cache_limit_mb),
        prefetch: state.prefetch.trim().parse().unwrap_or(current.prefetch),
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
        overlay_clock: state.overlay_clock,
        overlay_date: state.overlay_date,
        overlay_music: state.overlay_music,
        overlay_progress: state.overlay_progress,
        overlay_saver: state.overlay_saver,
        overlay_mirroring: state.overlay_mirroring,
        overlay_player: state.overlay_player,
        overlay_hour24: current.overlay_hour24,
        overlay_locale: current.overlay_locale.clone(),
        overlay_timezone_minutes: current.overlay_timezone_minutes,
        overlay_transition_ms: current.overlay_transition_ms,
        overlay_opacity: current.overlay_opacity,
    };
    *ui().lock().expect("ui lock") = Some(state);
    sync_fields(hwnd);
    apply_config(config, path);
    unsafe {
        let _ = InvalidateRect(hwnd, None, false);
    }
}

// ---------------------------------------------------------------------------
// Painting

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
        // A hairline between the sidebar and the content.
        let edge = RECT {
            left: SIDEBAR - 1,
            top: 0,
            right: SIDEBAR,
            bottom: height,
        };
        FillRect(memory, &edge, brush(COLORREF(C_BORDER)));
    }

    let (section, status, query, sheet) = {
        let guard = ui().lock().expect("ui lock");
        match guard.as_ref() {
            Some(state) => (
                state.section,
                state.status.clone(),
                state.query.clone(),
                state.sheet,
            ),
            None => (Section::General, String::new(), String::new(), false),
        }
    };

    draw_sidebar(memory, section, &query);
    draw_header(memory, hwnd, section);

    let layout = layout(hwnd);
    if let Some(rect) = layout.preview {
        draw_preview(memory, rect);
    }
    let mut cards = layout.cards;
    if let Some(side) = layout.side {
        cards.push(side);
    }
    for card in &cards {
        if !card.caption.is_empty() {
            draw_text(
                memory,
                card.caption,
                RECT {
                    left: card.rect.left + 2,
                    top: card.rect.top - CAPTION_HEIGHT + 2,
                    right: card.rect.right,
                    bottom: card.rect.top - 4,
                },
                fonts().caption,
                COLORREF(C_SECONDARY),
                DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX,
            );
        }
        fill_round(memory, card.rect, COLORREF(C_CARD), CARD_RADIUS);
        for (index, row) in card.rows.iter().enumerate() {
            if index > 0 {
                separator(
                    memory,
                    row.rect.left + 12,
                    row.rect.right - 12,
                    row.rect.top,
                );
            }
            draw_row(memory, row);
        }
    }

    // Footer: the live status on the left, the primary button on the right.
    draw_text(
        memory,
        &status,
        RECT {
            left: content_left(),
            top: height - 48,
            right: layout.apply.left - 20,
            bottom: height - 24,
        },
        fonts().small,
        COLORREF(C_SECONDARY),
        DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX | DT_END_ELLIPSIS,
    );
    draw_button(memory, layout.apply, "Применить", true);

    if sheet {
        draw_sheet(memory, hwnd);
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

fn draw_sidebar(hdc: HDC, section: Section, query: &str) {
    // Search box.
    let search_box = RECT {
        left: 12,
        top: SEARCH_TOP,
        right: SIDEBAR - 12,
        bottom: SEARCH_TOP + SEARCH_HEIGHT,
    };
    fill_round(hdc, search_box, COLORREF(C_SEARCH), 8);
    let center_x = search_box.left + 15;
    let center_y = search_box.top + SEARCH_HEIGHT / 2 + 1;
    ellipse_outline(
        hdc,
        RECT {
            left: center_x - 5,
            top: center_y - 5,
            right: center_x + 4,
            bottom: center_y + 4,
        },
        COLORREF(C_SECONDARY),
        2,
    );
    line(
        hdc,
        center_x + 4,
        center_y + 4,
        center_x + 8,
        center_y + 8,
        COLORREF(C_SECONDARY),
        2,
    );

    for row in sidebar_layout(section, query) {
        let item = row.section;
        let selected = item == section;
        if selected {
            fill_round(hdc, row.rect, COLORREF(C_ACCENT), 8);
        }
        let tile = RECT {
            left: row.rect.left + 10,
            top: row.rect.top + (SIDEBAR_ITEM_HEIGHT - 20) / 2,
            right: row.rect.left + 30,
            bottom: row.rect.top + (SIDEBAR_ITEM_HEIGHT - 20) / 2 + 20,
        };
        if selected {
            fill_round(hdc, tile, COLORREF(C_CARD), 5);
        } else {
            fill_round(hdc, tile, COLORREF(item.tone()), 5);
        }
        draw_icon(hdc, tile, item.icon(), if selected { item.tone() } else { C_CARD });
        draw_text(
            hdc,
            item.title(),
            RECT {
                left: tile.right + 10,
                top: row.rect.top,
                right: row.rect.right - 8,
                bottom: row.rect.bottom,
            },
            fonts().body,
            COLORREF(if selected { C_CARD } else { C_TEXT }),
            DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX | DT_END_ELLIPSIS,
        );
    }
}

fn draw_header(hdc: HDC, hwnd: HWND, section: Section) {
    let (cursor, len) = {
        let guard = ui().lock().expect("ui lock");
        match guard.as_ref() {
            Some(state) => (state.cursor, state.history.len()),
            None => (0, 1),
        }
    };
    chevron(
        hdc,
        SIDEBAR + 28,
        36,
        -1,
        if cursor > 0 { C_TEXT } else { C_BORDER },
    );
    chevron(
        hdc,
        SIDEBAR + 58,
        36,
        1,
        if cursor + 1 < len { C_TEXT } else { C_BORDER },
    );
    draw_text(
        hdc,
        section.title(),
        RECT {
            left: SIDEBAR + 92,
            top: 18,
            right: content_right(hwnd),
            bottom: 58,
        },
        fonts().title,
        COLORREF(C_TEXT),
        DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX,
    );
}

fn draw_row(hdc: HDC, row: &RowOut) {
    draw_text(
        hdc,
        row.row.label,
        RECT {
            left: row.rect.left + 14,
            top: row.rect.top,
            right: row.rect.right - 120,
            bottom: row.rect.bottom,
        },
        fonts().body,
        COLORREF(C_TEXT),
        DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX | DT_END_ELLIPSIS,
    );
    match &row.row.control {
        Control::Switch(kind) => {
            let on = switch_value(*kind);
            draw_switch(hdc, switch_rect(&row.rect), on);
        }
        Control::Field(_) => {
            let rect = field_rect(&row.rect);
            fill_round(hdc, rect, COLORREF(C_CARD), 6);
            outline_round(hdc, rect, COLORREF(C_BORDER), 6);
        }
        Control::Value(value) => {
            // Read-only information: no disclosure chevron, nothing to open.
            draw_text(
                hdc,
                value,
                RECT {
                    left: row.rect.left + 120,
                    top: row.rect.top,
                    right: row.rect.right - 18,
                    bottom: row.rect.bottom,
                },
                fonts().body,
                COLORREF(C_SECONDARY),
                DT_SINGLELINE | DT_VCENTER | DT_RIGHT | DT_NOPREFIX | DT_END_ELLIPSIS,
            );
        }
        Control::Action(_) | Control::OpenSheet => {
            chevron(hdc, row.rect.right - 18, row.rect.top + ROW / 2, 1, C_SECONDARY);
        }
    }
}

fn switch_value(kind: SwitchKind) -> bool {
    let guard = ui().lock().expect("ui lock");
    let Some(state) = guard.as_ref() else {
        return false;
    };
    kind.value(state)
}

fn draw_sheet(hdc: HDC, hwnd: HWND) {
    let width = client_width(hwnd);
    let height = client_height(hwnd);
    veil(hdc, width, height);

    let card = sheet_rect(hwnd);
    fill_round(hdc, card, COLORREF(C_CARD), 12);
    outline_round(hdc, card, COLORREF(C_BORDER), 12);

    draw_text(
        hdc,
        "Имя устройства",
        RECT {
            left: card.left + 18,
            top: card.top + 12,
            right: card.right - 18,
            bottom: card.top + 40,
        },
        fonts().small,
        COLORREF(C_SECONDARY),
        DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX,
    );
    draw_text(
        hdc,
        "Имя",
        RECT {
            left: card.left + 18,
            top: card.top + 48,
            right: card.right - 240,
            bottom: card.top + 86,
        },
        fonts().body,
        COLORREF(C_TEXT),
        DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX,
    );
    separator(hdc, card.left + 18, card.right - 18, card.top + 90);

    draw_button(hdc, sheet_reset_rect(hwnd), "Сбросить", false);
    separator(hdc, card.left + 18, card.right - 18, card.top + 132);
    draw_text(
        hdc,
        "Так приёмник виден на iPhone и в AirPlay.",
        RECT {
            left: card.left + 18,
            top: card.top + 138,
            right: card.right - 18,
            bottom: card.top + 164,
        },
        fonts().small,
        COLORREF(C_SECONDARY),
        DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX | DT_END_ELLIPSIS,
    );

    draw_button(hdc, sheet_delete_rect(hwnd), "Удалить…", false);
    draw_button(hdc, sheet_done_rect(hwnd), "Готово", true);
}

fn veil(hdc: HDC, width: i32, height: i32) {
    let veil_dc = unsafe { CreateCompatibleDC(hdc) };
    let bitmap = unsafe { CreateCompatibleBitmap(hdc, width.max(1), height.max(1)) };
    let previous = unsafe { SelectObject(veil_dc, HGDIOBJ(bitmap.0)) };
    let area = RECT {
        left: 0,
        top: 0,
        right: width,
        bottom: height,
    };
    unsafe {
        FillRect(veil_dc, &area, brush(COLORREF(0x00000000)));
        let blend = BLENDFUNCTION {
            BlendOp: 0, // AC_SRC_OVER
            BlendFlags: 0,
            SourceConstantAlpha: 96,
            AlphaFormat: 0,
        };
        let _ = AlphaBlend(hdc, 0, 0, width, height, veil_dc, 0, 0, width, height, blend);
        SelectObject(veil_dc, previous);
        let _ = DeleteObject(HGDIOBJ(bitmap.0));
        let _ = DeleteDC(veil_dc);
    }
}

// ---------------------------------------------------------------------------
// Small painters

fn draw_preview(hdc: HDC, rect: RECT) {
    let region = unsafe { CreateRoundRectRgn(rect.left, rect.top, rect.right + 1, rect.bottom + 1, 18, 18) };
    unsafe {
        let _ = SelectClipRgn(hdc, region);
    }

    // Dusk sky: warm at the horizon, cooler above.
    let steps = 96;
    for index in 0..steps {
        let t = index as f32 / (steps - 1) as f32;
        let color = interpolate(0x00B8A186, 0x00A2C4D2, t);
        let band = RECT {
            left: rect.left,
            top: rect.top + index * (rect.bottom - rect.top) / steps,
            right: rect.right,
            bottom: rect.top + (index + 1) * (rect.bottom - rect.top) / steps + 1,
        };
        unsafe {
            FillRect(hdc, &band, brush(COLORREF(color)));
        }
    }

    // Hazy ridges receding into the distance.
    let height = rect.bottom - rect.top;
    let width = rect.right - rect.left;
    let ridge = |base: i32, color: u32, offset: i32| {
        let points = [
            POINT { x: rect.left, y: rect.bottom },
            POINT {
                x: rect.left,
                y: rect.top + height * base / 100,
            },
            POINT {
                x: rect.left + width / 5,
                y: rect.top + height * (base - 8) / 100 + offset,
            },
            POINT {
                x: rect.left + width * 2 / 5,
                y: rect.top + height * base / 100,
            },
            POINT {
                x: rect.left + width * 3 / 5,
                y: rect.top + height * (base - 12) / 100,
            },
            POINT {
                x: rect.left + width * 4 / 5,
                y: rect.top + height * (base - 4) / 100,
            },
            POINT {
                x: rect.right,
                y: rect.top + height * base / 100,
            },
            POINT {
                x: rect.right,
                y: rect.bottom,
            },
        ];
        fill_polygon(hdc, &points, color);
    };
    ridge(58, 0x0050534C, 0);
    ridge(70, 0x0038402F, 6);
    ridge(84, 0x00222C26, 0);

    // A river catching the light.
    let river = [
        POINT {
            x: rect.left + width * 30 / 100,
            y: rect.bottom,
        },
        POINT {
            x: rect.left + width * 52 / 100,
            y: rect.top + height * 66 / 100,
        },
        POINT {
            x: rect.left + width * 62 / 100,
            y: rect.top + height * 66 / 100,
        },
        POINT {
            x: rect.left + width * 74 / 100,
            y: rect.bottom,
        },
    ];
    fill_polygon(hdc, &river, 0x00C4BEA9);

    unsafe {
        let _ = SelectClipRgn(hdc, windows::Win32::Graphics::Gdi::HRGN(0));
        let _ = DeleteObject(HGDIOBJ(region.0));
    }
    outline_round(hdc, rect, COLORREF(C_BORDER), 9);

    // A play badge, as on the wallpaper thumbnails in System Settings.
    let badge = RECT {
        left: rect.right - 40,
        top: rect.bottom - 40,
        right: rect.right - 12,
        bottom: rect.bottom - 12,
    };
    fill_ellipse(hdc, badge, COLORREF(0x00201E1E));
    let cx = (badge.left + badge.right) / 2;
    let cy = (badge.top + badge.bottom) / 2;
    let triangle = [
        POINT { x: cx - 3, y: cy - 6 },
        POINT { x: cx + 6, y: cy },
        POINT { x: cx - 3, y: cy + 6 },
    ];
    fill_polygon(hdc, &triangle, C_CARD);
}

fn draw_icon(hdc: HDC, tile: RECT, icon: Icon, color: u32) {
    let pen = unsafe { CreatePen(PS_SOLID, 2, COLORREF(color)) };
    let previous = unsafe { SelectObject(hdc, HGDIOBJ(pen.0)) };
    let cx = (tile.left + tile.right) / 2;
    let cy = (tile.top + tile.bottom) / 2;
    match icon {
        Icon::Gear => {
            let radius = 5;
            ellipse_outline(
                hdc,
                RECT {
                    left: cx - radius,
                    top: cy - radius,
                    right: cx + radius,
                    bottom: cy + radius,
                },
                COLORREF(color),
                2,
            );
            for (dx, dy) in [(0, -1), (0, 1), (-1, 0), (1, 0)] {
                line(
                    hdc,
                    cx + dx * 5,
                    cy + dy * 5,
                    cx + dx * 7,
                    cy + dy * 7,
                    COLORREF(color),
                    2,
                );
            }
        }
        Icon::AirPlay => {
            let body = RECT {
                left: cx - 6,
                top: cy - 7,
                right: cx + 6,
                bottom: cy + 3,
            };
            outline_round(hdc, body, COLORREF(color), 2);
            let triangle = [
                POINT { x: cx - 4, y: cy + 4 },
                POINT { x: cx + 4, y: cy + 4 },
                POINT { x: cx, y: cy + 8 },
            ];
            fill_polygon(hdc, &triangle, color);
        }
        Icon::Photo => {
            let frame = RECT {
                left: cx - 7,
                top: cy - 6,
                right: cx + 7,
                bottom: cy + 6,
            };
            outline_round(hdc, frame, COLORREF(color), 2);
            fill_ellipse(
                hdc,
                RECT {
                    left: cx - 4,
                    top: cy - 3,
                    right: cx,
                    bottom: cy + 1,
                },
                COLORREF(color),
            );
            let hill = [
                POINT {
                    x: cx - 5,
                    y: cy + 4,
                },
                POINT {
                    x: cx - 1,
                    y: cy - 1,
                },
                POINT { x: cx + 2, y: cy + 2 },
                POINT { x: cx + 4, y: cy },
                POINT { x: cx + 6, y: cy + 4 },
            ];
            fill_polygon(hdc, &hill, color);
        }
        Icon::Clock => {
            let radius = 7;
            ellipse_outline(
                hdc,
                RECT {
                    left: cx - radius,
                    top: cy - radius,
                    right: cx + radius,
                    bottom: cy + radius,
                },
                COLORREF(color),
                2,
            );
            line(hdc, cx, cy, cx, cy - 4, COLORREF(color), 2);
            line(hdc, cx, cy, cx + 4, cy + 2, COLORREF(color), 2);
        }
        Icon::Screen => {
            let frame = RECT {
                left: cx - 8,
                top: cy - 6,
                right: cx + 8,
                bottom: cy + 4,
            };
            outline_round(hdc, frame, COLORREF(color), 2);
            line(hdc, cx, cy + 4, cx, cy + 7, COLORREF(color), 2);
            line(hdc, cx - 4, cy + 7, cx + 4, cy + 7, COLORREF(color), 2);
        }
        Icon::Chip => {
            let body = RECT {
                left: cx - 5,
                top: cy - 5,
                right: cx + 5,
                bottom: cy + 5,
            };
            outline_round(hdc, body, COLORREF(color), 2);
            for offset in [-3, 0, 3] {
                line(hdc, cx - 7, cy + offset, cx - 5, cy + offset, COLORREF(color), 1);
                line(hdc, cx + 5, cy + offset, cx + 7, cy + offset, COLORREF(color), 1);
            }
        }
        Icon::Globe => {
            let radius = 7;
            ellipse_outline(
                hdc,
                RECT {
                    left: cx - radius,
                    top: cy - radius,
                    right: cx + radius,
                    bottom: cy + radius,
                },
                COLORREF(color),
                2,
            );
            line(hdc, cx - radius, cy, cx + radius, cy, COLORREF(color), 1);
            ellipse_outline(
                hdc,
                RECT {
                    left: cx - 3,
                    top: cy - radius,
                    right: cx + 3,
                    bottom: cy + radius,
                },
                COLORREF(color),
                1,
            );
        }
        Icon::Sliders => {
            for knob in [(-4i32, -1i32), (0, 2), (4, -2)] {
                let y = cy + knob.0;
                line(hdc, cx - 7, y, cx + 7, y, COLORREF(color), 1);
                let x = cx + knob.1;
                fill_ellipse(
                    hdc,
                    RECT {
                        left: x - 2,
                        top: y - 2,
                        right: x + 2,
                        bottom: y + 2,
                    },
                    COLORREF(color),
                );
            }
        }
    }
    unsafe {
        SelectObject(hdc, previous);
        let _ = DeleteObject(HGDIOBJ(pen.0));
    }
}

fn chevron(hdc: HDC, x: i32, y: i32, direction: i32, color: u32) {
    let pen = unsafe { CreatePen(PS_SOLID, 2, COLORREF(color)) };
    let previous = unsafe { SelectObject(hdc, HGDIOBJ(pen.0)) };
    unsafe {
        let _ = MoveToEx(hdc, x - 4 * direction, y - 6, None);
        let _ = LineTo(hdc, x + 4 * direction, y);
        let _ = LineTo(hdc, x - 4 * direction, y + 6);
    }
    unsafe {
        SelectObject(hdc, previous);
        let _ = DeleteObject(HGDIOBJ(pen.0));
    }
}

fn draw_switch(hdc: HDC, rect: RECT, on: bool) {
    fill_round(
        hdc,
        rect,
        COLORREF(if on { C_SWITCH_ON } else { C_SWITCH_OFF }),
        (rect.bottom - rect.top) / 2,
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
    fill_ellipse(hdc, knob, COLORREF(C_CARD));
}

fn draw_button(hdc: HDC, rect: RECT, label: &str, primary: bool) {
    fill_round(
        hdc,
        rect,
        COLORREF(if primary { C_ACCENT } else { C_SECONDARY_BUTTON }),
        7,
    );
    if !primary {
        outline_round(hdc, rect, COLORREF(C_BORDER), 7);
    }
    draw_text(
        hdc,
        label,
        rect,
        fonts().body,
        COLORREF(if primary { C_CARD } else { C_TEXT }),
        DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_NOPREFIX,
    );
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

fn outline_round(hdc: HDC, rect: RECT, color: COLORREF, radius: i32) {
    let pen = unsafe { CreatePen(PS_SOLID, 1, color) };
    unsafe {
        let previous_pen = SelectObject(hdc, HGDIOBJ(pen.0));
        let previous_brush = SelectObject(
            hdc,
            GetStockObject(windows::Win32::Graphics::Gdi::NULL_BRUSH),
        );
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
    }
}

fn fill_ellipse(hdc: HDC, rect: RECT, color: COLORREF) {
    let fill = brush(color);
    let pen = unsafe { CreatePen(PS_SOLID, 1, color) };
    unsafe {
        let previous_pen = SelectObject(hdc, HGDIOBJ(pen.0));
        let previous_brush = SelectObject(hdc, HGDIOBJ(fill.0));
        let _ = Ellipse(hdc, rect.left, rect.top, rect.right + 1, rect.bottom + 1);
        SelectObject(hdc, previous_brush);
        SelectObject(hdc, previous_pen);
        let _ = DeleteObject(HGDIOBJ(pen.0));
        let _ = DeleteObject(HGDIOBJ(fill.0));
    }
}

fn ellipse_outline(hdc: HDC, rect: RECT, color: COLORREF, width: i32) {
    let pen = unsafe { CreatePen(PS_SOLID, width, color) };
    unsafe {
        let previous_pen = SelectObject(hdc, HGDIOBJ(pen.0));
        let previous_brush = SelectObject(
            hdc,
            GetStockObject(windows::Win32::Graphics::Gdi::NULL_BRUSH),
        );
        let _ = Ellipse(hdc, rect.left, rect.top, rect.right, rect.bottom);
        SelectObject(hdc, previous_brush);
        SelectObject(hdc, previous_pen);
        let _ = DeleteObject(HGDIOBJ(pen.0));
    }
}

fn fill_polygon(hdc: HDC, points: &[POINT], color: u32) {
    let fill = solid_brush(color);
    unsafe {
        let previous_brush = SelectObject(hdc, HGDIOBJ(fill.0));
        let _ = Polygon(hdc, points);
        SelectObject(hdc, previous_brush);
        let _ = DeleteObject(HGDIOBJ(fill.0));
    }
}

fn line(hdc: HDC, x1: i32, y1: i32, x2: i32, y2: i32, color: COLORREF, width: i32) {
    let pen = unsafe { CreatePen(PS_SOLID, width, color) };
    unsafe {
        let previous = SelectObject(hdc, HGDIOBJ(pen.0));
        let _ = MoveToEx(hdc, x1, y1, None);
        let _ = LineTo(hdc, x2, y2);
        SelectObject(hdc, previous);
        let _ = DeleteObject(HGDIOBJ(pen.0));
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

fn interpolate(from: u32, to: u32, t: f32) -> u32 {
    let channel = |value: u32, shift: u32| ((value >> shift) & 0xFF) as f32;
    let mix = |shift: u32| {
        (channel(from, shift) + (channel(to, shift) - channel(from, shift)) * t).round() as u32
    };
    (mix(0) & 0xFF) | ((mix(8) & 0xFF) << 8) | ((mix(16) & 0xFF) << 16)
}

fn brush(color: COLORREF) -> windows::Win32::Graphics::Gdi::HBRUSH {
    unsafe { CreateSolidBrush(color) }
}

fn solid_brush(color: u32) -> windows::Win32::Graphics::Gdi::HBRUSH {
    unsafe { CreateSolidBrush(COLORREF(color)) }
}

