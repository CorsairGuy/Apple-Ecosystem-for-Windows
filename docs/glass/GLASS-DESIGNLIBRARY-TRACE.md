# DesignLibrary trace: TextRegularAODSpec, ControlClearSpec, ControlParametersModifier

Everything here was read in this pass with `ipsw dyld disass` or decoded from
the extracted DesignLibrary Mach-O. Status vocabulary is the one in
`GLASS-BINARY-RESEARCH.md`.

| item | address | status |
|---|---|---|
| TextRegularAODSpec Schema conformance | 0x18c2f7030 | CONFIRMED |
| TextRegularAODSpec Schema witness table | 0x1ef27ee60 | CONFIRMED |
| TextRegularAODSpec Schema witness | 0x18c29901c | CONFIRMED |
| TextRegularAODSpec body | 0x18c29aae8 | CONFIRMED |
| ControlClearSpec Schema conformance | 0x18c2f2d00 | CONFIRMED |
| ControlClearSpec Schema witness table | 0x1ef27f4c0 | CONFIRMED |
| ControlClearSpec Schema witness | 0x18c26f8a0 | CONFIRMED |
| ControlClearSpec body | 0x18c2700b4 | CONFIRMED |
| ControlParametersModifier Schema conformance | 0x18c2f2d78 | CONFIRMED |
| ControlParametersModifier Schema witness table | 0x1ef27da70 | CONFIRMED |
| ControlParametersModifier Schema witness | 0x18c26f8a4 | CONFIRMED |
| ControlParametersModifier body | 0x18c274234 | CONFIRMED |
| TextSpec field offsets | metadata +0x10 + 4*i | CONFIRMED (layout used by the compiler; see below) |
| ParametersContext field offsets | metadata +0x10 + 4*i | CONFIRMED |
| Spec field offsets | not recovered | UNKNOWN |
| Spec → QuartzCore filter keys | not traced | UNKNOWN |

The witness functions at 0x18c26f8a0 and 0x18c26f8a4 are single branches:
`b 0x18c2700b4` and `b 0x18c274234`. The AOD witness is `b 0x18c29aae8`.

## 0. Field-offset convention

Both constructors load a field offset with `bl <metadata accessor>` then
`ldrsw xN, [x0, #0x14]` (TextSpec) or `[x0, #0x14]`, `[0x18]`, `[0x1c]`, … with
ParametersContext/Environment. For a non-resilient Swift struct the field
offset vector starts at metadata+0x10, so `[meta+0x14]` is field index 1. This
matches the reflected field order used in the rest of these documents, e.g.
TextSpec index 1 = `blur` at `[meta+0x14]`, and ParametersContext index 1 =
`flags`. Status: CONFIRMED by the consistent use across three accessors.

## 1. TextRegularAODSpec — 0x18c29aae8

The body first calls 0x18c1050b8 (a text-spec default initializer), then writes
fields through the TextSpec metadata accessor 0x18c104a44.

### 1.1 Blur (TextSpec field index 1)

From 0x18c29abb8–0x18c29abf4:

| offset in blur | value | source |
|---|---|---|
| radius | 16.0f | 0x18c2f63b0 |
| opacities[0..2] (after radius) | 1.0, 0.5, 0.5 | 0x18c2f63b0 |
| opacities[3] | 1.0 | immediate 0x3f800000 |
| distances[0] | tag 1, payload 0.5 | immediate |
| distances[1] | tag 0, payload -1.0 | immediate 0xbf800000 |
| distances[2] | tag 0, payload 0.0 | zero |
| distances[3] | tag 0, payload 0.0 | zero |

Blur layout used: `radius` Float at +0x00, four `opacities` Floats at
+0x04..+0x13, then four `Distance` values of 8 bytes each at +0x14..+0x33.
That matches `TextSpec.Blur { radius: Float; opacities: (Float,Float,Float,Float);
distances: (Distance,Distance,Distance,Distance) }` and the observed total span
(0x34). Status: PARTIAL — the tag meaning follows §4 of the research file
(tag 1 = inset), the layout follows the struct order and the stores.

### 1.2 Refraction (field index 2)

0x18c29ac00–0x18c29ac08 stores 0x40 bytes of zero at the refraction field.
So both `TextDimensionsMap`s are `slope = 0, intercept = 0`. Effective inner
amount and height are zero. Status: CONFIRMED for the stores; the semantic
"refraction disabled" follows the evaluator in `GLASS-BINARY-RESEARCH.md` §4.

### 1.3 Highlights (field index 3)

From 0x18c29ac18–0x18c29ac3c, with constants at 0x18c2dae60 and 0x18c2f63c0:

- key opacity: 0.0f (4 bytes at +0x00)
- key height map: `slope 0, intercept 1` (doubles at +0x08)
- key spread map: `slope -10, intercept 60` (doubles at +0x18)
- then optional tags/zeros: amount tag 0, offset tag 1, ycc tag 1

Status: PARTIAL — offsets follow `Specular { opacity: Float; height:
LinearMap1D; spread: LinearMap1D; … }` with double alignment.

