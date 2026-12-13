//! Mockup of the settings window, built from rust-glass components.
//!
//! ```text
//! cargo run --release                 the window
//! cargo run --release -- --capture out.bmp    one frame, no window
//! ```
//!
//! The window is an ordinary one, without glass or transparency: the two
//! panels around the page are flat, and the glass of rust-glass is what draws
//! the cards and the controls inside them. The title bar is drawn here, not by
//! Windows: the app name on the left, minimize and close on the right, and its
//! height is the height of those buttons.

mod chrome;
mod content;
mod data;
mod state;

use rust_glass::material::Corner;
use rust_glass::context::Cursor;
use rust_glass::prelude::*;
use rust_glass::winit::raw_window_handle::{HasWindowHandle, RawWindowHandle};
use windows::Win32::Foundation::{HINSTANCE, HWND, POINT, RECT};
use windows::Win32::Graphics::Gdi::{HDC, HGDIOBJ};
use windows::Win32::UI::WindowsAndMessaging::HMENU;
use windows::Win32::UI::Input::KeyboardAndMouse::{ReleaseCapture, SetCapture};
use windows::Win32::UI::WindowsAndMessaging::{
    GetCursorPos, GetWindowRect, SetWindowPos, ShowWindow, SW_MINIMIZE, SWP_NOACTIVATE,
    SWP_NOSIZE, SWP_NOZORDER,
};

use state::State;

/// Window size in points.
const SIZE: (f32, f32) = (940.0, 640.0);
const SHADOW: f32 = 28.0;
/// Width of the sidebar.
const SIDEBAR_W: f32 = 224.0;
/// Height of the theme switch at the bottom of the sidebar.
const THEME_H: f32 = 34.0;
/// Radius of the window corners: the sidebar's corner (26 px) plus the gap
/// (14 px) between the sidebar and the window edge, so the two roundings are
/// concentric.
const RADIUS: f32 = 40.0;

struct Mock {
    state: State,
    /// App icon loaded from assets, shown in the sidebar.
    app_icon: Option<ImageId>,
    /// The window, for dragging, rounding and minimizing it. Captured once it
    /// exists.
    hwnd: isize,
    /// The drag in progress, while the title bar is held.
    drag: Option<Drag>,
}

/// A drag of the window by its title bar.
#[derive(Clone, Copy)]
struct Drag {
    /// Cursor position when the drag started, in screen pixels.
    at: (i64, i64),
    /// Window position when the drag started, in screen pixels.
    origin: (i64, i64),
}

impl Mock {
    fn new() -> Self {
        Self { state: State::default(), app_icon: None, hwnd: 0, drag: None }
    }

    /// Starts moving the window with the title bar.
    fn start_drag(&mut self) {
        let Some(origin) = window_pos(self.hwnd) else { return };
        self.drag = Some(Drag { at: cursor_pos(), origin });
        unsafe {
            // Keeps the mouse events coming while the pointer is off the window.
            let _ = SetCapture(HWND(self.hwnd));
        }
    }

    /// Moves the window as far as the cursor went since the drag started.
    fn follow_drag(&mut self, ctx: &mut Context) {
        let Some(d) = self.drag else { return };
        if !ctx.input.down {
            self.drag = None;
            unsafe {
                let _ = ReleaseCapture();
            }
            return;
        }
        let (x, y) = cursor_pos();
        let (dx, dy) = (x - d.at.0, y - d.at.1);
        if dx != 0 || dy != 0 {
            unsafe {
                let _ = SetWindowPos(
                    HWND(self.hwnd),
                    HWND(0),
                    (d.origin.0 + dx) as i32,
                    (d.origin.1 + dy) as i32,
                    0,
                    0,
                    SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE,
                );
            }
        }
        // The window follows the cursor for as long as the bar is held.
        ctx.request_repaint();
    }
}

impl App for Mock {
    fn setup(&mut self, ctx: &mut Context) {
        ctx.theme.dark = false;
        ctx.theme.accent = chrome::ACCENT;
        ctx.theme.body_size = 13.0;
        ctx.theme.caption_size = 11.5;
        ctx.theme.title_size = 20.0;
        ctx.theme.control_height = 36.0;
        ctx.theme.spacing = 12.0;
        // Load the app icon (the one used in the tray) for the sidebar.
        let icon_path = std::path::Path::new("../../app/assets/apple-black.ico");
        if let Ok(img) = image::open(icon_path) {
            // Pick the 32x32 (or nearest) frame.
            let img = img.resize_exact(32, 32, image::imageops::FilterType::Lanczos3).to_rgba8();
            let (w, h) = img.dimensions();
            self.app_icon = Some(ctx.add_image(w, h, img.into_raw()));
        }
    }

