# Glass: connecting the renderer to the recovered input table

Status: **plan only.** Nothing here changes renderer, shader or engine code.
The connection is a data manifest plus the parameter surface the engine
already has (`glass_material_set` / `overlay.ini` / presets).

Goal: make every DLCAFilter input of the Liquid Glass builder addressable by
its recovered `id -> key`, and state for each value whether it is **RECOVERED**
(proved in the iOS binary) or **AUTHORED** (chosen locally), without inventing
values the binary does not contain.

## 1. Where the values live in the engine today

| Anchor | Role |
|---|---|
| `glass/include/glass.h:67-157` | `GlassMaterial` — the only parameter store. Field names are the recovered uniform spellings (`face_opacity`, `blur_radius`, `ring_shadow`, …) |
| `glass/src/glass.c:103` | `glass_material_init` — presets per style; the default blur LUT (`blur_alpha[4]`, `blur_dist[4]`) is set for all styles at `:121-128` |
| `glass/src/glass.c:212` | `GLASS_STYLE_CLEAR` preset — the ControlClear profile; `blur_radius = 18.0f` at `:217` |
| `glass/src/glass.c:359` | `glass_material_set(name, value)` — the name surface; the float key table starts at `:400` |
| `glass/src/glass.c:505` | `glass_material_get` — read-back table, same names |
| `glass/src/glass_ios_metrics.c:20,43` | recovered blur arithmetic already implemented (distance tags, `radius + radius` for text) |
| `wallpaper/native/overlay.c:39-41, 328, 349-352, 443-446` | three materials (clock/buttons/panel), presets, and `glass.*` keys from `%LOCALAPPDATA%\AppleEcosystem\overlay.ini` |
| `wallpaper/native/glass_gpu.c:107` | `cbuffer Params` — GPU uniforms are filled from the same `GlassMaterial` per draw; there is no second parameter copy |

Consequence: the engine has **no place** where an input id exists. It has a
name surface and a struct. The plan therefore adds one data file and binds by
name; no struct field, shader, pass or uniform is added.

## 2. What the recovered side actually contains

