# Spec: field-offset vector and field names

Binary: iOS 27.2 DesignLibrary, DSC `dyld_shared_cache_arm64e`.

## 1. Result

`Spec` is a real type with 17 fields. Its layout was recovered from the
binary, not inferred:

| item | address | status |
|---|---|---|
| field descriptor | `0x18c32ea48` | CONFIRMED |
| nominal type descriptor | `0x18c305f64` | CONFIRMED |
| type metadata (kind `0x200`) | `0x1e2e48de8` | CONFIRMED |
| value witness table | `0x1e2e48d80` | CONFIRMED |
| field-offset vector | metadata `+0x10`, 17 × `u32` | CONFIRMED |

The metadata address `0x1e2e48de8` is exactly the pointer loaded by the
trampoline `0x18c0faf40` (`adrp 0x1e2e48000 + 0xde8`). That thunk therefore
destroys a `Spec` through VWT slot `[1]`; it is not a Parameters builder.

## 2. Spec field offsets

| # | field | offset | next | size |
|---|---|---|---|---|
| 0 | `backdropScale` | `0x000` | `0x010` | 16 |
| 1 | `shadow` | `0x010` | `0x130` | 288 |
| 2 | `blur` | `0x130` | `0x1a0` | 112 |
| 3 | `refraction` | `0x1a0` | `0x208` | 104 |
| 4 | `edgeBleed` | `0x208` | `0x2a0` | 152 |
| 5 | `faceEffect` | `0x2a0` | `0x2f8` | 88 |
| 6 | `highlights` | `0x2f8` | `0x48c` | 468 |
| 7 | `blurFill` | `0x48c` | `0x4a0` | 20 |
| 8 | `ringShadow` | `0x4a0` | `0x4c8` | 40 |
| 9 | `darkSpecular` | `0x4c8` | `0x4f8` | 48 |
| 10 | `intelligence` | `0x4f8` | `0x5c0` | 200 |
| 11 | `backgroundAberrationLensing` | `0x5c0` | `0x608` | 72 |
| 12 | `backdropLensing` | `0x608` | `0x650` | 72 |
| 13 | `contentLensing` | `0x650` | `0x680` | 48 |
| 14 | `controlDisplacement` | `0x680` | `0x690` | 16 |
| 15 | `adaptivity` | `0x690` | `0x6e0` | 80 |
| 16 | `sdrAdjustment` | `0x6e0` | `0x700` | 32 |

Sizes are the differences between consecutive offsets; the last is the
aligned size implied by the body writing up to `0x6f0` + 16 bytes.

## 3. Nested layouts

All of these are nested types of `Spec` (parent descriptor `0x18c305f64`) and
were read from their own metadata vectors.

### Spec.Shadow — `0x18c32eb58`, metadata `0x1e2e49070`

| field | offset |
|---|---|
| `normalizedHeight` | `0x00` |
| `normalizedAmount` | `0x08` |
| `blurRadius` | `0x10` |
| `opacity` | `0x18` |
| `shadowRadius` | `0x48` |
| `offset` | `0x88` |
| `ycc` | `0x98` |
| `vibrancyContibution` | `0xe0` |

### Spec.Blur — `0x18c32ebc8`, metadata `0x1e2e49108`

| field | offset |
|---|---|
| `opacity` | `0x00` |
| `opacities` (4 × Float, ends where `distances` starts) | `0x04` |
| `distances` (only `distances[0]` at `0x14` is pinned by the body; the span to `blurRadius` is larger than 4 floats, so the element count is not established) | `0x14` |
| `blurRadius` | `0x38` |
| `outerRefractionBlurRadius` | `0x64` |

### Spec.Refraction — `0x18c32ec14`, metadata `0x1e2e49568`

| field | offset |
|---|---|
| `normalizedInnerHeight` | `0x00` |
| `innerHeightRange` (2 × Double) | `0x08` |
| `normalizedInnerAmount` | `0x18` |
| `innerAmountRange` | `0x20` |
| `normalizedOuterHeight` | `0x30` |
| `outerHeightRange` | `0x38` |
| `normalizedOuterAmount` | `0x48` |
| `outerAmountRange` | `0x50` |
| `outerOpacity` | `0x60` |

### Spec.EdgeBleed — `0x18c32ec90`, metadata `0x1e2e48eb8`

| field | offset |
|---|---|
| `opacity` | `0x00` |
| `normalizedHeight` | `0x30` |
| `normalizedAmount` | `0x38` |
| `normalizedBlurRadius` | `0x40` |
| `maxBlurRadius` | `0x48` |
| `ycc` | `0x50` |
| `useDarkenBlending` | `0x95` |

### FaceEffects (shape used by `Spec.faceEffect`) — `0x18c3058b8`

| field | offset |
|---|---|
| `opacity` | `0x00` |
| `ycc` | `0x04` |
| `maxLuminance` | `0x4c` |
| `maxLuminanceSDR` | `0x50` |

`YCC` — `0x18c305730`: `black` `0x00`, `white` `0x04`, `saturation` `0x08`,
`normalFill` `0x0c`, `dodgeFill` `0x20`, `burnFill` `0x34`.

## 4. The requested offsets

