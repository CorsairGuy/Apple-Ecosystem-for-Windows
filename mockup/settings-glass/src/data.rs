//! What the settings window shows, as data.
//!
//! The rows below are the same content the app's settings window has today,
//! regrouped the way the redesign asks for: wallpapers and the screen saver in
//! one section, AirPlay only in its own section, the device name in General.

use rust_glass::{Color, Icon};

/// Name in the title bar.
pub const APP_NAME: &str = "Apple Ecosystem";
/// Read only version line.
pub const APP_VERSION: &str = "AirPlay + Aerial · 0.1.0";

/// A switch that keeps its state in [`State`](crate::state::State).
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Kind {
    AirPlay,
    Live,
    Primary,
    Offline,
}

/// The control at the end of a row.
pub enum Control {
    /// On and off.
    Switch(Kind),
    /// Editable text, stored under this key.
    Field(&'static str),
    /// Read only text.
    Value(&'static str),
    /// Read only text that opens a sheet.
    Link(&'static str),
    /// A button.
    Action(&'static str),
    /// The accented button of a section.
    PrimaryAction(&'static str),
}

/// One line of a card.
pub struct Row {
    /// Name of the row.
    pub label: &'static str,
    /// What sits at its end.
    pub control: Control,
}

/// A card with a caption.
pub struct Group {
    /// Caption shown above the card.
    pub caption: &'static str,
    /// Lines of the card.
    pub rows: &'static [Row],
}

/// One entry of the sidebar and its page.
pub struct Section {
    /// Name in the sidebar.
    pub label: &'static str,
    /// Icon in the sidebar.
    pub icon: Icon,
    /// Heading of the page.
    pub title: &'static str,
    /// Cards of the page.
    pub groups: &'static [Group],
    /// Whether the page starts with the wallpaper preview.
    pub preview: bool,
}

/// Starting text of the editable fields.
pub const FIELDS: &[(&str, &str)] = &[
    ("port", "7000"),
    ("audio", "Динамики (Realtek)"),
    ("item", "lake-tahoe.mp4"),
    ("catalog", "%LOCALAPPDATA%\\Aerial"),
    ("idle", "30"),
    ("cache", "2048"),
    ("prefetch", "3"),
];

/// The sidebar, in order.
pub static SECTIONS: &[Section] = &[
    Section {
        label: "Общие",
        icon: Icon::Gear,
        title: "Общие",
        preview: false,
        groups: &[
            Group {
                caption: "Устройство",
                rows: &[
                    Row { label: "Имя устройства", control: Control::Link("Кабинет · Apple Ecosystem") },
                ],
            },
            Group {
                caption: "Сведения",
                rows: &[
                    Row { label: "Версия", control: Control::Value(APP_VERSION) },
                    Row { label: "Источник обоев", control: Control::Value("Apple CDN") },
                ],
            },
        ],
    },
    Section {
        label: "AirPlay",
        icon: Icon::AirPlay,
        title: "AirPlay",
        preview: false,
        groups: &[
            Group {
                caption: "Приём",
                rows: &[
                    Row { label: "Приёмник AirPlay", control: Control::Switch(Kind::AirPlay) },
                    Row { label: "Порт", control: Control::Field("port") },
                    Row { label: "Аудиоустройство", control: Control::Field("audio") },
                ],
            },
            Group {
                caption: "Обслуживание",
                rows: &[
                    Row { label: "Перезапустить AirPlay", control: Control::Action("Перезапустить") },
                    Row { label: "Профиль", control: Control::Value("DEXP · OLED55C4RLA") },
                ],
            },
        ],
    },
    Section {
        label: "Обои и заставка",
        icon: Icon::Photo,
        title: "Обои и заставка",
        preview: true,
        groups: &[
            Group {
                caption: "Обои",
                rows: &[
                    Row { label: "Видео или кадр", control: Control::Field("item") },
                    Row { label: "Каталог", control: Control::Field("catalog") },
                    Row { label: "Видео на рабочем столе", control: Control::Switch(Kind::Live) },
                    Row { label: "Только основной монитор", control: Control::Switch(Kind::Primary) },
                ],
            },
            Group {
                caption: "Заставка",
                rows: &[
                    Row { label: "Экранная заставка", control: Control::Link("Aerial с часами") },
                    Row { label: "Запуск по простою, с", control: Control::Field("idle") },
                    Row { label: "Показать сейчас", control: Control::PrimaryAction("Показать") },
                ],
            },
        ],
    },
    Section {
        label: "Мониторы",
        icon: Icon::Monitor,
        title: "Мониторы",
        preview: false,
        groups: &[Group {
            caption: "Рабочий стол",
            rows: &[
                Row { label: "Видео на рабочем столе", control: Control::Switch(Kind::Live) },
                Row { label: "Только основной монитор", control: Control::Switch(Kind::Primary) },
                Row { label: "Подключено мониторов", control: Control::Value("1 · 1920×1080") },
            ],
        }],
    },
    Section {
        label: "Память",
        icon: Icon::Storage,
        title: "Память",
        preview: false,
        groups: &[Group {
            caption: "Кэш и предзагрузка",
            rows: &[
                Row { label: "Размер кэша, МБ", control: Control::Field("cache") },
                Row { label: "Предзагрузка, роликов", control: Control::Field("prefetch") },
                Row { label: "Каталог кэша", control: Control::Value("…\\Aerial\\cache") },
            ],
        }],
    },
    Section {
        label: "Сеть",
        icon: Icon::Network,
        title: "Сеть",
        preview: false,
        groups: &[Group {
            caption: "Загрузка роликов",
            rows: &[
                Row { label: "Автономно, без сети", control: Control::Switch(Kind::Offline) },
                Row { label: "Маршрут загрузки", control: Control::Value("напрямую") },
                Row { label: "Каталог Apple", control: Control::Value("resources-16.tar") },
            ],
        }],
    },
    Section {
        label: "Диагностика",
        icon: Icon::Diagnostics,
        title: "Диагностика",
        preview: false,
        groups: &[
            Group {
                caption: "Управление",
                rows: &[
                    Row { label: "Перезапустить обои", control: Control::Action("Перезапустить") },
                    Row { label: "Перезапустить AirPlay", control: Control::Action("Перезапустить") },
                    Row { label: "Пауза / продолжить", control: Control::Action("Пауза") },
                    Row { label: "Показать заставку", control: Control::Action("Показать") },
                ],
            },
            Group {
                caption: "Журналы",
                rows: &[
                    Row { label: "Журнал обоев", control: Control::Link("host.log") },
                    Row { label: "Журнал AirPlay", control: Control::Link("airplay.log") },
                ],
            },
        ],
    },
];

/// The colored icon of a row, as Apple's settings draw them.
pub fn row_icon(section: &str, label: &str) -> Option<(Icon, Color)> {
    if label == "Приёмник AirPlay" {
        return Some(if section == "AirPlay" {
            (Icon::AirPlay, Color::hex(0x5E5CE6))
        } else {
            (Icon::Window, Color::hex(0x8E8E93))
        });
    }
    let (icon, color) = match label {
        // General
        "Имя устройства" => (Icon::User, Color::hex(0x0A84FF)),

        "Версия" => (Icon::Info, Color::hex(0x8E8E93)),
        "Источник обоев" => (Icon::Download, Color::hex(0x8E8E93)),
        // AirPlay
        "Порт" => (Icon::Sliders, Color::hex(0x8E8E93)),
        "Аудиоустройство" => (Icon::Volume, Color::hex(0xFF375F)),
        "Перезапустить AirPlay" => (Icon::AirPlay, Color::hex(0xFF9F0A)),
        "Профиль" => (Icon::Window, Color::hex(0x8E8E93)),
        // Wallpapers
        "Видео или кадр" => (Icon::Photo, Color::hex(0x40C8E0)),
        "Каталог" => (Icon::Folder, Color::hex(0x0A84FF)),
        "Видео на рабочем столе" => (Icon::Play, Color::hex(0x30D158)),
        "Только основной монитор" => (Icon::Window, Color::hex(0x8E8E93)),
        "Экранная заставка" => (Icon::Moon, Color::hex(0x5E5CE6)),
        "Запуск по простою, с" => (Icon::Sliders, Color::hex(0x8E8E93)),
        "Показать сейчас" => (Icon::Play, Color::hex(0x30D158)),
        // Monitors
        "Подключено мониторов" => (Icon::Window, Color::hex(0x0A84FF)),
        // Memory
        "Размер кэша, МБ" => (Icon::Layers, Color::hex(0xBF5AF2)),
        "Предзагрузка, роликов" => (Icon::Download, Color::hex(0x0A84FF)),
        "Каталог кэша" => (Icon::Folder, Color::hex(0xFF9F0A)),
        // Network
        "Автономно, без сети" => (Icon::Wifi, Color::hex(0x0A84FF)),
        "Маршрут загрузки" => (Icon::Link, Color::hex(0x8E8E93)),
        "Каталог Apple" => (Icon::Download, Color::hex(0x40C8E0)),
        // Diagnostics
        "Перезапустить обои" => (Icon::Photo, Color::hex(0x40C8E0)),
        "Пауза / продолжить" => (Icon::Pause, Color::hex(0xFF9F0A)),
        "Показать заставку" => (Icon::Moon, Color::hex(0x5E5CE6)),
        "Журнал обоев" => (Icon::Folder, Color::hex(0x8E8E93)),
        "Журнал AirPlay" => (Icon::Folder, Color::hex(0x8E8E93)),
        _ => return None,
    };
    Some((icon, color))
}
