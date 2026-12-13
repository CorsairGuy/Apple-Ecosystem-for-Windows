//! Title bar and sidebar: the parts around the page.

use rust_glass::context::Cursor;
use rust_glass::prelude::*;

use crate::data;
use crate::state::State;

/// Height of the title bar: the height of its buttons, with no empty space
/// above or below them. Change it together with the buttons.
pub const TITLE_H: f32 = 32.0;
const BUTTON_W: f32 = 46.0;

pub const WINDOW_BG: Color = Color::hex(0xE2E1E5);
pub const CHROME_BG: Color = Color::hex(0xEAE9EB);
pub const BORDER: Color = Color::hex(0xE2E0E3);
pub const ACCENT: Color = Color::hex(0x5B5CF0);
pub const TEXT: Color = Color::hex(0x1F1D1D);
pub const SECONDARY: Color = Color::hex(0x807D80);

/// What the user asked of the window while drawing the title bar.
pub enum TitleAction {
    None,
    /// The bar was pressed: the window should start moving.
    Drag,
    Minimize,
    Close,
}

/// Floating window controls on the right, vertically aligned with the search
/// field in the sidebar. No title bar is drawn at all. Uses rust-glass icon
/// buttons.
pub fn window_buttons(ctx: &mut Context) -> TitleAction {
    // Window controls in their own top row, with the same 12 px inset as the
    // sidebar's padding.
    let inset = 12.0;
    let btn_h = ctx.theme.control_height;
    let gap = 8.0;
    let mut action = TitleAction::None;
    // Minimize: tinted glass button (gray).
    let min_right = ctx.screen.max.x - (inset + btn_h + gap);
    let min_rect = Rect {
        min: vec2(min_right - btn_h, inset),
        max: vec2(min_right, inset + btn_h),
    };
    region(ctx, "winmin", min_rect, |ui| {
        ui.spacing = 0.0;
        if ui.add(Button::icon_only(Icon::Minus).tinted(Color::hex(0x8E8E93))).clicked() {
            action = TitleAction::Minimize;
        }
    });
    // Close: rust-glass tinted (red) glass button.
    let close_rect_right = ctx.screen.max.x - inset;
    let close_rect = Rect {
        min: vec2(close_rect_right - btn_h, inset),
        max: vec2(close_rect_right, inset + btn_h),
    };
    region(ctx, "winclose", close_rect, |ui| {
        ui.spacing = 0.0;
        if ui.add(Button::icon_only(Icon::Close).tinted(Color::hex(0xE81123))).clicked() {
            action = TitleAction::Close;
        }
    });
    let _ = (BUTTON_W, Cursor::Default);
    let _ = (BUTTON_W, Cursor::Default);
    action
}

/// The app name at the top of the sidebar: the tray icon and "for Windows",
/// on the same columns as the menu icons and their labels.
fn sidebar_title(ui: &mut Ui, app_icon: Option<ImageId>) {
    let r = ui.allocate(vec2(ui.available_width(), 28.0));
    let style = TextStyle::new(ui.ctx.theme.body_size).weight(Weight::Semibold);
    let text = ui.layout_text("for Windows", &style);
    let tc = ui.ctx.theme.text_color();
    let mut p = ui.painter();
    if let Some(id) = app_icon {
        p.image(
            Rect::from_center_size(vec2(r.min.x + 20.0, r.center().y), vec2(18.0, 18.0)),
            Corner::Radius(4.0),
            id,
            Rect::from_min_size(vec2(0.0, 0.0), vec2(1.0, 1.0)),
            Color::WHITE,
        );
    }
    p.text(vec2(r.min.x + 40.0, r.center().y - text.size.y * 0.5), &text, tc);
}

/// Search first, then the sections, then AirDrop which cannot be opened yet.
pub fn sidebar(ui: &mut Ui, state: &mut State, app_icon: Option<ImageId>) {
    ui.spacing = 0.0;
    sidebar_title(ui, app_icon);
    ui.space(8.0);
    ui.add(
        TextEdit::new(&mut state.query)
            .hint("Поиск")
            .search()
            .glass()
            .height(36.0),
    );
    ui.space(8.0);

    let needle = state.query.trim().to_lowercase();
    let items: Vec<(Icon, &'static str)> = data::SECTIONS
        .iter()
        .filter(|s| needle.is_empty() || s.label.to_lowercase().contains(&needle))
        .map(|s| (s.icon, s.label))
        .collect();
    if items.is_empty() {
        ui.caption("Ничего не найдено");
    } else {
        let current = data::SECTIONS[state.active].label;
        let mut index = items.iter().position(|(_, label)| *label == current).unwrap_or(0);
        if nav_list(ui, &mut index, &items) {
            if let Some(found) = data::SECTIONS.iter().position(|s| s.label == items[index].1) {
                state.active = found;
            }
        }
    }

    ui.space(4.0);
    if needle.is_empty() || "airdrop".contains(&needle) {
        soon_row(ui, Icon::AirDrop, "AirDrop");
    }

    let footer = Rect {
        min: vec2(ui.max_rect.min.x, ui.max_rect.max.y - 34.0),
        max: ui.max_rect.max,
    };
    ui.in_rect("theme", footer, |ui| {
        ui.add(Segmented::new(&mut state.theme, &["Auto", "Light", "Dark"]).width(footer.width()));
    });
}

/// A section that stays in the sidebar but cannot be opened yet.
fn soon_row(ui: &mut Ui, icon: Icon, label: &str) {
    let w = ui.available_width();
    let r = ui.allocate(vec2(w, 36.0));
    let style = TextStyle::new(ui.ctx.theme.body_size).weight(Weight::Medium);
    let text = ui.layout_text(label, &style);
    let mut note_style = TextStyle::new(ui.ctx.theme.caption_size);
    note_style = note_style.weight(Weight::Medium);
    let note = ui.layout_text("скоро", &note_style);
    let muted = SECONDARY.fade(0.55);
    let mut p = ui.painter();
    p.icon(vec2(r.min.x + 20.0, r.center().y), 18.0, icon, muted.fade(0.75));
    p.text(vec2(r.min.x + 40.0, r.center().y - text.size.y * 0.5), &text, muted);
    p.text(vec2(r.max.x - note.size.x - 6.0, r.center().y - note.size.y * 0.5), &note, muted.fade(0.8));
}