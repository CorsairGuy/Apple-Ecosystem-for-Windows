# Shared presentation surface

## Rust-glass integration

The saver clock uses wallpaper's per-surface rust-glass renderer. It renders
over the saver frame and is independent of the media child window. The
transport controls and now-playing card use cached rust-glass materials from
`rust_glass_layer.dll`; the native windows still composite them over their
backdrops and handle media input. The transport plates are rendered on a worker
and reused. They do not sample the live video when rust-glass renders them.
The previous GPU material and its tests are kept as research references.

`airplay/native/build.sh` builds the DLL with the media helpers. The installer
copies it alongside the helpers. For an isolated host, `APPLE_GLASS_LAYER` may
point to the built DLL.

The fullscreen window the saver already used is now the single output surface
for everything the receiver shows. One host-owned window per monitor, topmost
and covering the taskbar, switches its content instead of stacking separate
fullscreen windows:

| Content | Owner | Window |
| --- | --- | --- |
| saver video or still, with the clock | wallpaper host | the saver surface itself (`wallpaper/native/video.c`) |
| AirPlay mirroring | `video-viewer.exe` | child of the saver surface |
| HLS | `dexp-gst-player.exe` | child of the saver surface |
| music player | wallpaper host | the same saver surface, drawn by `overlay.c` |

The saver frame is a DirectComposition visual on the saver window. A child
window draws into that window's own content, which the visual is composed
above, so the host detaches the visual while a media child owns the surface
(`video_saver_suspend`) and restores it when the child leaves. A child never
owns the monitor, the z-order or the taskbar coverage; the host does.

`overlay.c` is the clock and the music player. It is still a separate owned,
layered, non-activating window, and it is shown only while the saver frame is
the content.

## Content protocol

`airplay/native/presentation-client.h` is the small contract:

- `PRESENTATION_BEGIN` (`WM_APP+0x391`) with the child window handle asks the
  host to put the surface up and to hide the clock.
- `PRESENTATION_END` (`WM_APP+0x392`) gives it back.
- The host keeps the saver visible while a live child is parented to it, and
  `presentation_reap` restores the previous state when a child disappears
  without saying goodbye (a crashed helper).

A media child is shown before it starts playing. A sink that is handed a hidden
window may keep its swap chain unconfigured and never present, so the child is
made visible first (at most one dark frame) and the sink is told the window
handle afterwards. Earlier revisions tried to hide the window until the first
picture; that kept the stage that decides whether the picture is on screen from
ever being reached.

## Decoder and idle rules

One decoder feeds the desktop wallpaper window and the saver surface with the
same picture.

- When a media child or the music player takes the surface, the shared decoder
  is paused and keeps the frame it presented last. The desktop wallpaper freezes
  on that same frame; nothing is reopened or seeked.
- The idle timer keeps running from the system's last-input clock. If the idle
  threshold passes during playback, the host does **not** put the clock over the
  running content: it records that the saver is due and waits.
- When playback ends, the real idle time decides. Still idle: the held frame
  comes back with the clock and the decoder resumes from that frame. Used in the
  meantime: the desktop returns, the wallpaper resumes, and its idle count
  continues. A configuration that ignores input keeps the saver either way.
- Commands from the sender are not input on this machine and never reset the
  wall clock.

## Glass material

`glass/` is a standalone library. `glass/include/glass.h` and `glass/src/glass.c`
contain the material and have no GDI+, Direct3D or Windows types: they work on a
BGRA backdrop, a shape, a `GlassMaterial` and return a premultiplied BGRA
`GlassImage`. The overlay is one consumer; the same code renders the clock, the
player pills and the now-playing panel.

It is built the way the macOS material is: **shared components and separate
recipes**. The components are the frost pyramid, the signed-distance coverage,
the refraction lens, the chromatic fringe, the edge ramp with its bleed and
clarity, the key and fill highlights, the ring shadow and the dark specular.
A recipe decides what a length means:

| Recipe | Lengths | Metrics | Used by |
| --- | --- | --- | --- |
| `GLASS_RECIPE_TEXT` | bevel follows stroke thickness; body lens follows stroke; decay and blur use 1080p-scaled pixels | stroke thickness, cap height, stroke/height ratio | clock digits, the colon, any glyph |
| `GLASS_RECIPE_SURFACE` | bevel and body lens follow surface height; decay and blur use 1080p-scaled pixels | width, height, radius, interaction state | pills, panel, any control |

Both recipes use the same normalized refraction strength: a percentage of the
resolved bevel width. Before that was shared, text used absolute screen-pixel
refraction and body displacement scaled to the full digit height. That made
clock glyphs bend the scene far more strongly than a button using the same
nominal setting.

`glass_material_for_text` and `glass_material_for_surface` resolve a material
for a concrete shape; the returned material carries `resolved = 1`, so a caller
that shades several shapes from one configuration does not scale the lengths
twice. Both recipes run the same passes — only the resolution of the numbers
differs — which is also what the recovered shader families suggest.

