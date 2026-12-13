# Wallpaper handoff

## Current state

The glass material is a standalone library in `glass/`: `include/glass.h`,
`src/glass.c`, a portable CPU adapter in `src/glass_cpu.c` and this
application's Windows worker-pool adapter in `src/glass_win32.c`. The core has
no GDI+, Direct3D or Windows types; it renders a shape over a frosted BGRA
backdrop with the refraction, chromatic aberration, edge ramp,
`edge_clarity`/`edge_bleed` and key/fill highlights recovered from the macOS
binaries. It is organised like the Apple material: shared components plus two
recipes, `GLASS_RECIPE_TEXT` (lengths as fractions of the stroke thickness and
the glyph height, with `GlassShape` carrying the measured metrics) and
`GLASS_RECIPE_SURFACE` (pixels at 1080p, with width/height/radius and the
`GLASS_STATE_*` interaction state). Four presets: frosted (the transparent
clock), clear (pills, panel), legacy (the old flat face) and AOD (dimmest).
`GlassRenderer` caches up to 32 shaded shapes keyed by shape, material hash,
frame version and geometry, so steady frames only draw cached images; the
clock's roll reuses the cache at a vertical offset and samples the backdrop at
that same offset. Every parameter is settable through `glass.clock.*`,
`glass.buttons.*` and `glass.panel.*` in `overlay.ini` (including `style` and
`recipe`) and readable back with `glass_material_get`.
`glass/tests/glass-test.c` checks the library, the cache and both adapters
without a window (60+ checks).

Confirmed from the research: the coverage/`fwidth` term, the refraction lens
profile, the two edge profiles, four blur alphas with four distances,
`key_fill_highlight_*`, `ring_shadow_*`, `edge_bleed_*`, `dark_specular`, and
that text and surfaces are separate configurations in one material system. Not
confirmed and therefore approximation: that `glass_foreground` is only text and
`glass_background` only surfaces, the uniform values a specific clock recipe
feeds into RenderBox/QuartzCore, and the transition curve (560 ms). The general
filter's fallback values are not the clock's parameters and are not used as
theirs.

The Windows wallpaper host builds on commit `08bc318`. A clip is kept in RAM and shared by the desktop and saver presenters. Apple CDN loads through WinHTTP with the Apple issuer check and without writing clip bytes to disk. Transfer timeout tracks recent progress; failed downloads are reported to the engine instead of opening an empty response.

The saver entry uses the already-open shared stream, skips the entry seek while the saver is being prepared, reveals the non-activating surface, then starts continuous playback. Exit retains the existing easing. A stationary cursor can generate a synthetic `WM_MOUSEMOVE` on showing a window; stale mouse messages are ignored. These changes do not prove frame-perfect playback or visually verify every transition.

The fullscreen saver window is now the single output surface. Mirroring and HLS helpers create a child window inside it and announce it with `PRESENTATION_BEGIN`/`PRESENTATION_END` (`airplay/native/presentation-client.h`); the host keeps the surface topmost, hides the clock, pauses the shared decoder on the frame already presented, and restores the previous content when the child disappears, including after a crash. A child is shown before its pipeline goes to `PLAYING`; a sink handed a hidden window may never configure its swap chain, which is one way the mirroring window stays black while its buffers decode. The host also detaches its own DirectComposition visual from the saver while a media child owns it (`video_saver_suspend`). When content ends the real last-input clock decides: still idle, the held frame returns with the clock and the decoder resumes; used in the meantime, the desktop returns and the wallpaper resumes. If the idle threshold passes mid-playback, the saver is deferred instead of covering the content.

The music player is a mode of the same surface: `wallpaper/native/overlay.c` draws a full-screen now-playing layout (artwork, album, title, artist, times, scrubber, prev/play-pause/next) and takes the pointer only in that mode. Its clicks are written to `overlay\music-command.ini` and forwarded by the tray application through the receiver's `Remote` to the sender. Mirroring or HLS always wins over the player, which returns when they end. See `docs/overlay/README.md`.

