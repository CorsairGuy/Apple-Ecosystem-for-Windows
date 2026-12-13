/* Client side of the wallpaper host's fullscreen presentation surface. */
#ifndef PRESENTATION_CLIENT_H
#define PRESENTATION_CLIENT_H
#include <windows.h>
#include "overlay.h"

static HWND presentation_find_host(void) {
  POINT cursor = {0, 0};
  GetCursorPos(&cursor);
  HMONITOR wanted = MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY);
  HWND candidate = NULL, fallback = NULL;
  while ((candidate = FindWindowExW(NULL, candidate, L"WallpaperSurface",
                                     L"Saver surface")) != NULL) {
    if (!GetPropW(candidate, SAVER_OVERLAY_PROPERTY)) continue;
    if (!fallback) fallback = candidate;
    if (MonitorFromWindow(candidate, MONITOR_DEFAULTTONEAREST) == wanted)
      return candidate;
  }
  return fallback;
}

/* Sends the presentation message and waits at most `timeout_ms`.
 *
 * The caller may be the mirroring window's own thread. A three-second wait on
 * another process that is not pumping its messages is exactly the state a user
 * reads as a frozen window (the cursor stops changing, the window stops
 * redrawing), so the wait is bounded here and the caller retries. */
static int presentation_send(HWND host, UINT message, HWND child, int timeout_ms) {
  DWORD_PTR result = 0;
  if (timeout_ms <= 0) timeout_ms = 3000;
  return host && SendMessageTimeoutW(host, message, (WPARAM)child, 0,
      SMTO_ABORTIFHUNG, (UINT)timeout_ms, &result) && result != 0;
}
#endif