### 1.4 FaceEffects (field index 4)

From 0x18c29ac88–0x18c29ace4 and 0x18c29acc4:

- four floats from 0x18c2f63a0: 1.0, 0.6, 1.0, 1.0
- 0.37 (double) from 0x18c2f6588 written at +0x4c
- several zero groups and tag bytes = 1

Status: PARTIAL — the 0.37 double and the floats are confirmed; the exact
`FaceEffects { opacity: Float; ycc: YCCRange }` mapping is inferred from order.

### 1.5 RingShadow (field index 6) and DarkSpecular (field index 7)

0x18c29ad1c–0x18c29ad48:

- RingShadow: verticalOffset 0, strokeWidth 0, blurRadius 1.0, opacity 0.0f,
  maskAmount 1.0. Layout confirmed by `Parameters.RingShadow` (8/8/8/4+pad/8).
- DarkSpecular: height 0, angle 0, spread 0, spreadSDR 0, amount 1.0,
  effectOffset 0, colorBias 0. Layout confirmed by `Parameters.DarkSpecular`.

Status: CONFIRMED values and offsets; the field names follow the reflected
struct order, which is the only consistent mapping for the observed sizes.

### 1.6 Second AOD constructor — 0x18c29ad60

A separate function is reached from 0x18c2990cc. It writes different values,
including 100.0f (0x42c80000), -80.0f (0xc2a00000), 9.0f (0x41100000), and
1.5/2.0 selected by `context.flags & 0x4`. Which conformance selects it is not
established in this pass. Status: PARTIAL; do not merge its constants with the
Schema body above.

### 1.7 Tinted wrapper

The Swift metadata has
`typealias SubduedSpec = ConditionalModifiedSchema<TextRegularAODSpec, TintedFaceEffectsOverride, TintedCondition>`
(designlibrary-swift.txt, line 17117). The plain AOD constants above are
therefore not necessarily the effective values when `TintedCondition` holds.
Status: PARTIAL.

## 2. ControlClearSpec — 0x18c2700b4

Signature: x0 = output `Spec *`, x1 = `ParametersContext *` (stored at
`[x19,#0x168]`).

### 2.1 Branch conditions (CONFIRMED)

| condition | evidence |
|---|---|
| V2Condition | `bl 0x18c0db8c8` at 0x18c270240; result stored `[x19,#0x164]`; `tbz w8,#0` at 0x18c270444 |
| `ParametersContext.flags` bit 3 | 0x18c270340 `bl 0x18c0ecc00`; `ldrsw x8,[x0,#0x14]` (field index 1 = flags); `ldr x24,[x8]`; `tst x24,#0x8` |
| `Environment.colorScheme` | 0x18c27024c `bl 0x18c0d08a8`; `ldrsw x26,[x0,#0x18]` (Environment index 2 = colorScheme); `tbz w26,#0` at 0x18c270374 |

`colorScheme` is also stored at `[x19,#0xdc]` (0x18c27036c).

### 2.2 Constants (CONFIRMED values, stored offsets CONFIRMED)

| store | value | source |
|---|---|---|
| `[out+0x00]` | 0.25f | 0x3e800000 at 0x18c270834 |
| `[out+0xa8]`, `[out+0x258]` | double 0.0078125 | 0x18c2ea250 |
| `[out+0x58]` | double 8.0 | 0x4020000000000000 |
| `[out+0xb0]` | 1.0f | 0x3f800000 |
| `[out+0x140]` | two floats 0.8, -10.0 | 0xc12000003f4ccccd |
| `[out+0x1b0]` | double 20.0 | 0x4034000000000000 |
| `[out+0x248]` | double 0.35 | 0x3fd6666666666666 |
| `[out+0x250]` | double 120.0 | 0x405e000000000000 |
| `[out+0x260]`, `[out+0x2a0]`, `[out+0x2ac]` | 1.0f | 0x3f800000 |
| `[out+0x2ec]` | two floats 1.0, 1.0 | 0x3f8000003f800000 |
| `[out+0x2a4]`, `[out+0x2a8]` | see 2.3 | loaded from stack |
| `[out+0x2b0]` | colour, see 2.3 | 16 bytes from stack |
| `[out+0x264]` | colour built from stack | 0x18c270904–0x18c270924 |

Field names for these offsets are now recovered from the type metadata
(`GLASS-SPEC-LAYOUT.md`): `0x00` `Spec.backdropScale`; `0x58`
`Spec.shadow.shadowRadius`; `0xa8` `Spec.shadow.ycc` (black, white); `0xb0`
`Spec.shadow.ycc.saturation`; `0x140`/`0x144` `Spec.blur.opacities[3]` /
`distances[0]`; `0x1b0` `Spec.refraction.innerHeightRange` upper Double;
`0x248`/`0x250` `Spec.edgeBleed.normalizedBlurRadius` / `maxBlurRadius`;
`0x258` `Spec.edgeBleed.ycc`; `0x260` `Spec.edgeBleed.ycc.saturation`;
`0x2a0`/`0x2ac` `Spec.faceEffect.opacity` / `ycc.saturation`; `0x2a4`/`0x2a8`
`Spec.faceEffect.ycc.black` / `.white`; `0x2ec` `Spec.faceEffect.maxLuminance`
/ `maxLuminanceSDR`.

