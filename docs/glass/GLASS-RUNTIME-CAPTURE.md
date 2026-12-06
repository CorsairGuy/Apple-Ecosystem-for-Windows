# Glass: runtime capture of the 0x258 struct (ControlClear)

Status: **plan only** — nothing in this document has been captured yet. No
values below are observed; every claim about the binary is marked with its
status. The Windows renderer is intentionally untouched.

Purpose: close the last open link

```
ControlClearSpec / TextSpec  ->  0x258-byte struct (name UNKNOWN, NOT Parameters)  ->  0x18c0f4e68  ->  DLCAFilter
```

by measuring, not by guessing: the holder class name, the 71 input values, and
the text `Parameters` (0x858).

## 1. Why static tracing is closed

All of the following were re-checked on the extracted image
(`ios-glass/extracted/DesignLibrary`, same slice as the DSC subcaches):

| Check | Result | Status |
|---|---|---|
| Load commands | `SEGMENT_64` ×7, `SYMTAB`, `UUID`, `FUNCTION_STARTS` only — **no `LC_DYLD_CHAINED_FIXUPS`** | CONFIRMED |
| `__swift5_type_metadata` | absent (only `typeref`, `builtin`, `reflstr`, `fieldmd`, `assocty`, `proto`, `types`, `types2`, `capture`, `protos`, `mpenum`) | CONFIRMED |
| `__objc_classlist` (24 classes) | all named; max `instanceSize` = 0x198 (`ScrollPocket`); none has fields at `[0x10,0x18,0x20,0x278]` | CONFIRMED |
| All 822 types in `__swift5_types` | exactly one class descriptor with 4 fields: `SegmentedControlDragTrackingInfo` (fields `_point,_initialPressedSegmentIndex,_drag,_$observationRegistrar`) — not the holder | CONFIRMED |
| Field offsets `0x278` in `__DATA*`/`__AUTH*` | zero u32 occurrences anywhere in the image | CONFIRMED |
| Pointers to `_Recipe` descriptor `0x18c305ca0` in data | zero (its metadata is not in this image) | CONFIRMED |

Consequence: the class that stores `Parameters` at `+0x20` is **not declared**
in the DesignLibrary image (or its metadata was not emitted). Its name cannot
be produced from this file: chained fixups do not exist here, and even with
them the metadata is absent. Only runtime metadata or another image can name
it. Therefore: runtime capture.

## 2. What is already fixed about the holder (CONFIRMED-ADDRESS)

```
0x18c0f4d60  ldp  x19, x21, [x20, #0x10]     ; self+0x10, self+0x18
0x18c0f4d88  ldrb w8,  [x16, #0x50]          ; mask from metadata of [self+0x10]
0x18c0f4d94  ldr  x22, [x20, #0x278]         ; field +0x278
0x18c0f4d98  add  x23, x20, x8               ; x8 = (w8 + 0x280) & ~w8
0x18c0f4da8  bl   memcpy                     ; sp+8 <- self+0x20, 0x258
0x18c0f4dac  add  x20, sp, #0x8               ; x20 = copy — self is gone
0x18c0f4dc0  bl   0x18c0f4e68               ; builder
```

- `x20` = the holder instance **only from entry to `0x18c0f4da8`**. At
  `0x18c0f4dac` it is overwritten with `sp+8` (the 0x258 copy), so at the
  builder call `0x18c0f4dc0` it no longer points at the holder. The class name
  must be read at entry (`0x18c0f4d44`), not at the builder call.
- Stored fields at `+0x10`, `+0x18`, `+0x20` (the 0x258 struct — **not** `Parameters`),
  `+0x278`. The trailing region starts at
  `self + ((w8 + 0x280) & ~w8)`, where `w8` is a **byte loaded at
  `[metadata_of_[self+0x10], #0x50]` and used as an alignment bit mask** — it
  is not a field offset of the holder, and not `0x280` unconditionally.
- `x23` (trailing array) therefore depends on the type stored at `self+0x10`,
  not on the holder's own metadata.
- The builder's only entry edge is `0x18c0f4dc0`; it receives the 0x258 copy
  in `x20` (swiftself), while `x0` is `[self+0x278]`, `x1` the trailing array,
  and `x2`/`x3` are the two words from `+0x10`/`+0x18`. The copy is the
  provenance boundary.

