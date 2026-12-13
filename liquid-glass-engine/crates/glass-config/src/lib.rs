//! Configuration for the Liquid Glass engine.
//!
//! Two levels: [`EngineConfig`] (global) and [`ElementConfig`] (per-element),
//! with partial patches ([`ElementConfigPatch`]) that only touch supplied fields.

use serde::{Deserialize, Serialize};
use thiserror::Error;

#[derive(Debug, Error)]
pub enum ConfigError {
    #[error("invalid value: {0}")]
    Invalid(String),
    #[error("serde error: {0}")]
    Serde(String),
}

/// Theme mode.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, Default)]
#[serde(rename_all = "snake_case")]
pub enum ThemeMode {
    #[default]
    Auto,
    Light,
    Dark,
}

/// Performance tier.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, Default)]
#[serde(rename_all = "snake_case")]
pub enum PerformanceTier {
    Quality,
    #[default]
    Balanced,
    Low,
}

/// Global engine configuration.
#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(default)]
pub struct EngineConfig {
    pub theme: ThemeMode,
    pub transparency: f32,
    pub reduce_transparency: bool,
    pub increase_contrast: bool,
    pub reduce_motion: bool,
    pub light_angle_deg: f32,
    pub performance: PerformanceTier,
    pub max_blur_px: u32,
    pub idle_render: bool,
    pub glass_on_glass: bool,
    pub adapt_to_content: bool,
}

impl Default for EngineConfig {
    fn default() -> Self {
        Self {
            theme: ThemeMode::Auto,
            transparency: 1.0,
            reduce_transparency: false,
            increase_contrast: false,
            reduce_motion: false,
            light_angle_deg: 45.0,
            performance: PerformanceTier::Balanced,
            max_blur_px: 24,
            idle_render: true,
            glass_on_glass: true,
            adapt_to_content: true,
        }
    }
}

impl EngineConfig {
    pub fn validate(&mut self) {
        self.transparency = self.transparency.clamp(0.0, 1.0);
        self.max_blur_px = self.max_blur_px.clamp(0, 128);
        self.light_angle_deg = self.light_angle_deg.rem_euclid(360.0);
    }

    pub fn from_toml(s: &str) -> Result<Self, ConfigError> {
        let mut c: Self = toml::from_str(s).map_err(|e| ConfigError::Serde(e.to_string()))?;
        c.validate();
        Ok(c)
    }

    pub fn to_toml(&self) -> Result<String, ConfigError> {
        toml::to_string_pretty(self).map_err(|e| ConfigError::Serde(e.to_string()))
    }

    pub fn from_json(s: &str) -> Result<Self, ConfigError> {
        let mut c: Self = serde_json::from_str(s).map_err(|e| ConfigError::Serde(e.to_string()))?;
        c.validate();
        Ok(c)
    }

    pub fn to_json(&self) -> Result<String, ConfigError> {
        serde_json::to_string_pretty(self).map_err(|e| ConfigError::Serde(e.to_string()))
    }
}

/// Preset.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, Default)]
#[serde(rename_all = "snake_case")]
pub enum Preset {
    #[default]
    Regular,
    Clear,
    Tinted,
    Identity,
    ClearBar,
}

/// Shape spec.
#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum ShapeSpec {
    Rounded {
        radius: f32,
        smoothing: f32,
    },
    Circular,
    Capsule,
    GlyphMask {
        id: u64,
    },
}

impl Default for ShapeSpec {
    fn default() -> Self {
        ShapeSpec::Rounded {
            radius: 16.0,
            smoothing: 0.6,
        }
    }
}

/// Text vibrancy hint.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, Default)]
#[serde(rename_all = "snake_case")]
pub enum TextHint {
    #[default]
    Auto,
    Light,
    Dark,
    Additive,
    Multiply,
}

/// Per-element overrides (all optional).
#[derive(Debug, Clone, Default, Serialize, Deserialize)]
#[serde(default)]
pub struct MaterialOverrides {
    pub refraction: Option<f32>,
    pub depth: Option<f32>,
    pub dispersion: Option<f32>,
    pub frost: Option<f32>,
    pub splay: Option<f32>,
    pub specular: Option<f32>,
    pub tint: Option<[f32; 4]>,
    pub shadow: Option<f32>,
}

/// Animation spec.
#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(default)]
pub struct AnimationSpec {
    pub spring_duration: f32,
    pub spring_bounce: f32,
    pub material_fade_ms: u32,
}

impl Default for AnimationSpec {
    fn default() -> Self {
        Self {
            spring_duration: 0.45,
            spring_bounce: 0.15,
            material_fade_ms: 180,
        }
    }
}

/// Per-element configuration.
#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(default)]
pub struct ElementConfig {
    pub preset: Preset,
    pub overrides: MaterialOverrides,
    pub shape: ShapeSpec,
    pub z: i32,
    pub container: Option<u64>,
    pub interactive: bool,
    pub animation: AnimationSpec,
    pub padding: (f32, f32, f32, f32),
    pub text_hint: TextHint,
}

impl Default for ElementConfig {
    fn default() -> Self {
        Self {
            preset: Preset::Regular,
            overrides: MaterialOverrides::default(),
            shape: ShapeSpec::Rounded {
                radius: 16.0,
                smoothing: 0.6,
            },
            z: 0,
            container: None,
            interactive: false,
            animation: AnimationSpec::default(),
            padding: (0.0, 0.0, 0.0, 0.0),
            text_hint: TextHint::Auto,
        }
    }
}

/// Partial patch for an element: only `Some` fields are applied.
#[derive(Debug, Clone, Default, Serialize, Deserialize)]
#[serde(default)]
pub struct ElementConfigPatch {
    pub preset: Option<Preset>,
    pub overrides: Option<MaterialOverrides>,
    pub shape: Option<ShapeSpec>,
    pub z: Option<i32>,
    pub container: Option<Option<u64>>,
    pub interactive: Option<bool>,
    pub animation: Option<AnimationSpec>,
    pub padding: Option<(f32, f32, f32, f32)>,
    pub text_hint: Option<TextHint>,
}

impl ElementConfig {
    pub fn apply_patch(&mut self, p: &ElementConfigPatch) {
        if let Some(v) = p.preset {
            self.preset = v;
        }
        if let Some(v) = &p.overrides {
            // merge overrides: only Some fields override
            if v.refraction.is_some() {
                self.overrides.refraction = v.refraction;
            }
            if v.depth.is_some() {
                self.overrides.depth = v.depth;
            }
            if v.dispersion.is_some() {
                self.overrides.dispersion = v.dispersion;
            }
            if v.frost.is_some() {
                self.overrides.frost = v.frost;
            }
            if v.splay.is_some() {
                self.overrides.splay = v.splay;
            }
            if v.specular.is_some() {
                self.overrides.specular = v.specular;
            }
            if v.tint.is_some() {
                self.overrides.tint = v.tint;
            }
            if v.shadow.is_some() {
                self.overrides.shadow = v.shadow;
            }
        }
        if let Some(v) = &p.shape {
            self.shape = v.clone();
        }
        if let Some(v) = p.z {
            self.z = v;
        }
        if let Some(v) = p.container {
            self.container = v;
        }
        if let Some(v) = p.interactive {
            self.interactive = v;
        }
        if let Some(v) = &p.animation {
            self.animation = v.clone();
        }
        if let Some(v) = p.padding {
            self.padding = v;
        }
        if let Some(v) = p.text_hint {
            self.text_hint = v;
        }
    }
}