    fn window_created(&mut self, window: &rust_glass::winit::window::Window) {
        if let Ok(handle) = window.window_handle() {
            if let RawWindowHandle::Win32(w) = handle.as_raw() {
                self.hwnd = w.hwnd.get();
            }
        }
        // The title bar is drawn by the mockup, so Windows draws none. No
        // shadow, no thick frame: a plain borderless window clipped to 40 px.
        window.set_decorations(false);
        window.set_resizable(false);
        round_window(self.hwnd);
    }

    fn update(&mut self, ctx: &mut Context, _: &FrameInfo) {
        let screen = ctx.screen;

        // Flat window background; no title bar.
        ctx.background().fill(screen, 0.0, chrome::WINDOW_BG);
        // The border of the window itself, in the rounded shape it is clipped to.
        ctx.background().stroke(screen.shrink(0.5), Corner::Radius(RADIUS), 1.0, chrome::BORDER);

        match chrome::window_buttons(ctx) {
            chrome::TitleAction::None => {}
            chrome::TitleAction::Minimize => minimize_window(self.hwnd),
            chrome::TitleAction::Close => std::process::exit(0),
            _ => {}
        }
        self.follow_drag(ctx);

        // Glass sidebar from the rust-glass showcase: a rounded panel with a
        // gap (MARGIN) to the window edge. The window's outer corner radius
        // is the panel's radius plus that gap (concentric).
        let margin = 14.0_f32;
        // Header occupies the top strip (margin + padding + button height +
        // padding); the sidebar starts below it.
        let header_h = margin + 12.0 + ctx.theme.control_height + 12.0;
        let app_icon = self.app_icon;
        // The sidebar panel is full height: its top is the window margin. The
        // app name sits inside it, above the search field.
        let sidebar_rect = Rect {
            min: vec2(margin, margin),
            max: vec2(margin + SIDEBAR_W, screen.max.y - margin),
        };
        let mut mat = ctx.theme.thick;
        mat.dark_edge = 0.0;
        mat.inner_shadow = 0.0;
        mat.shadow = 0.0;
        Panel::new("sidebar", sidebar_rect)
            .corner(26.0)
            .padding(12.0)
            .material(mat)
            .show(ctx, |ui| chrome::sidebar(ui, &mut self.state, app_icon));

        // Variants 1..3 lift the page up so its top lines up with the search
        // field; the shipped layout (0) starts the page below the floating
        // window controls.
        let content_top = if self.state.variant == 0 {
            header_h
        } else {
            header_h + 12.0
        };
        let page = Rect {
            min: vec2(sidebar_rect.max.x + margin, content_top),
            max: vec2(screen.max.x - margin, screen.max.y - margin),
        };
        region(ctx, "content", page, |ui| content::content(ui, &mut self.state));

        // Drag the window by any empty spot: if the pointer went down on a
        // place where no widget claimed it (cursor left at its default),
        // treat the whole window background as a handle.
        if ctx.input.pressed
            && ctx.input.pointer.is_some()
            && ctx.cursor == Cursor::Default
        {
            self.start_drag();
        }
    }
}

fn main() -> Result<(), String> {
    let args: Vec<String> = std::env::args().collect();
    let page = args
        .iter()
        .position(|arg| arg == "--page")
        .and_then(|i| args.get(i + 1))
        .and_then(|n| n.parse::<usize>().ok())
        .map_or(0, |n| n.min(data::SECTIONS.len() - 1));
    let variant = args
        .iter()
        .position(|arg| arg == "--variant")
        .and_then(|i| args.get(i + 1))
        .and_then(|n| n.parse::<u8>().ok())
        .unwrap_or(0);
    if let Some(i) = args.iter().position(|arg| arg == "--capture") {
        let path = args.get(i + 1).map(String::as_str).unwrap_or("settings-mock.bmp");
        return capture(path, page, variant);
    }
    let options = Options {
        title: data::APP_NAME.into(),
        size: SIZE,
        min_size: SIZE,
        ..Default::default()
    };
    let mut app = Mock::new();
    app.state.active = page;
    app.state.variant = variant;
    run(options, app)
}

/// Renders one settled frame without a window and writes it as a BMP.
fn capture(path: &str, page: usize, variant: u8) -> Result<(), String> {
    let (width, height) = (SIZE.0 as u32, SIZE.1 as u32);
    let mut headless = rust_glass::headless::Headless::new(width, height, 1.0)?;
    let mut app = Mock::new();
    app.state.active = page;
    app.state.variant = variant;
    app.setup(&mut headless.ctx);
    headless.settle(&mut app, 1.5);
    let pixels = headless.pixels();
    write_bmp(path, width, height, &pixels)?;
    println!("{path}: {width}x{height}, {}", headless.describe());
    Ok(())
}