### What is confirmed and what is approximation

Confirmed from the extracted binaries and IR (`glass_foreground_sdf_lpf`,
`shader-field-layouts.json`, `Configuration.Base.text`, `TextSpec`,
`_TextRecipeImpl`, `_TextFrostMixRecipeImpl`): the coverage term, the refraction
lens profile, the two independent edge profiles, the four-level blur (four
alphas and four distances), `key_fill_highlight_*`, `ring_shadow_*`,
`edge_bleed_*`, `dark_specular`, `face_opacity`, and that text material and
surface material are separate configurations inside one material system.

Not confirmed, and treated as an approximation in the code:

- that `glass_foreground` is only text and `glass_background` only surfaces;
- the concrete uniform values a given clock recipe feeds into RenderBox and
  QuartzCore — the presets below were tuned visually against the reference
  picture, not read out of a binary;
- the fallback values of the general filter, which are **not** the clock's
  parameters;
- the transition curves and duration (560 ms default, adjustable).

No extracted binary, font or shader blob is committed; `glass/` is this
repository's own implementation of the recovered behaviour.

### The HomeView photo clock

The visual reference is the HomeView picture of `10:09` over a sunlit portrait.
The **behaviour** reference is the Apple Liquid Glass clip
(`bandicam 2026-12-05 11-22-44-990.mp4`): a piece of glass that bends the scene
over a bevel at its boundary, collects light on the side facing the key light
and shows a bright line where the surface turns away. The HomeView picture is
the **appearance** reference for the digits: a transparent, milky body and a
thin light edge, no volumetric depth inside the stroke.

Reading both gives the recipe that is fitted here:

- the inside of a stroke is a **blurred, desaturated and slightly lightened**
  copy of the picture — foliage and hair still read through it, bleached;
- the outer **18 % of the stroke** is a bevel: the picture there is seen
  **sharp and displaced** by the lens, with a per-channel fringe, so a stroke
  bends the scene like a lens rather than washing over it;
- the boundary is a **soft light edge** with a bright line on the lit side, a
  soft bleed of the colour just outside and a faint 1 px inner shadow on the
  side away from the key light — no ring shadow and no drop shadow;
- the middle of the stroke stays matte, so the digits never become a clear
  window.

`edge_start` is the bevel width as a fraction of the measured stroke thickness
and `inner_refraction_height` is the distance over which the bend decays, so a
40 px label and a 300 px digit both get the same glass. `edge_clarity` uses the
same rim falloff in the shader, which keeps the sharp image inside the bevel.

These numbers are a **fit by comparison, not recovered constants**. The
recovered part is the arithmetic (`amount * (1 - sqrt(t * (2 - t)))`, the edge
ramp and the key/fill/bleed/dark-specular terms); the values are tuned by eye
against the clip and the picture. An earlier version of this recipe had no lens
at all and was fitted to a single still frame; that is gone on purpose, because
the clip shows the bend and the still frame cannot. The lightening/saturation
figures quoted in earlier revisions of this file predate the bevel rework and
were not re-measured.

The HomeView firmware slice (`HomeAccessory17,1/17,2`, 24V560) holds application
executables, `Info.plist` files and asset catalogs only — no framework binaries —
and neither `TVPortraitClockTextSpec` nor `HomeFaceFlowBaseSpec` appears in those
executables. That slice therefore cannot confirm which recipe the photo clock
uses; the names alone do not tie them to this screen. The geometry stays the
repository's own contours in `wallpaper/native/clock-outline.h` and
`clock-union.h`.

Platform pieces sit behind `GlassAdapter`: allocator, release and a row
dispatcher. `glass/src/glass_cpu.c` is the portable adapter (malloc plus a
serial loop) and `glass/src/glass_win32.c` is this application's adapter
(64-byte aligned buffers and a persistent worker pool). A missing callback
falls back to the portable behaviour, so a host can supply only what it needs.

`GlassRenderer` owns the cache and the frame backdrop. Its 32 slots are keyed by
shape key, material hash, frame version, size and origin, so a digit or a pill
is shaded once and then reused every frame; a changed material, frame or shape
misses the cache and replaces the least recently used entry. Draw-time opacity
is a parameter of the draw call, not part of the render, which keeps a fade from
re-rendering. The clock renders each digit mask at full resolution, so its edge
does not lose detail, and the roll animation reuses the cached image with a
vertical offset instead of sampling three times.

The arithmetic was recovered from the IR and is used unchanged:

```
coverage = saturate(0.5 - d / max(fwidth(d), eps))
t        = saturate((-d - refraction_offset) * inv_refraction_height)
lens     = refraction_amount * (1 - sqrt(t * (2 - t)))
edge_opacity = mix(edge_opacity_start, edge_opacity_end,
                   saturate((d - edge_start) / (edge_end - edge_start)))
face          *= 1 - edge_opacity
```

