# Parameters → DLCAFilter input keys

Binary: iOS 27.2 DesignLibrary (DSC `dyld_shared_cache_arm64e`).
All addresses are VM addresses in that DSC.

## 0. Correction: 0x18c0faf40 is not the Parameters builder

`0x18c0faf40` is a 0x48-byte trampoline:

```
0x18c0faf40  pacibsp
0x18c0faf54  adrp x1, 0x1e2e48000 ; add x1, x1, #0xde8
0x18c0faf60  ldr  x16, [x8, #-8]!        ; signed pointer at 0x1e2e48de0
0x18c0faf6c  autda x16, x17
0x18c0faf70  ldr  x8, [x16, #8]
0x18c0faf78  blraa x8, x16               ; witness entry [1]
0x18c0faf7c  mov  x0, x19                ; returns the same pointer
0x18c0faf88  retab
```

It loads the witness table at `0x1e2e48d80` (entry [1] = `0x181c7b8bc`) and
calls it with `x0` unchanged, then returns `x0`. The metadata word it passes
(`0x1e2e48de8`) is the type metadata of `Spec` (descriptor `0x18c305f64`,
`GLASS-SPEC-LAYOUT.md`), and slot [1] of a Swift value witness table is
`destroy`. Status: **CONFIRMED** — it is the outlined destroy of a `Spec`, not
a builder and not a conversion.

Consequence: `ControlClearSpec` body `0x18c2700b4` calls this thunk on its
output pointer at `0x18c270234`, i.e. it runs the destroy witness on that
buffer before writing defaults — the buffer is treated as already initialised
(inout-style entry, exact Swift signature INFERENCE). It cannot be the
Spec → Parameters conversion.

## 1. The actual builder: 0x18c0f4e68

The Parameters → `DLCAFilter` conversion is a single function:

| item | address | status |
|---|---|---|
| builder entry | `0x18c0f4e68` | CONFIRMED |
| builder epilogue | `0x18c0f5d28` (`add sp,#0x4e0`), `autibsp` `0x18c0f5d54`, tail `b 0x1900cc5e0` `0x18c0f5d64` | CONFIRMED-ADDRESS |
| last setInput call | id `0x15` (21) at `0x18c0f5d20` | CONFIRMED |
| only call site | `0x18c0f4dc0` (from `0x18c0f4d44`) | CONFIRMED |
| setter | `-[DLCAFilter setInput:forInput:]` `0x18c0fc068` | CONFIRMED (previous pass) |
| `x20` | 0x258-byte struct copy (from caller+0x20 at `0x18c0f4da8`) | CONFIRMED |
| parameter staging | `mov x20, sp+8` at `0x18c0f4dac`, after `memcpy(sp+8, self+0x20, 0x258)` | CONFIRMED |
| caller object | class with stored fields `+0x10`, `+0x18`, `+0x20` (0x258), `+0x278`, tail array from `+0x280` | CONFIRMED-ADDRESS |

Correction: this 0x258-byte struct is **not** `Parameters`. `Parameters`
(`0x18c3056a4`) is at least 0x858 bytes with `backdropScale` 0x000, `_shadow`
0x018, `_blur` 0x0ac, `_faceEffects` 0x110, `_edgeBleed` 0x168. The copy read by
the builder has shadow data at 0x08 and blur radius at 0x98, so it is a third,
smaller type whose name is not yet recovered.

The builder makes 71 calls to `0x18c0fc068` (ids 1–70 plus id 0). The input
id is the `w2` immediate at each call (the third argument), the value is `x1`.

## 2. Confirmed offset → input map

Every row below was read from the builder listing: the load of
`[x20,#off]` (or the immediate) that feeds the NSNumber created immediately
before the call.

The last column is the **source** side of the chain. It is filled only
where a producer was actually traced; everything else is UNKNOWN and must
not be inferred from field order. See §2b for the 0x258 producers.

