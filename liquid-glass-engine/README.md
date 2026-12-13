# Unified Liquid Glass Engine

A platform-independent **Liquid Glass** rendering engine built on top of
[`liquid-rust`](https://github.com/al1h3n/liquid-rust) (wgpu 30). It exposes a
stable **C ABI**, platform adapters (Windows first), and a two-level configuration
system (global `EngineConfig` + per-element `ElementConfig` with partial patches).

- Crate layout:
  - `crates/glass-core` — platform-independent wgpu renderer (Snell, blur pyramid, springs, merging, accessibility).
  - `crates/glass-config` — configuration structs, presets, `ShapeSpec` (incl. `GlyphMask`), serialization (TOML/JSON).
  - `crates/glass-ffi` — shared C types and error codes.
  - `crates/glass-platform-windows` — Windows adapter (DX12/Vulkan/GL via wgpu) + C ABI.

## Building (MSYS2 UCRT64)

```sh
export PATH="/c/msys64/ucrt64/bin:/c/msys64/usr/bin:$PATH"
export PKG_CONFIG_PATH="/c/msys64/ucrt64/lib/pkgconfig:/c/msys64/ucrt64/share/pkgconfig"
export CARGO_TARGET_DIR="/tmp/lge-target"
rustup run stable-x86_64-pc-windows-gnu cargo build -p glass-platform-windows
```

The result is `glass_engine.dll`.

## C host example

```c
#include <stdio.h>
#include "glass_engine.h"   /* see bindings/c */

int main(void) {
    GlassEngineDesc desc = { 640, 480, 1.0f };
    GlassEngine *eng = glass_engine_create(&desc);
    GlassScene  *scn = glass_scene_create(eng);

    GlassDesc g = { .frame = {10,10,100,60}, .preset = 0, .interactive = 1, .container = 0, .z = 0 };
    GlassId id = glass_scene_add_glass(scn, &g);

    FrameDesc f = { 640, 480, 1.0f, 1, NULL, NULL };
    int r = glass_render(eng, scn, &f);   /* 0 == ok */
    printf("render result: %d\\n", r);

    while (glass_scene_update(scn, 1.0/60.0)) { }   /* settle springs */

    glass_scene_destroy(scn);
    glass_engine_destroy(eng);
    return 0;
}
```

Compile:

```sh
gcc examples/c_host.c -Ibindings/c -L/tmp/lge-target/debug -lglass_engine -o c_host.exe
```

## Configuration

### Global (`EngineConfig`)

```toml
theme = "auto"              # auto | light | dark
transparency = 1.0          # 0.0..=1.0
reduce_transparency = false
increase_contrast = false
reduce_motion = false
light_angle_deg = 45.0
performance = "balanced"    # quality | balanced | low
max_blur_px = 24
idle_render = true
glass_on_glass = true
adapt_to_content = true
```

### Per-element (`ElementConfig`)

```toml
preset = "regular"          # regular | clear | tinted | identity | clear_bar
z = 0
interactive = false
text_hint = "auto"          # auto | light | dark | additive | multiply

[overrides]
refraction = 1.0
frost = 0.5

[shape]
kind = "rounded"            # rounded | circular | capsule | glyph_mask
radius = 16.0
smoothing = 0.6

[animation]
spring_duration = 0.45
spring_bounce = 0.15
material_fade_ms = 180
```

Partial updates use `ElementConfigPatch` (only supplied fields are applied) via
`glass_scene_set_config`, including shape (rounded/circular/capsule/glyph).

## Performance

- Dirty-region skip: `Renderer::render_layers` hashes packed content and skips the
  whole pass when nothing changed and content is static.
- Idle render: `Scene::update` returns `false` at rest; hosts stop requesting frames.
- Auto-quality: `glass_engine_create` detects the adapter (discrete/integrated,
  max texture dimension) and picks an initial `PerformanceTier`; `glass_engine_auto_quality`
  suggests downgrades from measured frame time.
- Blur pyramid is reused while content holds still.
- Half-res (or quarter-res on Low tier) insides: `Renderer::set_inside_div` switches the
  backdrop pyramid's resolution divisor (1/2/4) by `PerformanceTier`, cutting memory and
  bandwidth on integrated GPUs; `glass_render` re-applies it from `EngineConfig`.

## Accessibility

`glass_engine_set_accessibility` applies Reduce Transparency, Increase Contrast,
Reduce Motion, color scheme and transparency slider to the engine config.

## Status

- Phase 0/1: scaffold complete (core + config + FFI + Windows adapter + C host smoke).
- Phase 2 (pending): `Shape::GlyphMask` + SDF atlas from `ClockDigits.ttf`,
  migration of the clock saver to the engine.
- Phase 3 (pending): config file + hot-reload.
- Phase 4 (pending): macOS/Linux adapters.

## License

MIT OR Apache-2.0 (inherited from liquid-rust).