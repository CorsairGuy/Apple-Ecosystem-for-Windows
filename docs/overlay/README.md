# Shared visual overlay

`wallpaper/native/overlay.c` is the single composition layer for:

- the wallpaper saver;
- AirPlay mirroring (`airplay/native/video-viewer.c`);
- HLS playback (`airplay/player/dexp-gst-player.c`).

Each call creates one owned, click-through, non-activating layered window. The
overlay does not own a decoder and never reads or copies the wallpaper/video
frame. The wallpaper host still feeds one decoded stream to the desktop and
saver surfaces; the overlay is a separate top window over them.

## Layers and order

From back to front: wallpaper/video surface, translucent now-playing card,
date, large time. The card is at the lower left on the saver and at the upper
left on mirroring/player surfaces so playback controls stay unobstructed.

The switches in **Настройки → Экран** are written to `overlay.ini`:

```ini
clock=1
date=1
music=1
progress=1
on_saver=1
on_mirroring=1
on_player=1
hour24=-1
locale=
timezone_minutes=auto
transition_ms=560
opacity=245
```

`hour24` is `-1` for the locale default, `0` for 12-hour, `1` for 24-hour.
`timezone_minutes` is a fixed offset east of UTC; `auto` uses the system zone.
The file is read beside `wallpaper.ini`, with a fallback to
`%LOCALAPPDATA%\AppleEcosystem\overlay.ini`.

## Now playing

The AirPlay receiver's `Events` implementation writes
`%LOCALAPPDATA%\AppleEcosystem\overlay\now-playing.ini` and caches artwork as
`cover.jpg` or `cover.png` beside it. It contains only sender metadata and the
playback state; no screen pixels, keys or pairing data are written. Any overlay
process polls that file, so the saver, viewer and player show the same card
without a second decoder or a window-to-window link.

## Clock drawing

The digits are this repository's own rounded GDI+ paths. Auxiliary text uses
the installed Segoe UI family. No Apple font file or outline is shipped.
Each changed character rolls vertically inside a clipped time line with a
short three-sample motion exposure. The default 560 ms is adjustable; it is an
approximation, not a confirmed Apple duration.

An optional licensed font can be loaded privately (never installed in the
system) from `clock-font.ttf` or `clock-font.otf` beside `overlay.ini`, or from
the path in `APPLE_OVERLAY_FONT`. It is used for the date and metadata only;
the large digits remain the built-in paths so the clock does not depend on a
redistributed font.

## Player transport

The HLS player (`airplay/player/dexp-gst-player.c`) uses the same glass
language for a full-width transport overlay. It follows the tvOS 26 player:
a transparent-to-black gradient across the bottom of the picture, the title at
the leading edge, the timeline across the width, and small glass pills below
it. When the overlay opens, it captures the bottom strip while the overlay is
still hidden and blurs that capture with GDI+. Each pill clips itself to that
capture and adds the white-to-`C5D3E2` sheen used by the clock digits, so the
video is visible through the glass instead of sitting under an opaque strip.

The overlay is a per-pixel-alpha layered window. Areas outside the pills and
timeline are click-through, so clicking the video still toggles playback. The
pills contain play/pause and 10-second skip actions; elapsed and remaining time
sit under the scrubber; volume and close sit at the trailing edge. The overlay
hides after four idle seconds and does not take keyboard focus.

![Player glass transport](player-glass.png)

The screenshot is a render of the same C drawing code over a synthetic video
frame. The title is the generic `AirPlay` label because the HLS helper is not
given a display title. The live capture path, a real video under the overlay,
and multi-monitor DPI still need a physical run.

## Preview assets

- `clock-comparison.png` — the supplied reference (left) and a render of the
  own digits on a neutral background (right).
- `clock-roll.gif` and `clock-roll-sheet.png` — a 560 ms character roll.
- `layers.png` — clock plus the now-playing card at 1280×800.
- `player-glass.png` — the transport panel over a synthetic video frame.

These were rendered from the same drawing code on a DIB, then composited by
ImageMagick. They verify glyph/layout output; they are not a screenshot of a
live layered window on a physical monitor.

## Verification status

- `cargo test -p apple-airplay --lib`: 4 passed, including now-playing file
  output and overlay-directory resolution.
- `cargo test -p apple-ecosystem`: 7 passed, including overlay settings
  persistence.
- `cargo build -p apple-ecosystem` (Windows GNU) passed.
- `airplay/native/build.sh` rebuilt `video-viewer.exe`, `dexp-gst-player.exe`
  and `photo-viewer.exe` with the overlay and GDI+.
- `overlay.c` was compiled with GCC and rendered to DIB for the assets above.
- A 700 ms offscreen layered-window harness reported `visible=1` and an
  unchanged foreground window while the overlay was shown.
- `apple-ecosystem --airplay-self-test` reported `AIRPLAY SELF-TEST ok`.

Not verified in this run: a live layered window on real monitors, mixed DPI,
resolution changes, focus retention, actual saver/video synchronization,
AirPlay from a real iPhone/Mac, sound, and A/V synchronization. The Mac
black-frame cause is not declared confirmed; the core now logs the declared NAL
length so the next Mac session can distinguish framing from key failure.
