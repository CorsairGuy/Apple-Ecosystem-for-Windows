//! The user-visible configuration.
//!
//! The field set is deliberately provisional: it covers what the host needs
//! to run today. It is not the final settings design.

use std::fs;
use std::path::{Path, PathBuf};

use wallpaper_core::engine::EngineConfig;
use wallpaper_core::session::Mode;

/// Apple's own aerial catalog (tvOS 16): 114 clips, each with a 1080p H.264
/// variant. It is the source an Apple TV uses, so a fresh install plays Apple's
/// aerials without a local file.
pub const APPLE_CATALOG: &str = "https://sylvan.apple.com/Aerials/resources-16.tar";

#[derive(Clone, Debug)]
pub struct Config {
    pub item: String,
    pub saver_item: String,
    pub mode: String,
    pub idle_seconds: f64,
    pub catalog: String,
    pub day_manifest: String,
    pub state_dir: PathBuf,
    pub cache_dir: PathBuf,
    pub cache_limit_mb: f64,
    pub prefetch: usize,
    pub primary_only: bool,
    pub offline: bool,
    pub airplay_enabled: bool,
    /// The name the receiver shows on an iPhone, as an Apple TV shows its room.
    pub airplay_name: String,
    pub airplay_port: u16,
    pub airplay_audio: String,
    /// Shared visual layers. They are also written to `overlay.ini`, which the
    /// saver and the separate AirPlay/HLS processes read.
    pub overlay_clock: bool,
    pub overlay_date: bool,
    pub overlay_music: bool,
    pub overlay_progress: bool,
    pub overlay_saver: bool,
    pub overlay_mirroring: bool,
    pub overlay_player: bool,
    /// -1 follows the locale, 0 forces 12-hour, 1 forces 24-hour.
    pub overlay_hour24: i32,
    pub overlay_locale: String,
    /// Minutes east of UTC; `None` follows the system time zone.
    pub overlay_timezone_minutes: Option<i32>,
    pub overlay_transition_ms: i32,
    pub overlay_opacity: i32,
}

impl Default for Config {
    fn default() -> Self {
        Config {
            item: String::new(),
            saver_item: String::new(),
            mode: "live".to_string(),
            idle_seconds: 300.0,
            catalog: String::new(),
            day_manifest: String::new(),
            state_dir: default_dir(),
            cache_dir: default_dir().join("cache"),
            cache_limit_mb: 4096.0,
            prefetch: 2,
            primary_only: false,
            offline: false,
            airplay_enabled: true,
            airplay_name: "DEXP".to_string(),
            airplay_port: 7123,
            airplay_audio: "default".to_string(),
            overlay_clock: true,
            overlay_date: true,
            overlay_music: true,
            overlay_progress: true,
            overlay_saver: true,
            overlay_mirroring: true,
            overlay_player: true,
            overlay_hour24: -1,
            overlay_locale: String::new(),
            overlay_timezone_minutes: None,
            overlay_transition_ms: 560,
            overlay_opacity: 245,
        }
    }
}

/// The application's own data folder; the wallpaper keeps its state in the
/// `wallpaper` subfolder, logs and helpers sit beside it.
pub fn app_dir() -> PathBuf {
    std::env::var_os("LOCALAPPDATA")
        .map(PathBuf::from)
        .unwrap_or_else(std::env::temp_dir)
        .join("AppleEcosystem")
}

pub fn default_dir() -> PathBuf {
    app_dir().join("wallpaper")
}

pub fn default_path() -> PathBuf {
    std::env::var_os("APPLE_ECOSYSTEM_CONFIG")
        .map(PathBuf::from)
        .unwrap_or_else(|| default_dir().join("wallpaper.ini"))
}