| Parameters offset | type | transform | input id | key | call | source field (status) |
|---|---|---|---|---|---|---|
| `0x08` | double | — | 50 | `inputShadowOffset` | `0x18c0f5104` | UNKNOWN |
| `0x18` | double | — | 42 | `inputShadowAmount` | `0x18c0f5128` | UNKNOWN |
| `0x20` | double | — | 49 | `inputShadowHeight` | `0x18c0f514c` | UNKNOWN |
| `0x28` | double | — | 48 | `inputShadowDistanceOffset` | `0x18c0f5170` | UNKNOWN |
| `0x30` | double | — | 43 | `inputShadowBlurRadius` | `0x18c0f5194` | UNKNOWN |
| `0x38` | double | — | 52 | `inputShadowRadius` | `0x18c0f51b8` | UNKNOWN |
| `0x40` | float | — | 44 | `inputShadowColorMatrixBlack` | `0x18c0f51dc` | UNKNOWN |
| `0x44` | float | — | 47 | `inputShadowColorMatrixWhite` | `0x18c0f51fc` | UNKNOWN |
| `0x48` | float | — | 46 | `inputShadowColorMatrixSaturation` | `0x18c0f521c` | UNKNOWN |
| `0x4c…0x5c` | colour | — | 45 | `inputShadowColorMatrixFillColor` | `0x18c0f5270` | UNKNOWN |
| `0x88` | float | — | 51 | `inputShadowOpacity` | `0x18c0f5294` | UNKNOWN |
| `0x90` | double | — | 53 | `inputShadowVibrancyContribution` | `0x18c0f52b4` | UNKNOWN |
| `0x98` | float | ×0.5 | 19 | `inputBlurRadius` | `0x18c0f52dc` | UNKNOWN — `Spec+0x168` is zeroed by ControlClear (`0x18c2708bc`) |
| `0x9c` | float | — | 11 | `inputBlurDistance0` | `0x18c0f52fc` | UNKNOWN |
| `0xa0` | float | — | 12 | `inputBlurDistance1` | `0x18c0f531c` | UNKNOWN |
| `0xa4` | float | — | 13 | `inputBlurDistance2` | `0x18c0f533c` | UNKNOWN |
| `0xa8` | float | — | 14 | `inputBlurDistance3` | `0x18c0f535c` | UNKNOWN |
| `0xac` | float | ×`0xbc` | 15 | `inputBlurOpacity0` | `0x18c0f5384` | UNKNOWN |
| `0xb0` | float | ×`0xbc` | 16 | `inputBlurOpacity1` | `0x18c0f53a8` | UNKNOWN |
| `0xb4` | float | ×`0xbc` | 17 | `inputBlurOpacity2` | `0x18c0f53cc` | UNKNOWN |
| `0xb8` | float | ×`0xbc` | 18 | `inputBlurOpacity3` | `0x18c0f53f0` | UNKNOWN |
| `0xc8` | double | — | 29 | `inputInnerRefractionAmount` | `0x18c0f5410` | UNKNOWN |
| `0xc0` | double | — | 30 | `inputInnerRefractionHeight` | `0x18c0f5430` | UNKNOWN |
| `0xd8` | double | — | 32 | `inputOuterRefractionAmount` | `0x18c0f5450` | UNKNOWN |
| `0xd0` | double | — | 33 | `inputOuterRefractionHeight` | `0x18c0f5470` | UNKNOWN |
| `0xe0` | double | — | 34 | `inputRefractionDistance0` | `0x18c0f5490` | UNKNOWN |
| `0xe8` | double | — | 35 | `inputRefractionDistance1` | `0x18c0f54b0` | UNKNOWN |
| `0xf0` | float | — | 36 | `inputRefractionOpacity` | `0x18c0f54d0` | UNKNOWN |
| `0xf4` | float | — | 28 | `inputFaceOpacity` | `0x18c0f54f0` | UNKNOWN |
| `0xf8` | float | — | 22 | `inputFaceColorMatrixBlack` | `0x18c0f5510` | UNKNOWN |
| `0xfc` | float | — | 27 | `inputFaceColorMatrixWhite` | `0x18c0f5530` | UNKNOWN |
| `0x100` | float | — | 26 | `inputFaceColorMatrixSaturation` | `0x18c0f5550` | UNKNOWN |
| `0x104…0x114` | colour | assembled from stack words at `sp+0xb0`/`sp+0xb8` (PARTIAL) | 23 | `inputFaceColorMatrixFillColor` | `0x18c0f55ac` | UNKNOWN |
| `0x140` | float | — | 24 | `inputFaceColorMatrixMaxLuma` | `0x18c0f55d0` | PARTIAL — `Spec+0x2ec` = 1.0 (`0x18c270998`), transfer function not traced |
| `0x144` | float | — | 25 | `inputFaceColorMatrixMaxLumaSDR` | `0x18c0f55f0` | PARTIAL — `Spec+0x2f0` = 1.0 (`0x18c2709a0`), transfer function not traced |
| `0x148` | double | — | 0 | `inputBleedAmount` | `0x18c0f5610` | UNKNOWN — key CONFIRMED, producer not traced |
| `0x150` | double | — | 9 | `inputBleedHeight` | `0x18c0f5630` | UNKNOWN |
| `0x158` | double | — | 1 | `inputBleedBlurRadius` | `0x18c0f5650` | UNKNOWN |
| `0x160` | float | — | 10 | `inputBleedOpacity` | `0x18c0f5670` | UNKNOWN |

