# GLASS — Spec → 0x258 struct (name UNKNOWN): what writes `+0x98` and `+0x140`

Scope: iOS DesignLibrary, `dyld_shared_cache_arm64e`, DesignLibrary
`__TEXT` vmaddr `0x18c0bc000`. Companion to `GLASS-SPEC-LAYOUT.md`,
`GLASS-PARAMETERS-TO-FILTER.md`, `GLASS-DESIGNLIBRARY-TRACE.md`.

Status alphabet used everywhere: **CONFIRMED-ADDRESS** (instruction-level
proof at the cited address), **CONFIRMED** (address plus a second independent
fact), **PARTIAL**, **INFERENCE**, **UNKNOWN**. Nothing here is inferred from
constants alone; each claim names the instruction it rests on.

## 1. `0x18c0dab40` is not a converter

**CONFIRMED-ADDRESS.** `0x18c0dab40` is the middle of `sub_18c0d96f0`
(entry `0x18c0d96f0`, frame `0x1f50`). The two instructions in question are

```
0x18c0dab40: ldr  d0, [x19, #0x1b8]   ; x19 = sp (frame), not a Parameters base
0x18c0dab44: str  d0, [x19, #0xb30]
0x18c0dab48: ldr  d0, [x19, #0x250]
0x18c0dab4c: str  d0, [x19, #0xb38]
0x18c0dab50: mov  x8, #0x7ff0000000000000   ; +inf
0x18c0dab54: str  x8, [x19, #0xb40]
0x18c0dab58: ldr  d1, [x19, #0x1a0]
0x18c0dab5c: str  d1, [x19, #0xb48]
0x18c0dab60: str  d0, [x19, #0xb50]
0x18c0dab64: str  x8, [x19, #0xb58]
0x18c0dab68: ldr  s0, [x19, #0x1ac]
0x18c0dab6c: str  s0, [x19, #0xb60]
0x18c0dab70: mov  x8, #0x4050000000000000   ; 64.0
0x18c0dab74: str  x8, [x19, #0xb68]
0x18c0dab78: mov  x8, #0x4064000000000000   ; 160.0
0x18c0dab7c: str  x8, [x19, #0xb70]
0x18c0dab88: ldr  q0, [x19, #0x160]
0x18c0dab8c: str  q0, [x19, #0xb80]
0x18c0dab90: mov  w9, #0x201
0x18c0dab94: strh w9, [x19, #0xb90]
0x18c0dab98: mov  x9, #0x3fd6666666666666   ; 0.35
0x18c0daba0: str  x9, [x19, #0xb98]
0x18c0daba4: str  x9, [x19, #0xba0]
0x18c0daba8: ldr  d0, [x19, #0x1b0]
0x18c0dabac: str  d0, [x19, #0xba8]
0x18c0dabb0: str  x8, [x19, #0xbb0]
0x18c0dabb4: ldr  s0, [x19, #0x1e4]
0x18c0dabb8: str  s0, [x19, #0xbb8]
0x18c0dabbc: ldr  s0, [x19, #0x23c]
0x18c0dabc0: str  s0, [x19, #0xbbc]
0x18c0dabc4: ldr  s0, [x19, #0x234]
0x18c0dabc8: str  s0, [x19, #0xbc0]
```

The window `sp+0xb00 … sp+0xbc4` is a **frame-local descriptor** assembled
from Spec refraction/edge-bleed fields plus constants
(`+inf`, `64.0`, `160.0`, `0.35`, `20.0`, halfword `0x201`). It is not the
0x258-byte struct: the destination base is `sp`, the writes are spaced
8 bytes apart through `+0xbc4`, and no 0x258-byte copy follows the block.

**CONFIRMED.** The owner function `sub_18c0d96f0` is a Spec mutator, not a
producer of the filter struct: its only caller, `0x18c11aba4` (a Schema
modifier), passes `x0 = Spec*` and `x1 = ParametersContext*`
(`bl 0x18c0d96f0` at `0x18c11abc0`), and after it returns the caller writes
`Spec+0x134` (`blur.opacities`) from `0x18c2f3000+0xea0` when the colour
scheme is 4 and flag bit 5 is set.

