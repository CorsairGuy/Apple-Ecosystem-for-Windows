# Liquid Glass: Windows implementation gap

Read against the current tree (`ecosystem-publish`, 2026-12-06). No product code
was changed; only these documents and `glass/tests/glass-ios-test.c` were added.

## 0. Correction to a previous conclusion

A previous hand-off said `wallpaper/native/glass_gpu.c` was a stub. That is
**wrong**. The file contains a full D3D11 implementation:

- HLSL source compiled at runtime through `d3dcompiler_47.dll`
  (`vs_5_0`/`ps_5_0`, fallback `4_0`);
- a `Uniforms` constant buffer with the material fields;
- a mip chain (`ensure_scene`, `GenerateMips`) of a cropped region of the
  presented frame;
- per-glyph mask upload (`mask_view`, R32G32_FLOAT: distance in R, coverage
  in G);
- state save/restore around the draw;
- `glass_gpu_draw_frame` with a direct source-view path when no mips are needed.

It is wired into the saver: `wallpaper/native/video.c` calls
`glass_gpu_create` (line 960) and `glass_gpu_draw_frame` (line 939) from
`present_saver`. The clock is shaded into the swap-chain back buffer after the
picture is copied, and `overlay_clock_gpu_active` stops the CPU from painting
the digits. This is CONFIRMED by source.

## 1. What is implemented

| area | file | status |
|---|---|---|
| Material presets (frosted/clear/legacy/AOD) | `glass/src/glass.c` | implemented (authored values) |
| CPU frost (4 levels), shape, renderer | `glass/src/glass.c` | implemented |
| GPU clock material | `wallpaper/native/glass_gpu.c` | implemented |
| Backdrop from the presented frame (GPU copy + mips) | `glass_gpu.c`, `video.c` | implemented |
| Per-glyph SDF + coverage mask | `glass_gpu.c` | implemented |
| Key/fill SDF highlight factor | shader `KeySdfFactor` | implemented, matches recovered factor |
| Lens profile `1 - sqrt(t*(2-t))` | shader Pass 2 | implemented |
| 3+4 aberration samples | shader Pass 2 | implemented |
| Edge ramp | shader Pass 4 | implemented |
| Ring shadow / dark specular | shader Pass 6 | implemented (heuristic composition) |
| Interaction state | `glass.h`, `glass.c` | idle/rollover/pressed/deeplyPressed/disabled/focus/materialize/matchedGeometry; deltas AUTHORED |
| State transition spring | `glass.c`, `overlay.c` | underdamped spring, duration/bounce/delay factor/min/max delay separate |
| iOS metrics helpers | `glass/src/glass_ios_metrics.c` | spring connected to the control animation; blur/refraction helpers still test-only |

## 2. What does not match the recovered data

### 2.1 Blur formula

The AIR formula (`GLASS-BINARY-RESEARCH.md` §3.1) computes one radius from
four `blur_dist` spans and `blur_alpha` differences, then one LOD. The Windows
shader instead loops four levels and samples each at
`blurDist[level]` with `blurLod[level]`, then averages by `blurWeight`. The
`resolve()` function also computes LOD from `radius * (1 + spread[i])` with a
hard-coded `{0, 0.55, 1.35, 2.4}` spread, not from the recovered span formula.

Consequence: the Windows `blur_alpha`/`blur_dist` parameters do **not** have the
same semantics as the AIR uniforms. The presets cannot be reinterpreted without
migration. Status: DIFFERENT.

### 2.2 Background shift — RESOLVED in both paths

The AIR shift is `amount * (1 - saturate(sqrt(t*(2-t))))` with
`t = saturate(-d * inv_height)`. The GPU body pass already used it; the CPU
`shade_point` used the linear `amount * (1 - depth / body_height)` until this
pass and now uses the same eased profile. The lens pass uses it in both.
Status: CONFIRMED-FORMULA, AUTHORED-VALUES.

### 2.3 Composition

The shader applies face matrix → saturation → contrast → holding tone →
brightness → white → tint → fill → edge ramp → key/fill → shadows → alpha.
The AIR order is not verified against this sequence. Status: UNVERIFIED.