## 3. Type facts recovered in this pass (new)

Names come from `__swift5_types` relative pointers plus each descriptor's
`FieldDescriptor`; **the field offsets do not exist** in the image, so field
*order* is confirmed but field *addresses* are not.

| Descriptor | Kind | Declared fields | Status |
|---|---|---|---|
| `Parameters` `0x18c3056a4` | struct, 27 fields | `backdropScale, updateRate, platterOpacity, contentOpacity, _shadow, _blur, _refraction, _faceEffects, _edgeBleed, _tinting, _highlights, _blurFill, _ringShadow, _darkSpecular, _intelligence, _backgroundAberrationLensing, _sdrAdjustment, _contentLensing, _backdropLensing, _controlContentLensing, _controlDisplacement, _contrastEdge, _innerGlow, _radiosity, _siriWave, _dimensionalityHighlights, _contourGradient` | CONFIRMED-ADDRESS |
| `_Recipe` `0x18c305ca0` | class, 2 fields | `spec`, `parameters` | CONFIRMED-ADDRESS |
| `_TextRecipeImpl` `0x18c305d38` | class, 2 fields | `spec`, `parameters` | CONFIRMED-ADDRESS |
| `ResolvedRecipe` `0x18c30998c` | struct, 6 fields | `parameters, layers, flags, colorScheme, optimizationLevel, contentEffect` | CONFIRMED-ADDRESS |
| `ResolvedParameters` `0x18c3097c0` | struct | `darkeningAlpha` (descriptor reports 1 field) | CONFIRMED-ADDRESS |
| `Parameters` `0x18c309740` | struct, 3 fields | `blurRadius, darkeningAlpha, lighteningAlpha` | CONFIRMED-ADDRESS |
| `ParametersContext` `0x18c305660` | struct, 11 fields | `environment, flags, options, base, subvariant, layers, frost, contentEffect, interaction, siriWaveOptions, mixValues` | CONFIRMED-ADDRESS |

Notes for future readers:

- For **class** descriptors: `numFields` at `+0x24`, `fieldOffsetVectorOffset`
  at `+0x28` (words). For **struct** descriptors: `numFields` at `+0x14`,
  `fieldOffsetVectorOffset` at `+0x18`. Reading a struct with the class
  offsets yields garbage (e.g. `numFields=4292869900`), which is how the
  earlier passes mis-parsed `ResolvedRecipe`.
- `Parameters` (27 glass groups) is the only type in the image whose field
  names match the builder's inputs (`_blur`, `_refraction`, `_tinting`,
  `_highlights`, `_controlDisplacement`, `_contrastEdge`, …).
- **The 0x258 bytes at `self+0x20` are NOT `Parameters`.** `Parameters`
  (`0x18c3056a4`) is at least 0x858 bytes with `_shadow` at `0x18` and `_blur`
  at `0xac`; the copied struct has its shadow block at `0x08` and its blur
  radius at `0x98`, so it is a third, smaller type whose name is UNKNOWN
  (see `GLASS-PARAMETERS-TO-FILTER.md` §1). The field-name similarity of
  `Parameters` is therefore not evidence for the copy. The runtime capture
  names it from the class metadata and the instance size; until then the type
  is UNKNOWN, not `Parameters`.

## 4. Capture targets

All addresses are DSC VAs of `DesignLibrary` as analysed; at runtime add the
image slide (section 5).

