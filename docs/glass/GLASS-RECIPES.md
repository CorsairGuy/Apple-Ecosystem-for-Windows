# Liquid Glass: recipes and values

Four layers must be kept distinct. Mixing them is how the previous pass
produced wrong presets.

1. **QuartzCore fallback** — values used only when a named filter input is
   absent (`CA::OGL::GlassBackgroundFilter::render`, 0x184373834).
2. **DesignLibrary recipe constants** — what a spec constructor stores into
   `TextSpec`/`ControlSpec` before conversion.
3. **Recipe after modifiers** — V2, accessibility, device, interaction.
4. **Actual GPU uniforms** — what the shader receives after all conversion.

Only (1) and (2) are partly recovered. (3) and (4) are UNKNOWN for the active
clock.

Every value below is **PARTIAL** and comes from the earlier disassembly pass,
not from a re-read in this pass. The addresses are the evidence anchors.

## 1. QuartzCore fallbacks (NOT active values)

| key | fallback |
|---|---:|
| innerRefractionAmount | -150 |
| innerRefractionHeight | 60 |
| outerRefractionAmount | 100 |
| outerRefractionHeight | 50 |
| blurRadius | 30 |
| blurOpacity0..3 | 1, 0.1, 0.1, 0.4 |
| blurDistance0..3 | -450, -3, -0.0, 0 |

Source: read instructions at 0x184373e14–0x184374088.

## 2. Text recipes

### TextRegularClearSpec — 0x18c104e38 (PARTIAL)

- blur radius 1.0
- blur opacities (0.0, 0.5, 0.5, 1.0) from 0x18c2f6450
- refraction amount pair (-20, -80) twice
- refraction height pair (0, 6) twice
- highlights: 50.0 or 80.0 chosen by an unidentified runtime predicate

### TextRegularLegacyFrostedSpec — 0x18c107c94 (PARTIAL)

- blur radius 3.0
- blur opacities (0.5, 1.0, 0.5, 1.0) from 0x18c2f64e0
- refraction amount pair (-20, -50) twice from 0x18c2f64f0
- refraction height pair (0, 6) twice from 0x18c2f6470
- highlights: (0, 0.75) at 0x18c2f6500 and (10, 50) at 0x18c2f6510

### TextRegularFrostedSpec — 0x18c109448 (PARTIAL)

- calls legacy constructor 0x18c107c94 (CONFIRMED-ADDRESS this pass)
- overrides blur radius to 10.0 at metadata +0x14 (previous pass; not re-read)
- may be wrapped by `ConditionalModifiedSchema<..., V2TextDefaults, V2Condition>`

### TextRegularAODSpec — 0x18c29901c → 0x18c29aae8 (PARTIAL)

- blur radius 16.0
- blur opacities (1.0, 0.5, 0.5, 1.0)
- blur distances: tag 1 payload 0.5, then fixed -1.0, fixed 0, fixed 0
- refraction: both maps zero (inner amount and height become 0)
- highlights key: opacity 0.0, height map (0, 1), spread map (-10, 60)
- ringShadow: 0, 0, 1.0, 0.0, 1.0
- darkSpecular: 0, 0, 0, 0, amount 1.0, 0, 0
- wrapped by `ConditionalModifiedSchema<TextRegularAODSpec, TintedFaceEffectsOverride, TintedCondition>` in one typealias, so these are not always the effective values

A second constructor at 0x18c29ad60 writes different constants (100.0, -80.0,
9.0, and 1.5/2.0 by `flags & 0x4`); which conformance selects it is UNKNOWN.
Details: `GLASS-DESIGNLIBRARY-TRACE.md` §1.

### TVPortraitClockTextSpec — 0x18c299090 → 0x18c29b4a8 (PARTIAL)

- blur radius 10.0
- blur opacities (1.0, 0.6, 0.0, 0.0)
- refraction amount pair (-20, -80), height pair (0, 8.5)
- This is a **tvOS-named** recipe. It is not evidence for the iOS lock screen.

### HomeFaceFlowBaseSpec — 0x18c29936c → 0x18c29af34 (PARTIAL)

- blur radius 72.0 or 0.0 by `ParametersContext.flags` bit 2
- blur opacities (1.0, 0.25, 1.0, 1.0) from 0x18c2f6400
- `HomeFaceFlowRingShadow` (0x18c299318): verticalOffset 12.0, strokeWidth 4.0,
  blurRadius 5.0, opacity 0.1, maskAmount 0.0

### V2TextDefaults — 0x18c106e38 (PARTIAL)

- ringShadow: verticalOffset 8.0, strokeWidth 4.0, blurRadius 5.0,
  opacity 0.0, maskAmount 0.0
