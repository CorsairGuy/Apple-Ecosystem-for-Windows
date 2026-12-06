# Liquid Glass: binary research report

Status vocabulary:

- **CONFIRMED** — the semantic claim is backed by code read in this pass and the
  address is recorded.
- **CONFIRMED-ADDRESS** — the function exists at the recorded address and its
  prologue/body were read **in this pass**. Semantic details that come from an
  earlier pass are labelled "previous pass" next to the claim.
- **PARTIAL** — a subset (one branch, one field, one constant) is proven, or the
  evidence is from an earlier pass and has not been re-read here.
- **INFERENCE** — consistent with metadata but not proven by control/data flow.
- **UNKNOWN** — not enough data.

All addresses are unslid virtual addresses in the iOS 27.2 arm64e shared cache
unless stated otherwise. Disassembly command:
`ipsw dyld disass <DSC> --vaddr <addr> --quiet`.

This file is the single source for addresses, signatures and shader formulas.
Recipe values live in `GLASS-RECIPES.md`; the stage order lives in
`GLASS-PIPELINE.md`.

## 1. Binaries in scope

| id | platform | artefact | notes |
|---|---|---|---|
| ios27.2-dsc | iOS 27.2 arm64e | `dyld_shared_cache_arm64e` | QuartzCore, RenderBox, DesignLibrary, CoreMaterial3D, SwiftUI, SwiftUICore, CoverSheetKit, PosterKit |
| macos26-dsc | macOS 26B123 arm64e | `dsc-26B123-arm64e/dyld_shared_cache_arm64e` (+ slices) | QuartzCore, RenderBox |
| ios-metallib | iOS | QuartzCore/RenderBox/CoreMaterial3D/DesignLibrary `.metallib` | decoded to AIR/LLVM IR |
| macos-metallib | macOS | QuartzCore `default.metallib` 187 MB, RenderBox `default/archive` | extracted from `022-22150-174.dmg` with 7-Zip, **not decoded to IR** (no `metal` tool on Windows) |

The macOS metallib was extracted in this pass; it has not been decoded to LLVM
IR, so the macOS/AIR comparison is **PARTIAL**.

## 2. Entry points and functions

### 2.1 `CA::OGL::GlassBackgroundFilter::render` — 0x184373834

CONFIRMED-ADDRESS (this pass): prologue `pacibsp` + `stp` of d8–d15 and x19–x28,
then `sub sp, sp, #0x4f0`; early code dereferences `[x4]`/`[x4,#8]` (input
array), `[x2,#0x18]`, `[x5]` (two floats), `[x1,#0x28]`, `[x6,#0xc8]`.

The details below the prologue are PARTIAL, previous pass:

- Named filter inputs are read via `CA::Render::KeyValueArray::get_float_key`
  with atoms decoded from `_wordlist` (0x1846f6ca8) and
  `_stringpool_contents` (0x1846f9434); `_CAAtomGetCString` is at 0x18449e0e4.
- Fallback values when a key is absent are in `GLASS-RECIPES.md` §1. They are
  not the active clock values.
- Alpha transform: `p0`, `p0-p1`, `p1-p2`, `p2-p3` at 0x184374890–0x1843748a4,
  stored at context offsets 0x150..0x15c; distances follow at 0x160..0x16c
  (0x184374b78–0x184374b84). This matches AIR `blur_alpha0..3` /
  `blur_dist0..3` with a 0xb0 base. The GPU upload binding is not verified.

### 2.2 `TextRegularFrostedSpec` witness — 0x18c109448

CONFIRMED-ADDRESS (this pass): the function calls 0x18c107c94 and returns.
The 10.0 blur-radius override at metadata +0x14 is previous-pass evidence and
was not re-read here. Status of the override: PARTIAL.

### 2.3 TextSpec → material converter (candidate) — 0x18c105c0c

CONFIRMED-ADDRESS (this pass): body present. The detailed field mapping below
is PARTIAL, previous pass:

- `Environment.textDimensions` (metadata +0x30) → two doubles (weight, height)
  at 0x18c105c68–0x18c105c80;
- optional `normalizedFactor` clamped to [0,1] replaces weight
  (0x18c105d28–0x18c105d54);
- `TextSpec.blur.radius` loaded at 0x18c105d6c, doubled at 0x18c105d98;
- four indexed distance resolutions;
- 40-byte `Parameters.Blur` packed at 0x18c105fe8–0x18c106004;
- calls 0x18c263234 for refraction.

Whether the packed blur maps 1:1 to `GlassBackgroundUniforms` is UNKNOWN.

### 2.4 `-[DLCAFilter setInput:forInput:]` — 0x18c0fc068

CONFIRMED-ADDRESS (this pass): guard `cbz x0` + prologue. The jump table at
0x18c0fc44c and the ID→key mapping are PARTIAL, previous pass; see
`DLCA-FILTER-INPUTS.txt`.

### 2.5 AOD and control witnesses