**Verdict:** `0x18c0dab40` is **not** the Spec → 0x258 converter. The block it
builds is a refraction/edge-bleed temporary that has no confirmed consumer in
the 0x258 path.

## 2. The 0x258 struct: where it lives and who reads it

**CONFIRMED-ADDRESS.** `sub_18c0f4d44` copies the struct out of a class
instance and hands it to the filter builder:

```
0x18c0f4d60: ldp  x19, x21, [x20, #0x10]  ; self+0x10, self+0x18
0x18c0f4d88: ldrb w8,  [x16, #0x50]       ; alignment mask from metadata of [self+0x10]
0x18c0f4d94: ldr  x22, [x20, #0x278]
0x18c0f4d98: add  x23, x20, x8            ; x23 = self + ((w8 + 0x280) & ~w8)
0x18c0f4da4: mov  w2, #0x258
0x18c0f4da8: bl   0x1900cc430            ; memcpy(sp+8, x20+0x20, 0x258)
0x18c0f4dac: add  x20, sp, #0x8          ; x20 = copy; self is no longer in a register
0x18c0f4dc0: bl   0x18c0f4e68            ; builder(x0=x22, x1=x23, x2=x19, x3=x21)
```

The 0x258-byte struct is a **stored property at `self+0x20`** of a Swift class
whose other stored properties are at `+0x10`, `+0x18` and `+0x278`; the
trailing region starts at `self + ((w8 + 0x280) & ~w8)`, where `w8` is an
alignment mask read as a byte at `[metadata_of_[self+0x10], #0x50]` — not a
field offset of the holder and not a fixed `0x280`. This struct is **not**
`Parameters`: see §3 and `GLASS-PARAMETERS-TO-FILTER.md` §1.

**CONFIRMED-ADDRESS.** The 0x258 type also has its own code:
`sub_18c0f5d98` reads it through `swiftself` in `x20` (`0x18c0f5d98`
prologue saves `x20` and never assigns it; first use is
`ldp d12, d14, [x20, #0x8]` at `0x18c0f5dc4`), with reads at
`+0x08, +0x18, +0x28, +0x38, +0x88, +0x90, +0x98, +0xa0, +0xa8, +0xb0,
+0xb8, +0xc8, +0xd8, +0xf0, +0x148, +0x158, +0x160`.
It is called as `sub_18c0f5d98(params*)` from `0x18c257864` right after
`memcpy(sp+0x208, sp+0x460, 0x258)` at `0x18c257850`.

**PARTIAL / open contradiction.** The builder `0x18c0f4e68` reads
`+0x30` (shadow blur radius) and `+0x140`/`+0x144` (face max luma / SDR),
while `sub_18c0f5d98` reads `+0x28`/`+0x38` and `+0x148`/`+0x158`. Either
there are two distinct 0x258-shaped types in the binary (a SiriWave/other
consumer and the filter input), or `sub_18c0f5d98`'s `self` is a different
struct of the same size. Not resolved; do not merge them in recipes.

## 3. There is no single Spec → Parameters function

**PARTIAL (corrected this pass).** `sub_18c0fda2c` takes `x0 = Spec*`
(reads `[x0,#0x58]`, `[x0,#0x68]`, `[x0,#0x78]`, `[x0,#0x88]` — `Spec.shadow`)
and a second struct in `x1`. The earlier claim that it "stores back" is
wrong: over its 420-instruction body there is **no store to `x1` at all**
(only loads). What it loads is a 16 × 16-byte block at `+0x08..+0x108`
(`ldur q0..q3`, `0x18c0fdb50`–`0x18c0fdbc8`) plus `+0x0e0`, `+0x0f0`,
`+0x1c8..+0x250`; what it writes is a stack copy, including `+0x140` and
`+0x144` (`str q1,[sp,#0x160]`, `str d13,[sp,#0xb8]`). The 0x10-byte stride
of the `+0x08..+0x108` block does not match the builder's field map
(`+0x08` offset, `+0x18` amount, `+0x20` height, `+0x30` blur radius), so
`x1` is **not proven** to be the 0x258 params value nor `Parameters`; base
type UNKNOWN. It is excluded from the 0x258 producer list.