- darkSpecular: height 1.0, angle π/2, spread π/2, spreadSDR 2π/3, amount 0.5,
  colorBias -0.2
- effectOffset = `x < 0.5 ? -2*x : -x`; x is consistent with
  `environment.pixelLength` (INFERENCE)
- Activation via V2Condition (0x18c105be4 → 0x18c0db8c8): UNKNOWN

## 3. Controls

### ControlClearSpec — 0x18c26f8a0 → 0x18c2700b4 (PARTIAL)

Confirmed constants, now with field names from the recovered `Spec` layout
(`GLASS-SPEC-LAYOUT.md`): `backdropScale` 0.25 at +0x00; shadow →
`shadow.shadowRadius` 8.0 at +0x58; `shadow.ycc` (black 0, white 1.0) written
as the double 0.0078125 at +0xa8 and `shadow.ycc.saturation` 1.0 at +0xb0;
blur → `opacities[3]` 0.8 and `distances[0]` -10.0 at +0x140; refraction →
`innerHeightRange` upper 20.0 at +0x1b0; edgeBleed → `normalizedBlurRadius`
0.35 at +0x248, `maxBlurRadius` 120.0 at +0x250, `ycc` (0, 1.0) at +0x258,
`ycc.saturation` 1.0 at +0x260; faceEffect → `opacity` 1.0 at +0x2a0,
`ycc.black/white` 0.2/0.6 or 0.5/1.0299 at +0x2a4/+0x2a8, `ycc.saturation`
1.0 at +0x2ac, `maxLuminance`/`maxLuminanceSDR` (1.0, 1.0) at +0x2ec.

Colour branches: dark (colorScheme odd) black with opacity 0 or 0.7799 and
+0x2a4/+0x2a8 = 0.2/0.6; light white with opacity 0.4 or 0.85 and
0.5/1.0299. The choice inside each branch depends on `ParametersContext.flags`
bit 3. The function also calls V2Condition 0x18c0db8c8.

`Spec` field names for these offsets are UNKNOWN: the Spec field-offset vector
was not recovered. Details: `GLASS-DESIGNLIBRARY-TRACE.md` §2.

Filter side: the 0x258-struct → `DLCAFilter` builder is `0x18c0f4e68`, and its
full offset → input table is in `GLASS-PARAMETERS-TO-FILTER.md`. It consumes a
`0x258`-byte struct that is **not** `Parameters`, while this function materialises at least `0x2b0`
bytes with a double at `+0xa8`; the conversion between the two is still
UNKNOWN, so none of the constants above can yet be named as a filter input.

### ControlParametersModifier — 0x18c26f8a4 → 0x18c274234 (PARTIAL)

Schema modifier with signature `Spec* x0, ParametersContext* x1`. Confirmed
constant cluster: 1.0, double 0.5, double 0.7, 0.4f, 1.25f, plus colour
construction. Field-by-field mapping is UNKNOWN. Details:
`GLASS-DESIGNLIBRARY-TRACE.md` §3.

`GlassRecipes.ControlRecipe` composes `ControlClearSpec` with
`ApplyPostProcessing`, `ControlParametersModifier`, inactive-state
modifications, reduced transparency/motion handling and layer disabling.

### ControlCenterRecipe.IdiomModifier — 0x18c27733c → 0x18c278400 (PARTIAL)

| interaction | float @+0x2a4 | float pair @+0x2a8 |
|---|---:|---:|
| rollover | 0.9 | (1.3, 1.0) |
| pressed | ~0.74 | (1.22, 1.06) |
| neither | 0.1 | (0.9, 1.3) |

Literal float32 patterns at 0x18c2f3068/0x18c2f3060/0x18c2f3058.
ControlCenter-specific; do not apply to generic controls. Field names, color
payload, and how `disabled`/`deeplyPressed` reach this modifier are UNKNOWN.

### FocusBorderRecipe.Modifier — 0x18c27b4b8 → 0x18c27b768 (PARTIAL)

Selects 10/20, 15/30, ~0.15/0.30 by pressed. Destination fields UNKNOWN.

## 4. What the Windows presets may use

The Windows `GLASS_STYLE_*` presets are **authored approximations**, not Apple
values. They must be labelled as such. The only numbers that may be called
"recovered" are the source-level constants above, and even those are not final
uniforms.

## 5. Missing to finish recipes

- Active clock recipe and its post-modifier values.
- `Spec` field offsets, so the ControlClearSpec/ControlParametersModifier
  constants can be named rather than only numbered.
- The `Spec` → `Parameters` → filter-key conversion for controls and text.
- Accessibility reduced-transparency and reduced-motion branches.
- Device-class branches.
- The uniform conversion from `Parameters.Blur` and `TextSpec.refraction`.