The digits are this repository's own rounded vector paths, not an Apple font. The body and edge sample the saver frame: `video.c` keeps a GPU mip level of the presented decoder texture and reads that small copy back at most every 120 ms while the clock, the player or the panel needs it, and `overlay_publish_saver_frame` hands it to the material. This is the saver picture, not a screen capture, and it is skipped when nothing is visible; the old full readback remains as a fallback. The colon is a two-ellipse silhouette shaded by the text recipe, not a control. The digit shadow is drawn outside the glyph (multiplied by `1 - coverage`), otherwise a dark blur shows through the transparent face and the digits read grey. The transition is a per-character vertical roll clipped to the time line; only the moving digits are re-shaded. The macOS duration and exact curves were not established; the default 560 ms is a tunable approximation, not a confirmed Apple value. Do not claim exact visual matching, and no per-frame cost has been measured.

The current visual reference is the Apple HomeView picture of `10:09` over a sunlit portrait: the inside of a stroke is a blurred, desaturated, slightly lightened copy of the picture, the boundary is a soft light edge, and there is no shadow, no drawn contour and no lens displacement (`docs/overlay/README.md`, "The HomeView photo clock" — the frosted text recipe is fitted to that picture by measurement, not recovered from a binary). `docs/overlay/clock-comparison.png` shows two bright, filled macOS clocks and is **not** the reference; `docs/overlay/clock-material-light.png` and `clock-material-dark.png` are the current renders, produced offscreen by `wallpaper/native/tests/glass-preview.c` (which compiles `overlay.c` and paints one frame; `PREVIEW_TIME=hh:mm` pins the time, `GLASS_PREVIEW_NO_CLOCK=1` renders the same frame without the clock so the two can be diffed, `GLASS_PREVIEW_TRACE=1` prints glyph placement). Multi-monitor/DPI and clock formatting still need a live check. The clock is absent from the paused desktop and the overlay never takes focus.

## Mirroring state

`airplay/native/video-viewer.c` logs each stage with its own `stage=` token:
`config` (arrival, number, size, reopen or reconfigure), `config declared=WxH`
(the size inside the SPS the sender wrote), `nal` (slices, IDR, SPS, PPS, SEI,
AUD of the unit, plus a warning when slices arrive before any IDR), `caps` (the
decoder's real output: size, format, PAR, colorimetry), `content` (first
non-black frame, or the explicit verdict that every decoded frame is black),
`pts` (a backwards step or a jump), `surface` (host acknowledgement, child
class/parent/rect/visibility, five-second replay) and `visible` (rendered into a
visible window inside a visible surface with a non-black decode). The last one is
worded as evidence, not as a screenshot.

`d3d11videosink` only emits `present` when `emit-present=true` is set (default
false), so an earlier note that read `present=0` as "the signal never fires" was
wrong: the property was missing. With it set, present is a real stage after the
buffer.

Fixes: pause/play/step moved to a pace thread in `video.c` (the old log's
expired three-second `SendMessageTimeout` is a blocked window thread, which is
what a "frozen" window looks like); `presentation_send` is bounded (400 ms from
a window thread, 1000 ms when releasing) and retried from the window timer
instead of waiting on another process; the viewer shows its child before
`PLAYING`, so the sink is never handed a hidden window; the host detaches its
DirectComposition visual from the saver while a media child owns it
(`video_saver_suspend`); a same-codec parameter-set packet now resets the PTS
anchor, the caps comparison and the black watchdog; and a backwards time step
larger than 300 ms rebases the timeline instead of ending the session. The last
one mattered most: the old code ended the viewer on **any** decrease, and the
macOS sender has a dedicated bitstream-restart command that resets its time.

Verified on this machine with a synthetic MRV1 session carrying a real H.264
stream: `stage=config declared=1280x720`, `stage=caps` 1280x720 RGB,
`stage=content` non-black, `sink presented its first frame 42 ms after its first
buffer`, `stage=visible`, a screen capture showing the SMPTE bars full screen,
and `stage=pts sender time jumped -999 ms, rebasing` followed by `lead_min_ms=47
late=0` where the same input previously left 74 late frames. No keys, secrets or
pairing material are logged; the brightness probe stores one aggregate number.

## Saver freeze and the glass readback

`wallpaper/native/video.c` used to call `GenerateMips`, `CopySubresourceRegion`
and `Map` (without `D3D11_MAP_FLAG_DO_NOT_WAIT`) **inside** the appsink callback
while holding the GStreamer device lock. That blocks the streaming thread on the
GPU, and because the same lock is taken by the pipeline's state changes, it can
hold the host thread too. The evidence in `host.log` is a pipeline that reads
`state=4` while `pos`, `frames`, `presented` and `saver` stop moving, and a
`STATE saved position_ms` that then jumps past the frozen position: media kept
being consumed while nothing reached the screen.

