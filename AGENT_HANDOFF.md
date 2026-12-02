# Wallpaper handoff

## Current state

The Windows wallpaper host builds on commit `08bc318`. A clip is kept in RAM and shared by the desktop and saver presenters. Apple CDN loads through WinHTTP with the Apple issuer check and without writing clip bytes to disk. Transfer timeout tracks recent progress; failed downloads are reported to the engine instead of opening an empty response.

The saver entry uses the already-open shared stream, skips the entry seek while the saver is being prepared, reveals the non-activating surface, then starts continuous playback. Exit retains the existing easing. A stationary cursor can generate a synthetic `WM_MOUSEMOVE` on showing a window; stale mouse messages are ignored. These changes do not prove frame-perfect playback or visually verify every transition.

The saver has a prototype date/time overlay in `wallpaper/native/clock.c`, shown only with the saver. It is an owned, click-through, non-activating layered window. Digits currently crossfade, not a confirmed reproduction of Apple's animation. `wallpaper/assets/Inter.ttf` is embedded in the binary and registered privately in memory with `AddFontMemResourceEx`; it is not installed system-wide. Its OFL license is in `wallpaper/assets/Inter-OFL.txt`. Inter is an approximation, not Apple's SF font. Apple restricts distributing SF fonts; do not claim a pixel-identical result.

The user's visual reference has a centered date above large time near the top of the screen, with a bright translucent appearance. The attached screenshot was supplied in chat; it is not included in this repository. Compare the appearance and digit transition with an actual reference, verify multi-monitor/DPI and clock formatting, and make any necessary corrections. Do not claim exact visual matching until checked. Ensure the clock is absent from the paused desktop and never takes focus.

## Verification

Windows GNU build uses MSYS2 UCRT64 GStreamer, pkg-config, and libclang. `cargo test -p wallpaper --lib --offline` passed. The `cycle` harness ran three cycles without an activation change and checks that playback advances. The harness defaults to ignoring real input; `APPLE_CYCLE_REAL_INPUT=1` enables it and may fail if the user moves the mouse during a test. Local video and loopback tests do not establish that Apple CDN or GPU transitions work on all machines.

Outstanding: verify actual Apple CDN playback and first frame, clock appearance and minute-roll animation visually; check real mouse/keyboard exit and repeat entry; ensure that stopping a 30 FPS clip does not stall the next playback. Slow motion with low-frame-rate sources can look stepped; frame interpolation has not been implemented. Do not make claims about 240 FPS, HDR, or multi-monitor without testing.