The lens displaces the sampled backdrop along the outward normal; a second,
independent profile with its own direction produces the chromatic fringe. The
rim combines that edge ramp (its `edge_ratio` is a per-stroke fraction for text
and a fraction of the radius for surfaces), `edge_clarity` (how much of the
sharp, unfrosted frame shows at the edge), `edge_bleed` (colour pulled from just
outside the rim), a directional key light, a fill highlight and a ring shadow.
The sampled picture is frosted first — `blur_alpha0..3` weights four mip levels
at `blur_dist0..3` — and graded afterwards (saturation, contrast, brightness,
white, tint, `face_opacity`). `holding_tone` leans the body towards the tone of
its own neighbourhood, which is how a digit on a light picture stays readable.
The shadow is drawn outside the glyph: its contribution is multiplied by
`1 - coverage`, so a dark blur cannot bleed through the transparent body and
turn the digits grey.

Four presets are built in; `style` picks one and resets that profile.

| Preset | Recipe | Use | Blur | White | Face | Edge clarity |
| --- | --- | --- | --- | --- | --- | --- |
| `GLASS_STYLE_FROSTED` | text | clock digits | 30 | 0.11 | 0.40 | 0.80 |
| `GLASS_STYLE_CLEAR` | surface | pills, panel | 36 | 0.05 | 0.26 | 0.90 |
| `GLASS_STYLE_LEGACY` | text | flat, reading-first face | 10 | 0.30 | 0.90 | 0.10 |
| `GLASS_STYLE_AOD` | text | dim always-on variant | 10 | 0.06 | 0.16 | 0.15 |

The reference picture is transparent digits with a thin light rim: the face is
nearly clear and the rim carries the shape. `FROSTED` is the default for the
clock, `CLEAR` for the pills and the panel. `GLASS_STYLE_LEGACY` keeps the
earlier opaque look and `GLASS_STYLE_AOD` the dimmest one, so a user who prefers
the old reading can switch with one key. `GLASS_STATE_IDLE`, `_HOVER` and
`_PRESSED` lift the face and the edge light of a control, which is what the
surface recipe's interaction state does.

The bevel widths follow the two recipes: 18 % of the stroke for the digits and
12 px of a 1080p surface for the pills and the panel (about an eighth of a
96 px control). A 5 px band, which is what the preset used before, read as a
drawn outline with almost no bend next to the clip.

On a real frame the pills do not get the synthetic checker: the player screen
draws the picture at 0.72 and puts a black veil of 78–83 % over it, so the glass
samples about 15 % of the frame (the capture of `surface <clip> music` below
measured a mean of 35/255 on the picture behind the panel).
There the lens has almost nothing to bend, and the first CLEAR values showed a
wide soft glow with no line: it read as a smudge rather than an edge. The preset
now carries the bevel by its shading instead — a 3 px key arc at full strength
(`key_highlight` 1.0, `key_height` 3), a 0.62 `dark_specular` arc on the shadow
side, a narrower bleed (0.12 over 7 px), a 0.70 `edge_light` and a slightly
lighter shadow band (0.16 over 10 px, was 0.20 over 10). That still left the
body a grey slab, so it was compared with the reference clip frame by frame
(the pill over the dune): the body there is clear, the picture shows through it
and only the rim shades. The remaining grey came from the interior shadow and
the key wash, not from the face, so CLEAR now has `face_opacity` 0.42,
`blur_radius` 18, `brightness` 0.07, `white` 0.02, `shadow_opacity` 0.05,
`ring_shadow` 0.20, `edge_light` 0.55 and `key_highlight` 0.55; the pills now
read as clear controls with the picture behind them and a thin rim, which is
what the clip shows. Still missing against the clip: the strong magnification
of the picture at the rim (the clip bends the dune visibly over the outer
fifth of the pill), which is a change in the surface recipe itself, not a
value. `player-glass.png` is the same music run after the change.

### API

```c
GlassMaterial material;
glass_material_init(&material, GLASS_STYLE_FROSTED);
glass_material_set(&material, "face_opacity", "0.3");  /* names and ranges here */

GlassBlur frost = {0};
glass_blur_prepare(&frost, adapter, bgra, width, height, surface_width,
                   material.blur_radius, version);
GlassBackdrop backdrop = {frost.pixels, bgra, width, height,
                          surface_width, surface_height, 1.0f, 0.0f};

GlassRenderer *renderer = glass_renderer_create(adapter);
glass_renderer_set_backdrop(renderer, &backdrop, version);
/* A glyph: the shape carries the stroke thickness and the height, so the text
 * recipe has the metrics it needs. */
const GlassImage *digit = glass_renderer_shape(
    renderer, &glass_material_for_text(&material, &shape), &shape, x, y, key);
const GlassImage *pill = glass_renderer_round_rect(
    renderer, &glass_material_for_surface(&material, w, h, GLASS_STATE_HOVER),
    x, y, w, h, radius, key);
/* draw, then glass_renderer_destroy(renderer) and glass_blur_free(&frost) */
```