impl Config {
    pub fn load(path: &Path) -> Config {
        let mut config = Config::default();
        let Ok(text) = fs::read_to_string(path) else {
            return config;
        };
        for line in text.lines() {
            let line = line.trim();
            if line.is_empty() || line.starts_with('#') || line.starts_with(';') {
                continue;
            }
            let Some((key, value)) = line.split_once('=') else {
                continue;
            };
            let key = key.trim().to_lowercase();
            let value = value.trim();
            match key.as_str() {
                "item" => config.item = value.to_string(),
                "saver_item" => config.saver_item = value.to_string(),
                "mode" => config.mode = value.to_lowercase(),
                "idle_seconds" => {
                    config.idle_seconds = value.parse().unwrap_or(config.idle_seconds)
                }
                "catalog" => config.catalog = value.to_string(),
                "day_manifest" => config.day_manifest = value.to_string(),
                "state_dir" if !value.is_empty() => config.state_dir = PathBuf::from(value),
                "cache_dir" if !value.is_empty() => config.cache_dir = PathBuf::from(value),
                "cache_limit_mb" => {
                    config.cache_limit_mb = value.parse().unwrap_or(config.cache_limit_mb)
                }
                "prefetch" => config.prefetch = value.parse().unwrap_or(config.prefetch),
                "primary_only" => config.primary_only = truthy(value),
                "offline" => config.offline = truthy(value),
                "airplay_enabled" => config.airplay_enabled = truthy(value),
                "airplay_name" => {
                    if !value.trim().is_empty() {
                        config.airplay_name = value.trim().to_string();
                    }
                }
                "airplay_port" => config.airplay_port = value.parse().unwrap_or(config.airplay_port),
                "airplay_audio" => config.airplay_audio = value.to_string(),
                "overlay_clock" => config.overlay_clock = truthy(value),
                "overlay_date" => config.overlay_date = truthy(value),
                "overlay_music" => config.overlay_music = truthy(value),
                "overlay_progress" => config.overlay_progress = truthy(value),
                "overlay_saver" => config.overlay_saver = truthy(value),
                "overlay_mirroring" => config.overlay_mirroring = truthy(value),
                "overlay_player" => config.overlay_player = truthy(value),
                "overlay_hour24" => {
                    config.overlay_hour24 = match value.to_ascii_lowercase().as_str() {
                        "auto" => -1,
                        "12" => 0,
                        "24" => 1,
                        _ => value.parse().unwrap_or(config.overlay_hour24),
                    }
                }
                "overlay_locale" => config.overlay_locale = value.to_string(),
                "overlay_timezone_minutes" => {
                    config.overlay_timezone_minutes = if value.eq_ignore_ascii_case("auto") {
                        None
                    } else {
                        value.parse().ok()
                    }
                }
                "overlay_transition_ms" => {
                    config.overlay_transition_ms = value.parse().unwrap_or(config.overlay_transition_ms)
                }
                "overlay_opacity" => {
                    config.overlay_opacity = value.parse().unwrap_or(config.overlay_opacity)
                }
                _ => {}
            }
        }
        if config.cache_dir.as_os_str().is_empty() {
            config.cache_dir = config.state_dir.join("cache");
        }
        config
    }

    pub fn save(&self, path: &Path) -> std::io::Result<()> {
        if let Some(parent) = path.parent() {
            fs::create_dir_all(parent)?;
        }
        let text = format!(
            "# Apple Ecosystem wallpaper\n\
             item={}\n\
             saver_item={}\n\
             mode={}\n\
             idle_seconds={}\n\
             catalog={}\n\
             day_manifest={}\n\
             state_dir={}\n\
             cache_dir={}\n\
             cache_limit_mb={}\n\
             prefetch={}\n\
             primary_only={}\n\
             offline={}\n\
             airplay_enabled={}\n\
             airplay_name={}\n\
             airplay_port={}\n\
             airplay_audio={}\n\
             overlay_clock={}\n\
             overlay_date={}\n\
             overlay_music={}\n\
             overlay_progress={}\n\
             overlay_saver={}\n\
             overlay_mirroring={}\n\
             overlay_player={}\n\
             overlay_hour24={}\n\
             overlay_locale={}\n\
             overlay_timezone_minutes={}\n\
             overlay_transition_ms={}\n\
             overlay_opacity={}\n",
            self.item,
            self.saver_item,
            self.mode,
            self.idle_seconds,
            self.catalog,
            self.day_manifest,
            self.state_dir.display(),
            self.cache_dir.display(),
            self.cache_limit_mb,
            self.prefetch,
            self.primary_only as i32,
            self.offline as i32,
            self.airplay_enabled as i32,
            self.airplay_name,
            self.airplay_port,
            self.airplay_audio,
            self.overlay_clock as i32,
            self.overlay_date as i32,
            self.overlay_music as i32,
            self.overlay_progress as i32,
            self.overlay_saver as i32,
            self.overlay_mirroring as i32,
            self.overlay_player as i32,
            self.overlay_hour24,
            self.overlay_locale,
            self.overlay_timezone_minutes
                .map(|minutes| minutes.to_string())
                .unwrap_or_else(|| "auto".to_string()),
            self.overlay_transition_ms,
            self.overlay_opacity,
        );
        fs::write(path, text)?;
        fs::write(path.with_file_name("overlay.ini"), self.overlay_ini())
    }

    /// The file read by `wallpaper/native/overlay.c`. It contains appearance
    /// only; now-playing data is published separately by the receiver.
    pub fn overlay_ini(&self) -> String {
        format!(
            "clock={}\n\
             date={}\n\
             music={}\n\
             progress={}\n\
             on_saver={}\n\
             on_mirroring={}\n\
             on_player={}\n\
             hour24={}\n\
             locale={}\n\
             timezone_minutes={}\n\
             transition_ms={}\n\
             opacity={}\n",
            self.overlay_clock as i32,
            self.overlay_date as i32,
            self.overlay_music as i32,
            self.overlay_progress as i32,
            self.overlay_saver as i32,
            self.overlay_mirroring as i32,
            self.overlay_player as i32,
            self.overlay_hour24,
            self.overlay_locale,
            self.overlay_timezone_minutes
                .map(|minutes| minutes.to_string())
                .unwrap_or_else(|| "auto".to_string()),
            self.overlay_transition_ms,
            self.overlay_opacity,
        )
    }