### 2.4 Alpha / EDR

The shader discards when `coverage <= 0.002` and returns premultiplied
`body * alpha`. The AIR divides sampled RGB by `max(alpha, epsilon)` and has EDR
and SDR-holding-tone branches (`inputMaxHeadroom`, `inputSDRHoldingToneEnabled`,
`inputSDRHoldingToneWhite`, `maxLumaSDR`). These are not implemented for the
clock. Status: MISSING.

### 2.5 Interaction

Eight states exist (idle, rollover, pressed, deeplyPressed, disabled, focus,
`materialize`, `matchedGeometry`) and the player's transport now animates
between them. The per-state deltas are AUTHORED — the binary gives the state
vocabulary and the spring, not a generic surface recipe. The recovered
ControlCenter and FocusBorder numbers are still not used (they are
surface-specific). `materialize`/`matchedGeometry` change geometry in the
caller, not here. Status: IMPLEMENTED-AUTHORED.

### 2.6 iOS metrics: spring connected, blur helpers not

`glass_ios_spring_value_underdamped` is now called by
`glass_state_transition_progress` (`glass.c`) and therefore by
`overlay.c` for the transport pills. Duration (seconds), bounce (0..1),
delay factor and the min/max delay are separate parameters in
`GlassInteractionTiming`. The refraction normal branch, tagged distance
resolver, V2 neighbour rule, Quartz alpha differences and background blur
subexpression remain test-only. Status: PARTIAL-CONNECTED.

## 3. What is missing outright

- TextSpec → `Parameters.Blur` → GPU uniform conversion.
- `Spec` field offsets, so the recovered AOD/ControlClear/ControlParameters
  constants can be named instead of referenced by offset.
- The spec → `Parameters` conversion for controls and text. The other half is
  mapped: `0x18c0f4e68` turns the 0x258-byte struct into 71 `DLCAFilter`
  inputs — ids 1–70 from the key table plus the id-0 default path — and that struct is
  **not** `Parameters` (0x858). See `GLASS-PARAMETERS-TO-FILTER.md` §1–§2.
- The active recipe selection and post-modifier values.
- Accessibility reduced-transparency/motion branches.
- EDR/SDR holding tone.
- `materialize` / `matchedGeometry` transition geometry (only the state and a
  key-light lift exist; the box/opacity animation is the caller's).
- Recovered disabled/deeplyPressed values (the current deltas are authored).
- macOS-specific behaviour (not traced).

## 4. What can be implemented next without guessing

1. Connect `glass_ios_background_blur`, `glass_ios_quartz_blur_alphas` and
   `glass_ios_resolve_blur_distance*` to the GPU `resolve()` behind a new,
   separately named parameter set (do not reinterpret the old presets).
2. Add a GPU-shader comparison for the AIR blur; the helper is already pinned by
   `glass/tests/glass-ios-test.c`.
3. Measure the spring against recorded iOS transitions before tuning
   `duration`/`bounce`; the delay factor (seconds per pixel) is authored.

## 5. What must not be claimed

- That the clock material equals the iOS clock. The blur semantics, the
  composition order and the active recipe are not established.
- That the presets are Apple values. They are authored approximations.
- That the macOS and iOS render functions are equivalent. Their signatures
  differ and the macOS metallib was not decoded.

## 6. Verification performed on 2026-12-06

- `glass/tests/glass-ios-test.c`: 29 checks pass.
- `glass/tests/glass-test.c` (now linked with `glass_ios_metrics.c` and
  `glass_cpu.c`): 77 checks pass, including the eight interaction states, the
  spring bounds/delay and the material blend.
- `wallpaper/native/tests/glass-gpu-test.c`: shader compiles (vs/ps 5.0),
  124 draws, one mask upload, four BMPs over light/dark/colour/pattern
  backgrounds; 0.013 ms CPU submission per present, 5 us for the last draw.
- `cargo build --release -p wallpaper` with MSYS2 UCRT64 gcc: success.
- Not verified: GPU timestamp (no query yet), real saver pacing, visual match
  against the WWDC frames, any iOS runtime value.