For a one-off shape outside a renderer, `glass_render_mask` and
`glass_render_round_rect` write into a `GlassImage` that the caller frees with
`glass_image_free`. `glass/tests/glass-test.c` covers the presets, the
parameter parser, the frost, the round rectangle, the SDF mask, the renderer
cache and both adapters (including the thread pool against the serial result)
without opening a window.

### Settings

The material is configured per profile in `overlay.ini`. `style` picks a preset
and resets the profile; the remaining keys refine it and are read in file order.
Three prefixes exist: `glass.clock.*` (digits, text recipe), `glass.buttons.*`
(pills) and `glass.panel.*` (the now-playing card).

Each profile also accepts `face_cmRC` and `bleed_cmRC`, where `R` is the row
0–2 and `C` is the column 0–3. Each row is an affine RGB transform of
`(red, green, blue, 1)`. Both matrices default to identity; for example,
`glass.clock.face_cm03=0.1` adds 0.1 to red before subsequent grading.
The iOS binaries expose independent face and bleed matrices. The current
renderer exposes the same class of controls, but the placement and values in
its complete material remain an approximation, not an iOS recipe.

For a saver frame, the GPU renderer can read the compositor's D3D11 BGRA
texture directly if GStreamer exposes a matching shader-resource view and all
active blur levels resolve to level zero. That avoids the additional backdrop
copy for this draw, while the frame is still copied into the presentation
surface. When those conditions are not met, a single shared GPU backdrop is
copied and its mip chain is generated for the batch. The `clock_direct`
counter in the debug log shows how many clock draws actually took the direct
path. It is not a GPU execution-time measurement. The player's controls and
panels still use the separate CPU backdrop path.

```ini
glass.clock.style=frosted
glass.clock.face_opacity=0.40
glass.clock.blur_radius=30
glass.clock.edge_opacity_end=0.50
glass.buttons.style=clear
glass.panel.style=clear
glass.panel.blur_radius=44
```

All three prefixes accept the same names:

- body: `enabled`, `style`, `recipe`, `face_opacity` (alias `opacity`),
  `fill_opacity`, `saturation`, `contrast`, `brightness` (`-1..1`), `white`,
  `holding_tone`, `tint` (`RRGGBB`), `tint_opacity`;
- frost: `blur_radius` (alias `blur`), `blur_alpha0..3`, `blur_dist0..3`;
- refraction: `inner_refraction_amount`/`_height` (amount is a percent of bevel width),
  `outer_refraction_amount`/`_height`, `refraction_offset`,
  `refraction_threshold0/1`; `body_refraction` is a fraction of stroke width
  for text or surface height for controls;
- aberration: `aberration_amount`, `_height`, `_offset`, `_angle`;
- edge: `edge_start`, `edge_end` (fractions of stroke width for text or surface
  height for controls), `edge_opacity_start`, `edge_opacity_end`, `edge_ratio`,
  `edge_clarity`, `edge_light` (alias `fresnel`), `edge_bleed`,
  `edge_bleed_height`;
- light: `key_angle`, `key_highlight`, `key_height`, `key_spread`,
  `fill_angle`, `fill_highlight`, `fill_height`, `dark_specular`;
- shadow: `shadow_opacity`, `shadow_height`, `shadow_offset_x/_y`,
  `ring_shadow`, `ring_shadow_width/_height/_offset_x/_offset_y`;
- shape response: `height_curve`, `size_gain`;
- animation: `time`, `shimmer`.

`glass_material_get` reads any of them back (`face_opacity`, `recipe`, `tint`,
`style`, ...), which is what the settings UI uses, and `glass_material_hash`
is the cache key, so a changed value always re-renders. Every key is clamped to
the range listed in `glass/src/glass.c`; an unknown key is reported instead of
silently accepted.

## Frame pacing

`surface <clip> hold` on the same 1920-wide 48 fps clip, saver surface
2560×1440, `APPLE_WALLPAPER_DEBUG=1`, statistics from `host.log`. The window is
`pos=` 15–48 s (about 1550 frames), so neither the session start nor the held
last frame is in it. `gwin=` in the log is the maximum frame gap and the overrun
count of the last 300-frame window; the cumulative `sync=…/max` keeps the
first-frame stall of a session forever and is not comparable.