/// 24 bit BMP, rows bottom up.
fn write_bmp(path: &str, width: u32, height: u32, rgba: &[u8]) -> Result<(), String> {
    let stride = (width * 3).next_multiple_of(4);
    let image = stride * height;
    let mut out = Vec::with_capacity((54 + image) as usize);
    out.extend_from_slice(b"BM");
    out.extend_from_slice(&(54 + image).to_le_bytes());
    out.extend_from_slice(&[0; 4]);
    out.extend_from_slice(&54u32.to_le_bytes());
    out.extend_from_slice(&40u32.to_le_bytes());
    out.extend_from_slice(&(width as i32).to_le_bytes());
    out.extend_from_slice(&(height as i32).to_le_bytes());
    out.extend_from_slice(&1u16.to_le_bytes());
    out.extend_from_slice(&24u16.to_le_bytes());
    out.extend_from_slice(&0u32.to_le_bytes());
    out.extend_from_slice(&image.to_le_bytes());
    out.extend_from_slice(&2835u32.to_le_bytes());
    out.extend_from_slice(&2835u32.to_le_bytes());
    out.extend_from_slice(&0u32.to_le_bytes());
    out.extend_from_slice(&0u32.to_le_bytes());
    for y in (0..height).rev() {
        let mut row = 0;
        for x in 0..width {
            let i = ((y * width + x) * 4) as usize;
            out.extend_from_slice(&[rgba[i + 2], rgba[i + 1], rgba[i]]);
            row += 3;
        }
        while row < stride {
            out.push(0);
            row += 1;
        }
    }
    std::fs::write(path, out).map_err(|e| e.to_string())
}

/// Gives the window the standard shadow and rounded corners, which Windows
/// only draws for a window that has a frame of its own.
fn round_window(hwnd: isize) {
    if hwnd == 0 {
        return;
    }
    use std::ffi::c_void;
    use windows::Win32::Graphics::Dwm::{
        DwmExtendFrameIntoClientArea, DwmSetWindowAttribute, DWMWINDOWATTRIBUTE,
    };
    use windows::Win32::UI::Controls::MARGINS;
    use windows::Win32::UI::WindowsAndMessaging::{
        SetWindowPos, SWP_FRAMECHANGED, SWP_NOACTIVATE, SWP_NOMOVE, SWP_NOSIZE, SWP_NOZORDER,
    };
    // DWMWA_WINDOW_CORNER_PREFERENCE, DWMWCP_DONOTROUND: Windows 11 only.
    // We clip the window ourselves so the radius is fully custom.
    const CORNER: DWMWINDOWATTRIBUTE = DWMWINDOWATTRIBUTE(33);
    // DWMWA_BORDER_COLOR, the same light gray the window paints, as 0x00BBGGRR.
    const BORDER_COLOR: DWMWINDOWATTRIBUTE = DWMWINDOWATTRIBUTE(34);
    // DWMWCP_DONOTROUND: we clip the window ourselves so the radius is fully custom.
    let dont_round: i32 = 1;
    let border: u32 = 0x00E3_E0E2;
    let margins = MARGINS { cxLeftWidth: 1, cxRightWidth: 1, cyTopHeight: 1, cyBottomHeight: 1 };
    unsafe {
        let h = HWND(hwnd);
        let _ = DwmSetWindowAttribute(h, CORNER, &dont_round as *const _ as *const c_void, 4);
        let _ = DwmSetWindowAttribute(h, BORDER_COLOR, &border as *const _ as *const c_void, 4);
        let _ = DwmExtendFrameIntoClientArea(h, &margins);
        // Clip the window to a rounded rectangle of our own radius.
        use windows::Win32::Graphics::Gdi::{CreateRoundRectRgn, SetWindowRgn};
        use windows::Win32::UI::HiDpi::GetDpiForWindow;
        let dpi = GetDpiForWindow(h).max(96) as f32;
        let scale = dpi / 96.0;
        let r = (RADIUS * scale) as i32;
        let mut rect = windows::Win32::Foundation::RECT::default();
        let _ = windows::Win32::UI::WindowsAndMessaging::GetClientRect(h, &mut rect);
        let region = CreateRoundRectRgn(0, 0, rect.right, rect.bottom, r * 2, r * 2);
        let _ = SetWindowRgn(h, region, true);
        let _ = SetWindowPos(
            h,
            HWND(0),
            0,
            0,
            0,
            0,
            SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE,
        );
    }
}

/// Creates a layered window behind `main_hwnd` that carries the external
/// drop shadow, and fills it with a pre-rendered shadow bitmap.
/// Cursor position in screen pixels.
fn cursor_pos() -> (i64, i64) {
    let mut p = POINT::default();
    unsafe {
        let _ = GetCursorPos(&mut p);
    }
    (p.x as i64, p.y as i64)
}

/// Position of the window in screen pixels.
fn window_pos(hwnd: isize) -> Option<(i64, i64)> {
    if hwnd == 0 {
        return None;
    }
    let mut r = RECT::default();
    unsafe {
        GetWindowRect(HWND(hwnd), &mut r).ok()?;
    }
    Some((r.left as i64, r.top as i64))
}

fn minimize_window(hwnd: isize) {
    if hwnd == 0 {
        return;
    }
    unsafe {
        let _ = ShowWindow(HWND(hwnd), SW_MINIMIZE);
    }
}
