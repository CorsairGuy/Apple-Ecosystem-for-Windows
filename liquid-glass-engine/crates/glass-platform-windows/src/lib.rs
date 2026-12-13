#![allow(unsafe_code)]
#![allow(missing_docs)]

use glass_config::{ElementConfig, ElementConfigPatch, EngineConfig, MaterialOverrides, Preset};
use glass_core::{
    Glass, Key, KeyData, Material, Rect, Renderer, Scene as CoreScene,
};
use glass_core::GlassId as CoreGlassId;
use glass_core::ContainerId as CoreContainerId;
use glass_ffi::*;
use std::collections::HashMap;
use std::ffi::c_void;

// Re-export config C types? We'll define C mirrors here.

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct GlassEngineDesc {
    pub width: u32,
    pub height: u32,
    pub scale: f32,
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct RectC {
    pub x: f32,
    pub y: f32,
    pub w: f32,
    pub h: f32,
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct GlassDesc {
    pub frame: RectC,
    pub preset: i32, // 0 regular 1 clear 2 tinted 3 identity 4 clear_bar
    pub interactive: bool,
    pub container: u64, // 0 = none
    pub z: i32,
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct EngineConfigC {
    pub theme: i32, // 0 auto 1 light 2 dark
    pub transparency: f32,
    pub reduce_transparency: bool,
    pub increase_contrast: bool,
    pub reduce_motion: bool,
    pub light_angle_deg: f32,
    pub performance: i32, // 0 quality 1 balanced 2 low
    pub max_blur_px: u32,
    pub idle_render: bool,
    pub glass_on_glass: bool,
    pub adapt_to_content: bool,
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct ElementConfigPatchC {
    pub has_preset: bool,
    pub preset: i32,
    pub has_z: bool,
    pub z: i32,
    pub has_interactive: bool,
    pub interactive: bool,
    pub has_text_hint: bool,
    pub text_hint: i32,
    pub has_shape: bool,
    pub shape_kind: i32, // 0 rounded 1 circular 2 capsule 3 glyph
    pub shape_radius: f32,
    pub shape_smoothing: f32,
    pub shape_glyph_id: u64,
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct FrameDesc {
    pub width: u32,
    pub height: u32,
    pub scale: f32,
    pub content_changed: bool,
    pub frame_time_ms: f32,
    // opaque handles (unused in phase1; engine uses internal textures)
    pub content: *mut c_void,
    pub target: *mut c_void,
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct AccessibilitySnapshotC {
    pub reduce_transparency: bool,
    pub increase_contrast: bool,
    pub reduce_motion: bool,
    pub color_scheme: i32, // 0 light 1 dark
    pub transparency: f32,
}

pub struct Engine {
    device: wgpu::Device,
    queue: wgpu::Queue,
    format: wgpu::TextureFormat,
    width: u32,
    height: u32,
    scale: f32,
    config: EngineConfig,
    recommended_performance: glass_config::PerformanceTier,
    // internal textures
    content_tex: Option<wgpu::Texture>,
    target_tex: Option<wgpu::Texture>,
    content_view: Option<wgpu::TextureView>,
    target_view: Option<wgpu::TextureView>,
}

pub struct Scene {
    core: CoreScene,
    renderer: Renderer,
    element_configs: HashMap<glass_core::GlassId, ElementConfig>,
    width: u32,
    height: u32,
    scale: f32,
}

impl Scene {
    pub fn set_inside_div(&mut self, div: u32) {
        self.renderer.set_inside_div(div);
    }
}

fn preset_from_i32(p: i32) -> Preset {
    match p {
        1 => Preset::Clear,
        2 => Preset::Tinted,
        3 => Preset::Identity,
        4 => Preset::ClearBar,
        _ => Preset::Regular,
    }
}

fn material_for_preset(p: Preset) -> Material {
    match p {
        Preset::Clear => Material::clear(),
        Preset::ClearBar => Material::clear_bar(),
        Preset::Tinted => Material::tinted(glass_core::Color {
            r: 0.2,
            g: 0.5,
            b: 1.0,
            a: 0.4,
        }),
        Preset::Identity => Material::identity(),
        Preset::Regular => Material::regular(),
    }
}

// Material::identity may not exist; provide fallback via const? Check.
// We'll handle compile: if missing, use regular.

fn config_to_engine(c: &EngineConfigC) -> EngineConfig {
    let mut cfg = EngineConfig::default();
    cfg.theme = match c.theme {
        1 => glass_config::ThemeMode::Light,
        2 => glass_config::ThemeMode::Dark,
        _ => glass_config::ThemeMode::Auto,
    };
    cfg.transparency = c.transparency;
    cfg.reduce_transparency = c.reduce_transparency;
    cfg.increase_contrast = c.increase_contrast;
    cfg.reduce_motion = c.reduce_motion;
    cfg.light_angle_deg = c.light_angle_deg;
    cfg.performance = match c.performance {
        0 => glass_config::PerformanceTier::Quality,
        2 => glass_config::PerformanceTier::Low,
        _ => glass_config::PerformanceTier::Balanced,
    };
    cfg.max_blur_px = c.max_blur_px;
    cfg.idle_render = c.idle_render;
    cfg.glass_on_glass = c.glass_on_glass;
    cfg.adapt_to_content = c.adapt_to_content;
    cfg.validate();
    cfg
}

#[unsafe(no_mangle)]
pub extern "C" fn glass_engine_create(desc: *const GlassEngineDesc) -> *mut Engine {
    if desc.is_null() {
        set_last_error("null desc");
        return std::ptr::null_mut();
    }
    let d = unsafe { &*desc };
    let w = if d.width == 0 { 800 } else { d.width };
    let h = if d.height == 0 { 600 } else { d.height };
    let scale = if d.scale <= 0.0 { 1.0 } else { d.scale };

    let instance = wgpu::Instance::new(wgpu::InstanceDescriptor {
        backends: wgpu::Backends::all(),
        flags: Default::default(),
        memory_budget_thresholds: Default::default(),
        backend_options: Default::default(),
        display: None,
    });
    let adapter = match pollster::block_on(instance.request_adapter(&wgpu::RequestAdapterOptions {
        power_preference: wgpu::PowerPreference::HighPerformance,
        compatible_surface: None,
        force_fallback_adapter: false,
        apply_limit_buckets: true,
    })) {
        Ok(a) => a,
        Err(e) => {
            set_last_error(format!("no adapter: {e}"));
            return std::ptr::null_mut();
        }
    };
    let adapter_info = adapter.get_info();
    let adapter_limits = adapter.limits();
    let recommended_performance = if adapter_limits.max_texture_dimension_2d >= 8192
        && matches!(adapter_info.device_type, wgpu::DeviceType::DiscreteGpu)
    {
        glass_config::PerformanceTier::Quality
    } else if matches!(adapter_info.device_type, wgpu::DeviceType::IntegratedGpu)
        || adapter_limits.max_texture_dimension_2d < 4096
    {
        glass_config::PerformanceTier::Low
    } else {
        glass_config::PerformanceTier::Balanced
    };

    let (device, queue) = match pollster::block_on(adapter.request_device(&wgpu::DeviceDescriptor {
        label: Some("glass-engine"),
        required_features: wgpu::Features::empty(),
        required_limits: wgpu::Limits::default(),
        memory_hints: wgpu::MemoryHints::default(),
        trace: wgpu::Trace::Off,
        experimental_features: wgpu::ExperimentalFeatures::disabled(),
    })) {
        Ok(x) => x,
        Err(e) => {
            set_last_error(format!("device: {e}"));
            return std::ptr::null_mut();
        }
    };

    let mut engine_config = EngineConfig::default();
    engine_config.performance = recommended_performance;
    let engine = Engine {
        device,
        queue,
        format: wgpu::TextureFormat::Bgra8UnormSrgb,
        width: w,
        height: h,
        scale,
        config: engine_config,
        recommended_performance,
        content_tex: None,
        target_tex: None,
        content_view: None,
        target_view: None,
    };
    Box::into_raw(Box::new(engine))
}

#[unsafe(no_mangle)]
pub extern "C" fn glass_engine_destroy(engine: *mut Engine) {
    if !engine.is_null() {
        unsafe {
            drop(Box::from_raw(engine));
        }
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn glass_engine_set_config(engine: *mut Engine, cfg: *const EngineConfigC) -> i32 {
    if engine.is_null() || cfg.is_null() {
        set_last_error("null");
        return GlassError::NullPointer.as_i32();
    }
    unsafe {
        let e = &mut *engine;
        e.config = config_to_engine(&*cfg);
    }
    clear_last_error();
    GlassError::Ok.as_i32()
}

#[unsafe(no_mangle)]
pub extern "C" fn glass_engine_set_accessibility(
    engine: *mut Engine,
    snap: *const AccessibilitySnapshotC,
) -> i32 {
    if engine.is_null() || snap.is_null() {
        return GlassError::NullPointer.as_i32();
    }
    // Apply to engine config
    unsafe {
        let e = &mut *engine;
        let s = &*snap;
        e.config.reduce_transparency = s.reduce_transparency;
        e.config.increase_contrast = s.increase_contrast;
        e.config.reduce_motion = s.reduce_motion;
        e.config.transparency = if s.transparency <= 0.0 {
            1.0
        } else {
            s.transparency
        };
        if s.color_scheme == 1 {
            e.config.theme = glass_config::ThemeMode::Dark;
        } else if s.color_scheme == 0 {
            e.config.theme = glass_config::ThemeMode::Light;
        }
    }
    GlassError::Ok.as_i32()
}

#[unsafe(no_mangle)]
pub extern "C" fn glass_scene_create(engine: *mut Engine) -> *mut Scene {
    if engine.is_null() {
        return std::ptr::null_mut();
    }
    unsafe {
        let e = &*engine;
        let mut scene = Scene {
            core: CoreScene::new(),
            renderer: Renderer::new(&e.device, e.format),
            element_configs: HashMap::new(),
            width: e.width,
            height: e.height,
            scale: e.scale,
        };
        scene.set_inside_div(match e.config.performance {
            glass_config::PerformanceTier::Quality => 2,
            glass_config::PerformanceTier::Low => 4,
            _ => 2,
        });
        // Load the ClockDigits SDF atlas for GlyphMask support.
        const FONT_BYTES: &[u8] = include_bytes!("../../../../wallpaper/assets/ClockDigits.ttf");
        let glyphs: Vec<char> = "0123456789:".chars().collect();
        if let Ok(atlas) = glass_core::build_atlas(FONT_BYTES, &glyphs, 64.0) {
            scene.renderer.set_glyph_atlas(&e.device, &e.queue, &atlas);
        }
        Box::into_raw(Box::new(scene))
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn glass_scene_destroy(scene: *mut Scene) {
    if !scene.is_null() {
        unsafe {
            drop(Box::from_raw(scene));
        }
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn glass_scene_add_container(
    scene: *mut Scene,
    spacing: f32,
    z: i32,
) -> GlassContainerId {
    if scene.is_null() {
        return 0;
    }
    unsafe {
        let c = (&mut *scene).core.add_container(spacing, z);
        c.data().as_ffi()
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn glass_scene_add_glass(scene: *mut Scene, desc: *const GlassDesc) -> GlassId {
    if scene.is_null() || desc.is_null() {
        return 0;
    }
    unsafe {
        let s = &mut *scene;
        let d = &*desc;
        let preset = preset_from_i32(d.preset);
        let material = material_for_preset(preset);
        let mut glass = Glass::new(Rect {
            x: d.frame.x,
            y: d.frame.y,
            width: d.frame.w,
            height: d.frame.h,
        })
        .material(material)
        .z(d.z);
        if d.interactive {
            glass = glass.interactive();
        }
        if d.container != 0 {
            let cc = CoreContainerId::from(KeyData::from_ffi(d.container));
            glass = glass.container(cc);
        }
        let id = s.core.add(glass);
        let mut ec = ElementConfig::default();
        ec.preset = preset;
        s.element_configs.insert(id, ec);
        id.data().as_ffi()
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn glass_scene_set_frame(scene: *mut Scene, id: GlassId, frame: RectC) {
    if scene.is_null() {
        return;
    }
    unsafe {
        let s = &mut *scene;
        let cid = CoreGlassId::from(KeyData::from_ffi(id));
        s.core.set_frame(
            cid,
            Rect {
                x: frame.x,
                y: frame.y,
                width: frame.w,
                height: frame.h,
            },
        );
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn glass_scene_remove(scene: *mut Scene, id: GlassId) {
    if scene.is_null() {
        return;
    }
    unsafe {
        let s = &mut *scene;
        let cid = CoreGlassId::from(KeyData::from_ffi(id));
        s.core.remove(cid);
        s.element_configs.remove(&cid);
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn glass_scene_update(scene: *mut Scene, dt: f64) -> i32 {
    if scene.is_null() {
        return 0;
    }
    unsafe {
        let s = &mut *scene;
        if s.core.update(dt as f32) {
            1
        } else {
            0
        }
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn glass_scene_set_config(
    scene: *mut Scene,
    id: GlassId,
    patch: *const ElementConfigPatchC,
) -> i32 {
    if scene.is_null() || patch.is_null() {
        return GlassError::NullPointer.as_i32();
    }
    unsafe {
        let s = &mut *scene;
        let p = &*patch;
        let cid = CoreGlassId::from(KeyData::from_ffi(id));
        let ec = s.element_configs.entry(cid).or_default();
        let mut rpatch = ElementConfigPatch::default();
        if p.has_preset {
            rpatch.preset = Some(preset_from_i32(p.preset));
        }
        if p.has_z {
            rpatch.z = Some(p.z);
        }
        if p.has_interactive {
            rpatch.interactive = Some(p.interactive);
        }
        // text_hint ignored for now
        ec.apply_patch(&rpatch);
        if p.has_shape {
            let shape = match p.shape_kind {
                1 => glass_core::Shape::Circular(p.shape_radius),
                2 => glass_core::Shape::Capsule,
                3 => glass_core::Shape::GlyphMask { glyph_id: p.shape_glyph_id },
                _ => glass_core::Shape::Smooth {
                    radius: p.shape_radius,
                    smoothing: p.shape_smoothing,
                },
            };
            let mut sp = glass_config::ShapeSpec::Rounded {
                radius: p.shape_radius,
                smoothing: p.shape_smoothing,
            };
            if p.shape_kind == 1 {
                sp = glass_config::ShapeSpec::Circular;
            } else if p.shape_kind == 2 {
                sp = glass_config::ShapeSpec::Capsule;
            } else if p.shape_kind == 3 {
                sp = glass_config::ShapeSpec::GlyphMask { id: p.shape_glyph_id };
            }
            let mut ecp = ElementConfigPatch::default();
            ecp.shape = Some(sp);
            ec.apply_patch(&ecp);
            s.core.set_shape(cid, shape);
        }
        // apply material change to core glass if preset changed
        if p.has_preset {
            let m = material_for_preset(preset_from_i32(p.preset));
            s.core.set_material(cid, m);
        }
        if p.has_z {
            // z not directly settable after add in core? set via? core has no set_z; skip
        }
    }
    GlassError::Ok.as_i32()
}

#[unsafe(no_mangle)]
pub extern "C" fn glass_suggest_text_color(
    _engine: *mut Engine,
    _scene: *mut Scene,
    _id: GlassId,
) -> Color {
    Color {
        r: 1.0,
        g: 1.0,
        b: 1.0,
        a: 1.0,
    }
}

fn ensure_textures(engine: &mut Engine, w: u32, h: u32, scale: f32) {
    let pw = ((w as f32) * scale).max(1.0) as u32;
    let ph = ((h as f32) * scale).max(1.0) as u32;
    let need = engine
        .content_tex
        .as_ref()
        .map(|t| t.width() != pw || t.height() != ph)
        .unwrap_or(true);
    if !need {
        return;
    }
    let content = engine.device.create_texture(&wgpu::TextureDescriptor {
        label: Some("content"),
        size: wgpu::Extent3d {
            width: pw,
            height: ph,
            depth_or_array_layers: 1,
        },
        mip_level_count: 1,
        sample_count: 1,
        dimension: wgpu::TextureDimension::D2,
        format: engine.format,
        usage: wgpu::TextureUsages::RENDER_ATTACHMENT | wgpu::TextureUsages::TEXTURE_BINDING | wgpu::TextureUsages::COPY_DST,
        view_formats: &[],
    });
    let target = engine.device.create_texture(&wgpu::TextureDescriptor {
        label: Some("target"),
        size: wgpu::Extent3d {
            width: pw,
            height: ph,
            depth_or_array_layers: 1,
        },
        mip_level_count: 1,
        sample_count: 1,
        dimension: wgpu::TextureDimension::D2,
        format: engine.format,
        usage: wgpu::TextureUsages::RENDER_ATTACHMENT | wgpu::TextureUsages::TEXTURE_BINDING | wgpu::TextureUsages::COPY_SRC,
        view_formats: &[],
    });
    let cv = content.create_view(&Default::default());
    let tv = target.create_view(&Default::default());
    engine.content_view = Some(cv);
    engine.target_view = Some(tv);
    engine.content_tex = Some(content);
    engine.target_tex = Some(target);
}

#[unsafe(no_mangle)]
pub extern "C" fn glass_render(engine: *mut Engine, scene: *mut Scene, frame: *const FrameDesc) -> i32 {
    if engine.is_null() || scene.is_null() || frame.is_null() {
        return GlassError::NullPointer.as_i32();
    }
    unsafe {
        let e = &mut *engine;
        let s = &mut *scene;
        let f = &*frame;
        let w = if f.width == 0 { e.width } else { f.width };
        let h = if f.height == 0 { e.height } else { f.height };
        let scale = if f.scale <= 0.0 { e.scale } else { f.scale };
        s.width = w;
        s.height = h;
        s.scale = scale;

        if f.frame_time_ms > 0.0 {
            glass_engine_auto_quality(e, f.frame_time_ms);
        }
        s.set_inside_div(match e.config.performance {
            glass_config::PerformanceTier::Quality => 2,
            glass_config::PerformanceTier::Low => 4,
            _ => 2,
        });

        ensure_textures(e, w, h, scale);

        // Fill content texture with a backdrop color if content_changed or first
        if f.content_changed || e.content_tex.as_ref().map(|t| true).unwrap_or(true) {
            // write a simple solid color
            let pw = ((w as f32) * scale).max(1.0) as u32;
            let ph = ((h as f32) * scale).max(1.0) as u32;
            // create a small buffer of BGRA
            let mut data = vec![0u8; (pw * ph * 4) as usize];
            for i in 0..(pw * ph) as usize {
                data[i * 4] = 40; // B
                data[i * 4 + 1] = 30; // G
                data[i * 4 + 2] = 60; // R
                data[i * 4 + 3] = 255;
            }
            if let Some(tex) = &e.content_tex {
                e.queue.write_texture(
                    wgpu::TexelCopyTextureInfo {
                        texture: tex,
                        mip_level: 0,
                        origin: wgpu::Origin3d::ZERO,
                        aspect: wgpu::TextureAspect::All,
                    },
                    &data,
                    wgpu::TexelCopyBufferLayout {
                        offset: 0,
                        bytes_per_row: Some(pw * 4),
                        rows_per_image: Some(ph),
                    },
                    wgpu::Extent3d {
                        width: pw,
                        height: ph,
                        depth_or_array_layers: 1,
                    },
                );
            }
        }

        let content_view = e.content_view.clone().unwrap();
        let target_view = e.target_view.clone().unwrap();
        let frame_obj = glass_core::Frame {
            content: &content_view,
            target: &target_view,
            size: (w, h),
            scale,
            content_changed: f.content_changed,
        };
        let mut encoder = e.device.create_command_encoder(&Default::default());
        s.renderer.render(&e.device, &e.queue, &mut encoder, &frame_obj, &s.core);
        e.queue.submit([encoder.finish()]);
    }
    GlassError::Ok.as_i32()
}

#[unsafe(no_mangle)]
pub extern "C" fn glass_render_layers(
    engine: *mut Engine,
    scene: *mut Scene,
    frame: *const FrameDesc,
    _z_from: i32,
    _z_to: i32,
) -> i32 {
    glass_render(engine, scene, frame)
}

#[unsafe(no_mangle)]
pub extern "C" fn glass_engine_recommended_performance(engine: *mut Engine) -> i32 {
    if engine.is_null() {
        return 1;
    }
    unsafe {
        match (*engine).recommended_performance {
            glass_config::PerformanceTier::Quality => 0,
            glass_config::PerformanceTier::Low => 2,
            _ => 1,
        }
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn glass_engine_auto_quality(engine: *mut Engine, frame_time_ms: f32) -> i32 {
    if engine.is_null() {
        return 1;
    }
    unsafe {
        let e = &mut *engine;
        // Suggest a tier from measured frame time (60 fps budget ~16.7 ms).
        let suggested = if frame_time_ms > 24.0 {
            2 // Low
        } else if frame_time_ms > 18.0 {
            1 // Balanced
        } else {
            0 // Quality
        };
        // Only ever downgrade automatically; upgrades require an explicit config call,
        // to avoid oscillation between tiers.
        let current = match e.config.performance {
            glass_config::PerformanceTier::Quality => 0,
            glass_config::PerformanceTier::Low => 2,
            _ => 1,
        };
        if suggested > current {
            e.config.performance = match suggested {
                0 => glass_config::PerformanceTier::Quality,
                2 => glass_config::PerformanceTier::Low,
                _ => glass_config::PerformanceTier::Balanced,
            };
        }
        suggested
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn glass_last_error(buf: *mut std::ffi::c_char, cap: usize) -> usize {
    unsafe { last_error_copy(buf, cap) }
}

