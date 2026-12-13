//! The page on the right: a heading, the preview and the cards of a section.

use rust_glass::prelude::*;

use crate::chrome::{ACCENT, SECONDARY};
use crate::data::{self, Control};
use crate::state::State;

/// A large title for the page. With `badge`, the section icon sits in a
/// tinted rounded tile before it.
fn page_title(ui: &mut Ui, section: &data::Section, badge: bool) {
    let style = TextStyle::new(24.0).weight(Weight::Bold);
    let title = ui.layout_text(section.title, &style);
    let text_color = ui.ctx.theme.text_color();
    if badge {
        let h = title.size.y.max(32.0) + 6.0;
        let r = ui.allocate(vec2(ui.available_width(), h));
        let tile = Rect::from_min_size(vec2(r.min.x, r.center().y - 16.0), vec2(32.0, 32.0));
        ui.painter().fill(tile, Corner::Radius(9.0), ACCENT);
        ui.painter().icon(tile.center(), 19.0, section.icon, Color::WHITE);
        let at = vec2(tile.max.x + 11.0, r.center().y - title.size.y * 0.5);
        ui.painter().text(at, &title, text_color);
    } else {
        let r = ui.allocate(vec2(ui.available_width(), title.size.y + 6.0));
        let at = vec2(r.min.x, r.center().y - title.size.y * 0.5);
        ui.painter().text(at, &title, text_color);
    }
}

/// Draws the page of the active section in the content area.
pub fn content(ui: &mut Ui, state: &mut State) {
    let section = &data::SECTIONS[state.active];
    ScrollArea::new().id("settings-scroll").show(ui, |ui| {
        ui.spacing = 14.0;
        // Proposal layouts put a large page title on top of the cards, so the
        // page has a clear anchor and the empty top band is used.
        if state.variant >= 2 {
            page_title(ui, section, state.variant >= 3);
        }
        // No page title in the shipped layout: the list on the left already
        // says which page this is.
        if section.preview {
            preview(ui);
        }
        for group in section.groups {
            group_card(ui, section.label, group, state);
        }
        ui.space(8.0);
    });
}

/// A card with its rows, separated by hairlines.
fn group_card(ui: &mut Ui, section_label: &'static str, group: &data::Group, state: &mut State) {
    section(ui, group.caption, |ui| {
        ui.spacing = 2.0;
        let last = group.rows.len().saturating_sub(1);
        for (i, row) in group.rows.iter().enumerate() {
            let mut line = SettingsRow::new(row.label);
            if let Some((icon, color)) = data::row_icon(section_label, row.label) {
                line = line.icon(icon, color);
            }
            line.show(ui, |ui| control(ui, &row.control, state));
            if i != last {
                ui.separator();
            }
        }
    });
}

/// The control at the end of a row.
fn control(ui: &mut Ui, control: &Control, state: &mut State) {
    match control {
        Control::Switch(kind) => {
            ui.add(Toggle::new(state.switch(*kind)).tint(ACCENT).scale(0.85));
        }
        Control::Field(key) => {
            if let Some(text) = state.fields.get_mut(key) {
                ui.add(TextEdit::new(text).width(190.0));
            }
        }
        Control::Value(text) => {
            ui.secondary(text);
        }
        Control::Link(text) => {
            ui.secondary(text);
            chevron(ui);
        }
        Control::Action(label) => {
            ui.button(label);
        }
        Control::PrimaryAction(label) => {
            ui.prominent_button(label);
        }
    }
}

/// The disclosure arrow after a link row.
fn chevron(ui: &mut Ui) {
    let r = ui.allocate(vec2(16.0, 16.0));
    ui.painter().icon(r.center(), 13.0, Icon::ChevronRight, SECONDARY);
}

/// The wallpaper and screen saver share one preview: the aerial picture with
/// the clock the saver draws on it.
fn preview(ui: &mut Ui) {
    let r = ui.allocate(vec2(ui.available_width(), 172.0));
    ui.painter().gradient(r, 16.0, Color::hex(0x16232F), Color::hex(0xD99A62), vec2(0.25, 1.0));

    let clock_style = TextStyle::new(46.0).weight(Weight::Semibold);
    let clock = ui.layout_text("12:59", &clock_style);
    let clock_at = vec2(r.center().x - clock.size.x * 0.5, r.center().y - clock.size.y * 0.62);
    ui.painter().text(clock_at, &clock, Color::white(0.94));

    let date = ui.layout_text("Tuesday, December 8", &TextStyle::new(13.0));
    let date_at = vec2(r.center().x - date.size.x * 0.5, r.center().y + 26.0);
    ui.painter().text(date_at, &date, Color::white(0.72));

    ui.caption("Aerial · Lake Tahoe · 1920×1080 · 30 fps");
}