| | whole-frame scene (before) | digit region (now) | no clock |
| --- | --- | --- | --- |
| frame gap mean | 20.86 ms | 20.85 ms | 20.85 ms |
| frame gap max in window | 46.5 ms | 35.8–37.1 ms | 37.3 ms |
| gaps over threshold in window | 2 | 0 (0–3 across runs) | 0 |
| desktop present mean / max | 0.38 / 6.2 ms | 0.32 / 3.7–7.3 ms | 0.29 / 2.9 ms |
| saver present mean / max | 3.23 / 13.5 ms | 3.12–3.68 / 4.7–8.9 ms | 3.68 / 9.1 ms |
| clock draws | 2279 | 2554–2588 | 0 |

Across the repeated runs the whole-frame path measured 8 and 18 overruns in the
steady window (one run 1) and saver present maxima of 13.5–24.3 ms; the region
path measured 0 overruns in three of five runs and 2–3 in the others, with saver
present maxima of 4.7–8.9 ms, which is the no-clock level. The mean gap is
unchanged either way: the clock does not drop frames on average, it added
occasional ~100 ms hitches and raised the present times, and the region copy
removed most of that.

What changed: `glass_gpu_draw` used to copy the whole target into the scene
texture and run `GenerateMips` on it for **every presented frame**, which is a
14.7 MB copy plus a full mip chain at 2560×1440. It now copies only the union of
the digit rectangles plus a 64 px margin (the lens displacement, the
aberration, the bleed and the frost distances all sample inside it), a
subresource box of roughly a fifth of the frame, and builds the mip chain of
that region. Positions stay in surface pixels and the shader remaps them into
the region with the new `sceneRect` uniform, so the material and its lengths are
unchanged; the digits were checked on a real saver frame after the change.

The shaded time reported by the material itself is 12.8–14.1 ms **in total** for
about 2500 draws (≈5 µs each) both before and after, so the gain is in what
surrounded the draw, not in the shader arithmetic. Still open: with the clock
enabled, the first saver prepare sometimes stalls for 4–15 s (the first-frame
gap of the session) on both the whole-frame and the region path, so it is the
first-time GPU material setup, not this copy; it is outside the measured window
and is the next thing to look at, together with the per-frame mask upload.

## Clock drawing

The digits are this repository's own filled GDI+ silhouettes; most have
independent Bézier contours in `wallpaper/native/clock-outline.h`, and 2, 6 and
9 use joined contours from `wallpaper/native/clock-union.h`. Each digit is
rasterised once into a full-resolution coverage mask and cached by character
and size, with the stroke thickness, height and stroke/height ratio measured
from that mask and handed to the text recipe. The colon is a silhouette too —
two ellipses measured like a glyph — so it goes through the same text material
instead of being drawn as a control. A soft drop shadow is baked once per glyph
and drawn *outside* the body, so the clock stays readable on a light picture
without the shadow showing through the transparent face. Auxiliary text uses
the installed Segoe UI family; no Apple font file or outline is shipped.

`video.c` keeps a GPU mip chain of the presented frame and reads back one small
level (about 0.5 MB instead of the 33 MB a full 4K copy needs) at most every
120 ms, and only while the clock, the player or the panel needs it.
`overlay_publish_saver_frame` copies it and bumps the frame version, and the
material frosts it into the profiles' caches. If the mip path is unavailable the
older full-readback path is used. This is the real saver picture, never a
capture of the screen or of the overlay itself, and it costs nothing when
nothing needs it. The readback cadence and the staging size are design choices;
the cost of a shaded frame on this machine has **not** been measured, so no
speed-up is claimed for it.

Each changed character rolls vertically inside a clipped time line; the glass
path draws the cached material image at a vertical offset **and samples the
backdrop at that same offset**, so a rolled digit refracts the picture where it
actually is, not where it used to be. Only the two digits that move are shaded
again; the rest are cache hits. The default 560 ms is adjustable; it remains an
approximation, not a measured Apple value.

An optional licensed font can be loaded privately (never installed in the
system) from `clock-font.ttf` or `clock-font.otf` beside `overlay.ini`, or from
the path in `APPLE_OVERLAY_FONT`. It is used for the date and metadata only;
the large digits remain the built-in paths.

## Music player

The player is a mode of the shared surface, not a card and not a window of its
own: `overlay.c` draws a full-screen layout with the artwork, album, title,
artist, elapsed/total time, a scrubber and prev/play-pause/next pills over the
dimmed saver frame. It takes the pointer only in this mode; every other overlay
context stays click-through.

Transport clicks are written to `overlay\music-command.ini`
(`playpause`, `previous`, `next`, `seek <seconds>`). The tray application polls
that file and forwards the action to the sender through the receiver's
`Remote`, so the UI owns no network code and no second audio path. The screen
yields to mirroring or HLS, returns when they end, and leaves when the audio
session stops. "Скрыть" puts the screen away without stopping the sender; it
comes back with the next track.

## Player transport

