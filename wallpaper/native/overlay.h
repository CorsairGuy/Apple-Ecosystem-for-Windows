/* Shared, click-through visual layer: clock, date and now-playing card.
 *
 * One overlay window belongs to one output surface. The caller chooses the
 * surface context; the overlay reads its layer switches and appearance from
 * %LOCALAPPDATA%\AppleEcosystem\overlay.ini and the current track from
 * %LOCALAPPDATA%\AppleEcosystem\overlay\now-playing.ini. The wallpaper video is
 * never copied or captured: the overlay is a separate premultiplied layered
 * window on top of the surface.
 */
#ifndef APPLE_ECOSYSTEM_OVERLAY_H
#define APPLE_ECOSYSTEM_OVERLAY_H

#include <windows.h>
#define SAVER_OVERLAY_PROPERTY L"AppleEcosystem.SaverGlassOverlay"

#include "glass_gpu.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
  OVERLAY_DESKTOP = 0,
  OVERLAY_SAVER = 1,
  OVERLAY_MIRROR = 2,
  OVERLAY_PLAYER = 3,
  /* Fullscreen music player: the same window, its own layout. */
  OVERLAY_MUSIC = 4
};

/* `owner` may be NULL. A non-NULL owner is followed for position and size, so
 * the overlay tracks a fullscreen video window and its monitor. */
HWND overlay_create(HWND owner, int x, int y, int width, int height, int context);
void overlay_show(HWND hwnd, int show);
void overlay_move(HWND hwnd, int x, int y, int width, int height);
void overlay_set_context(HWND hwnd, int context);
void overlay_destroy(HWND hwnd);

/* Publish a BGRA snapshot of the top of the saver frame from its decoder.
 * Safe to call from the video thread; pixels are copied before returning. */
void overlay_publish_saver_frame(HWND saver, const void *pixels, int width,
                                 int height, int stride);

/* Whether the glass clock is on screen and can use a decoded backdrop. The
 * video thread asks before reading a frame back, so an idle saver costs
 * nothing. */
int overlay_saver_frame_wanted(HWND saver);

/* The digits of the clock as the video thread should shade them: one entry per
 * glyph, in draw order, with the glyph's coverage and signed distance. `visit`
 * runs with the overlay's own lock held, so the mask buffers cannot be freed
 * while the caller uploads them; `clip` is the clock line in surface pixels.
 * Returns the number of glyphs the visitor saw. */
int overlay_clock_gpu(HWND saver,
                      int (*visit)(void *context, const GlassGpuLayer *layers,
                                   int count, const float clip[4]),
                      void *context);

/* Tells the overlay that the digits are shaded on the GPU, so it stops
 * painting the CPU material (and its shadow) into the layered window. Called
 * by the video thread once the shader is ready, and with 0 again when that
 * path fails so the clock never disappears. */
void overlay_clock_gpu_active(HWND saver, int active);

/* Whether the shared surface should show the fullscreen music player instead
 * of the clock. Reads the now-playing state; false while a media surface
 * (mirroring or HLS) owns the presentation window. */
int overlay_wants_music(HWND overlay);

#define PRESENTATION_BEGIN (WM_APP + 0x391)
#define PRESENTATION_END   (WM_APP + 0x392)
int presentation_message(HWND saver, UINT message, HWND media);
int presentation_active(HWND saver);
void presentation_saver_state(HWND saver, int active);
void presentation_reap(HWND saver);

#ifdef __cplusplus
}
#endif

#endif