**CONFIRMED-ADDRESS.** `sub_18c1d4d68` returns a 0x258 struct **by value**
(`mov x19, x8` at `0x18c1d4db0` = sret), and its only caller builds it into a
field and then duplicates it three times:

```
0x18c1d4704: bl   0x18c1d4d68        ; x8 = x19+0x3a0 (sret)
0x18c1d4710: add  x0, x19, #0x5f8
0x18c1d4714: add  x1, x19, #0x3a0
0x18c1d4718: mov  w2, #0x258
0x18c1d471c: bl   0x1900cc430        ; memcpy
0x18c1d4734: ldrsw x8, [x0, #0x24]   ; field offset from metadata
0x18c1d4738: add  x0, x28, x8
0x18c1d4740: bl   0x1900cc430        ; memcpy into the class field
0x18c1d4748: add  x0, x19, #0x850
0x18c1d4750: bl   0x1900cc430        ; third copy
```

**Conclusion (PARTIAL):** the 0x258 struct is an **accumulator**. It is
built in place by component modifiers of the shape `f(Spec*, 0x258*)`
and/or by a sret builder such as `0x18c1d4d68`, then copied wholesale when
the layer is committed. The literal question "which one function converts
ControlClearSpec into Parameters" has the answer "none of them alone"; the
per-component writers below are the conversion, split by schema.

## 4. Writers of `+0x98` and `+0x140`

Machine scan (`param-writers.py`, all `str/stur/stp` in `__text`, grouped at
`pacibsp`, both scalar and 4/8/16/32-byte widths). Addresses are the store
instruction. `+0x98` = blur radius cluster, `+0x140` = face max-luma cluster.

| function | store `+0x98` | store `+0x140` | status |
|---|---|---|---|
| `0x18c0f4e68` (builder, reads only) | `0x18c0f4e90` w16, `0x18c0f4ef8` w4 | `0x18c0f4f3c` w4 | CONFIRMED reader |
| `0x18c0f5d98` (params method) | `0x18c0f5e50`, `0x18c0f6068`, `0x18c0f60e8`, `0x18c0f61a0`, `0x18c0f63d8` | `0x18c0f5db8` w16, `0x18c0f5dec` w32 | PARTIAL (self = 0x258 struct) |
| `0x18c0f1298` | `0x18c0f1a08` w32 | `0x18c0f19ac` w32 | candidate |
| `0x18c0f3f5c` | `0x18c0f447c` w8 | `0x18c0f425c` w8 | candidate |
| `0x18c0dd9c4` | `0x18c0de060` w8 | `0x18c0de550` w8 | candidate |
| `0x18c0f7334` | `0x18c0f735c` w16, `0x18c0f767c` w16 | `0x18c0f7858` w4 | candidate |
| `0x18c0fda2c` | via `sp+0xb8` (`0x18c0fdc3c`, `0x18c0fdc48` w16) | via `sp+0x160` (`0x18c0fdc1c` w16) | CONFIRMED modifier shape |
| `0x18c0dbb60` | `0x18c0dbce4`, `0x18c0dc290`, `0x18c0dd670`, `0x18c0dd67c` | `0x18c0dd3f4` w32 | candidate (Spec method) |
| `0x18c0d96f0` | `0x18c0daa68` (frame) | `0x18c0d9cfc`, `0x18c0da12c`, `0x18c0da960`, `0x18c0da98c` (frame) | not Parameters |

Relative-offset variants that matter if the base is the *class* rather than
the struct: `+0xb8` (= `Params+0x98`) at `0x18c0dbce4`, `0x18c0dc290`,
`0x18c0dd670`, `0x18c0dd67c`; `+0x160` (= `Params+0x140`) at
`0x18c0dd3f4`, `0x18c0dc910`.

The scan is mechanical and cannot tell a Parameters base from a stack
temporary. Only `0x18c0f5d98` and `0x18c0fda2c` have a confirmed base
(`0x18c0f5d98` has the 0x258 struct as swiftself; `0x18c0fda2c` only loads
`x1`, whose type is unproven — neither the 0x258 value nor `Parameters`). **UNKNOWN:**
which candidate executes for a ControlClearSpec control.