The HLS player (`airplay/player/dexp-gst-player.c`) keeps the glass transport:
a transparent-to-black gradient across the bottom of the picture, the title at
the leading edge, the timeline across the width and small glass pills below it.
When the panel opens, it captures the bottom strip while the panel is hidden and
blurs that capture with GDI+; each pill clips itself to the capture and adds the
white-to-`C5D3E2` sheen used by the clock digits.

The panel is a layered child of the player window inside the shared surface (a
popup of its own would be composed below the topmost surface and never seen).
Areas outside the pills and timeline are click-through. The pills contain
play/pause and 10-second skips; elapsed and remaining time sit under the
scrubber; volume and close sit at the trailing edge. The panel hides after four
idle seconds, and the player never takes focus or the foreground.

![Player glass transport](player-glass.png)

This one is a crop of `saver.bmp` from a `surface <clip> music` run, so it is
the panel the application actually presents over the dimmed saver frame.

## Preview assets

- `clock-material-light.png` — a crop of a real saver frame presented by the
  GPU path (`surface <clip> hold`, Earth from space): the body is a thin wash
  of the picture, the boundary is beveled — the clouds bend and sharpen just
  inside the stroke — and the lit edge carries a bright line with a soft
  bleed. No drawn contour.
- `clock-material-dark.png` — the same drawing code over a dark picture with a
  moon: the body is a dim haze, the bevel shows the moon bent at the edge, and
  the rim is the bright line the clip shows on dark backgrounds.
- `clock-comparison.png` — an older comparison predating the translucent
  digit rendering. It shows two bright, filled clocks and is **not** the
  reference for this material.
- `clock-roll.gif` and `clock-roll-sheet.png` — a 560 ms character roll.
- `layers.png` — clock plus the now-playing card at 1280×800.
- `player-glass.png` — the transport panel and its three pills, cropped 1:1 at
  (124, 560) 1700×600 from `saver.bmp` of `surface <clip> music` over a real
  video frame (the player screen dims it to about 15 %).

`clock-material-light.png` is a crop (690,70 1200x450) of `saver.bmp`, the
frame `surface <clip> hold` captures from its own process while the saver is
up; it is the material the application actually presents, not a preview render.
`clock-material-dark.png` is the offscreen preview over a dark picture, because
no dark saver frame was captured in this pass. The older pair came from
`wallpaper/native/tests/glass-preview.c`, which compiles `overlay.c` itself and
paints one frame over a still picture with no window at all:

```
gcc -O2 -DOVERLAY_PREVIEW -I wallpaper/native -I glass/include \
  -o glass-preview.exe wallpaper/native/tests/glass-preview.c \
  glass/src/glass.c glass/src/glass_cpu.c glass/src/glass_win32.c \
  $(pkg-config --cflags --libs gstreamer-1.0 gstreamer-app-1.0 glib-2.0) \
  -lgdiplus -lgdi32 -luser32 -ldwmapi -lole32 -luuid
PREVIEW_TIME=10:09 ./glass-preview.exe picture.jpg out.png 880 495 0 1.0
```

The arguments are `<photo> <png> [width height] [style] [face multiplier]`;
`PREVIEW_TIME=hh:mm` pins the time, `GLASS_PREVIEW_NO_CLOCK=1` renders the same
frame without the clock for a pixel comparison, and `GLASS_PREVIEW_TRACE=1`
prints each glyph's placement. The other images were rendered from the same
drawing code on a DIB and composited with ImageMagick. All of them verify glyph,
material and layout output; none is a screenshot of a live layered window on a
physical monitor.

## Verification status

Run on this machine (one monitor, 1640×1076 logical, Windows 11):

- `cargo build` (workspace) passed, `airplay/native/build.sh` rebuilt the three
  helpers, `cargo test -p wallpaper` passed (including the idle-decision test).
- `glass/tests/glass-test.c` passed again after the material rewrite: over 60
  checks, no failure — presets and recipes, the parameter parser, colour channel
  order (a pure red backdrop stays red), the four blur levels, `edge_end`,
  `edge_opacity_*`, refraction, highlights, the frost pyramid, the panel
  renderer, the cache and both adapters.
- The clock was rendered over a light and a dark picture
  (`clock-material-*.png`): transparent digits, a soft light edge, no contour
  and no outer shadow, and the colon on the text material. A substituted time and a pixel diff
  confirmed all five glyphs of `10:09` are drawn and placed on the expected
  advances. A moving background was **not** exercised.
- `wallpaper/native/tests/presentation-test.c` passed: the surface appears,
  keeps its child while it lives, restores after the child disappears, hides
  when the saver was not due, and offers the player only while no media surface
  owns the window.
- `cargo run -p wallpaper --bin surface -- <clip> stays` and the same command
  without `stays` both passed: a real saver surface, a foreign child window
  parented from another process,
  the clock leaving and returning, the music mode taking and yielding the
  pointer, and both idle branches (deferred saver after content vs. desktop
  return) as the real last-input clock dictated.
