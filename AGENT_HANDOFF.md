# Wallpaper handoff

## Current state

The Windows wallpaper host builds on commit `08bc318`. A clip is kept in RAM and shared by the desktop and saver presenters. Apple CDN loads through WinHTTP with the Apple issuer check and without writing clip bytes to disk. Transfer timeout tracks recent progress; failed downloads are reported to the engine instead of opening an empty response.

The saver entry uses the already-open shared stream, skips the entry seek while the saver is being prepared, reveals the non-activating surface, then starts continuous playback. Exit retains the existing easing. A stationary cursor can generate a synthetic `WM_MOUSEMOVE` on showing a window; stale mouse messages are ignored. These changes do not prove frame-perfect playback or visually verify every transition.

The shared overlay is `wallpaper/native/overlay.c`: one owned, click-through, non-activating layered window per surface, used by the saver, the AirPlay viewer and the HLS player. See `docs/overlay/README.md` for the layer switches, now-playing file and preview assets. It draws the date, the large time and an optional now-playing card. Layers are independent (`clock`, `date`, `music`, `progress`) and selectable per surface in Settings > Экран; the switches are written to `overlay.ini`. The AirPlay receiver publishes track metadata and artwork to `overlay/now-playing.ini`; the overlay never captures wallpaper or video pixels. The HLS player's full-width transport overlay is a separate layered glass surface: it captures and blurs the bottom strip only when it appears, then draws the same white-to-`C5D3E2` glass sheen as the clock on its timeline and pills. See the player transport section in `docs/overlay/README.md`.

The digits are this repository's own rounded vector paths, not an Apple font. The transition is a per-character vertical roll with a short motion-blur exposure, clipped to the time line. The iOS 27 `ClockPoster` components found in the extracted materials show a rolling/time-transition design, but the macOS duration and exact curves were not established; the default 560 ms is a tunable approximation, not a confirmed Apple value. Verify the appearance against the supplied reference; do not claim exact visual matching.

The user's visual reference has a centered date above large time near the top of the screen, with a bright translucent appearance. It is reproduced on the left of `docs/overlay/clock-comparison.png`; the right side is this repository's own render. Multi-monitor/DPI and clock formatting still need a live check. The clock is absent from the paused desktop and the overlay never takes focus.

## Verification

Windows GNU build uses MSYS2 UCRT64 GStreamer, pkg-config, and libclang. `cargo test -p wallpaper --lib --offline` passed. The `cycle` harness ran three cycles without an activation change and checks that playback advances. The harness defaults to ignoring real input; `APPLE_CYCLE_REAL_INPUT=1` enables it and may fail if the user moves the mouse during a test. Local video and loopback tests do not establish that Apple CDN or GPU transitions work on all machines.

Outstanding: verify actual Apple CDN playback and first frame, clock appearance and minute-roll animation visually; check real mouse/keyboard exit and repeat entry; ensure that stopping a 30 FPS clip does not stall the next playback. Slow motion with low-frame-rate sources can look stepped; frame interpolation has not been implemented. Do not make claims about 240 FPS, HDR, or multi-monitor without testing.