The readback now runs on its own worker. The callback only does one ordered GPU
copy into the glass texture and signals the worker; the mip build, the small
copy and the `Map` with `DO_NOT_WAIT` happen there, outside the lock. The copy
is repeated when a run is already in flight, so the material always ends on the
newest frame. `video_stats` reports `glass=path/readbacks/coalesced/map_stalls`,
and the cadence dropped from 120 ms to 40 ms because the read no longer sits on
the streaming thread.

The same line now carries `drop=memory/presenter/texture`: the three silent
early returns in `present_sample`. A sample that is not Direct3D11 memory, a
swap chain that cannot be created, and a memory without a texture all used to
return without a word, which on screen is the last picture with the pipeline
playing — exactly the frozen-saver symptom. A future log now names which one it
is.

`end_stepping` sends a step of **zero** frames, the documented way to finish a
step sequence ("a 0 amount immediately completes and can be used to cancel the
current step and resume normal non-stepping behaviour") instead of one final
frame, which can leave the sink waiting for a step that never comes.

Measured on this machine, real desktop saver, one monitor, current build:
60 seconds of playback with the clock on screen showed `state=4`, `pos`
advancing every five seconds (15.1 s to 60.6 s), `frames`/`presented`/`saver`
growing ~150 per five seconds, `glass=1/896/0/0` (≈15 readbacks a second, no
stalls) and `drop=0/0/0`. Two screen captures three seconds apart show a
changed picture **and** digit interiors carrying that new picture, so the
material is on the current frame. The full sequence "slow motion → step →
leave → re-enter → play" and a pause/resume after mirroring were **not** driven:
the saver's input path needs real input, which this session does not simulate.

### The event channel

The receiver core (`CorsairGuy/AirPlay` rev `7b55b2f`) opens the event channel in
`services/media/src/rx.rs::start_events`, and that function returns `None` when
there is no HAP pairing secret — the first `SETUP` reply then carries
`eventPort=0`. The channel itself is sealed with the pairing key
(`ControlKeys::accessory_events`), so a legacy AES session (`aes_key` set,
`shared` empty) has no event channel at all. That is a conclusion from the code
path, not from a recorded reply of the observed session.

To settle it from the next attempt instead of by inference, the checkout now
logs (INFO; no keys, pairings or session identifiers): `SETUP: ответ` with
`event_port`, `timing`, `hap_shared`, `legacy_shared` and the stream count;
`канал событий: общего секрета нет, eventPort=0` when the channel is refused;
`HAP: общий секрет установлен` the moment `self.shared` is set; and
event-channel connect, close and command lines with
`protection=hap-control-sealed`. **These edits live in
`~/.cargo/git/checkouts/airplay-05932e739b91c775/7b55b2f`, not in this
repository** — they survive until the checkout is removed or the revision
changes, and have to be re-applied or moved into a fork before anything relies
on them.

Cargo fingerprints a git dependency by its revision, not by the files in the
checkout, so a patched checkout is **not** rebuilt by `cargo build`. Remove the
crate's artifacts first (`cargo clean -p media`, or delete `libmedia-*` and
`target/<profile>/.fingerprint/media-*`); the release build the installer uses
keeps its own target directory beside the checkout.

What is still unknown, and is not assumed anywhere in the code: whether the
sender needs the event channel for the mirroring handshake to finish (the
loading indicator on the Mac), what `_ScreenStart` / `_ScreenStartPresentation`
and `forceKeyFrame` carry and when, and whether `POST /feedback` (which answers
an empty `200` here) is what the sender waits for. Black **decoded** frames while
frames still arrive point at the decode or colour path rather than at the event
channel, and every recorded black session predates the current build.

## Verification

Windows GNU build uses MSYS2 UCRT64 GStreamer, pkg-config, and libclang (`LIBCLANG_PATH=C:/msys64/ucrt64/bin`). `cargo build` and `cargo test -p wallpaper` passed. Two harnesses drive the real surface: `cargo run -p wallpaper --bin surface -- <clip> [stays]` (foreign child window, clock, music mode, both idle branches) and `cargo run -p wallpaper --bin content -- <clip>` (real GStreamer session in `dexp-gst-player.exe` parented to the saver, held frame before the first picture, desktop back after close). `wallpaper/native/tests/presentation-test.c` covers the state transitions including the silent-disappearance path. These used a local MP4, one monitor. After the material rewrite `glass/tests/glass-test.c` passes again (60+ checks, no failure), `airplay/native/build.sh` and `cargo build -p wallpaper --bins` build clean, and the clock was rendered on a light and a dark picture with a pixel diff confirming all five glyphs of `10:09` are placed on the expected advances. A moving background was not exercised and no per-frame cost was measured.

