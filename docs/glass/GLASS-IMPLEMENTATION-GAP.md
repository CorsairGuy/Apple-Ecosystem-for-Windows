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
| Interaction state | `glass.h` | only idle/hover/pressed |
| iOS metrics helpers | `glass/src/glass_ios_metrics.c` | implemented, **not connected** |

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

### 2.2 Background shift

The AIR shift is `amount * (1 - saturate(sqrt(t*(2-t))))` with
`t = saturate(-d * inv_height)`. The Windows body shift is
`bodyLens.x * saturate(1 - depth / bodyLens.y)` — a linear clamp, not the
sqrt profile. The lens pass does use the sqrt profile, but the body/face pass
does not. Status: DIFFERENT for the face pass.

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

Only idle/hover/pressed. iOS has idle/disabled/rollover/pressed/deeplyPressed.
The recovered CC and focus-border numbers are not used (correctly — they are
surface-specific). Generic control timing is UNKNOWN. Status: PARTIAL.

### 2.6 iOS metrics not connected

`glass_ios_metrics.c` implements the refraction normal branch, the tagged
distance resolver, the V2 neighbour rule, the Quartz alpha differences, the
background blur subexpression and the underdamped spring. `grep` shows no call
site outside its own files. Status: IMPLEMENTED-UNCONNECTED.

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
- `materialize` / `matchedGeometry` transition geometry.
- Disabled and deeplyPressed parameters for most surfaces.
- macOS-specific behaviour (not traced).

## 4. What can be implemented next without guessing

1. Connect `glass_ios_background_blur`, `glass_ios_quartz_blur_alphas` and
   `glass_ios_resolve_blur_distance*` to the GPU `resolve()` behind a new,
   separately named parameter set (do not reinterpret the old presets).
2. Replace the body shift with the sqrt profile behind a flag.
3. Add `disabled` and `deeplyPressed` enums without assigning values until a
   recipe is recovered; expose them as config with an explicit "unknown" mark.
4. Add a GPU-shader comparison for the AIR blur; the helper is already pinned by
   `glass/tests/glass-ios-test.c`.

## 5. What must not be claimed

- That the clock material equals the iOS clock. The blur semantics, the
  composition order and the active recipe are not established.
- That the presets are Apple values. They are authored approximations.
- That the macOS and iOS render functions are equivalent. Their signatures
  differ and the macOS metallib was not decoded.

## 6. Verification performed in this pass

- Source read of `glass_gpu.h`, `glass_gpu.c`, `glass.h`, `glass_ios_metrics.h`.
- `grep` proving `glass_gpu_draw_frame`/`glass_gpu_create` are called from
  `video.c`, and `glass_ios_*` has no external call site.
- `glass/tests/glass-ios-test.c` built with gcc and run: 29 checks pass.
- No product build and no pixel output; the saver path was not exercised.