The key table is **one-based**. `-[DLCAFilter setInput:forInput:]` at
`0x18c0fc068` computes `sub w2, w2, #1` (`0x18c0fc088`), rejects the result
when `> 0x45` (`0x18c0fc08c`) and clamps it (`csel` at `0x18c0fc098`) before
indexing the 70-entry offset table at `0x18c0fc44c`. Id `0` therefore takes
the `b.hi` default at `0x18c0fc408`, which loads the key object at
`0x1e2e58d78`: CFString `inputBleedAmount` (length field 16, flags `0x7c8`,
16 ASCII bytes, read from `0x18c2fd07d`). That name is absent from the table
(ids 1–70), so it is reachable only through the default path; out-of-range
ids land on the same key. Dataflow for the row above: `ldp d1, d0,
[x20, #0x148]` at `0x18c0f4ff0` → `stp d0, d1, [sp, #0xf0]` at `0x18c0f4ff4`
(d1 = `Parameters+0x148` → `sp+0xf8`) → `ldr d0, [sp, #0xf8]` at
`0x18c0f55f8` → `mov w2, #0` at `0x18c0f560c` → `bl 0x18c0fc068` at
`0x18c0f5610`. Status: **CONFIRMED**, not INFERENCE.

The builder makes 71 `setInput:forInput:` calls (ids 1–70 from the table plus
id 0 above); the earlier count of 70 was the table size only.

Blur opacity scale `0xbc` is a separate float, read once at `0x18c0f4f3c`
and multiplied into all four opacity inputs (`0x18c0f5368`, `0x18c0f538c`,
`0x18c0f53b0`, `0x18c0f53d4`).

Input 54 is not a Parameters field: its value is produced by the helper
`0x1900ed970` from the entry argument saved at `0x18c0f50a8` (`x0`), then
wrapped by `0x1900c7350`. Status: **UNKNOWN**.

The block `0x248…0x257` is loaded as one 16-byte `q0` at `0x18c0f4f84` and
copied to a stack scratch buffer (`x23 = sp+0x430`), not directly to a
`setInput:` call; its consumer is inside the ring/key-fill helpers and is
**PARTIAL**.

## 2b. Producers of the 0x258-byte struct

Every site that creates, returns or moves a 0x258-byte value in `__text`
(machine scan for `mov w2,#0x258` + `bl 0x1900cc430`, then a backward scan to
the enclosing `pacibsp`):