| Artifact | Content | Status |
|---|---|---|
| `ios-glass/DLCA-FILTER-INPUTS.txt` | 71 rows: id `0..70`, dispatch address, CFString key | CONFIRMED (id 0 is the `b.hi` default path, `inputBleedAmount`) |
| `GLASS-PARAMETERS-TO-FILTER.md` §2 | 39 rows `0x258-struct offset -> input id -> key -> call site` (the column is titled `Parameters offset` there, but the struct is not `Parameters` — see that file's §1) | CONFIRMED-ADDRESS (per-row, from the builder listing) |
| builder transforms | `Parameters+0x98 x 0.5 -> id 19` (`0x18c0f4ef8`); `+0xac..+0xb8 x 0xbc -> ids 15..18` (`0x18c0f4f3c`) | CONFIRMED |
| ids without a Parameters row | **32**: `2,3,4,5,6,7,8,20,21,31,37,38,39,40,41,54,55,56,57,58,59,60,61,62,63,64,65,66,67,68,69,70` | key CONFIRMED, source UNKNOWN |
| id 54 | key is literally unknown (helper `0x1900ed970`, entry arg `x0`) | UNKNOWN |

So: all 71 keys are known, 39 inputs have a proved Parameters offset, and
**no ControlClear input has a fully proved value path** (see §5).

## 3. How each id binds to an engine field

Three binding classes. Only the first may be wired automatically.

**EXACT (15 ids)** — same physical quantity, one engine field, and no second
iOS input competing for that field:

| ids | engine field |
|---|---|
| 11,12,13,14 | `blur_dist[0..3]` |
| 15,16,17,18 | `blur_alpha[0..3]` |
| 19 | `blur_radius` |
| 28 | `face_opacity` |
| 29,30 | `inner_refraction_amount`, `inner_refraction_height` |
| 32,33 | `outer_refraction_amount`, `outer_refraction_height` |
| 58 | `ring_shadow` |

Checked against the code, not the names: `blur_alpha[i]` is a per-level weight
(`glass.c:1061`), `blur_dist[i]` a per-level sample distance (`:1062`),
`blur_radius` a radius, `face_opacity` the face alpha (`:1330`), the
refraction pairs are a percent-of-bevel amount (`:1158`) plus a px height
(`:1051-1053`), and `ring_shadow` is an opacity weight on the rim band
(`:1303`). Engine-side extras do not break the binding: `blur_dist` is further
multiplied by `radius_gain * surface scale`, and `blur_radius` carries the
recovered `x0.5` transform.

**APPROX (27 ids)** — the engine field is a different quantity, covers two iOS
inputs at once, or has a competing iOS input; binds only as documentation,
never as "the recovered value":

| ids | engine field | why not exact |
|---|---|---|
| 0 | `edge_bleed` | the bleed group has both `inputBleedAmount` (double, default branch) and `inputBleedOpacity` (float, id 10); the engine collapses them into one 0..1 weight (`glass.c:1214`), and the double's scale is unproven |
| 9 | `edge_bleed_height` | the engine uses it as a **normal sample distance** (`:1211`), while iOS separates `BleedHeight`, `BleedBlurRadius` (id 1, UNBOUND) and `BleedDistance0` (id 7, UNBOUND); `+0x150` could be any of the three |
| 23,26,27 | `tint`, `saturation`, `white` | face colour-matrix fill colour / saturation / white are matrix terms, not the grade |
| 34,35 | `refraction_threshold0/1` | iOS "distance" band vs engine thresholds |
| 39,40 | `holding_tone`, `white` | SDR holding-tone enable/white |
| 41,42,51 | `shadow_opacity` | iOS keeps `ShadowOpacity` (float, `+0x88`) and `ShadowAmount` (double, `+0x18`) apart; the engine has one weight (`:1314`), so the field plays both |
| 49 | `shadow_height` | the band width is a falloff distance (`:1313`), but iOS has `ShadowHeight` `+0x20`, `ShadowRadius` `+0x38` and `ShadowBlurRadius` `+0x30`; the dimension matches, the specific input does not |
| 50 | `shadow_offset_x/y` | one double vs a 2-D offset |
| 55,56 | `ring_shadow_offset_x/y`, `ring_shadow_width` | offset split; the engine width is a **half-width** (`1 - |depth+offset|/width`, `:1296-1298`) while iOS has `RingShadowStrokeWidth`, so a x2 relation is unproven |
| 57 | `ring_shadow_height` | iOS blur radius vs engine falloff |
| 60,61,62,64,65 | `key_height`, `key_angle`, `key_spread`, `key_highlight`, `key_offset` | one iOS `KeyFill*` input feeds **both** engine halves (`key_height`/`fill_height`, `key_angle`/`fill_angle`, `key_highlight`/`fill_highlight`); only the key half can be bound, and the fill has no spread or offset |
| 63 | `key_spread` | SDR variant of the same spread (the fill has no spread at all) |
| 67,68,69,70 | `fill_opacity` | blur-fill group (radius/lighten/darken/normal) has no exact field |

**UNBOUND (29 ids)** — no field, and none should be added for the connection:
`1,2,3,4,5,6,7,8,10,20,21,22,24,25,31,36,37,38,43,44,45,46,47,48,52,53,54,59,66`
(bleed CM terms, darken blend, clamp, EDR headroom, SDR gradient, shadow CM,
shadow radius/vibrancy, ring mask, colour bias, and id 54).

## 4. Provenance labels

Applied **per input**, not per table:

| Label | Meaning |
|---|---|
| `RECOVERED-KEY` | id → key proved (all 71) |
| `RECOVERED-TRANSFORM` | the builder transform into that input is proved (ids 15–19) |
| `RECOVERED-VALUE` | a value is proved **and** its transfer to that input is proved. **None today** |
| `RECOVERED-SPEC` | the value is proved at a Spec offset, but the transfer into `Parameters`/the input is not proved |
| `AUTHORED` | the number comes from the engine preset or `overlay.ini`; no binary evidence |
| `UNBOUND` | the id has no engine field |

Rule that the plan enforces: a recovered **key** or a recovered **transform**
does not make the **value** recovered. `RECOVERED-TRANSFORM` + `AUTHORED` value
is the normal state for ids 15–19.

## 5. ControlClear: the classification that matters

| Fact | Address | Label |
|---|---|---|
| `Spec+0x168` (`blur.blurRadius`) and the whole blur block `+0x168..+0x188` are zeroed | `0x18c2708bc`, `0x18c2708c8` | CONFIRMED |
| `blur.opacities[3] = 0.8` | `0x18c27089c` (`0x3f4ccccd`) | RECOVERED-SPEC |
| `blur.distances[0] = -10` | `0x18c27089c` (`0xc1200000`) | RECOVERED-SPEC |
| `faceEffect.maxLuminance = 1.0`, `maxLuminanceSDR = 1.0` | `0x18c2709a0` | RECOVERED-SPEC (transfer PARTIAL) |
| everything else in the Clear preset | `glass/src/glass.c:212-259` | AUTHORED |

**Blur radius (id 19).** The only Spec slot that could carry it is zeroed by
the ControlClear body, and no other producer is traced. Therefore:

- transform `Parameters+0x98 x 0.5 -> inputBlurRadius` — **RECOVERED**;
- engine value `blur_radius = 18.0f` (`glass.c:217`) — **AUTHORED**;
- the manifest row must carry `spec_zeroed=0x18c2708bc` and must not claim
  that `9.0` (= 18 / 2) is an iOS value. If a non-zero source is ever traced,
  the conversion is `input = source / 2`, not a new authored constant.

The same treatment applies to `blur_alpha[3]` (0.08f, `glass.c:124`) against
`opacities[3] = 0.8` and to `blur_dist[0]` (0.0f) against `distances[0] = -10`:
the Spec numbers exist, the binding to `+0xb8`/`+0x9c` does not.

## 6. Where the connection is stored

One new **data** file, no engine code:

`glass/data/glass-inputs.tsv`

```
id  key                          dispatch      params   transform  field                     binding  provenance         evidence
0   inputBleedAmount             0x18c0fc408   0x148    -          edge_bleed                APPROX   AUTHORED           ios-params-0258-gap
11  inputBlurDistance0           0x18c0fc300   0x9c     -          blur_dist[0]              EXACT    RECOVERED-SPEC     ios-clear-spec-blur
18  inputBlurOpacity3            0x18c0fc27c   0xb8     x0xbc      blur_alpha[3]             EXACT    AUTHORED           ios-builder-opacity-scale
19  inputBlurRadius              0x18c0fc2f4   0x98     x0.5       blur_radius               EXACT    AUTHORED(spec zeroed 0x18c2708bc)
24  inputFaceColorMatrixMaxLuma  0x18c0fc384   0x140    -          -                         UNBOUND  RECOVERED-SPEC     ios-clear-spec-maxluma
```

- `dispatch` comes from `DLCA-FILTER-INPUTS.txt`; `params`/`transform` from
  `GLASS-PARAMETERS-TO-FILTER.md` §2; `field`/`binding` from §3 here;
  `provenance` from §4–§5.
- The manifest is the single place where "RECOVERED" is written down. Engine
  values stay where they are: `GlassMaterial` presets (`glass.c:103-350`) and
  `overlay.ini` overrides through `glass_material_set` (`overlay.c:443-446`).
- No new fields, no renaming: the EXACT rows already resolve in the existing
  `glass_material_set` table, which is what makes "no code change" possible.
- The GPU path needs nothing: `glass_gpu.c` derives its `cbuffer Params` from
  the same `GlassMaterial`.

## 7. Steps

1. **Generate the manifest** (script, reads the two existing artifacts, writes
   TSV). No engine file is touched.
2. **Fill `field`/`binding` once** by hand from §3 (15/27/29) and review; the
   classification never changes automatically.
3. **Assert the name surface** in a test only: every EXACT/APPROX field name
   must be accepted by `glass_material_set` (returns 1) and read back by
   `glass_material_get`; every id `0..70` appears exactly once; keys match
   `DLCA-FILTER-INPUTS.txt` byte for byte. This is a test, not renderer code.
4. **Do not seed presets from the manifest yet.** `RECOVERED-SPEC` rows have no
   proved binding to an input, so writing them into `glass.c` would turn an
   unknown into a preset.
5. **Upgrade later, one row at a time:** when the runtime capture
   (`GLASS-RUNTIME-CAPTURE.md`) proves an input value, change that row to
   `RECOVERED` and the matching preset value in the same commit, citing the
   capture line.

## 8. Acceptance checks

- Manifest: 71 rows, ids `0..70` unique, 15 EXACT, 27 APPROX, 29 UNBOUND.
- Every EXACT name resolves in `glass_material_set`; no UNBOUND id has a field.
- 39 ids carry `params`; the other 32 carry `-`, matching §2 exactly.
- Blur radius row: `transform = x0.5`, `provenance = AUTHORED`, note
  `spec zeroed 0x18c2708bc`, and the engine site `glass/src/glass.c:217`.
- `git diff` over steps 1–3 touches no file under `glass/src`, `glass/include`
  or `wallpaper/native`; only `glass/data/` and a test file are new.

## 9. Non-goals and traps

- Do not rename `GlassMaterial` fields to the iOS keys: the engine names are
  the public config surface (`overlay.ini`), and 29 ids have no field at all.
- Do not call a value recovered because its key or its `×0.5`/`×0xbc` transform
  is recovered.
- Do not read `Spec+0x168` as a source for ControlClear: it is zeroed at
  `0x18c2708bc`; a non-zero blur must come from a recipe default or a
  derivation that is not traced.
- Do not bind `inputClamp`, `inputMaxHeadroom`, the colour-matrix terms or
  `inputBlurFill*` to unrelated fields to "complete" the table; they stay
  UNBOUND until a field with the same meaning exists.
