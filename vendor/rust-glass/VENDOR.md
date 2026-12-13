# rust-glass, vendored and patched

Upstream: https://github.com/MasterKPG/rust-glass, release v0.4.0,
commit `92ca11a5902f4804cac4dda4d287b0f44c18914d` (2026-11-28).
License: MIT OR Apache-2.0, `LICENSE-MIT` (Copyright (c) 2026 Mohammad Amara)
and `LICENSE-APACHE` kept as they are.

The copy holds the whole crate, its showcase and the `preview` folder removed
(the pictures are only documentation). `scripts/` and the guides are kept.

## What this copy adds

Glass glyphs: a letter or a digit can be the *shape* of a glass element, so the
bend, the rim, the dispersion and the shadow follow the stroke instead of a
rounded rectangle. Upstream draws text as paint only.

- `crates/rust-glass/src/glyph.rs` — `GlyphAtlas`, a signed distance atlas built
  from a font's coverage mask in device pixels (two-pass euclidean propagation),
  and `GlyphQuad`, how one glyph sits in the atlas and on the baseline.
- `crates/rust-glass/src/material.rs` — `GlassShape::glyph(pen, quad)` and
  `GlassShape::glyph`, so a shape can carry a glyph instead of a corner.
- `crates/rust-glass/src/paint.rs` — the shape instance carries `kind`, `uv` and
  `spread`; `paint.rs`'s `GlassShape` keeps the glyph through to the GPU.
- `crates/rust-glass/src/gpu/glass.wgsl` — `sd_glyph` samples the distance field
  (with the gradient as the normal) and `shape_sd` feeds it to the same union,
  lens, dispersion and rim code the rounded rectangles use.
- `crates/rust-glass/src/gpu/mod.rs` — the glyph atlas texture, its binding in
  the backdrop group, and `Renderer::upload_glyph_atlas`.
- `crates/rust-glass/src/context.rs` — `Context::glyphs`, uploaded by the app
  host and by `Headless` after each frame.
- `examples/clock` — the clock face: glass digits, the date as text, and
  `--png <path>` to render one frame without a window.

Commands (MSYS2 UCRT64 with the GNU toolchain, the machine has no MSVC linker):

```sh
rustup run stable-x86_64-pc-windows-gnu cargo build --release -p clock
cargo run --release -p clock
cargo run --release -p clock -- --png clock.png
```