- `cargo run -p wallpaper --bin content -- <clip>` passed: a real GStreamer
  decode in `dexp-gst-player.exe` inside the surface, the surface up on its held
  frame before the player window appeared, the player window parented to the
  saver, the clock absent during playback, and the desktop back after the player
  closed.
- `... surface -- <clip> hold` and `... music` captured the composited screen
  from inside the host (a separate capture program counts as input and makes
  the saver leave). The surface covered the taskbar, the clock digits took the
  colour of a bright SMPTE frame behind them while staying readable, and the
  music screen drew its artwork, texts, scrubber and pills over the dimmed
  frame. Artwork was a placeholder: no real sender was involved.

- Material rework in this pass: `glass/tests/glass-test.c` passed with 0
  failures after the bevel and the wider pill rim; the clock was rendered over
  a light, a dark and a hard-edged checker backdrop and the pill over a hard
  checker at 2× zoom, where the bend sits inside the bevel and the middle of a
  stroke stays matte; the three images above were re-captured from the built
  binary. The bevel widths, amounts and light-gathering values are a fit to the
  clip and the picture, not constants recovered from a binary, and no visual
  check of a moving background was done beyond the pacing runs.

Mirroring is the one path that is still open. The viewer logs each stage
separately, because a buffer at the sink pad and a picture on the monitor are
different events and the old `first_frame` probe only saw the first:

| Token | Says | Failure it names |
| --- | --- | --- |
| `stage=config` | a parameter-set packet arrived: number, size, codec, and whether the decoder was reopened or the running one reconfigured | config never arrived, or arrived but changed nothing |
| `stage=config declared=WxH` | the frame size **inside the SPS** the sender wrote | sender declares a size we never produce |
| `stage=nal` | NAL units of the unit: slices, IDR, SPS, PPS, SEI, AUD | slices before any IDR — no picture is possible until one arrives |
| `stage=caps` | the decoder's real output caps: width, height, format, PAR, framerate, colorimetry | declared and decoded disagree, or the format is not what the sink wants |
| `stage=content` | first non-black decoded frame, and a verdict if every frame stays black | **the decode itself is black, so the sink is not the cause** |
| `stage=pts` | the sender's time went backwards or jumped | a bitstream restart, or a corrupt time base |
| `stage=surface` | host acknowledged `PRESENTATION_BEGIN`, child class/parent/rect/visibility, five-second replay | the surface never came up, or the child is hidden or sized wrong |
| `stage=visible` | the sink rendered into a visible window inside a visible surface and the decode was not black | the picture exists but is not proven to reach the screen |

`emit-present=true` has to be set on `d3d11videosink` for its `present` signal
to fire at all (the property defaults to false); with it set, `sink presented
its first frame N ms after its first buffer` is a real second stage after the
buffer. An earlier revision reported `present=0` while frames were visibly on
screen, which was the missing property, not a failed present.

Two blocking paths were removed from the window thread. GStreamer
pause/play/step moved to a pace thread in `video.c` (an expired three-second
`SendMessageTimeout` in the old log *is* a blocked message loop, which is what
"the window looks frozen" looks like), and `presentation_send` is now bounded
(400 ms from a window thread, 1000 ms when giving the surface back) with a
retry from the window timer instead of an unbounded wait on another process.

The child window is made visible before the pipeline goes to `PLAYING`, and the
host detaches its own DirectComposition visual while a media child owns the
surface. Both were checked end to end on this machine: a synthetic MRV1 session
with a real H.264 stream put SMPTE bars on a full-screen shared surface, with
`stage=visible` and a screen capture agreeing.

### Reconfiguration and restarts

A parameter-set packet of the same codec does not rebuild the pipeline;
`h264parse` takes the new SPS/PPS in band and the decoder renegotiates. What the
viewer does reset is everything that assumed a fixed frame size: the PTS anchor,
the caps comparison and the black-frame watchdog, so the first frames after a
resolution or scale change are judged on their own. `stage=config reconfigured`
marks that point, and the next `stage=caps` shows the size actually in effect.

The sender may restart its bitstream (the macOS sender has a dedicated restart
command). The first presentation time after a restart has nothing to do with the
one before it, so a backwards step larger than 300 ms rebases the time instead of
ending the session — the previous code ended the viewer on any decrease, which
turns a normal restart into a dead mirror. A smaller backwards step is kept and
reported once: a picture timed slightly in the past is rendered immediately,
which is what a live stream wants, and treating every such step as a restart
would be the opposite mistake. In the local session a reset of 1.5 s printed
`stage=pts sender time jumped -999 ms, rebasing` and left `lead_min_ms=47,
late=0`; without the rebase the same input produced 74 late frames and a 1.5 s
backlog.

The macOS sender was not driven from this machine. What can be said from the
logs is narrower and worth stating precisely:

- every recorded black session (`decoded brightness_mean=0` over 1920×1080
  buffers while `frames` kept growing) predates the installed build, so the
  current binaries have no macOS session at all yet;
- a black **decode** is upstream of the sink, which the new `stage=content`
  verdict states directly instead of leaving it to be inferred;
- no frame was ever dropped in the AVCC→Annex B conversion (`mirroring frame
  lengths invalid` never appears), so NAL framing was not the fault in those
  sessions.

Not implemented, and not claimed: HDR (the HEVC path decodes through
`avdec_h265` to 8-bit RGB), UDP transport for the video stream, the second or
virtual display modes, and a keyframe request. The sender binary shows the
symbols for these (`SetSecondDisplayMode`, `screenstream_handleUpdateDisplayInfo`,
`ScreenRestartBitstream`, `ForceTCPScreenMirroring`, `hdrMirroringSupported`,
`screenEnableHDR`), but a symbol's presence is not evidence that a session used
it, and there is no recovered contract for the restart command to implement
against. Nothing in the capability mask, the crypto or the session timings was
changed for this.

Not verified: AirPlay mirroring from a real MacBook or iPhone, Apple's HLS
streams, a second monitor, mixed DPI, a taskbar that auto-hides, the music
screen with a real sender, and audible output. The local MP4 run proves the
decoder, parenting, gating and state machine, not Apple's protocol.

## The material in the presented frame

The digits are no longer a picture the layered window paints. `present_saver()`
in `wallpaper/native/video.c` copies the decoded frame into the saver's back
buffer and then shades the clock into that same buffer, once per frame, before
`Present`. The backdrop of the material is a GPU copy of that back buffer taken
in the same pass, so the picture behind a digit is the picture of the frame
being presented: nothing is read back, and the digits cannot lag the video by a
readback interval. `wallpaper/native/glass_gpu.c` holds the pass: the HLSL is a
transliteration of `glass.c::shade_point`, the four CPU box-blur levels are mip
levels of the copy (`GenerateMips`), the glyph masks are the already-cached
`GlassShape` coverage and distance fields, one draw per glyph, premultiplied
blending, and the device context's state is saved and restored around it because
the decoder shares it.

Measured on this machine (2560x1440 surface, 1080p60 test clip through
`wallpaper --bin surface <clip> hold`, `APPLE_WALLPAPER_DEBUG=1`, one sample per
second in `host.log`):

- `clock=<draws>/<glyphs>/<micros>`: 567 draws, 2835 glyphs, 48-75 us per frame
  for the whole material in the worst sample. The CPU cost is one copy and one
  `Present`; the shading is GPU work in the same command stream.
- `glass=<path>/<readbacks>/<skipped>/<stalls>`: `0/0/0/0` - with the GPU path
  active there is no picture readback at all. The readback exists only for the
  now-playing card, which is still drawn on the CPU, and its worker maps its
  staging texture without holding `gst_d3d11_device_lock` across a wait.
- `lock_wait_us` (time spent waiting for the device lock in the sink callback):
  365-528 us maximum.
- `sync=<count>/<mean>/<max>/<over>`: mean 16.81 ms and 35 of 566 gaps over
  1.8x the frame interval at 60 fps with the clock; 39 of 606 in the same run
  with `clock=0` and `date=0`. The remaining misses are single dropped refresh
  periods in a composited two-surface present (desktop and saver), not the
  material: removing the clock does not remove them, and its own share is the
  50 us above.

What was wrong before this pass, and is measurable in the old build: the
layered overlay window repainted itself every 350 ms - clearing a full-screen
DIB, building three full-frame frost pyramids, and calling
`UpdateLayeredWindow` over the whole screen *in front of* the video - and the
digits' backdrop was a 500 ms-old CPU readback. Now `paint()` builds a frost
pyramid only for a consumer that exists (the digits when the CPU shades them,
the player's controls, the card), and `tick()` skips the repaint entirely when
`paint_key()` says the picture cannot differ (same minute, same date, same
settings, same digits owner, same size). The empty layer is also not presented
again: `layer_presented` remembers that there is nothing to take away.

The current `GLASS_STYLE_FROSTED` preset keeps scene detail visible through the
digits (`face_opacity` 0.20, `blur_radius` 1.5, `brightness` 0.045), with the
inner and body lens strengths resolved from bevel and stroke width. This is a
custom approximation, not Apple's shader or a set of constants extracted from
it. The supplied glass reference has not yet been validated side by side with
this preset. Every material value remains configurable through `glass.clock.*`
in `overlay.ini`.

The moving-background check is the saver itself: the test clip is decoded and
presented while the digits sample the same frame, so a change in the picture is
inside the stroke in the same present. What was *not* done: a side-by-side
against a screen recording of the reference clock, and a run of several minutes
with mirroring started and stopped in between.