CONFIRMED (this pass): `TextRegularAODSpec` Schema conformance 0x18c2f7030,
witness table 0x1ef27ee60, witness 0x18c29901c, body 0x18c29aae8;
`ControlClearSpec` conformance 0x18c2f2d00, table 0x1ef27f4c0, witness
0x18c26f8a0, body 0x18c2700b4; `ControlParametersModifier` conformance
0x18c2f2d78, table 0x1ef27da70, witness 0x18c26f8a4, body 0x18c274234.

The field-level constants, the condition branches and the remaining unknowns
are in `GLASS-DESIGNLIBRARY-TRACE.md`.

The 0x258-struct → `DLCAFilter` builder is `0x18c0f4e68` (single caller
`0x18c0f4dc0`, 71 `setInput:forInput:` calls: ids 1–70 plus the id-0 default
path). The copied struct is 0x258 bytes and is **not** `Parameters` (0x858);
see `GLASS-PARAMETERS-TO-FILTER.md` §1. `0x18c0faf40` is only a witness
trampoline. Offset → input table: `GLASS-PARAMETERS-TO-FILTER.md`.

## 3. Shader IR (LLVM) — background pass

Source: `glass_background_sdf_all_lpf.ll`, function `glass_background_base`,
block 299–378 and %28–%106. Status PARTIAL: one compiled variant.

### 3.1 Background blur (block 299–378)

```
t      = saturate(-d * inner_refraction_inv_height)
shift  = inner_refraction_amount * (1 - saturate(sqrt(t * (2 - t))))
s      = d + shift
r0     = saturate((s - dist0) / (dist1 - dist0))
r1     = saturate((s - dist1) / (dist2 - dist1))
r2     = saturate((s - dist2) / (dist3 - dist2))
radius = blur_radius * (a0 - a1*r0 - a2*r1 - a3*r2)
pos    = original_position + shift * transformed_normal
lod    = max(0, log2(radius < 2 ? 1 + radius/2 : radius))
color  = sample_level(backdrop, pos, lod)
rgb   /= max(alpha, epsilon)
```

The aberration-enabled branch uses the same position/radius through
`aberrate_texture` with different sampling.

### 3.2 Key/fill highlight (%28–%106)

```
result = 0
if h > 0 and sdf_is_valid:
  signed  = d + effect_offset
  inward  = -signed
  if signed < 0.5*w and (stroke_mode ? coverage < 1 : inward < h + 0.5*w):
    if stroke_mode: band = (1-coverage)*coverage
    else:
      v = 1 - saturate(inward / h)
      falloff = mix(v != 0 ? 1 : 0, v, 0.75)
      band = falloff * saturate((signed + h)/w + 0.5)
                     * saturate(inward/w + 0.5)
    aligned = dot(dir, n)
    denom   = max(1 - spread, epsilon)
    q0 = band * saturate(( aligned - spread)/denom)
    q1 = band * saturate((-aligned - spread)/denom)
    result = q0/max(1 + amount*(1-q0), eps)
           + q1/max(1 + amount*(1-q1), eps)
```

One internal factor. The shader later combines it with face/edge matrices,
compositing alpha and highlight-extension flags that are not fully mapped.

## 4. Distance and refraction evaluation

PARTIAL, previous pass:

- Tagged distance resolver 0x18c0fae64: tag 0 returns the value; tag 1 returns
  `-value*minimumDistance` (48.0 fallback); the remaining tag returns
  `value*minimumDistanceOfLargestArea` (fallback minimumDistance, then 48.0).
- V2 neighbour adjustment 0x18c0f7bd4: first-match scan (later smaller, else
  earlier larger), not global min/max.
- Refraction map evaluator 0x18c263234:
  `innerHeight = max(a*height.weight…, b*height.height…)`,
  `innerAmount = min(a*amount.weight…, b*amount.height…)`.
  The packed-subvariant branch behaves differently.

## 5. What is NOT recovered

- Active recipe for the lock-screen clock and its runtime uniforms.
- Full composition order and color matrices of the background shader.
- V2Condition enum/feature meanings.
- macOS-specific recipe values (macOS metallib not decoded).
- EDR/HDR conversion and max-headroom use.
- Zero-copy vs copy per surface.
- Generic control press/hover timings; only container/CC/focus-border
  fallbacks are recovered.
- Morph geometry of `GlassContainerMorphTargetRendererEffect`.

## 6. Checks performed in this pass

| check | result |
|---|---|
| macOS DMG listing and extraction | OK — QuartzCore + RenderBox metallib extracted |
| `ipsw dyld extract` QuartzCore/RenderBox/DesignLibrary/CoreMaterial | OK |
| `ipsw class-dump QuartzCore` | FAILED (protocol pointer/cstring read error) |
| Disassemble 0x184373834 | OK, prologue + body |
| Disassemble 0x18c109448 | OK, calls 0x18c107c94 |
| Disassemble 0x18c105c0c | OK, body present |
| Disassemble 0x18c0fc068 | OK, guard + prologue |
| macOS `GlassBackgroundFilter::render` at 0x18debc054 | OK, prologue matches iOS |
| Decode macOS metallib to IR | NOT POSSIBLE on Windows (no `metal`) |