### 2.3 Colour branches (CONFIRMED)

Dark (`colorScheme` odd, 0x18c270378):

- colour components 0, 0, 0; opacity `flags bit3 ? 0.7799 : 0.0`
  (0x3f47ae14 = 0.7799)
- `[out+0x2a4] = 0.2`, `[out+0x2a8] = 0.6`

Light (`colorScheme` even, 0x18c2703c0):

- colour components 1, 1, 1; opacity `flags bit3 ? 0.85 : 0.4`
  (0x3f59999a, 0x3ecccccd)
- `[out+0x2a4] = 0.5`, `[out+0x2a8] = 1.0299` (0x3f83d70a)

The `fcsel` condition is the Z flag from `tst x24,#0x8`, so "bit set" selects
the second operand. Status: CONFIRMED for the values and the condition; the
names of the two floats at 0x2a4/0x2a8 are UNKNOWN because the `Spec` field
offset vector was not recovered.

### 2.4 Calls

- 0x18c0faf40 at 0x18c270238 (takes the output Spec pointer)
- 0x18c0fb078 at 0x18c27027c (lazy singleton accessor)
- 0x18c0be3f4, 0x1900ee3e0, 0x1900ed6a0, 0x1900ccec0 are Swift runtime/alloc
  helpers

Status: addresses CONFIRMED; semantics of 0x18c0faf40 PARTIAL.

## 3. ControlParametersModifier — 0x18c274234

Signature: x0 = `Spec *`, x1 = `ParametersContext *` (both saved in the
prologue at 0x18c274284–0x18c274288). The function allocates a large stack
frame (`sub sp, sp, #0x1e40`) and works on copies of the Spec.

Observed constant cluster (CONFIRMED values; target fields UNKNOWN):

- 1.0 (0x3f800000) at 0x18c2743e8, 0x18c2744d0, 0x18c274550,
  0x18c274810, 0x18c274a9c, 0x18c275a30, 0x18c275c18
- double 0.5 (0x3fe0000000000000) at 0x18c275420, 0x18c2755fc,
  0x18c276558, 0x18c276734
- double 0.7 (0x3fe6666666666666 region) at 0x18c274e88, 0x18c275ee4
- 0.4f (0x3e4ccccd) at 0x18c276814
- 1.25f (0x3fa00000) at 0x18c276858
- colour constructors: 0x18c274424–0x18c274450 build four floats and keep
  them in w20/w23/w22/w24, then call
  `SwiftUI.Color.Resolved(colorSpace:red:green:blue:opacity:)`

The function is a Schema modifier: it reads the context, builds adjusted
colours and numbers, and writes them back into the Spec copy. A field-by-field
map is not established. Status: PARTIAL; the addresses and constants are
CONFIRMED, the field mapping and the ordering relative to ControlClearSpec are
UNKNOWN.

## 4. Uniform conversion

None of these three functions writes a QuartzCore filter key. The chain that
this trace establishes is:

```
recipe witness (AOD / ControlClear) -> Spec fields (constants above)
ControlParametersModifier          -> adjusts Spec fields
```

The next link — `Spec` -> `Parameters` -> `DLCAFilter` input keys ->
`CA::OGL::GlassBackgroundFilter::render` uniforms — was **not** traced in this
pass. `DLCA-FILTER-INPUTS.txt` only proves the API key names, and
`GLASS-RECIPES.md` §1 only proves QuartzCore fallbacks. There is no evidence
here that, for example, `[out+0x58] = 8.0` becomes `inputShadowHeight` or
`inputBlurRadius`. Status: UNKNOWN. Do not map these numbers to uniforms by
name similarity.

## 5. What is now known vs still missing

Known and confirmed in this pass:

- the three conformance/witness chains and their exact bodies;
- AOD blur radius 16 with opacities (1, 0.5, 0.5, 1) and distances
  (inset 0.5, fixed -1, fixed 0, fixed 0);
- AOD refraction maps are zero;
- AOD ring shadow and dark specular values;
- ControlClearSpec's 0.25 / 8 / 20 / 0.35 / 120 / 0.8 / -10 constants, its
  colour branches and the two conditions (V2, colorScheme, flags bit 3);
- ControlParametersModifier's signature and constant cluster.

Still missing:

- the 0x258-byte struct -> filter-key conversion for controls and text (the
  `Spec` layout itself is recovered in `GLASS-SPEC-LAYOUT.md`);
- the nominal type of `Spec.faceEffect` (indirect type reference);
- which AOD conformance is active (plain vs Tinted wrapper vs the
  0x18c29ad60 variant);
- the meaning of `Distance` tag 1 (inset vs outset) beyond the earlier
  inference;
- any runtime capture of the effective values.