Outstanding: AirPlay mirroring from a real MacBook/iPhone, Apple's HLS streams, a second monitor, mixed DPI, an auto-hiding taskbar, the music screen with a real sender, and audible output. Slow motion with low-frame-rate sources can look stepped; frame interpolation has not been implemented. Do not make claims about 240 FPS, HDR, or multi-monitor without testing.

Mirroring, macOS specifically: no session has been recorded since the current
build was installed (2026-12-05 04:08 UTC), so no cause for the MacBook black
screen is confirmed. Every black session in the logs is older, and in those the
*decode* was black (1920×1080 buffers, `brightness_mean=0`, frames still
arriving), which rules the sink and the window out for those sessions and points
upstream. The AVCC→Annex B conversion never failed in any logged session
(`mirroring frame lengths invalid` is absent), so NAL framing was not it either.
Unconfirmed and deliberately not implemented: HDR, UDP video transport, second /
virtual display modes, and a keyframe request. The sender framework contains
symbols for all of them, but presence is not use, and the restart command has no
recovered contract. The capability mask, crypto and session timings were not
touched. The next macOS session's log should be read top to bottom by `stage=`
and it will name the failing one.

## 2026-12-05, second pass: the material in the frame, and the core in the repo

### What changed

- **The digits are shaded into the presented frame.** `present_saver()` copies
  the decoded picture into the saver's back buffer and `glass_gpu_draw()` shades
  the clock into that buffer before `Present`, with the backdrop being a GPU copy
  of the same buffer. The CPU readback no longer feeds the clock: while the GPU
  path is up `glass_readbacks=0` in every sample. The readback survives only for
  the now-playing card, and its worker no longer holds the device lock while it
  waits for a map. Details and measurements: `docs/overlay/README.md`, "The
  material in the presented frame".
- **The overlay stopped repainting for nothing.** `paint()` built three
  full-frame frost pyramids and presented the whole layered window every 350 ms
  even when the digits were on the GPU and no card was shown. Each recipe is now
  built only for a consumer that exists, `tick()` skips the repaint when
  `paint_key()` cannot have changed, and an empty layer is not presented twice.
  This was the periodic work in front of the video; it is gone, not moved.
- **The material itself** was retuned against the reference: less white, less
  lift, more saturation kept, a shallow lens just inside the stroke boundary and
  a thin light edge with a neutral component. `docs/overlay/clock-material-*.png`
  are now crops of real GPU-presented saver frames.
- **The AirPlay core lives in the repository**: `vendor/airplay-core` at
  `7b55b2f`, with `README-VENDOR.md`. Its member manifests had their
  `workspace = true` inheritance written out and the nested workspace manifest
  removed, because a path dependency cannot inherit from a workspace that is not
  the one being built. The event-channel diagnostics and the read side of the
  channel are in that copy, so they no longer exist only in a cargo checkout.
- **The event channel is read as a stream**: undecrypted tail kept, sealed frames
  opened, RTSP messages split, replies matched to commands by CSeq, and an
  incoming request answered with `501` carrying the same CSeq - not a fabricated
  `200`. `vendor/airplay-core/services/media/tests/event_channel.rs` proves the
  framing, the decryption, the message split and the CSeq echo with the keys
  mirrored the way the two ends use them.
- **Mirroring diagnostics**: the stream SETUP now logs what the sender declares
  per stream (type, connection id, declared ports, latency, whether it carries
  key material - never the bytes), `RECORD` logs whether a video stream and the
  event channel exist at that moment, and the end of the video stream logs
  frames, bytes, idle time and the reason (sender closed / silence / transport
  error / oversized packet) instead of only a frame count.

### What the last real Mac session actually shows

From `logs/airplay.log` and `logs/mirror-viewer.log`, session of 2026-12-05
05:09:44Z (legacy, `hap_shared=false legacy_shared=false`, `eventPort=0`,
video `aes-128-ctr`, 1920x1080 H.264 High, parameter sets not repeated):