| offset | name | evidence |
|---|---|---|
| `0x058` | `Spec.shadow.shadowRadius` | `0x10 + 0x48`; body stores double 8.0 |
| `0x140` | `Spec.blur.opacities[3]` | `0x130 + 0x10`; 4th of the 4 floats at `blur+0x04` |
| `0x144` | `Spec.blur.distances[0]` | `0x130 + 0x14`; first of the 4 floats at `blur+0x14` |
| `0x1b0` | `Spec.refraction.innerHeightRange` upper Double | `0x1a0 + 0x10`; range at `+0x08`, 2 × Double |
| `0x248` | `Spec.edgeBleed.normalizedBlurRadius` | `0x208 + 0x40`; body stores double 0.35 |
| `0x250` | `Spec.edgeBleed.maxBlurRadius` | `0x208 + 0x48`; body stores double 120.0 |
| `0x2a4` | `Spec.faceEffect.ycc.black` | `0x2a0 + 0x04`; body stores 0.2 / 0.5 |
| `0x2a8` | `Spec.faceEffect.ycc.white` | `0x2a0 + 0x08`; body stores 0.6 / 1.0299 |

The `faceEffect` field's own type reference is indirect (`0x18c319bb0`), so its
exact nominal type was not resolved. The names `ycc.black`/`ycc.white` come
from the identically shaped `FaceEffects` + `YCC` types in the same binary and
match the stored values and the `+0x4c/+0x50` pair `(1.0, 1.0)` at
`Spec+0x2ec`. Status for those two names: **INFERENCE**; offsets and values are
CONFIRMED.

## 5. Cross-checks with the ControlClearSpec body

The body `0x18c2700b4` writes constants that now line up with the layout:

| body store | Spec field | value |
|---|---|---|
| `0x18c270838` `str x8,[x21]` | `backdropScale` (16-byte field) | 0.25f |
| `0x18c270864` `[x21,#0x58]` | `shadow.shadowRadius` | 8.0 double |
| `0x18c270844` `[x21,#0xa8]` | `shadow.ycc` (`black`,`white`) | double 0.0078125 = floats 0.0, 1.0 |
| `0x18c27089c` `[x21,#0x140]` | `blur.opacities[3]`, `blur.distances[0]` | 0.8f, -10.0f |
| `0x18c2708d4` `[x21,#0x1b0]` | `refraction.innerHeightRange` upper | 20.0 double |
| `0x18c2708f8` `[x21,#0x248]` | `edgeBleed.normalizedBlurRadius` | 0.35 double |
| `0x18c270900` `[x21,#0x250]` | `edgeBleed.maxBlurRadius` | 120.0 double |
| `0x18c270848` `[x21,#0x258]` | `edgeBleed.ycc` (`black`,`white`) | 0.0, 1.0 |
| `0x18c27090c` `[x21,#0x260]` | `edgeBleed.ycc.saturation` | 1.0f |
| `0x18c270948` `[x21,#0x2a0]` | `faceEffect.opacity` | 1.0f |
| `0x18c270950/954` `[#0x2a4/2a8]` | `faceEffect.ycc.black/white` | 0.2/0.6 or 0.5/1.0299 |
| `0x18c270958` `[x21,#0x2ac]` | `faceEffect.ycc.saturation` | 1.0f |
| `0x18c2709a0` `[x21,#0x2ec]` | `faceEffect.maxLuminance`, `maxLuminanceSDR` | 1.0f, 1.0f |

This also explains the two `0.0078125` doubles: `0x3f80000000000000` is the
bit pattern of the float pair `(0.0, 1.0)`, written as one 8-byte store into a
YCC header.

## 6. Why the first descriptor attempt failed

The field descriptor is only reachable through the right offsets:

- `TypeContextDescriptor` is 16 bytes: `flags+parent+name` (12) plus
  `AccessFunction` (+12). The `Fields` pointer sits at `+16`, and the
  relative offset is taken from `+16` itself.
- Using `+12` as the base reads the header four bytes early: `NumFields` then
  comes from the packed kind/record-size word of the neighbouring record
  (`0xc0000` for both types here), and the type-name pointer is garbage. That
  is why a first scan produced no usable descriptor. The correct computation
  is `0x18c3077e0 + 16 + 0x28254 = 0x18c32fa44` for ControlClearSpec and
  `0x18c305f64 + 16 + 0x28ad4 = 0x18c32ea48` for `Spec`.
- The record layout in this binary is 12 bytes: `flags` at `+0`, type
  reference at `+4`, field-name relative pointer at `+8`. Parsing it as
  `{name, type, flags}` yields garbage and was the second reason the early
  scanner failed.

## 7. What is still open

- The exact nominal type of `Spec.faceEffect` (indirect type ref not decoded).
- The conversion from `Spec` to the 0x258-byte struct consumed by the filter
  builder `0x18c0f4e68`. That struct is not the `Parameters` type either:
  `Parameters` is at `0x18c3056a4` and is at least `0x858` bytes with
  `_shadow` at `0x18`, `_blur` at `0xac`. The 0x258 struct's shadow block is at
  `0x08` and its blur radius at `0x98`, so it is a third, smaller type.
