# Liquid Glass: pipeline from backdrop to framebuffer

Stage order with a status per stage. The formulas are not repeated here: the
single source is `GLASS-BINARY-RESEARCH.md` §3–§4.

```
source frame / texture
   │  (decoder output, surface pool or cached texture)
   ▼
backdrop / readback or zero-copy path                          PARTIAL
   ▼
mip chain + four-level blur                                  CONFIRMED (formula)
   ▼
inner / outer refraction                                     CONFIRMED (formula)
   ▼
SDF + shape coverage mask                                    CONFIRMED (existence)
   ▼
edge band, ring shadow, dark specular, key/fill highlights   PARTIAL
   ▼
aberration + foreground samples                              PARTIAL
   ▼
glyph coverage / text                                        CONFIRMED (existence)
   ▼
composite into framebuffer                                   PARTIAL
```

## 1. Backdrop source

`RB::SurfacePool::alloc`, `RB::TextureCache::prepare_iosurface`,
`RB::TextureCache::prepare_from_cache` and `BackdropFilterItem` exist in iOS
RenderBox, and the string `copied IOSurface from image provider` is present.
This proves reusable surfaces and a copy path exist; it does not prove that a
given decoder frame reaches a given glass surface without a copy.

The QuartzCore background AIR declares a sampled `source_texture`.

## 2. Blur and mip selection

Formula: `GLASS-BINARY-RESEARCH.md` §3.1. Semantic notes:

- QuartzCore converts the four input opacities into base + three successive
  differences before upload (0x184374890–0x1843748a4, stored 0x150..0x15c),
  which is the `blur_alpha0..3` input to that formula.
- The store offsets match the AIR layout with a 0xb0 base; the GPU upload
  binding is not verified.

## 3. Refraction

Inner profile, outer profile, and the text map evaluation are in
`GLASS-BINARY-RESEARCH.md` §3.1 and §4. Chromatic aberration reuses the same
shift/radius through `aberrate_texture` with a per-channel offset.

## 4. Shape

SDF is the distance buffer the renderer keeps per glyph/control
(`glass_shape_distance`). The shader consumes signed distance (negative
inside), its derivative width, normal and coverage. That the shader reads these
is confirmed; the exact packaging per surface is PARTIAL.

## 5. Rim and lighting

- Edge ramp: `mix(edge_opacity_start, edge_opacity_end, saturate((d - edge_start)/(edge_end - edge_start)))`
  applied as `1 - opacity`.
- Ring shadow, dark specular and the V2 defaults are recipe/parameter driven
  (`GLASS-RECIPES.md`).
- Key/fill factor: `GLASS-BINARY-RESEARCH.md` §3.2. It is one input to a larger
  composition that is not fully mapped.

## 6. Text

Glyph coverage is the shape mask. TextSpec produces recipe values; the
converter 0x18c105c0c packs `Parameters.Blur` (2*radius, four distances, four
opacities, opacity 1.0). How that structure maps to the background uniform
buffer is UNKNOWN.

## 7. Composite

The AIR has distinct color matrices for face, edge and shadows, four blur
contributions, refraction opacity, holding tone, ring shadow, key/fill
lighting, blur fill and EDR-related controls. The order of these operations is
PARTIAL: names alone do not fix the order.

## 8. Runtime-only data

- The selected recipe and its effective values after accessibility/device
  modifiers.
- The four resolved distances and opacities for the active clock.
- Whether the clock uses `sdf_all_lpf` or another variant.
- EDR/headroom values and the SDR holding tone branch.

These need a runtime capture on an iOS/macOS device; see
`GLASS-IMPLEMENTATION-GAP.md` §3.