| VA | What it is | State at that point |
|---|---|---|
| `0x18c0f4d44` | wrapper entry | `x20` = holder instance (`ldp x19,x21,[x20,#0x10]` is the first use, no prior write) |
| `0x18c0f4d94` | last stop with `x20` = holder | `x20` = holder; `x22` = `[self+0x278]`; `x23` = trailing array |
| `0x18c0f4dac` | after `memcpy` | `x20` = `sp+8` (the 0x258 copy) — holder pointer lost |
| `0x18c0f4dc0` | immediately before `bl 0x18c0f4e68` | `x20` = copy, `x0=x22`, `x1=x23` (trailing array), `x2=x19`, `x3=x21`; no register holds the holder |
| `0x18c0f4e68` | builder entry | `x20` = Parameters copy (`ldr x0,[x20]`, `ldp d13,d9,[x20,#8]` before any write to `x20`) |
| `0x18c0fc068` | `-[DLCAFilter setInput:forInput:]` | `x0` = filter, `w2` = 1-based index (0 = default), `x1` = value object; **`x3` is not read** — the key is selected internally from a table of CFString constants |
| `0x18c0f66a8` | holder constructor (`memcpy(sp+0x290, x20, 0x258)`, alloc, `memcpy(obj+0x20, x20, 0x258)`, `str x21,[obj+0x278]`) | `x20` = source struct copied into `+0x20`; `x1` = boxed value whose metadata sits at `x1-8`; the allocating call takes `x0 = 0x1e2e58388` (a constant, not entry `x0`) |
| `0x18c105c0c` | text converter | `x8` = sret buffer (`Parameters`, 0x858): `mov x19, x8` at `0x18c105c64` |
| `0x18c1d4d68` | sret writer of a 0x258 struct | `x8` = sret buffer; sole caller `0x18c1d409c` |

Two of these are enough for the whole answer:

- `0x18c0f4d44` (wrapper entry) gives `self`, hence the **class name** —
  *if* `self` is a class instance, `[self]` is the metadata and
  `metadata+0x40 -> descriptor+0x8` is the name. The wrapper never reads
  `[self]`, so this step is an assumption to validate at runtime (see §12),
  not a static reading. The same stop gives the **0x258 bytes** at
  `self+0x20`.
- `0x18c0fc068` gives every `(input id, value, call site)`. `Frida`'s
  `returnAddress` is the instruction **after** the `BL`, so subtract 4 before
  matching the static call-site table. All 71 `BL` to this function lie inside
  the builder, so every return address is a builder address. The static table
  already maps 39 builder offsets to input ids — the log verifies or falsifies
  that table **per row**, instead of relying on it.

## 5. Slide arithmetic (do not hardcode absolute addresses)

`__TEXT` vmaddr of the image is `0x18c0bc000` (file offset 0).

```
base  = Module.findBaseAddress('DesignLibrary')   // Mach-O header at runtime
slide = base - 0x18c0bc000
rt(va) = va + slide
```

Verified from the load commands: `__TEXT` is the first `LC_SEGMENT_64`, vmaddr
`0x18c0bc000`, fileoff `0`, so the Mach-O header is the first byte of the
image and the base returned by Frida is exactly that vmaddr slid.

Sanity check: `base.readU32() == 0xfeedfacf` (little-endian magic), and
`rt(0x18c0f4dc0)` must decode as `bl` (`0x94000000` mask). The slide is
computed per module; do not reuse it for other images.

## 6. Capture matrix

One run per row; a "run" is one control interaction, no relaunch needed.

| Run | State | Trigger |
|---|---|---|
| C1 | default, light | open Control Center, toggle one clear-style control (Wi-Fi/BT), let the material settle |
| C2 | default, dark | same toggle |
| C3 | Increase Contrast on | same toggle |
| C4 | Reduce Transparency on | same toggle |
| T1 | default | any text field with glass background (text path, `0x18c105c0c`) |

Repeat C1 twice: identical values across repeats mean the commit is stable
(no animation), different values mean the capture caught a transition and the
last frame of the run is the settled one.

## 7. Frida agent

`glass.js` (arm64e, no patching, reads only):