| function | role | callers | Spec reads | writes the 0x258 | status |
|---|---|---|---|---|---|
| `0x18c0f4d44` | wrapper: `memcpy(sp+8, self+0x20, 0x258)` `0x18c0f4da8`, `mov x20,sp+8` `0x18c0f4dac`, then `bl 0x18c0f4e68` | none found (indirect/vtable) | — | copy only | CONFIRMED-ADDRESS |
| `0x18c0f66a8` | constructor of the holder class: alloc `0x18c0f67bc` with metadata `x0 = 0x1e2e58388` (see §2b.2), `stp x22,x25,[x0,#0x10]` `0x18c0f67c4`, `memcpy(x0+0x20, self, 0x258)` `0x18c0f67c8`–`0x18c0f67d4`, `str x21,[x0,#0x278]` `0x18c0f67d8` | tail `B` at `0x18c0fb294` | none (copies an existing 0x258 value passed as swiftself `x20`→`x24`) | `+0x20` of a new object | CONFIRMED-ADDRESS |
| `0x18c1d4d68` | sret builder returning 0x258 by value (`mov x19,x8` `0x18c1d4db0`); writes `+0x180…+0x248` (`0x18c1d5b28`–`0x18c1d5b6c`) and bytes at `+0x20` | only `0x18c1d4704` (inside `0x18c1d409c`) | none in 1500 instrs | sret at `x19+0x3a0`, copied 3× at `0x18c1d4718/4740/4750` | CONFIRMED-ADDRESS (shape); source args UNKNOWN |
| `0x18c0f5d98` | method whose swiftself is a 0x258-shaped value; reads `+0x08…+0x160`, applies clamp helper `0x18c0f4c74` at `0x18c0f5e70/6138/6440`; no `setInput`, no call to `0x18c0f4e68/0x18c0f4d44` | `0x18c257864`, tail `B 0x18c0f66a4` | reads its own fields | — | PARTIAL (shape mismatch: `+0x28/+0x38/+0x148` vs builder `+0x30/+0x140`) |
| `0x18c2317c8` | outlined `mov w2,#0x258; b 0x1900cc430` tail block (owner function ends at `0x18c2317c4`) | none found | — | helper only | CONFIRMED-ADDRESS |
| `0x18c0fda2c` | field-wise modifier: loads a 16×16-byte block at `+0x08..+0x108` (`ldur q0..q3` `0x18c0fdb50`–`0x18c0fdbc8`) and `+0x1c8..+0x250`, writes a stack copy incl. `+0x140/+0x144` | not found | no | never stores to `x1` | base type UNKNOWN |

Decisive negative results:

- No function in the binary both reads Spec offsets and writes a 0x258-byte
  result. `0x18c0d96f0` contains no 0x258 copy at all: its two `memcpy` calls
  are `0x11a` bytes (`0x18c0da610`, `0x18c0daaa0`). `0x18c1d4d68` never touches
  Spec layout offsets. `0x18c0f66a8` copies an existing value.
- Therefore the Spec → 0x258 link is **UNKNOWN**. The 0x258 value is produced
  by `0x18c1d4d68` from a class object plus two opaque arguments, or arrives
  as an already-built value that `0x18c0f66a8` boxes. Which of the two is
  used for a ControlClear control is not resolved.
- The class holding the field at `+0x20` cannot be named: the extracted image
  has no `__swift5_type_metadata` and no data-section references to
  `0x18c0f4d44`/`0x18c0f4e68` (scanned all sections for 32-bit relative and
  absolute references — zero hits), so its descriptor is not reachable here.
  The constructor's metadata constant is checked directly in §2b.2.

### 2b.1 Text: 0x18c105c0c is a different structure

`0x18c105c0c` does **not** use the 0x258 builder:

- signature: `x8` = sret, `x0`, `x1`, `x2` = arguments, `x20` = swiftself
  (`mov x22,x20` `0x18c105c58`, `mov x23,x1` `0x18c105c60`, `mov x21,x2`
  `0x18c105c5c`, `mov x19,x8` `0x18c105c64`);
- it writes the sret through `+0x18 … +0x858` (`stur q0,[x19,#0x78]`
  `0x18c106110`, `add x8,x19,#0x168` `0x18c106188`, `add x0,x19,#0x1e8`
  `0x18c1061ac`, `add x19,#0x3a8` `0x18c1061d0`, `#0x408`, `#0x510`, `#0x670`,
  `#0x858`), i.e. the `Parameters` type (≥0x858), not the 0x258 filter struct;
- its call list contains neither `0x18c0f4e68` nor `0x18c0f4d44` nor
  `0x18c0f5d98`; it calls `0x18c0f7bd4` (×4), `0x18c0fa7c0`, `0x18c0f9244`,
  `0x18c0f9380`, `0x18c0f9204`, `0x18c0f91e0`, `0x18c0f8cec`, `0x18c0f691c`,
  `0x18c106edc`, `0x18c107a5c`, `0x18c104a44`, `0x18c0fadec`, `0x18c0d0fcc`;