- the SETUP reply carried `event_port=0` because no HAP pairing secret existed on
  that session; the channel is sealed with the pairing key, so there was no event
  channel to open. The viewer log confirms the consequence rather than a guess:
  no event-channel lines at all.
- frames arrived and decoded: `viewer frames=522 ... elapsed_ms=84346`, i.e.
  about 6 frames per second, with `dropped=0`, `late=0` and a steady
  `lead 268-395 ms`. The low rate is the sender's own - a static black picture is
  sent rarely - not the receiver falling behind.
- **the decoded pictures were black for 13.5 s** (`stage=content first non-black
  decoded frame after 13507 ms`, `mean=177`), then the picture came back and the
  stream ran to 84 s. `brightness_mean=0` over 1920x1080 decoded buffers is
  upstream of the sink, so the window, the surface and the swap chain were not
  what made it black.
- the stream then ended from the sender's side. With the previous build the log
  line cannot say whether the sender closed the connection, went silent or the
  30 s read timeout fired; the new line can.
- the lid closing is **not** in the log. No event marks it, so the causal order
  "lid closed -> desktop for a second -> black with a cursor" is the user's
  observation, not something the files establish.

The protocol question "does the sender expect a video control channel" is
answered by this repository's own sender: `services/media/src/tx/mirror.rs` sends
`SETUP` with `streams: [{type: 110, streamConnectionID, latencyMs,
timestampInfo}]`, takes `dataPort` from the reply and connects TCP there. There is
no video control port in that flow, so the missing control channel is not the
cause of anything here.

### Not established

Whether macOS tears a mirroring session down because its time sync or its event
channel is absent, and whether the black second after the lid closes is a display
or capture reconfiguration - both need the next session's log with the new lines.
No macOS session has been run against the build with the GPU material, so
mirroring regressions from this pass are untested; the code paths it touches are
the same `present_saver()` the desktop uses.

## 2026-12-05, third pass: the bevel, the pill, and what the clock costs

The behavioural reference for this pass is the Liquid Glass clip
(`C:\Users\admin\Documents\Bandicam\bandicam 2026-12-05 11-22-44-990.mp4`,
15 s, 928×520, 60 fps): the boundary of a piece of glass is a bevel that bends
the scene and carries a bright line; the HomeView picture stays the appearance
reference for the digits (transparent body, thin light edge). The clip was
unpacked to /tmp/eco-ref (gst-launch pngenc) and read frame by frame.

`GLASS_STYLE_FROSTED` was refitted, not replaced: the face is still the matte,
blurred, lightened copy of the picture, but the outer 18 % of a stroke is now a
bevel — sharp displaced backdrop (`edge_clarity` 0.80, `inner_refraction_amount`
7, `inner_refraction_height` 44, `refraction_offset` −0.05 stroke,
aberration 0.6/22/−1.5), a wider soft key band (`key_height` 8,
`key_spread` 0.45), an 18 % edge bleed and a faint 1 px `dark_specular` (0.14).
`GLASS_STYLE_CLEAR` (pills, panel) got a real bevel too: `edge_start` −5 → −12 px
and lens 14/60. After checking it on a real music screen, where the picture is
left at about 15 %, the rim was made a narrow 3 px key arc (`key_height` 3,
`key_highlight` 1.0) with a 0.62 `dark_specular` opposite, `edge_light` 0.70,
`edge_bleed` 0.12 over 7 px and a lighter shadow band (`shadow_opacity` 0.16).
The arithmetic in the shader is untouched; only the preset values changed, in
both the CPU and the GPU path, because both read the same `GlassMaterial`.

Fitted, not recovered: the bevel width, the amounts and the light-gathering
values are chosen by comparison. What is recovered is the lens profile, the edge
ramp and the key/fill/bleed/dark-specular terms (see `glass.h` and
`docs/overlay/README.md`).

Checks: `glass/tests/glass-test.c` 0 failures; clock rendered offscreen over a
blue photo, a dark picture and the checker (`wallpaper/native/tests/glass-preview.c`,
with a new `GLASS_PREVIEW_SET` sweep env), pill rendered over a hard checker
(`work`-free throwaway in /tmp, not committed), and the GPU path rendered through
`glass-gpu-test.c` (new `GLASS_GPU_SET` sweep env) with the lens disabled for a
before/after crop. `docs/overlay/clock-material-light.png` and `player-glass.png`
are now crops of real `surface … hold` / `surface … music` captures;
`clock-material-dark.png` is the offscreen render over a dark picture.