```js
const MOD = 'DesignLibrary';
const HDR = 0x18c0bc000;

function rt(va) {
  const b = Module.findBaseAddress(MOD);
  if (b === null) throw new Error(MOD + ' not loaded');
  return b.add(va - HDR);
}
function send0(o) { send(o); }
function strip(p) { return p.strip ? p.strip() : p; }   // isa may be PAC-signed
function swiftName(meta) {
  try {
    const desc = meta.add(0x40).readPointer();
    const rel = desc.add(8).readS32();
    const nm = desc.add(8).add(rel).readUtf8String();
    return nm;
  } catch (e) { return null; }
}
function numOf(p) {
  try {
    const o = new ObjC.Object(p);
    if (o.$className.indexOf('Number') >= 0) return o.doubleValue();
    if (o.$className.indexOf('String') >= 0) return o.toString();
    return '<' + o.$className + '>';
  } catch (e) { return '<raw ' + p + '>'; }
}

let run = 'C1';

// 1. holder class name + params bytes, at wrapper entry (x20 = self here;
//    at 0x18c0f4dc0 x20 already points at the copy, so do not hook there)
Interceptor.attach(rt(0x18c0f4d44), {
  onEnter(args) {
    const self = this.context.x20;
    const meta = strip(self.readPointer());   // assumed isa == class metadata
    send0({ kind: 'holder', run: run, self: self.toString(),
            meta: meta.toString(),
            cls: swiftName(meta),
            clsMinus8: swiftName(strip(self.sub(8).readPointer())),
            instanceSize: meta.add(0x30).readU32() });
    send0({ kind: 'params', run: run,
            hex: self.add(0x20).readByteArray(0x258) });
    send0({ kind: 'field278', run: run, p: self.add(0x278).readPointer().toString() });
  }
});

// 2. every setInput call: id, value, and the builder call site.
//    LR is BL+4, and all 71 BL sites are inside the builder.
Interceptor.attach(rt(0x18c0fc068), {
  onEnter(args) {
    const id = this.context.w2;               // 1-based; 0 = default
    const callSite = this.returnAddress.sub(4);
    const inBuilder = callSite.compare(rt(0x18c0f4e68)) >= 0 &&
                      callSite.compare(rt(0x18c0f5d64)) < 0;
    send0({ kind: 'input', run: run, id: id, inBuilder: inBuilder,
            callSite: callSite.toString(),
            callSiteRel: callSite.sub(rt(0x18c0f4e68)).toString(),
            value: numOf(this.context.x1) });
  }
});

// 3. text Parameters (0x858) on return
Interceptor.attach(rt(0x18c105c0c), {
  onLeave(ret) {
    const buf = this.context.x8;              // sret
    send0({ kind: 'textParams', run: run, hex: buf.readByteArray(0x858) });
  }
});
```

Host side, one JSONL line per message, plus one file per big buffer:

```python
import frida, json, sys
log = open('capture.jsonl', 'a', encoding='utf-8')
bufs = {}
def on_message(m, data):
    if m['type'] == 'send':
        p = m['payload']
        if 'hex' in p:
            path = f"{p['kind']}-{p['run']}-{len(bufs)}.bin"
            open(path, 'wb').write(bytes(p['hex']))
            bufs[path] = p['run']
            p = {k: v for k, v in p.items() if k != 'hex'}
            p['file'] = path
        log.write(json.dumps(p) + '\n'); log.flush()
    else:
        print(m, file=sys.stderr)
session = frida.get_usb_device().attach('SpringBoard')
script = session.create_script(open('glass.js').read())
script.on('message', on_message)
script.load()
sys.stdin.read()
```

Notes:

- Change `run` between matrix rows (`glass.js` reload or a `rpc.exports.setrun`).
- `this.returnAddress` on arm64e is the signed link register already
  authenticated by the CPU; reading it is safe. Do **not** call functions from
  the agent, only read.
- `readByteArray` of a struct that contains pointers yields raw bytes; the
  agent never dereferences them, so PAC is not a problem.
- If `swiftName` returns `null`, log `meta` and decode offline with the same
  `meta+0x40 -> descriptor -> +8 relative` rule.

## 8. lldb fallback (no Frida)

```
(lldb) expr -- void *$b = (void*)0x...   // module base from `image list -o -f DesignLibrary`
(lldb) br s -a <base - 0x18c0bc000 + 0x18c0f4d44>   // entry: x20 = holder
(lldb) br command add 1
> register read x20
> memory read -f x -s 8 -c 1 `$x20`
> memory read -f x -s 8 -c 80 `$x20+0x20`
> continue
> DONE
(lldb) br s -a <base - 0x18c0bc000 + 0x18c0fc068>
(lldb) br command add 2
> register read w2 x1
> continue
> DONE
```