    pub fn engine(&self) -> EngineConfig {
        // Nothing configured: take the clips from Apple's CDN, the way an Apple
        // TV does, instead of waiting for a local file. A local item still wins,
        // and an explicit catalog or day pack is used as it is.
        let apple = self.catalog.is_empty()
            && self.item.is_empty()
            && self.day_manifest.is_empty();
        let catalog = if apple {
            APPLE_CATALOG.to_string()
        } else {
            self.catalog.clone()
        };
        // A remote catalog is never downloaded by the engine: the host buffers
        // each clip in memory and plays it from there.
        let streaming = apple || catalog.starts_with("http");
        EngineConfig {
            item: self.item.clone(),
            saver_item: self.saver_item.clone(),
            mode: match self.mode.as_str() {
                "static" => Mode::Static,
                "saver" => Mode::Saver,
                _ => Mode::Live,
            },
            idle_seconds: self.idle_seconds,
            primary_only: self.primary_only,
            state_dir: self.state_dir.clone(),
            catalog,
            cache_dir: self.cache_dir.clone(),
            cache_limit_mb: self.cache_limit_mb,
            prefetch: self.prefetch,
            offline: self.offline,
            stream: streaming,
            day_manifest: if self.day_manifest.is_empty() {
                PathBuf::new()
            } else {
                PathBuf::from(&self.day_manifest)
            },
            ..EngineConfig::default()
        }
    }
}

fn truthy(value: &str) -> bool {
    matches!(value.to_lowercase().as_str(), "1" | "true" | "yes" | "on")
}

#[cfg(test)]
mod tests {
    use super::*;

    fn temp_path() -> PathBuf {
        std::env::temp_dir().join(format!("wallpaper-config-{}", std::process::id()))
    }

    #[test]
    fn defaults_are_usable() {
        let config = Config::default();
        assert_eq!(config.mode, "live");
        assert!(config.idle_seconds > 0.0);
        assert!(!config.state_dir.as_os_str().is_empty());
        assert_eq!(config.engine().mode, Mode::Live);
    }

    #[test]
    fn roundtrip_keeps_fields() {
        let directory = temp_path();
        let _ = fs::remove_dir_all(&directory);
        let path = directory.join("wallpaper.ini");
        let mut config = Config::default();
        config.item = r"C:\media\aerial.mp4".to_string();
        config.saver_item = r"C:\media\saver.mp4".to_string();
        config.mode = "static".to_string();
        config.idle_seconds = 42.5;
        config.catalog = "https://example.invalid/videos.json".to_string();
        config.day_manifest = r"C:\media\day.json".to_string();
        config.cache_limit_mb = 128.0;
        config.prefetch = 3;
        config.primary_only = true;
        config.offline = true;
        config.overlay_clock = false;
        config.overlay_music = false;
        config.overlay_hour24 = 1;
        config.overlay_timezone_minutes = Some(180);

        config.save(&path).expect("save");
        let loaded = Config::load(&path);
        assert_eq!(loaded.item, config.item);
        assert_eq!(loaded.saver_item, config.saver_item);
        assert_eq!(loaded.mode, "static");
        assert_eq!(loaded.idle_seconds, 42.5);
        assert_eq!(loaded.catalog, config.catalog);
        assert_eq!(loaded.day_manifest, config.day_manifest);
        assert_eq!(loaded.cache_limit_mb, 128.0);
        assert_eq!(loaded.prefetch, 3);
        assert!(loaded.primary_only);
        assert!(loaded.offline);
        assert!(!loaded.overlay_clock);
        assert!(!loaded.overlay_music);
        assert_eq!(loaded.overlay_hour24, 1);
        assert_eq!(loaded.overlay_timezone_minutes, Some(180));
        let overlay = fs::read_to_string(directory.join("overlay.ini")).expect("overlay.ini");
        assert!(overlay.contains("clock=0"));
        assert!(overlay.contains("timezone_minutes=180"));
        let _ = fs::remove_dir_all(&directory);
    }

    #[test]
    fn missing_file_falls_back_to_defaults() {
        let config = Config::load(Path::new(r"C:\this\path\does\not\exist.ini"));
        assert_eq!(config.mode, "live");
        assert_eq!(config.prefetch, 2);
    }

    #[test]
    fn engine_maps_mode_and_empty_day() {
        let mut config = Config::default();
        config.mode = "saver".to_string();
        assert_eq!(config.engine().mode, Mode::Saver);
        assert!(config.engine().day_manifest.as_os_str().is_empty());
        config.mode = "unknown".to_string();
        assert_eq!(config.engine().mode, Mode::Live);
    }
}