Frame pacing, `surface <clip> hold` on a 1920-wide 48 fps clip, 2560×1440 saver,
window 10–54 s (2074 frames):

| | clock + date | off |
| --- | --- | --- |
| gap mean / max | 20.84 / 95.85 ms | 20.85 / 40.38 ms |
| gaps over | 18 | 1 |
| desktop present mean / max | 0.97 / 15.8 ms | 0.26 / 1.9 ms |
| saver present mean / max | 4.59 / 24.3 ms | 3.33 / 4.7 ms |

A third run with `on_saver=0` (clock kept off the saver surface) measured
2 overruns and 0.27 / 3.33 ms: the desktop overlay costs nothing while the saver
is up, so the cost is in the saver's GPU clock path. The material reports
12.9 ms in total for 2570 draws (~5 µs each), so the hitches are around the
draw: `glass_gpu_draw` copies the whole target into the scene texture and calls
`GenerateMips` once per presented frame before the digits. Moving that copy and
the per-frame mask upload off the present path (region copy, kept mip chain, or
a separate clock pass) is the next experiment; nothing of it is implemented and
no speed-up is claimed.

Not done here: a macOS mirroring session (the RTSP logging from the second pass
is in the tree and still needs the next session), and the commit — the working
tree keeps `vendor/airplay-core`, `glass/`, the tests, the images and the
`overlay.c`/`video.c`/`devices.rs` changes uncommitted, as the user asked.

### The scene copy is now the digit region

`glass_gpu_draw` copied the whole 2560×1440 target into its scene texture and
ran `GenerateMips` on it once per presented frame, before the digits. It now
copies only the union of the layer rectangles plus a 64 px margin (the lens
displacement, aberration, bleed and frost distances sample inside that), as a
`CopySubresourceRegion` box, and builds the mip chain of that region — roughly a
fifth of the frame. `Uniforms.scene` (`sceneRect` in the shader) holds the region
origin and 1/size; the vertex stage still works in surface pixels, so every
sample is mapped with `(p - sceneRect.xy) * sceneRect.zw` and the material's
lengths are unchanged. The clock was re-captured from a real saver frame after
the change and looks the same.

Measured with `surface <clip> hold`, 1920-wide 48 fps clip, 2560×1440 saver,
window `pos=` 15–48 s. The debug line now ends with `gwin=<max>/<over>`, the
frame-gap maximum and overruns of the last 300-frame window: the cumulative
`sync=…/max` keeps the session's first-frame stall and hid this.

| | whole frame | digit region | no clock |
| --- | --- | --- | --- |
| gap mean | 20.86 ms | 20.85 ms | 20.85 ms |
| gap max in window | 46.5 ms | 35.8–37.1 ms | 37.3 ms |
| gaps over in window | 2 (8 and 18 in other runs) | 0 (2–3 in two runs) | 0 |
| desktop present max | 6.2 ms (up to 17.4) | 3.7–7.3 ms | 2.9 ms |
| saver present max | 13.5 ms (up to 24.3) | 4.7–8.9 ms | 9.1 ms |

The material still reports ≈5 µs per draw, so the difference is the copy and the
mip chain, as expected. Not fixed, and reproducible on both paths: with the
clock on, the first saver prepare sometimes stalls 4–15 s (first-frame gap,
excluded from the window) — first-time GPU material setup, next on the list with
the per-frame mask upload.

### The pills were checked on a real player screen

`synthetic checker` is not what the pills sit on. `surface <clip> music` draws
the picture at 0.72 and adds a 78-83 % black veil, and the glass samples 0.20 of
the frame, so the backdrop under a pill is about 15 % of the picture (the
2560×1440 capture measured a mean of 35/255 behind the panel). With the first CLEAR values the
bend could not read there at all: the rim was a wide soft glow with no line.
CLEAR now carries the bevel by its shading — a 3 px key arc at 1.0, a 0.62 dark
arc opposite, a narrower bleed (0.12/7), `edge_light` 0.70 and a lighter shadow
band (0.16/10) — and `docs/overlay/player-glass.png` is the same music run
recaptured from `saver.bmp` (crop 124,560 1700×600). The bright checker and the
GPU test were re-checked so the thinner arc does not become a drawn hairline.
The panel keeps the same preset; on the dimmed screen its glass is a soft dark
card with a top rim, which is what the screen shows.