- caller evidence for the sret size: `0x18c108f80` passes `x8 = x19+0x908`
  and the callee writes up to `+0x858` from that base.

Status: **CONFIRMED-ADDRESS** that text converts into `Parameters` (0x858)
through a separate function; the later 0x858 → 0x258 step is **UNKNOWN**
(no site in `__text` was found that reads `Parameters` offsets `+0x168`,
`+0x1e8` or `+0x3e0` and writes a 0x258 copy).

### 2b.2 The constructor metadata constant `0x1e2e58388`

Probe of the allocation in `0x18c0f66a8` (§2b row 2):

```
0x18c0f67ac  adrp x0, 0x1e2e58000
0x18c0f67b0  add  x0, x0, #0x388      ; x0 = 0x1e2e58388
0x18c0f67b4  add  x1, x28, x27       ; required size
0x18c0f67b8  orr  x2, x8, #0x7        ; alignment mask
0x18c0f67bc  bl   0x1900ccb00
```

`0x1900ccb00` is a cache stub (`br x16`) to **`0x181c78a28` = `_swift_allocObject`**
in `libswiftCore` (`ipsw dyld a2s`). By the runtime contract the first argument
is the **class metadata pointer**, so `0x1e2e58388` is the metadata argument
of the holder's class. Status: **CONFIRMED-ADDRESS** (decoded `adrp`/`add`,
stub chain, symbol).

The address is in `DesignLibrary.__AUTH_CONST.__const` (section vmaddr
`0x1e2e424e8`, offset `0x15ea0` into it). Its bytes — identical in the extracted
image and in the cache dump — are:

| offset | value |
|---|---|
| `+0x00` | `0x0000000000000400` |
| `+0x08` | `0x0000000000000010` |
| `+0x10` | `0x0000000018c339150` |
| `+0x18` | `0x0000000018c2318b8` |
| `+0x20` | `0x0000000000000000` |

This is **not** a class-metadata header. A Swift `TargetClassMetadata` starts
with `isa` and `superclass` pointers, then two cache words, then a 32-bit
relative pointer to the class descriptor at `+0x20`; here `+0x00`/`+0x08` hold
small fixup-like values (`0x400`, `0x10`, which the cache dump renders as
`0x180000400`/`0x180000010` — neither is a class-metadata object), and the
descriptor slot `+0x20` is **zero**. The surrounding region is a repeating
`0x28`-byte record table (`{0, 0x400, 0x10, ptr, ptr}` at `0x1e2e58380`,
`0x1e2e583a8`, `0x1e2e583d0`, …) and several of its pointers resolve to runtime
code:
`0x181c7dffc = _swift_cvw_initializeBufferWithCopyOfBuffer`,
`0x18c0be3e4 = ___swift_noop_void_return`,
`0x18c2318b8 = ___swift_closure_destructor.49`.

**Result:** the allocation site says "class metadata", but the object at
`0x1e2e58388` has no readable `isa`/descriptor, so **the type name is not
recoverable statically from this address** — there is no `_TtC…`/`$s…` class
descriptor to resolve and no name string at the nominal pointer. Status:
**UNKNOWN (name)** with **CONFIRMED-ADDRESS (role)**. This refines, not
contradicts, the earlier "type not declared in the image" finding: the
constant is the metadata argument, but its descriptor link is absent from the
static image, so only a runtime read of `isa → metadata+0x40 → descriptor+8`
(as in `GLASS-RUNTIME-CAPTURE.md`) can name it. Do not label this address a
`Parameters` or a 0x258 descriptor.

## 3. ControlClearSpec constants: what is proved

`0x18c2700b4` materialises a struct of at least `0x2b0` bytes (last write
`0x18c270958` at `+0x2ac`), and the Parameters copy handed to the builder is
exactly `0x258` bytes (`0x18c0f4da4`). So they are different structs and no
constant can be labelled with a filter input until the conversion between them
is found.

Field widths in the materialised struct, re-verified from the stores:

| offset | value | store |
|---|---|---|
| `0x00` | 0.25f + 0.0f | `0x18c270834` (`str x8,[x21]`, `w8=0x3e800000`) |
| `0x58` | 8.0 double | `0x18c270864` (`x8=0x4020000000000000`) |
| `0xa8` | 0.0078125 double | `0x18c270844` (`ldr d2,[x8,#0x250]`) |
| `0x140` | (0.8f, -10.0f) | `0x18c27089c` (`x11=0xc12000003f4ccccd`) |
| `0x1b0` | 20.0 double | `0x18c2708d4` (`x11=0x4034000000000000`) |
| `0x248` | 0.35 double | `0x18c2708f8` (`x11=0x3fd6666666666666`) |
| `0x250` | 120.0 double | `0x18c270900` (`x11=0x405e000000000000`) |
| `0x260` | 1.0f | `0x18c27090c` |
| `0x2a4`, `0x2a8` | 0.2/0.6 or 0.5/1.0299f | `0x18c270950`, `0x18c270954` |
| `0x2a0`, `0x2ac` | 1.0f | `0x18c270948`, `0x18c270958` |

The tempting coincidence is `0x140`/`0x144`: the builder reads them as
`inputFaceColorMatrixMaxLuma`/`SDR`. But `0xa8` proves the two structs are not
aliases — the materialised struct stores a *double* there while the builder
reads two *floats* (`0xa8` and `0xac`). Status: **INFERENCE at best, not
claimed**.

Former candidate, now refuted: `0x18c0dab40` is the middle of
`sub_18c0d96f0` and writes `sp+0xb30…sp+0xbc4` — a frame-local
refraction/edge-bleed descriptor, not Parameters. The owner function is a
`Spec*` mutator called from the Schema modifier `0x18c11aba4`. Evidence and
disassembly in `GLASS-SPEC-TO-PARAMS.md` §1.

The 0x258 struct is an accumulator: a class property at `self+0x20`
(0x258 bytes, tail array from `self+((w8+0x280)&~w8)`) that component
modifiers of shape `f(Spec*, 0x258*)` mutate in place, plus sret builders
such as `0x18c1d4d68`. The machine-scanned writers of `+0x98` and `+0x140`, and what
is proven about their sources, are in `GLASS-SPEC-TO-PARAMS.md` §4–§5.

## 4. What would close the chain

1. Identify the type of the 0x258-byte struct: **a runtime dump is the
   only remaining path.** The extracted image has no `__swift5_type_metadata`
   and no `LC_DYLD_CHAINED_FIXUPS`, so its class metadata can neither be
   decoded nor relocated, and no declared type has fields at
   `[0x10,0x18,0x20,0x278]` (see `GLASS-SPEC-TO-PARAMS.md` §6 and evidence
   `ios-holder-class-not-declared`). At wrapper entry `0x18c0f4d44` (`x20` =
   holder; at `0x18c0f4dc0` it already holds the 0x258 copy) the name comes
   from `isa -> metadata+0x40 -> descriptor+8` and the size from `+0x30`,
   together with the 0x258 bytes. That struct is **not** `Parameters`:
   `Parameters` (0x858) has `_shadow` at `0x18` and `_blur` at `0xac`, the copy
   has its shadow block at `0x08` and blur radius at `0x98` (§1). Its identity
   stays UNKNOWN until the capture reads the class name and size; the 27-field
   `Parameters` is not a candidate.
2. Pick the writer that actually runs for ControlClear among the candidates
   in `GLASS-SPEC-TO-PARAMS.md` §4; then every ControlClear constant has one
   address on each side. The writer list itself is machine-scanned and
   complete for `+0x98`/`+0x140` stores; selection needs a runtime capture.
3. The capture plan (addresses, Frida/lldb scripts, success criteria) is
   `GLASS-RUNTIME-CAPTURE.md`. Its two decisive hooks are the wrapper entry
   `0x18c0f4d44` (holder class name via `isa -> metadata+0x40`, plus the 0x258
   bytes at `self+0x20`; at `0x18c0f4dc0` `x20` already holds the copy) and
   `-[DLCAFilter setInput:forInput:]` `0x18c0fc068` (every `(id, value, call
   site)`, which verifies the §2 table row by row).
