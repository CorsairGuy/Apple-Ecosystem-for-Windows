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

#ifdef __cplusplus
extern "C" {
#endif

enum {
  OVERLAY_DESKTOP = 0,
  OVERLAY_SAVER = 1,
  OVERLAY_MIRROR = 2,
  OVERLAY_PLAYER = 3
};

/* `owner` may be NULL. A non-NULL owner is followed for position and size, so
 * the overlay tracks a fullscreen video window and its monitor. */
HWND overlay_create(HWND owner, int x, int y, int width, int height, int context);
void overlay_show(HWND hwnd, int show);
void overlay_move(HWND hwnd, int x, int y, int width, int height);
void overlay_set_context(HWND hwnd, int context);
void overlay_destroy(HWND hwnd);

#ifdef __cplusplus
}
#endif

#endif