Do not break at `0x18c0f4dc0` for the holder: `x20` there is `sp+8` (the copy).
The `parse` of `[x20]` as metadata is the assumption to validate; read
`x20-8` as well and compare.

`memory read` on the sret buffer at `0x18c105c0c` must be done at function
return (`thread step-out`) or via a breakpoint on the caller's next
instruction.

## 9. Deliverables

1. `capture.jsonl` — one line per input: `{run, id, callSite, value}`.
2. `params-<run>.bin` — 0x258 bytes per builder commit.
3. `holder` line — class name + instance size.
4. `textParams-*.bin` — 0x858 bytes.
5. A filled table `source field -> transformed field -> filter input` in
   `GLASS-PARAMETERS-TO-FILTER.md`, with the runtime value per row.

## 10. Success criteria

1. `holder.cls` is a non-null mangled name, and `holder.instanceSize >= 0x280`.
2. At least 60 distinct input ids observed with numeric values in one run.
3. Every observed `(callSite, id)` pair with `inBuilder == true` matches the
   static table (`callSite = returnAddress - 4`); any mismatch marks that
   static row PARTIAL and is corrected from the capture. Rows with
   `inBuilder == false` are external callers and are not part of the builder
   mapping.
4. The struct's `+0x98`, `+0x140`, `+0x144` and `+0x148` are explained by the
   values that reach ids 19 (blur radius), 24/25 (face max luma / SDR) and 0
   (`inputBleedAmount`) — no value left unattributed.
5. Text: the 0x858 dump is paired with the input ids it produced.

If criteria 1–3 hold, the provenance question is closed and the Windows
renderer may be aligned to measured values in a separate change.

## 11. If no device is available

Leave the holder class and the ControlClear uniform values **UNKNOWN**. Do
not infer them from other recipes, from the macOS renderer, or from the
`Parameters` field order. The static result stands on its own: the class is
not declared in this image, so its name is unobtainable here.

## 12. Verification log of this plan's register claims

Every address and register statement above was re-read from the disassembly
(`ipsw dyld disass`) plus a `__text` BL scan, not from memory:

| Claim | What the code shows | Verdict |
|---|---|---|
| `x20` = holder at `0x18c0f4d44` | `ldp x19,x21,[x20,#0x10]` at `0x18c0f4d60` is the first use of `x20`; no write before it | CONFIRMED |
| `x20` = holder at `0x18c0f4dc0` | `add x20, sp, #0x8` at `0x18c0f4dac` replaces it with the copy | **CORRECTED** (was wrong) |
| builder reads params from `x20` | entry `ldr x0,[x20]`, `ldp d13,d9,[x20,#8]`, `ldp d15,d14,[x20,#0x18]` before `x20` is touched | CONFIRMED |
| text sret arrives in `x8` | `mov x19, x8` at `0x18c105c64`, `x19` used as the result buffer | CONFIRMED |
| `returnAddress` lands in the builder | 71 `BL 0x18c0fc068`, all in `[0x18c0f4e68, 0x18c0f5d64)`, no tail `B`; LR = site + 4 | CONFIRMED, with `-4` to map to the static table |
| `x3` = key object at `0x18c0fc068` | prologue only saves `x0` and `x1` (`mov x20,x0`, `mov x19,x1`) and uses `w2`; keys come from `adrp x1,#CFString` branches | **CORRECTED** (no `x3` argument) |
| `w2` is 1-based | `sub w16, w2, #1; cmp w16, #0x45; b.hi` | CONFIRMED |
| slide base `0x18c0bc000` | first `LC_SEGMENT_64` is `__TEXT`, vmaddr `0x18c0bc000`, fileoff `0`; header magic at offset 0 | CONFIRMED |
| trailing array aligned by a field offset | `ldrb w8,[x16,#0x50]; add x9,x8,#0x280; bic x8,x9,x8` — a bit mask, from the metadata of `[self+0x10]` | **CORRECTED** (mask, not holder offset) |
| holder class name via `isa` | the wrapper never loads `[self]`; the ctor allocates from the constant `0x1e2e58388` (contents start `0x400, 0x10`, not a metadata object) | **UNPROVEN** — runtime check required; the agent logs both `[self]` and `[self-8]` |