## 5. Where the two values come from

### `+0x98` (blur radius)

**CONFIRMED.** The builder reads it and halves it:
`0x18c0f4ef8` loads the float and multiplies by `0.5` before
`setInput(19, …)`.

**CONFIRMED-ADDRESS (source slot zeroed).** The obvious Spec source,
`Spec+0x168` (`blur.blurRadius`), is **explicitly zeroed** by the
ControlClearSpec body:

```
0x18c2708bc: add  x11, x21, #0x168
0x18c2708c0: str  wzr, [x21, #0x194]     ; blur.outerRefractionBlurRadius = 0
0x18c2708c4: stur q2, [x11, #0x1a]
0x18c2708c8: stp  q2, q2, [x11]          ; blur.blurRadius .. +0x188 = 0
```

ControlClear instead writes the alpha/distance pair
`opacities[3] = 0.8`, `distances[0] = -10` as one 64-bit store at
`Spec+0x140`: `0x18c27089c` stores `x11 = 0xc12000003f4ccccd`
(built by `0x18c270890`–`0x18c270898`), i.e. low word `0x3f4ccccd`, high
word `0xc1200000`.

**UNKNOWN:** therefore the clear recipe's non-zero effective blur cannot come
from `Spec.blur.blurRadius`. It must come either from a recipe default
outside the Spec or from a derivation over opacities/distances inside one of
the candidate writers. Do not fill this in by guesswork.

### `+0x140` / `+0x144` (face max luma / SDR)

**CONFIRMED.** The Spec side is unambiguous: ControlClearSpec stores two
floats `1.0 / 1.0` at `Spec+0x2ec` (`faceEffect.maxLuminance`,
`maxLuminanceSDR`):

```
0x18c270998: add  x9, x21, #0x2ec
0x18c27099c: mov  x10, #0x3f8000003f800000
0x18c2709a0: str  x10, [x9]
```

**PARTIAL:** the transfer into `Params+0x140`/`+0x144` is not traced to one
function. Candidates that store a 16-byte pair at `+0x140` from a struct they
also read as Spec: `0x18c0f1298` (`0x18c0f19ac`), `0x18c0f3f5c`
(`0x18c0f425c`), `0x18c0dd9c4` (`0x18c0de550`); the modifier shape is proven
for `0x18c0fda2c` (`0x18c0fdc1c`).

## 6. What would close it

**A runtime dump is the only remaining path.** The extracted `DesignLibrary`
has no `LC_DYLD_CHAINED_FIXUPS` (load commands: `SEGMENT_64` ×7, `SYMTAB`,
`UUID`, `FUNCTION_STARTS`) and no `__swift5_type_metadata`, so class metadata
can neither be decoded nor relocated from this file — decoding the fixups is
not an option that exists here. The static enumeration agrees: the 24 ObjC
classes are all named and none has fields at `[0x10, 0x18, 0x20, 0x278]` (max
`instanceSize` 0x198, `ScrollPocket`); of the 822 types in `__swift5_types`
exactly one class has 4 fields (`SegmentedControlDragTrackingInfo`) and it is
not the holder; the value `0x278` never occurs as a u32 in
`__DATA*`/`__AUTH*`, and no data word points at `_Recipe`'s descriptor
`0x18c305ca0`. So the class holding `Parameters` at `+0x20` is **not declared
in this image**, and its name has to be read at runtime:

1. `0x18c0f4d44` (wrapper entry): `x20` = holder, so `isa -> metadata+0x40 ->
   descriptor+8` yields the class name and `+0x30` the instance size; the same
   stop dumps the 0x258 bytes of `self+0x20`. Read the name here, not at
   `0x18c0f4dc0`: `add x20, sp, #0x8` at `0x18c0f4dac` replaces `x20` with the
   0x258 copy before the builder call. The `isa` step is itself an assumption
   the wrapper never confirms, so validate it at runtime.
2. `0x18c0fc068` (`-[DLCAFilter setInput:forInput:]`): `w2` = 1-based input
   id, `x1` = value; `x3` is not read (the key is resolved internally).
   `this.returnAddress - 4` is the builder call site, which verifies the §2
   table row by row instead of trusting it.
3. `0x18c105c0c`: `x8` = sret buffer, the text `Parameters` (0x858).

Addresses, slide arithmetic, Frida/lldb scripts, run matrix and success
criteria: [`GLASS-RUNTIME-CAPTURE.md`](GLASS-RUNTIME-CAPTURE.md).

Not part of this: `Spec.faceEffect`'s indirect type reference (`FaceEffect`
descriptor `0x18c3089ec` has `fields = 0`) is still undecoded statically and
would name `0x2ec`/`0x2f0` officially, but it does not identify the holder.

Type facts recovered while attempting the static route, useful for recipe work:
`Parameters` `0x18c3056a4` is a struct with **27 fields**
(`backdropScale, updateRate, platterOpacity, contentOpacity, _shadow, _blur,
_refraction, _faceEffects, _edgeBleed, _tinting, _highlights, _blurFill,
_ringShadow, _darkSpecular, _intelligence, _backgroundAberrationLensing,
_sdrAdjustment, _contentLensing, _backdropLensing, _controlContentLensing,
_controlDisplacement, _contrastEdge, _innerGlow, _radiosity, _siriWave,
_dimensionalityHighlights, _contourGradient`); `_Recipe` and `_TextRecipeImpl`
both declare `spec` and `parameters`; `ResolvedRecipe` declares `parameters,
layers, flags, colorScheme, optimizationLevel, contentEffect`.

That 27-field `Parameters` is **not** the struct copied into the builder: it
is at least 0x858 bytes with `_shadow` at `0x18` and `_blur` at `0xac`, while
the 0x258 copy has its shadow block at `0x08` and its blur radius at `0x98`
(`GLASS-PARAMETERS-TO-FILTER.md` §1). The copy is a third, smaller type; its
name is UNKNOWN until the runtime capture reads the class metadata. The
earlier "field-name match" argument is withdrawn.

## 7. `0x18c0d96f0` (the `0x18c0dab40` owner): callers and callees

**CONFIRMED-ADDRESS.** Two entry edges, no others in `__text` + data scan:

| edge | address | note |
|---|---|---|
| caller (BL) | `0x18c11abc0` | inside the Schema modifier `0x18c11aba4`, `x0 = Spec*`, `x1 = ParametersContext*` |
| caller (tail B) | `0x18c0faf3c` | second modifier path, same signature by register use |
| callee | `0x18c0db8c8` ×2 | V2Condition evaluation |
| callee | `0x18c0db450` ×2 | context/parameters helper (see `GLASS-SPEC-TO-PARAMS.md` §2) |
| callee | `0x18c0ff9c8` ×6 | context accessors |
| callee | `0x18c11ac3c` ×4 | Spec/schema helpers |
| callee | `0x18c0c00a8` ×3, `0x18c0c7564` ×2 | runtime helpers |
| callee | `0x18c0d08a8` | Environment |

Decisive negative: the function contains **no 0x258 copy**. Its two `memcpy`
calls are `0x11a` bytes each (`0x18c0da610`, `0x18c0daaa0`), copying
`sp+0x1a30 ← sp+0x1760` and then into `sp+0x970`. The `0x258` hits in its
listing are the frame float slot `[x19,#0x258]` (`0x18c0d9ab8`,
`0x18c0d9fbc`, `0x18c0da064`, `0x18c0daa58`), not the params size. It never
calls `0x18c0f4e68`, `0x18c0f4d44`, `0x18c0f66a8` or `0x18c0f5d98`. Status:
no overlap with the 0x258 result — **CONFIRMED negative**.

## 8. Invariants for the Windows engine

- Do not treat `sp+0xb00…` (the `0x18c0dab40` block) as filter parameters.
- The 0x258 struct lives at a class offset (`+0x20`), is 0x258 bytes, and is mutated in
  place component by component; a port must reproduce the accumulator, not
  a hypothetical one-shot conversion.
- `Spec+0x168 = 0` for ControlClear is a fact; any non-zero blur in the port
  must be labelled a port decision, not recovered behaviour.
