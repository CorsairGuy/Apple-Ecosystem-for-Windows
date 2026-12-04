/*
 * dexp-gst-player: the receiver's HLS video window.
 *
 * gst-play cannot be driven over a pipe: its keyboard handling is disabled
 * when stdin is not a terminal, so AirPlay pause and scrub had no way in.
 * This player keeps the GStreamer pipeline (playbin3 with hlsdemux2 and the
 * hardware decoder), renders into its own borderless fullscreen window and
 * adds the control channel the receiver needs:
 *
 *   stdin :  pause | resume | seek <seconds> | volume <0..1> | stop
 *   stdout:  READY
 *            STREAMS audio=<n> video=<m>   when the stream collection changes
 *            DURATION <ms>                 when it is first known or changes
 *            POSITION <ms>                 every 200 ms
 *            EOS
 *            ERROR <message>
 *
 * Usage: dexp-gst-player <url> [--start=<seconds>] [--audio-device=<id>]
 *        dexp-gst-player <url> --check      decode without a window (CI)
 *        dexp-gst-player --notice=drm       show a card instead of video
 *
 * The window is Apple TV style: no title bar, no taskbar button, pure black,
 * video letterboxed and the cursor hidden until the glass transport overlay
 * appears.
 * A separate console is still created by the receiver (the Direct3D sink
 * needs a normal startup state); it is hidden as soon as the process starts.
 *
 * Controls: moving the mouse or pressing a key shows the full-width glass
 * overlay with a timeline, play/pause and 10-second pills, volume and close.
 *
 *   mouse : click the video      play/pause
 *           click/drag progress  seek
 *           click/drag volume    volume
 *           click close          exit
 *   keys  : Space play/pause, Left/Right -/+10 s, Up/Down volume,
 *           M mute, Esc close
 */

#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0601
#include <windows.h>
#include <windowsx.h>

#include <gst/gst.h>
#include <gst/video/videooverlay.h>

#include <objidl.h>
#include <gdiplus.h>
#include "overlay.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

typedef struct {
  GstElement *pipeline;
  GstElement *video_sink;
  GstVideoOverlay *overlay;
  GMainLoop *loop;
  HWND window;
  HWND visual_overlay;
  HFONT title_font;
  HFONT body_font;
  HFONT hint_font;
  gdouble start;
  gint64 duration;
  gboolean ended;
  gboolean check;
  gboolean notice;
  gboolean prerolled;
  /* A sender scrub can arrive before the HLS pipeline prerolled; it is
   * applied on ASYNC_DONE instead of failing. */
  gboolean has_pending_seek;
  gdouble pending_seek;
  gboolean started;
  gboolean wait;
  gint retries;
  gint focus_tries;
  gint audio_streams;
  gint video_streams;
  gboolean layout_dirty;
  /* Transport overlay: its own window over the bottom of the video, shown on
   * mouse/keyboard movement and hidden again after a few idle seconds. */
  HWND controls;
  gboolean bar_visible;
  /* The control panel is a per-pixel-alpha layered surface: the video behind
   * it is captured once when the panel appears, blurred, and used as the
   * glass backdrop. The panel itself then uses the same gradient as the
   * clock digits instead of an opaque strip. */
  HDC control_dc;
  HBITMAP control_dib;
  void *control_bits;
  gint control_w;
  gint control_h;
  GpBitmap *backdrop;
  gboolean gdiplus_ready;
  ULONG_PTR gdiplus_token;
  gboolean paused;
  gboolean muted;
  gdouble volume;
  gint dragging; /* 0 none, 1 seek, 2 volume */
  gint64 hide_at;
  /* Last pointer position and last painted position: Windows sends
   * WM_MOUSEMOVE when the bar disappears under a still pointer, and treating
   * that as activity kept re-showing the bar. */
  POINT cursor;
  gboolean has_cursor;
  gint64 painted_position;
  RECT play_rect;
  RECT back_rect;
  RECT forward_rect;
  RECT progress_rect;
  RECT time_rect;
  RECT volume_rect;
  RECT volume_mute_rect;
  RECT close_rect;
} App;

static App *g_app = NULL;

static void show_bar(App *app);
static void hide_bar(App *app);
static void toggle_pause(App *app);
static void seek_relative(App *app, gdouble delta);
static void change_volume(App *app, gdouble delta);
static void toggle_mute(App *app);
static void place_bar(App *app);

/* Startup timing, so "instant" can be measured instead of assumed. */
static gint64 g_t0 = 0;

static void mark(const char *what) {
  fprintf(stderr, "TIMING %-10s %4ld ms\n", what,
          (long)((g_get_monotonic_time() - g_t0) / 1000));
}

/* ---------------------------------------------------------------- window -- */

static gboolean pump_messages(gpointer data);

/* The receiver runs as a background tray app, so the player it starts never
 * owns the foreground: Windows' foreground lock drops a plain
 * SetForegroundWindow and the window ends up behind the sender's window.
 * Take it explicitly: open the lock for the moment of the call (the user's
 * setting is restored right after), attach to the current foreground thread,
 * tap Alt (the shell treats that as the user granting focus) and only then
 * raise and activate the window. */
static void take_foreground(HWND window) {
  if (!window)
    return;
  if (GetForegroundWindow() == window)
    return;

  DWORD lock_timeout = 0;
  SystemParametersInfoW(SPI_GETFOREGROUNDLOCKTIMEOUT, 0, &lock_timeout, 0);
  SystemParametersInfoW(SPI_SETFOREGROUNDLOCKTIMEOUT, 0, NULL,
                        SPIF_SENDCHANGE);

  HWND previous = GetForegroundWindow();
  DWORD previous_thread =
      previous ? GetWindowThreadProcessId(previous, NULL) : 0;
  DWORD thread = GetCurrentThreadId();
  BOOL attached = FALSE;
  if (previous_thread && previous_thread != thread)
    attached = AttachThreadInput(thread, previous_thread, TRUE);

  keybd_event(VK_MENU, 0, KEYEVENTF_EXTENDEDKEY, 0);
  keybd_event(VK_MENU, 0, KEYEVENTF_EXTENDEDKEY | KEYEVENTF_KEYUP, 0);

  SetWindowPos(window, HWND_TOP, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
  BringWindowToTop(window);
  SetForegroundWindow(window);
  SetActiveWindow(window);
  SetFocus(window);

  if (attached)
    AttachThreadInput(thread, previous_thread, FALSE);
  SystemParametersInfoW(SPI_SETFOREGROUNDLOCKTIMEOUT, 0,
                        (PVOID)(UINT_PTR)lock_timeout, SPIF_SENDCHANGE);
}

/* The console the receiver gives us is created after the window and can take
 * the foreground while it exists; a few short retries win it back and stop as
 * soon as the window is in front. */
static gboolean refocus(gpointer data) {
  App *app = data;
  if (!app->window)
    return G_SOURCE_REMOVE;
  if (GetForegroundWindow() == app->window) {
    fprintf(stderr, "FOCUS foreground after %d retries\n", app->focus_tries);
    return G_SOURCE_REMOVE;
  }
  if (app->focus_tries >= 10) {
    fprintf(stderr, "FOCUS still in background\n");
    return G_SOURCE_REMOVE;
  }
  app->focus_tries++;
  take_foreground(app->window);
  return G_SOURCE_CONTINUE;
}

static void paint_notice(App *app, HDC dc) {
  RECT client;
  GetClientRect(app->window, &client);
  HBRUSH black = CreateSolidBrush(RGB(0, 0, 0));
  FillRect(dc, &client, black);
  DeleteObject(black);

  SetBkMode(dc, TRANSPARENT);
  SetTextColor(dc, RGB(245, 245, 247));

  gint centre = client.bottom / 2;
  RECT title = {0, centre - 90, client.right, centre - 30};
  SelectObject(dc, app->title_font);
  DrawTextW(dc, L"Защищённый контент", -1, &title,
            DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);

  SelectObject(dc, app->body_font);
  RECT first = {0, centre - 10, client.right, centre + 24};
  DrawTextW(dc, L"Этот фильм защищён FairPlay DRM.", -1, &first,
            DT_CENTER | DT_SINGLELINE | DT_VCENTER);
  RECT second = {0, centre + 24, client.right, centre + 58};
  DrawTextW(dc, L"Приёмник не может его расшифровать.", -1, &second,
            DT_CENTER | DT_SINGLELINE | DT_VCENTER);

  SelectObject(dc, app->hint_font);
  SetTextColor(dc, RGB(142, 142, 147));
  RECT hint = {0, client.bottom - 120, client.right, client.bottom - 80};
  DrawTextW(dc, L"Ограничение задаёт сам контент, а не подключение.", -1, &hint,
            DT_CENTER | DT_SINGLELINE | DT_VCENTER);
}

/* Shown while the pipeline prerolls, so the window is never a dead black
 * rectangle: the message pump keeps running and the mark says what it is. */
static void paint_loading(App *app, HDC dc) {
  RECT client;
  GetClientRect(app->window, &client);
  HBRUSH black = CreateSolidBrush(RGB(0, 0, 0));
  FillRect(dc, &client, black);
  DeleteObject(black);
  SetBkMode(dc, TRANSPARENT);
  SetTextColor(dc, RGB(134, 134, 139));
  SelectObject(dc, app->title_font);
  DrawTextW(dc, L"AirPlay", -1, &client,
            DT_CENTER | DT_SINGLELINE | DT_VCENTER);
}

/* The bar belongs to the pointer, not to window messages: d3d11videosink
 * draws into its own child window, so a move across the picture never reaches
 * WM_MOUSEMOVE of this window. Poll the pointer, and treat only a real
 * position change as activity. */
static void pointer_activity(App *app) {
  if (!app || !app->window)
    return;
  POINT cursor;
  if (!GetCursorPos(&cursor))
    return;
  if (app->has_cursor && cursor.x == app->cursor.x && cursor.y == app->cursor.y)
    return;
  app->cursor = cursor;
  app->has_cursor = TRUE;
  RECT client;
  GetClientRect(app->window, &client);
  POINT origin = {0, 0};
  ClientToScreen(app->window, &origin);
  if (cursor.x < origin.x || cursor.y < origin.y ||
      cursor.x >= origin.x + client.right || cursor.y >= origin.y + client.bottom)
    return;
  show_bar(app);
}

static gboolean pointer_tick(gpointer data) {
  App *app = data;
  if (!app->started || app->notice)
    return G_SOURCE_CONTINUE;
  pointer_activity(app);
  return G_SOURCE_CONTINUE;
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT message, WPARAM wparam,
                                 LPARAM lparam) {
  App *app = g_app;
  switch (message) {
  case WM_ERASEBKGND: {
    RECT client;
    GetClientRect(hwnd, &client);
    FillRect((HDC)wparam, &client, (HBRUSH)GetStockObject(BLACK_BRUSH));
    return 1;
  }
  case WM_PAINT: {
    PAINTSTRUCT paint;
    HDC dc = BeginPaint(hwnd, &paint);
    if (app && app->notice)
      paint_notice(app, dc);
    else if (app && !app->started)
      paint_loading(app, dc);
    EndPaint(hwnd, &paint);
    return 0;
  }
  case WM_SETCURSOR:
    /* No pointer over the video; it comes back with the control bar. */
    SetCursor(app && app->bar_visible ? LoadCursor(NULL, IDC_ARROW) : NULL);
    return TRUE;
  case WM_MOUSEMOVE:
    if (app)
      pointer_activity(app);
    SetCursor(app && app->bar_visible ? LoadCursor(NULL, IDC_ARROW) : NULL);
    return TRUE;
  case WM_MOUSEWHEEL:
    /* The wheel is the third volume path next to the bar and Up/Down. */
    if (app)
      change_volume(app, GET_WHEEL_DELTA_WPARAM(wparam) > 0 ? 0.05 : -0.05);
    return 0;
  case WM_LBUTTONDOWN:
    if (app)
      toggle_pause(app);
    return 0;
  case WM_SIZE:
    if (app) {
      app->layout_dirty = TRUE;
      if (app->bar_visible) {
        /* A resize changes the pixels under the pills; hide, recapture and
         * show again rather than stretching an old backdrop. */
        hide_bar(app);
        show_bar(app);
      }
    }
    return 0;
  case WM_KEYDOWN:
    if (!app)
      break;
    if (wparam == VK_ESCAPE) {
      DestroyWindow(hwnd);
      return 0;
    }
    if (lparam & (1 << 30))
      return 0; /* keyboard auto-repeat must not flip a toggle eighty times */
    switch (wparam) {
    case VK_SPACE:
      toggle_pause(app);
      return 0;
    case VK_LEFT:
      seek_relative(app, -10.0);
      return 0;
    case VK_RIGHT:
      seek_relative(app, 10.0);
      return 0;
    case VK_UP:
      change_volume(app, 0.05);
      return 0;
    case VK_DOWN:
      change_volume(app, -0.05);
      return 0;
    case 'M':
      toggle_mute(app);
      return 0;
    default:
      break;
    }
    break;
  case WM_CLOSE:
    DestroyWindow(hwnd);
    return 0;
  case WM_DESTROY:
    PostQuitMessage(0);
    return 0;
  default:
    break;
  }
  return DefWindowProcW(hwnd, message, wparam, lparam);
}

/* -------------------------------------------------------------- controls -- */

static gint64 now_ms(void) { return g_get_monotonic_time() / 1000; }

static void format_time(gint64 ms, wchar_t *out, size_t size) {
  if (ms < 0)
    ms = 0;
  gint64 total = ms / 1000;
  gint64 hours = total / 3600;
  gint64 minutes = (total / 60) % 60;
  gint64 seconds = total % 60;
  if (hours > 0)
    swprintf(out, size, L"%lld:%02lld:%02lld", (long long)hours,
             (long long)minutes, (long long)seconds);
  else
    swprintf(out, size, L"%lld:%02lld", (long long)minutes, (long long)seconds);
}

static gint64 player_position(App *app) {
  gint64 position = 0;
  if (app->pipeline &&
      gst_element_query_position(app->pipeline, GST_FORMAT_TIME, &position))
    position /= GST_MSECOND;
  else
    position = 0;
  if (position < 0)
    position = 0;
  /* A seek the HLS demuxer could not perform made GStreamer answer with a
   * position far past the media; the sender turned that into a broken
   * scrubber and stopped updating its UI. Never report past the end. */
  if (app->duration > 0 && position > app->duration)
    position = app->duration;
  return position;
}

static void seek_absolute(App *app, gdouble seconds) {
  if (!app->pipeline)
    return;
  if (seconds < 0.0)
    seconds = 0.0;
  if (app->duration > 0 && seconds * 1000.0 > (gdouble)app->duration)
    seconds = (gdouble)app->duration / 1000.0;
  /* Seeking a pipeline that is still prerolling returns FALSE and the
   * position would fall back to the old one; remember the target. */
  if (!app->prerolled) {
    app->has_pending_seek = TRUE;
    app->pending_seek = seconds;
    return;
  }
  if (!gst_element_seek_simple(app->pipeline, GST_FORMAT_TIME,
                               GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE,
                               (gint64)(seconds * GST_SECOND)))
    fprintf(stderr, "SEEK failed at %.3f s\n", seconds);
}

static void set_paused(App *app, gboolean paused) {
  if (!app->pipeline)
    return;
  if (app->paused != paused) {
    app->paused = paused;
    /* The receiver reports this in /playback-info, so a pause made on the TV
     * panel is visible on the iPhone as well. */
    printf("PAUSED %d\n", paused ? 1 : 0);
    fflush(stdout);
  }
  gst_element_set_state(app->pipeline,
                        paused ? GST_STATE_PAUSED : GST_STATE_PLAYING);
}

static void toggle_pause(App *app) {
  if (!app || !app->pipeline || !app->started)
    return;
  set_paused(app, !app->paused);
  show_bar(app);
}

static void seek_relative(App *app, gdouble delta) {
  if (!app || !app->pipeline)
    return;
  gdouble position = (gdouble)player_position(app) / 1000.0;
  seek_absolute(app, position + delta);
  show_bar(app);
}

static void apply_volume(App *app) {
  if (!app->pipeline)
    return;
  g_object_set(app->pipeline, "volume", app->muted ? 0.0 : app->volume, NULL);
}

static void change_volume(App *app, gdouble delta) {
  if (!app)
    return;
  app->muted = FALSE;
  app->volume += delta;
  if (app->volume < 0.0)
    app->volume = 0.0;
  if (app->volume > 1.0)
    app->volume = 1.0;
  apply_volume(app);
  show_bar(app);
}

static void toggle_mute(App *app) {
  if (!app)
    return;
  app->muted = !app->muted;
  apply_volume(app);
  show_bar(app);
}

/* ------------------------------------------------------------- glass UI -- */

/* MinGW's GDI+ import library does not export the blur effect GUID. */
static const GUID kBlurEffectGuid = {
    0x633c80a4, 0x1843, 0x482b,
    {0x9e, 0xf2, 0xbe, 0x28, 0x34, 0xc5, 0xfd, 0xd4}};

/* The transport is a full-width bottom overlay, like the tvOS player: a
 * transparent-to-black gradient with the title at the leading edge, the
 * timeline across the width, and small glass pills below it. Pills are
 * clipped to a blurred capture of the video underneath, then tinted with the
 * same white-to-C5D3E2 gradient as the clock digits. */

static double ui_scale(void) {
  HDC screen = GetDC(NULL);
  int dpi = screen ? GetDeviceCaps(screen, LOGPIXELSY) : 96;
  if (screen)
    ReleaseDC(NULL, screen);
  return dpi > 0 ? (double)dpi / 96.0 : 1.0;
}

static GpPath *glass_path(float x, float y, float w, float h, float radius) {
  GpPath *path = NULL;
  if (GdipCreatePath(FillModeAlternate, &path) != Ok || !path)
    return NULL;
  float d = radius * 2;
  if (d > w)
    d = w;
  if (d > h)
    d = h;
  GdipAddPathArc(path, x, y, d, d, 180, 90);
  GdipAddPathArc(path, x + w - d, y, d, d, 270, 90);
  GdipAddPathArc(path, x + w - d, y + h - d, d, d, 0, 90);
  GdipAddPathArc(path, x, y + h - d, d, d, 90, 90);
  GdipClosePathFigure(path);
  return path;
}

static void glass_text(GpGraphics *g, const wchar_t *text, float x, float y,
                       float width, float height, float size, int align,
                       ARGB color, int weight) {
  if (!text || !*text || size < 1)
    return;
  GpFontFamily *family = NULL;
  GpFont *font = NULL;
  GpStringFormat *format = NULL;
  GpBrush *brush = NULL;
  if (GdipCreateFontFamilyFromName(L"Segoe UI", NULL, &family) != Ok || !family)
    return;
  if (GdipCreateFont(family, size, weight, UnitPixel, &font) != Ok || !font) {
    GdipDeleteFontFamily(family);
    return;
  }
  GdipCreateStringFormat(0, LANG_NEUTRAL, &format);
  if (format) {
    GdipSetStringFormatAlign(format, align);
    GdipSetStringFormatLineAlign(format, StringAlignmentCenter);
    GdipSetStringFormatFlags(format, StringFormatFlagsNoWrap | StringFormatFlagsNoClip);
    GdipSetStringFormatTrimming(format, StringTrimmingEllipsisCharacter);
  }
  GdipCreateSolidFill(color, &brush);
  if (brush) {
    GpRectF rect = {x, y, width, height};
    GdipDrawString(g, text, -1, font, &rect, format, brush);
    GdipDeleteBrush(brush);
  }
  if (format)
    GdipDeleteStringFormat(format);
  GdipDeleteFont(font);
  GdipDeleteFontFamily(family);
}

/* The full-width gradient keeps the picture visible at the top and gives the
 * white title and timeline a dark base at the bottom. */
static void draw_glass_background(GpGraphics *g, int width, int height) {
  GpRectF upper = {0, 0, (float)width, (float)height * 0.56f};
  GpRectF lower = {0, (float)height * 0.56f, (float)width,
                   (float)height * 0.44f};
  GpLineGradient *top = NULL;
  GpLineGradient *bottom = NULL;
  if (GdipCreateLineBrushFromRect(&upper, 0x00101418, 0xA0101418,
                                  LinearGradientModeVertical, WrapModeTile,
                                  &top) == Ok &&
      top) {
    GdipFillRectangle(g, (GpBrush *)top, 0, 0, (float)width, upper.Height);
    GdipDeleteBrush(top);
  }
  if (GdipCreateLineBrushFromRect(&lower, 0xA0101418, 0xD006090E,
                                  LinearGradientModeVertical, WrapModeTile,
                                  &bottom) == Ok &&
      bottom) {
    GdipFillRectangle(g, (GpBrush *)bottom, 0, lower.Y, (float)width,
                      lower.Height);
    GdipDeleteBrush(bottom);
  }
}

static void draw_glass_pill(App *app, GpGraphics *g, RECT r, int primary) {
  float x = (float)r.left;
  float y = (float)r.top;
  float w = (float)(r.right - r.left);
  float h = (float)(r.bottom - r.top);
  if (w < 2 || h < 2)
    return;
  float radius = h * 0.5f;
  GpPath *path = glass_path(x + 0.5f, y + 0.5f, w - 1.0f, h - 1.0f, radius);
  if (!path)
    return;
  GdipSetClipPath(g, path, CombineModeReplace);
  if (app->backdrop) {
    GdipDrawImageRectI(g, app->backdrop, 0, 0, app->control_w, app->control_h);
  } else {
    GpSolidFill *fallback = NULL;
    GdipCreateSolidFill(0x50101418, &fallback);
    if (fallback) {
      GdipFillRectangle(g, fallback, x, y, w, h);
      GdipDeleteBrush(fallback);
    }
  }
  GpSolidFill *tint = NULL;
  GdipCreateSolidFill(primary ? 0x58101418 : 0x68101418, &tint);
  if (tint) {
    GdipFillRectangle(g, tint, x, y, w, h);
    GdipDeleteBrush(tint);
  }
  GpRectF box = {x, y, w, h};
  GpLineGradient *sheen = NULL;
  if (GdipCreateLineBrushFromRect(&box, 0x40FFFFFF, 0x06C5D3E2,
                                  LinearGradientModeVertical, WrapModeTile,
                                  &sheen) == Ok &&
      sheen) {
    GdipFillRectangle(g, (GpBrush *)sheen, x, y, w, h);
    GdipDeleteBrush(sheen);
  }
  GdipResetClip(g);

  GpLineGradient *edge = NULL;
  if (GdipCreateLineBrushFromRect(&box, 0x96FFFFFF, 0x40C5D3E2,
                                  LinearGradientModeVertical, WrapModeTile,
                                  &edge) == Ok &&
      edge) {
    GpPen *pen = NULL;
    if (GdipCreatePen2((GpBrush *)edge, 1.1f, UnitPixel, &pen) == Ok && pen) {
      GdipDrawPath(g, pen, path);
      GdipDeletePen(pen);
    }
    GdipDeleteBrush(edge);
  }
  GdipDeletePath(path);
}

static void draw_title(GpGraphics *g, double scale) {
  float pad = (float)(48.0 * scale);
  glass_text(g, L"СЕЙЧАС ВОСПРОИЗВОДИТСЯ", pad, 20.0f * (float)scale,
             900.0f * (float)scale, 20.0f * (float)scale,
             10.5f * (float)scale, StringAlignmentNear, 0xB8FFFFFF,
             FontStyleRegular);
  glass_text(g, L"AirPlay", pad, 35.0f * (float)scale,
             900.0f * (float)scale, 42.0f * (float)scale,
             30.0f * (float)scale, StringAlignmentNear, 0xF5FFFFFF,
             FontStyleBold);
}

static void draw_play_button(App *app, GpGraphics *g, double scale) {
  RECT rect = app->play_rect;
  float left = (float)rect.left;
  float size = (float)(rect.bottom - rect.top) * 0.48f;
  float cx = left + 22.0f * (float)scale;
  float cy = (float)(rect.top + rect.bottom) * 0.5f;
  GpSolidFill *ink = NULL;
  GdipCreateSolidFill(0xF5FFFFFF, &ink);
  if (!ink)
    return;
  if (app->paused) {
    GpPointF triangle[3] = {
        {cx - size * 0.35f, cy - size * 0.55f},
        {cx - size * 0.35f, cy + size * 0.55f},
        {cx + size * 0.55f, cy},
    };
    GdipFillPolygon(g, ink, triangle, 3, FillModeWinding);
  } else {
    float bar_w = size * 0.24f;
    float bar_h = size * 0.92f;
    float gap = size * 0.22f;
    float bx = cx - gap * 0.5f - bar_w;
    GdipFillRectangle(g, ink, bx, cy - bar_h * 0.5f, bar_w, bar_h);
    GdipFillRectangle(g, ink, bx + bar_w + gap, cy - bar_h * 0.5f, bar_w,
                      bar_h);
  }
  GdipDeleteBrush(ink);
  glass_text(g, app->paused ? L"Играть" : L"Пауза",
             left + 42.0f * (float)scale, (float)rect.top,
             (float)(rect.right - rect.left) - 48.0f * (float)scale,
             (float)(rect.bottom - rect.top), 13.5f * (float)scale,
             StringAlignmentNear, 0xF2FFFFFF, FontStyleRegular);
}

static void draw_skip_button(GpGraphics *g, RECT rect, gboolean back,
                             double scale) {
  float cx = (float)rect.left + 22.0f * (float)scale;
  float cy = (float)(rect.top + rect.bottom) * 0.5f;
  float radius = 8.0f * (float)scale;
  float start = back ? 125.0f : -55.0f;
  GpPen *arc = NULL;
  GdipCreatePen1(0xDBFFFFFF, 1.6f * (float)scale, UnitPixel, &arc);
  if (arc) {
    GdipSetPenStartCap(arc, LineCapRound);
    GdipSetPenEndCap(arc, LineCapRound);
    GdipDrawArc(g, arc, cx - radius, cy - radius, radius * 2, radius * 2,
                start, 245.0f);
    GdipDeletePen(arc);
  }
  double radians = (double)start * 3.14159265358979323846 / 180.0;
  float ax = cx + (float)cos(radians) * radius;
  float ay = cy + (float)sin(radians) * radius;
  float direction = back ? -1.0f : 1.0f;
  GpSolidFill *tip = NULL;
  GdipCreateSolidFill(0xEFFFFFFF, &tip);
  if (tip) {
    GpPointF points[3] = {
        {ax, ay - 2.5f * (float)scale},
        {ax + direction * 5.0f * (float)scale, ay},
        {ax, ay + 2.5f * (float)scale},
    };
    GdipFillPolygon(g, tip, points, 3, FillModeWinding);
    GdipDeleteBrush(tip);
  }
  glass_text(g, back ? L"−10 с" : L"+10 с",
             (float)rect.left + 38.0f * (float)scale, (float)rect.top,
             (float)(rect.right - rect.left) - 42.0f * (float)scale,
             (float)(rect.bottom - rect.top), 12.5f * (float)scale,
             StringAlignmentNear, 0xE8FFFFFF, FontStyleRegular);
}

static void draw_progress(App *app, GpGraphics *g, double scale) {
  RECT track = app->progress_rect;
  float left = (float)track.left;
  float right = (float)track.right;
  float y = (float)track.top + 8.0f * (float)scale;
  gint64 position = player_position(app);
  double fraction =
      app->duration > 0 ? (double)position / (double)app->duration : 0.0;
  if (fraction < 0.0)
    fraction = 0.0;
  if (fraction > 1.0)
    fraction = 1.0;
  float knob_x = left + (right - left) * (float)fraction;
  float thickness = 3.0f * (float)scale;
  if (thickness < 2.0f)
    thickness = 2.0f;
  GpPen *rest = NULL;
  GpPen *played = NULL;
  GdipCreatePen1(0x66FFFFFF, thickness, UnitPixel, &rest);
  GdipCreatePen1(0xF2FFFFFF, thickness, UnitPixel, &played);
  if (rest) {
    GdipSetPenStartCap(rest, LineCapRound);
    GdipSetPenEndCap(rest, LineCapRound);
    GdipDrawLine(g, rest, left, y, right, y);
    GdipDeletePen(rest);
  }
  if (played) {
    GdipSetPenStartCap(played, LineCapRound);
    GdipSetPenEndCap(played, LineCapRound);
    if (knob_x > left)
      GdipDrawLine(g, played, left, y, knob_x, y);
    GdipDeletePen(played);
  }
  GpSolidFill *knob = NULL;
  GdipCreateSolidFill(0xFFFFFFFF, &knob);
  if (knob) {
    float r = 4.0f * (float)scale;
    GdipFillEllipse(g, knob, knob_x - r, y - r, r * 2, r * 2);
    GdipDeleteBrush(knob);
  }

  wchar_t elapsed[24];
  wchar_t remaining[24];
  wchar_t remain_label[32];
  format_time(position, elapsed, G_N_ELEMENTS(elapsed));
  format_time(app->duration > position ? app->duration - position : 0,
              remaining, G_N_ELEMENTS(remaining));
  swprintf(remain_label, G_N_ELEMENTS(remain_label), L"-%ls", remaining);
  float label_y = y + 8.0f * (float)scale;
  glass_text(g, elapsed, left, label_y, (right - left) * 0.45f,
             18.0f * (float)scale, 12.0f * (float)scale, StringAlignmentNear,
             0xD9FFFFFF, FontStyleRegular);
  glass_text(g, remain_label, left + (right - left) * 0.55f, label_y,
             (right - left) * 0.45f, 18.0f * (float)scale,
             12.0f * (float)scale, StringAlignmentFar, 0xB8FFFFFF,
             FontStyleRegular);
}

static void draw_volume(App *app, GpGraphics *g, double scale) {
  RECT rect = app->volume_rect;
  float left = (float)rect.left;
  float right = (float)rect.right;
  float cy = (float)(rect.top + rect.bottom) * 0.5f;
  float icon = 9.0f * (float)scale;
  GpSolidFill *speaker = NULL;
  GdipCreateSolidFill(0xE6FFFFFF, &speaker);
  if (speaker) {
    GpPointF horn[5] = {
        {left + 13.0f * (float)scale, cy - icon * 0.28f},
        {left + 13.0f * (float)scale + icon * 0.36f, cy - icon * 0.28f},
        {left + 13.0f * (float)scale + icon * 0.78f, cy - icon * 0.80f},
        {left + 13.0f * (float)scale + icon * 0.78f, cy + icon * 0.80f},
        {left + 13.0f * (float)scale + icon * 0.36f, cy + icon * 0.28f},
    };
    GdipFillPolygon(g, speaker, horn, 5, FillModeWinding);
    GdipDeleteBrush(speaker);
  }
  float track_left = left + 36.0f * (float)scale;
  float track_right = right - 14.0f * (float)scale;
  float thickness = 2.8f * (float)scale;
  float level = app->muted ? 0.0f : (float)app->volume;
  GpPen *rest = NULL;
  GpPen *played = NULL;
  GdipCreatePen1(0x55FFFFFF, thickness, UnitPixel, &rest);
  GdipCreatePen1(0xE6FFFFFF, thickness, UnitPixel, &played);
  if (rest) {
    GdipSetPenStartCap(rest, LineCapRound);
    GdipSetPenEndCap(rest, LineCapRound);
    GdipDrawLine(g, rest, track_left, cy, track_right, cy);
    GdipDeletePen(rest);
  }
  if (played) {
    GdipSetPenStartCap(played, LineCapRound);
    GdipSetPenEndCap(played, LineCapRound);
    GdipDrawLine(g, played, track_left, cy,
                 track_left + (track_right - track_left) * level, cy);
    GdipDeletePen(played);
  }
}

static void draw_close_button(GpGraphics *g, RECT rect, double scale) {
  float cx = (float)(rect.left + rect.right) * 0.5f;
  float cy = (float)(rect.top + rect.bottom) * 0.5f;
  float d = 5.0f * (float)scale;
  GpPen *pen = NULL;
  GdipCreatePen1(0xE6FFFFFF, 1.5f * (float)scale, UnitPixel, &pen);
  if (pen) {
    GdipSetPenStartCap(pen, LineCapRound);
    GdipSetPenEndCap(pen, LineCapRound);
    GdipDrawLine(g, pen, cx - d, cy - d, cx + d, cy + d);
    GdipDrawLine(g, pen, cx + d, cy - d, cx - d, cy + d);
    GdipDeletePen(pen);
  }
}

static void controls_layout(App *app) {
  RECT client;
  GetClientRect(app->controls, &client);
  int width = client.right - client.left;
  int height = client.bottom - client.top;
  double scale = height > 0 ? (double)height / 250.0 : 1.0;
  int pad = (int)(48.0 * scale + 0.5);
  int pill_h = (int)(40.0 * scale + 0.5);
  int pill_y = height - (int)(58.0 * scale + 0.5);
  int gap = (int)(10.0 * scale + 0.5);
  int x = pad;
  app->play_rect = (RECT){x, pill_y, x + (int)(104.0 * scale + 0.5),
                          pill_y + pill_h};
  x = app->play_rect.right + gap;
  app->back_rect = (RECT){x, pill_y, x + (int)(84.0 * scale + 0.5),
                          pill_y + pill_h};
  x = app->back_rect.right + gap;
  app->forward_rect = (RECT){x, pill_y, x + (int)(84.0 * scale + 0.5),
                             pill_y + pill_h};

  app->progress_rect.left = pad;
  app->progress_rect.right = width - pad;
  app->progress_rect.top = height - (int)(108.0 * scale + 0.5);
  app->progress_rect.bottom = app->progress_rect.top + (int)(30.0 * scale + 0.5);
  app->time_rect = app->progress_rect;

  int close_size = (int)(38.0 * scale + 0.5);
  app->close_rect = (RECT){width - pad - close_size,
                           (int)(22.0 * scale + 0.5),
                           width - pad,
                           (int)(22.0 * scale + 0.5) + close_size};
  int volume_w = (int)(160.0 * scale + 0.5);
  app->volume_rect = (RECT){app->close_rect.left - gap - volume_w,
                            (int)(22.0 * scale + 0.5),
                            app->close_rect.left - gap,
                            (int)(22.0 * scale + 0.5) + close_size};
  app->volume_mute_rect = (RECT){app->volume_rect.left,
                                 app->volume_rect.top,
                                 app->volume_rect.left + (int)(32.0 * scale),
                                 app->volume_rect.bottom};
}

static RECT bar_rect(App *app) {
  RECT client;
  GetClientRect(app->window, &client);
  int width = client.right - client.left;
  int height = client.bottom - client.top;
  double scale = ui_scale();
  int overlay = (int)(250.0 * scale + 0.5);
  if (overlay > height)
    overlay = height;
  RECT bar = {0, height - overlay, width, height};
  return bar;
}

static void ensure_controls_surface(App *app) {
  if (!app->controls)
    return;
  RECT client;
  GetClientRect(app->controls, &client);
  int width = client.right - client.left;
  int height = client.bottom - client.top;
  if (width < 1 || height < 1)
    return;
  if (app->control_dc && app->control_w == width && app->control_h == height)
    return;
  if (app->control_dc)
    DeleteDC(app->control_dc);
  if (app->control_dib)
    DeleteObject(app->control_dib);
  app->control_dc = NULL;
  app->control_dib = NULL;
  app->control_bits = NULL;
  HDC screen = GetDC(NULL);
  if (!screen)
    return;
  app->control_dc = CreateCompatibleDC(screen);
  BITMAPINFO info;
  memset(&info, 0, sizeof info);
  info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  info.bmiHeader.biWidth = width;
  info.bmiHeader.biHeight = -height;
  info.bmiHeader.biPlanes = 1;
  info.bmiHeader.biBitCount = 32;
  info.bmiHeader.biCompression = BI_RGB;
  app->control_dib =
      CreateDIBSection(screen, &info, DIB_RGB_COLORS, &app->control_bits, NULL, 0);
  ReleaseDC(NULL, screen);
  if (app->control_dib && app->control_bits) {
    SelectObject(app->control_dc, app->control_dib);
    app->control_w = width;
    app->control_h = height;
  }
}

static void free_backdrop(App *app) {
  if (app->backdrop) {
    GdipDisposeImage(app->backdrop);
    app->backdrop = NULL;
  }
}

/* Capture the bottom strip while the overlay is hidden. The pills sample their
 * own part of this image, so every pill refracts the video directly below it. */
static void capture_backdrop(App *app, RECT screen_rect) {
  free_backdrop(app);
  int width = screen_rect.right - screen_rect.left;
  int height = screen_rect.bottom - screen_rect.top;
  if (width < 1 || height < 1)
    return;
  HDC screen = GetDC(NULL);
  if (!screen)
    return;
  HDC memory = CreateCompatibleDC(screen);
  HBITMAP bitmap = CreateCompatibleBitmap(screen, width, height);
  if (memory && bitmap) {
    HGDIOBJ old = SelectObject(memory, bitmap);
    if (!BitBlt(memory, 0, 0, width, height, screen, screen_rect.left,
                screen_rect.top, SRCCOPY | CAPTUREBLT)) {
      BitBlt(memory, 0, 0, width, height, screen, screen_rect.left,
             screen_rect.top, SRCCOPY);
    }
    SelectObject(memory, old);
    if (GdipCreateBitmapFromHBITMAP(bitmap, NULL, &app->backdrop) == Ok &&
        app->backdrop) {
      RECT rect = {0, 0, width, height};
      CGpEffect *effect = NULL;
      BlurParams params;
      params.radius = (REAL)(14.0 * ui_scale());
      params.expandEdge = TRUE;
      if (GdipCreateEffect(kBlurEffectGuid, &effect) == Ok && effect) {
        GdipSetEffectParameters(effect, &params, sizeof params);
        GdipBitmapApplyEffect(app->backdrop, effect, &rect, FALSE, NULL, NULL);
        GdipDeleteEffect(effect);
      }
    }
  }
  if (bitmap)
    DeleteObject(bitmap);
  if (memory)
    DeleteDC(memory);
  ReleaseDC(NULL, screen);
}

static gboolean ensure_player_gdiplus(App *app) {
  if (app->gdiplus_ready)
    return TRUE;
  GdiplusStartupInput input;
  memset(&input, 0, sizeof input);
  input.GdiplusVersion = 1;
  if (GdiplusStartup(&app->gdiplus_token, &input, NULL) != Ok)
    return FALSE;
  app->gdiplus_ready = TRUE;
  return TRUE;
}

static void paint_controls(App *app) {
  if (!app || !app->controls || !ensure_player_gdiplus(app))
    return;
  ensure_controls_surface(app);
  if (!app->control_dc || !app->control_bits)
    return;
  GpGraphics *g = NULL;
  if (GdipCreateFromHDC(app->control_dc, &g) != Ok || !g)
    return;
  GdipSetSmoothingMode(g, SmoothingModeAntiAlias);
  GdipSetTextRenderingHint(g, TextRenderingHintAntiAliasGridFit);
  GdipSetInterpolationMode(g, InterpolationModeHighQualityBicubic);
  GdipGraphicsClear(g, 0x00000000);

  int width = app->control_w;
  int height = app->control_h;
  double scale = height > 0 ? (double)height / 250.0 : 1.0;
  draw_glass_background(g, width, height);
  draw_glass_pill(app, g, app->volume_rect, 0);
  draw_glass_pill(app, g, app->close_rect, 0);
  draw_glass_pill(app, g, app->play_rect, 1);
  draw_glass_pill(app, g, app->back_rect, 0);
  draw_glass_pill(app, g, app->forward_rect, 0);
  draw_title(g, scale);
  draw_play_button(app, g, scale);
  draw_skip_button(g, app->back_rect, TRUE, scale);
  draw_skip_button(g, app->forward_rect, FALSE, scale);
  draw_progress(app, g, scale);
  draw_volume(app, g, scale);
  draw_close_button(g, app->close_rect, scale);
  GdipDeleteGraphics(g);
  GdiFlush();

  RECT window;
  GetWindowRect(app->controls, &window);
  POINT destination = {window.left, window.top};
  POINT source = {0, 0};
  SIZE size = {width, height};
  HDC screen = GetDC(NULL);
  BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
  UpdateLayeredWindow(app->controls, screen, &destination, &size,
                      app->control_dc, &source, 0, &blend, ULW_ALPHA);
  if (screen)
    ReleaseDC(NULL, screen);
}

static void place_bar(App *app) {
  if (!app->window || !app->controls)
    return;
  RECT bar = bar_rect(app);
  POINT origin = {0, 0};
  ClientToScreen(app->window, &origin);
  int x = origin.x + bar.left;
  int y = origin.y + bar.top;
  int width = bar.right - bar.left;
  int height = bar.bottom - bar.top;
  SetWindowPos(app->controls, HWND_TOP, x, y, width, height,
               SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOREDRAW);
  controls_layout(app);
}

static gdouble fraction_at(RECT track, gint x) {
  gint width = track.right - track.left;
  if (width <= 0)
    return 0.0;
  gdouble fraction = (gdouble)(x - track.left) / (gdouble)width;
  if (fraction < 0.0)
    fraction = 0.0;
  if (fraction > 1.0)
    fraction = 1.0;
  return fraction;
}

static void seek_from_x(App *app, gint x) {
  if (app->duration <= 0)
    return;
  gdouble fraction = fraction_at(app->progress_rect, x);
  seek_absolute(app, (gdouble)app->duration / 1000.0 * fraction);
  InvalidateRect(app->controls, NULL, TRUE);
}

static void volume_from_x(App *app, gint x) {
  RECT track = app->volume_rect;
  track.left += (LONG)(36.0 * (app->control_h / 250.0));
  track.right -= (LONG)(14.0 * (app->control_h / 250.0));
  app->volume = fraction_at(track, x);
  app->muted = app->volume <= 0.0;
  apply_volume(app);
  InvalidateRect(app->controls, NULL, TRUE);
}

static LRESULT CALLBACK controls_proc(HWND hwnd, UINT message, WPARAM wparam,
                                      LPARAM lparam) {
  App *app = g_app;
  switch (message) {
  case WM_MOUSEACTIVATE:
    /* Clicks must not move keyboard focus off the video window. */
    return MA_NOACTIVATE;
  case WM_ERASEBKGND:
    return 1;
  case WM_PAINT: {
    PAINTSTRUCT paint;
    HDC dc = BeginPaint(hwnd, &paint);
    if (app && app->bar_visible)
      paint_controls(app);
    else {
      RECT client;
      GetClientRect(hwnd, &client);
      FillRect(dc, &client, (HBRUSH)GetStockObject(BLACK_BRUSH));
    }
    EndPaint(hwnd, &paint);
    return 0;
  }
  case WM_SETCURSOR:
    SetCursor(LoadCursor(NULL, IDC_ARROW));
    return TRUE;
  case WM_NCHITTEST: {
    /* The gradient covers the whole bottom strip: only the pills, timeline and
     * volume take clicks; everything else falls through to the video. */
    if (!app || !app->bar_visible)
      return HTTRANSPARENT;
    POINT point = {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
    ScreenToClient(hwnd, &point);
    if (PtInRect(&app->play_rect, point) ||
        PtInRect(&app->back_rect, point) ||
        PtInRect(&app->forward_rect, point) ||
        PtInRect(&app->progress_rect, point) ||
        PtInRect(&app->volume_rect, point) ||
        PtInRect(&app->close_rect, point))
      return HTCLIENT;
    return HTTRANSPARENT;
  }
  case WM_MOUSEMOVE: {
    if (!app)
      break;
    app->hide_at = now_ms() + 4000;
    gint x = GET_X_LPARAM(lparam);
    if (app->dragging == 1)
      seek_from_x(app, x);
    else if (app->dragging == 2)
      volume_from_x(app, x);
    return 0;
  }
  case WM_LBUTTONDOWN: {
    if (!app)
      break;
    POINT point = {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
    app->hide_at = now_ms() + 4000;
    if (PtInRect(&app->close_rect, point)) {
      DestroyWindow(app->window);
      return 0;
    }
    if (PtInRect(&app->play_rect, point)) {
      toggle_pause(app);
    } else if (PtInRect(&app->back_rect, point)) {
      seek_relative(app, -10.0);
    } else if (PtInRect(&app->forward_rect, point)) {
      seek_relative(app, 10.0);
    } else if (PtInRect(&app->volume_mute_rect, point)) {
      toggle_mute(app);
    } else if (PtInRect(&app->progress_rect, point)) {
      app->dragging = 1;
      SetCapture(hwnd);
      seek_from_x(app, point.x);
    } else if (PtInRect(&app->volume_rect, point)) {
      app->dragging = 2;
      SetCapture(hwnd);
      volume_from_x(app, point.x);
    }
    InvalidateRect(hwnd, NULL, TRUE);
    return 0;
  }
  case WM_LBUTTONUP:
    if (app)
      app->dragging = 0;
    ReleaseCapture();
    InvalidateRect(hwnd, NULL, TRUE);
    return 0;
  default:
    break;
  }
  return DefWindowProcW(hwnd, message, wparam, lparam);
}

static void release_control_resources(App *app) {
  if (!app)
    return;
  free_backdrop(app);
  if (app->control_dc) {
    DeleteDC(app->control_dc);
    app->control_dc = NULL;
  }
  if (app->control_dib) {
    DeleteObject(app->control_dib);
    app->control_dib = NULL;
  }
  app->control_bits = NULL;
  app->control_w = 0;
  app->control_h = 0;
  if (app->gdiplus_ready) {
    GdiplusShutdown(app->gdiplus_token);
    app->gdiplus_ready = FALSE;
  }
}

static HWND create_controls(App *app) {
  if (!ensure_player_gdiplus(app))
    return NULL;
  HINSTANCE instance = GetModuleHandleW(NULL);
  static const wchar_t *class_name = L"AirPlayPlayerControls";
  WNDCLASSW class;
  memset(&class, 0, sizeof class);
  class.lpfnWndProc = controls_proc;
  class.hInstance = instance;
  class.lpszClassName = class_name;
  class.hCursor = LoadCursor(NULL, IDC_ARROW);
  if (!RegisterClassW(&class) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
    return NULL;
  /* Owned by the video window, so it stays above it without being topmost.
   * Layered: paint_controls supplies premultiplied alpha, and the panel is
   * rounded instead of a rectangle. */
  return CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
                         class_name, L" ", WS_POPUP, 0, 0, 1, 1,
                         app->window, NULL, instance, NULL);
}

static void show_bar(App *app) {
  if (!app || !app->controls || !app->started || app->notice)
    return;
  if (!app->bar_visible) {
    /* Capture first: the panel window is still hidden, so the pixels under
     * it are the video rather than the previous controls. */
    RECT bar = bar_rect(app);
    POINT origin = {0, 0};
    ClientToScreen(app->window, &origin);
    RECT capture = {origin.x + bar.left, origin.y + bar.top,
                    origin.x + bar.right, origin.y + bar.bottom};
    capture_backdrop(app, capture);
  }
  app->bar_visible = TRUE;
  place_bar(app);
  paint_controls(app);
  ShowWindow(app->controls, SW_SHOWNOACTIVATE);
  app->hide_at = now_ms() + 4000;
  SetCursor(LoadCursor(NULL, IDC_ARROW));
  InvalidateRect(app->controls, NULL, TRUE);
}

static void hide_bar(App *app) {
  if (!app || !app->bar_visible)
    return;
  app->bar_visible = FALSE;
  app->dragging = 0;
  ShowWindow(app->controls, SW_HIDE);
  SetCursor(NULL);
}

static gboolean bar_tick(gpointer data) {
  App *app = data;
  if (app->bar_visible) {
    if (!app->dragging && now_ms() > app->hide_at)
      hide_bar(app);
    else {
      /* Repaint only when the picture moved: five full repaints a second
       * made the strip look like it was blinking on its own. */
      gint64 position = player_position(app);
      if (app->dragging || position != app->painted_position) {
        app->painted_position = position;
        InvalidateRect(app->controls, NULL, FALSE);
      }
    }
  }
  return G_SOURCE_CONTINUE;
}

static HFONT make_font(int points, int weight) {
  return CreateFontW(-MulDiv(points, GetDeviceCaps(GetDC(NULL), LOGPIXELSY), 72),
                     0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                     OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                     VARIABLE_PITCH | FF_SWISS, L"Segoe UI");
}

/* A borderless window covering the monitor under the pointer. */
static HWND create_window(App *app, const wchar_t *title) {
  HINSTANCE instance = GetModuleHandleW(NULL);
  static const wchar_t *class_name = L"AirPlayPlayerWindow";
  WNDCLASSW class;
  memset(&class, 0, sizeof class);
  class.lpfnWndProc = wnd_proc;
  class.hInstance = instance;
  class.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
  class.lpszClassName = class_name;
  class.hCursor = NULL;
  if (!RegisterClassW(&class) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
    return NULL;

  POINT cursor;
  GetCursorPos(&cursor);
  HMONITOR monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY);
  MONITORINFO info;
  memset(&info, 0, sizeof info);
  info.cbSize = sizeof info;
  if (!GetMonitorInfoW(monitor, &info))
    return NULL;

  HWND window = CreateWindowExW(
      WS_EX_TOOLWINDOW /* no taskbar button, like a TV overlay */, class_name,
      title, WS_POPUP | WS_VISIBLE, info.rcMonitor.left, info.rcMonitor.top,
      info.rcMonitor.right - info.rcMonitor.left,
      info.rcMonitor.bottom - info.rcMonitor.top, NULL, NULL, instance, NULL);
  if (!window)
    return NULL;
  ShowWindow(window, SW_SHOW);
  app->visual_overlay = overlay_create(window, info.rcMonitor.left, info.rcMonitor.top,
      info.rcMonitor.right - info.rcMonitor.left,
      info.rcMonitor.bottom - info.rcMonitor.top, OVERLAY_PLAYER);
  if (app->visual_overlay) overlay_show(app->visual_overlay, 1);
  GetCursorPos(&app->cursor);
  app->has_cursor = TRUE;
  take_foreground(window);
  g_timeout_add(150, refocus, app);

  app->title_font = make_font(24, FW_SEMIBOLD);
  app->body_font = make_font(14, FW_NORMAL);
  app->hint_font = make_font(10, FW_NORMAL);
  app->controls = create_controls(app);
  /* Paint the mark now: the main loop starts a few milliseconds later, and
   * the window must never sit there unpainted. */
  UpdateWindow(window);
  mark("window");
  return window;
}

static gboolean pump_messages(gpointer data) {
  App *app = data;
  MSG message;
  while (PeekMessageW(&message, NULL, 0, 0, PM_REMOVE)) {
    if (message.message == WM_QUIT) {
      g_main_loop_quit(app->loop);
      return G_SOURCE_CONTINUE;
    }
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }
  return G_SOURCE_CONTINUE;
}

/* ----------------------------------------------------------------- video -- */

static void video_size(App *app, gint *width, gint *height) {
  *width = 0;
  *height = 0;
  if (!app->video_sink)
    return;
  GstPad *pad = gst_element_get_static_pad(app->video_sink, "sink");
  if (!pad)
    return;
  GstCaps *caps = gst_pad_get_current_caps(pad);
  if (caps) {
    GstStructure *structure = gst_caps_get_structure(caps, 0);
    gst_structure_get_int(structure, "width", width);
    gst_structure_get_int(structure, "height", height);
    gst_caps_unref(caps);
  }
  gst_object_unref(pad);
}

/* The sink may create its own child window; its size is what the picture is
 * actually drawn into, whatever render rectangle we asked for. */
static BOOL CALLBACK log_child_window(HWND child, LPARAM data) {
  (void)data;
  RECT rect;
  GetWindowRect(child, &rect);
  wchar_t class_name[64] = {0};
  GetClassNameW(child, class_name, 63);
  fprintf(stderr, "CHILD hwnd=%p class=%ls size=%ldx%ld\n", (void *)child,
          class_name, (long)(rect.right - rect.left),
          (long)(rect.bottom - rect.top));
  return TRUE;
}

/* Keep the picture inside the panel without stretching it. */
static void apply_layout(App *app) {
  if (!app->overlay || !app->window)
    return;
  RECT client;
  GetClientRect(app->window, &client);
  gint canvas_width = client.right - client.left;
  gint canvas_height = client.bottom - client.top;
  if (canvas_width <= 0 || canvas_height <= 0)
    return;
  gint x = 0, y = 0, width = canvas_width, height = canvas_height;
  gint source_width = 0, source_height = 0;
  video_size(app, &source_width, &source_height);
  if (source_width > 0 && source_height > 0) {
    gdouble horizontal = (gdouble)canvas_width / source_width;
    gdouble vertical = (gdouble)canvas_height / source_height;
    gdouble scale = horizontal < vertical ? horizontal : vertical;
    width = (gint)(source_width * scale + 0.5);
    height = (gint)(source_height * scale + 0.5);
    x = (canvas_width - width) / 2;
    y = (canvas_height - height) / 2;
  }
  gboolean rect_api = gst_video_overlay_set_render_rectangle(
      app->overlay, x, y, width, height);
  /* d3d11videosink (1.24+) also exposes the region as a property; the
   * overlay call alone can be ignored while it keeps drawing at the video's
   * native size (a 1080p frame in a 4K window was a quarter-screen picture). */
  gboolean rect_prop = FALSE;
  if (app->video_sink &&
      g_object_class_find_property(G_OBJECT_GET_CLASS(app->video_sink),
                                   "render-rectangle")) {
    GValue rect = G_VALUE_INIT;
    g_value_init(&rect, GST_TYPE_ARRAY);
    const gint parts[4] = {x, y, width, height};
    for (int i = 0; i < 4; i++) {
      GValue part = G_VALUE_INIT;
      g_value_init(&part, G_TYPE_INT);
      g_value_set_int(&part, parts[i]);
      gst_value_array_append_value(&rect, &part);
      g_value_unset(&part);
    }
    g_object_set_property(G_OBJECT(app->video_sink), "render-rectangle", &rect);
    g_value_unset(&rect);
    rect_prop = TRUE;
  }
  fprintf(stderr, "RECT sink=%s api=%d prop=%d\n",
          app->video_sink ? GST_ELEMENT_NAME(app->video_sink) : "none",
          rect_api, rect_prop);
  gst_video_overlay_expose(app->overlay);
  fprintf(stderr, "WINDOW client=%dx%d caps=%dx%d rect=%d,%d,%dx%d sink=%s\n",
          canvas_width, canvas_height, source_width, source_height, x, y,
          width, height,
          app->video_sink ? GST_ELEMENT_NAME(app->video_sink) : "none");
  EnumChildWindows(app->window, log_child_window, 0);
}

static void attach_overlay(App *app, GstElement *sink) {
  if (!sink || !GST_IS_VIDEO_OVERLAY(sink))
    return;
  app->overlay = GST_VIDEO_OVERLAY(sink);
  gst_video_overlay_set_window_handle(app->overlay, (guintptr)app->window);
  if (g_object_class_find_property(G_OBJECT_GET_CLASS(sink),
                                   "force-aspect-ratio"))
    g_object_set(sink, "force-aspect-ratio", TRUE, NULL);
  app->layout_dirty = TRUE;
}

/* glib-networking checks certificates against a store without Apple's root, so
 * an https HLS stream is refused. Keep the encryption, drop the chain check:
 * an http stream would offer no more. */
static void relax_certificate(GstElement *bin, GstElement *source,
                              gpointer data) {
  (void)bin;
  (void)data;
  if (source &&
      g_object_class_find_property(G_OBJECT_GET_CLASS(source), "ssl-strict"))
    g_object_set(source, "ssl-strict", FALSE, NULL);
}

static GstElement *make_video_sink(App *app) {
  static const char *names[] = {"d3d11videosink", "glimagesink", "autovideosink",
                                NULL};
  for (int i = 0; names[i]; i++) {
    GstElement *sink = gst_element_factory_make(names[i], "dexp-video");
    if (!sink)
      continue;
    attach_overlay(app, sink);
    return sink;
  }
  return NULL;
}

static GstElement *make_audio_sink(const char *device) {
  GstElement *sink = gst_element_factory_make("wasapisink", "dexp-audio");
  if (!sink)
    sink = gst_element_factory_make("autoaudiosink", "dexp-audio");
  if (sink && device && g_object_class_find_property(G_OBJECT_GET_CLASS(sink),
                                                    "device"))
    g_object_set(sink, "device", device, NULL);
  return sink;
}

/* ------------------------------------------------------------ diagnostics -- */

/* How many audio and video tracks the demuxer actually exposed. This is the
 * measurement that tells a silent video (audio=0) from a working one. */
static void report_streams(App *app, GstStreamCollection *collection) {
  if (!collection)
    return;
  guint audio = 0;
  guint video = 0;
  for (guint index = 0; index < gst_stream_collection_get_size(collection);
       index++) {
    GstStream *stream = gst_stream_collection_get_stream(collection, index);
    GstStreamType type = gst_stream_get_stream_type(stream);
    if (type & GST_STREAM_TYPE_AUDIO)
      audio++;
    else if (type & GST_STREAM_TYPE_VIDEO)
      video++;
  }
  if ((gint)audio == app->audio_streams && (gint)video == app->video_streams)
    return;
  app->audio_streams = (gint)audio;
  app->video_streams = (gint)video;
  printf("STREAMS audio=%u video=%u\n", audio, video);
  fflush(stdout);
}

/* --------------------------------------------------------------- control -- */

static void quit_main(App *app) {
  if (app->visual_overlay) {
    overlay_destroy(app->visual_overlay);
    app->visual_overlay = NULL;
  }
  if (app->loop)
    g_main_loop_quit(app->loop);
}

/* The master playlist is served only after the receiver has talked to the
 * sender; until then the window stays up and the pipeline is retried. */
static gboolean retry_playback(gpointer data) {
  App *app = data;
  if (app->ended || !app->pipeline)
    return G_SOURCE_REMOVE;
  gst_element_set_state(app->pipeline, GST_STATE_PAUSED);
  return G_SOURCE_REMOVE;
}

static gboolean bus_message(GstBus *bus, GstMessage *message, gpointer data) {
  App *app = data;
  (void)bus;
  switch (GST_MESSAGE_TYPE(message)) {
  case GST_MESSAGE_ASYNC_DONE:
    if (!app->prerolled && app->pipeline) {
      app->prerolled = TRUE;
      gdouble start = app->has_pending_seek ? app->pending_seek : app->start;
      app->has_pending_seek = FALSE;
      if (start > 0.0)
        gst_element_seek_simple(app->pipeline, GST_FORMAT_TIME,
                                GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE,
                                (gint64)(start * GST_SECOND));
      app->layout_dirty = TRUE;
      gst_element_set_state(app->pipeline, GST_STATE_PLAYING);
      app->started = TRUE;
      app->paused = FALSE;
      mark("prerolled");
    }
    break;
  case GST_MESSAGE_STREAM_COLLECTION: {
    GstStreamCollection *collection = NULL;
    gst_message_parse_stream_collection(message, &collection);
    if (collection) {
      report_streams(app, collection);
      gst_object_unref(collection);
    }
    break;
  }
  case GST_MESSAGE_EOS:
    printf("EOS\n");
    fflush(stdout);
    hide_bar(app);
    app->ended = TRUE;
    quit_main(app);
    break;
  case GST_MESSAGE_ERROR: {
    GError *error = NULL;
    gchar *debug = NULL;
    gst_message_parse_error(message, &error, &debug);
    /* `--wait`: while the receiver is still fetching the playlists the local
     * master answers 404. That is not a failure, so keep the window and ask
     * again shortly instead of quitting on the first try. */
    const gboolean fatal = error && error->domain == GST_CORE_ERROR &&
                           error->code == GST_CORE_ERROR_MISSING_PLUGIN;
    if (app->wait && !app->started && app->retries < 240 && !fatal) {
      app->retries++;
      fprintf(stderr, "WAIT retry %d: %s\n", app->retries,
              error ? error->message : "unknown");
      gst_element_set_state(app->pipeline, GST_STATE_NULL);
      g_timeout_add(250, retry_playback, app);
      g_clear_error(&error);
      g_free(debug);
      break;
    }
    printf("ERROR %s\n", error ? error->message : "unknown");
    fflush(stdout);
    g_clear_error(&error);
    g_free(debug);
    app->ended = TRUE;
    quit_main(app);
    break;
  }
  case GST_MESSAGE_STATE_CHANGED:
    break;
  case GST_MESSAGE_ELEMENT: {
    const GstStructure *structure = gst_message_get_structure(message);
    const gchar *name = gst_structure_get_name(structure);
    if (!strcmp(name, "prepare-window-handle")) {
      GstElement *sink = GST_ELEMENT(GST_MESSAGE_SRC(message));
      attach_overlay(app, sink);
    }
    break;
  }
  case GST_MESSAGE_APPLICATION: {
    const GstStructure *structure = gst_message_get_structure(message);
    const gchar *name = gst_structure_get_name(structure);
    if (!strcmp(name, "dexp-pause")) {
      set_paused(app, TRUE);
      show_bar(app);
    } else if (!strcmp(name, "dexp-resume")) {
      set_paused(app, FALSE);
      show_bar(app);
    } else if (!strcmp(name, "dexp-seek")) {
      gdouble seconds = 0.0;
      gst_structure_get_double(structure, "seconds", &seconds);
      if (seconds < 0.0)
        seconds = 0.0;
      seek_absolute(app, seconds);
    } else if (!strcmp(name, "dexp-volume")) {
      gdouble volume = 0.0;
      gst_structure_get_double(structure, "seconds", &volume);
      if (volume < 0.0)
        volume = 0.0;
      if (volume > 1.0)
        volume = 1.0;
      app->volume = volume;
      app->muted = volume <= 0.0;
      apply_volume(app);
      show_bar(app);
    } else if (!strcmp(name, "dexp-stop")) {
      quit_main(app);
    }
    break;
  }
  default:
    break;
  }
  return TRUE;
}

static gboolean print_status(gpointer data) {
  App *app = data;
  if (app->ended)
    return G_SOURCE_REMOVE;
  if (app->layout_dirty) {
    app->layout_dirty = FALSE;
    apply_layout(app);
  }
  if (app->pipeline) {
    gint64 duration = 0;
    if (gst_element_query_duration(app->pipeline, GST_FORMAT_TIME, &duration) &&
        duration > 0) {
      /* Milliseconds everywhere: player_position(), the seek clamp and
       * the control bar compare against app->duration in ms; storing the
       * raw nanoseconds made every clamp and slider ratio wrong. */
      gint64 ms = duration / GST_MSECOND;
      if (ms != app->duration) {
        app->duration = ms;
      printf("DURATION %" G_GINT64_FORMAT "\n", ms);
      }
    }
    gint64 position = player_position(app);
    if (position >= 0)
      printf("POSITION %" G_GINT64_FORMAT "\n", position);
    fflush(stdout);
  }
  return G_SOURCE_CONTINUE;
}

static void post_command(App *app, const gchar *name, gdouble seconds) {
  GstStructure *structure = gst_structure_new_empty(name);
  if (seconds >= 0.0)
    gst_structure_set(structure, "seconds", G_TYPE_DOUBLE, seconds, NULL);
  gst_element_post_message(
      app->pipeline,
      gst_message_new_application(GST_OBJECT(app->pipeline), structure));
}

static gpointer read_commands(gpointer data) {
  App *app = data;
  char line[256];
  while (fgets(line, sizeof line, stdin)) {
    char *text = line;
    while (*text == ' ' || *text == '\t')
      text++;
    size_t len = strlen(text);
    while (len > 0 && (text[len - 1] == '\n' || text[len - 1] == '\r' ||
                       text[len - 1] == ' '))
      text[--len] = '\0';
    if (!strcmp(text, "pause")) {
      post_command(app, "dexp-pause", -1.0);
    } else if (!strcmp(text, "resume")) {
      post_command(app, "dexp-resume", -1.0);
    } else if (!strncmp(text, "seek ", 5)) {
      post_command(app, "dexp-seek", atof(text + 5));
    } else if (!strncmp(text, "volume ", 7)) {
      post_command(app, "dexp-volume", atof(text + 7));
    } else if (!strcmp(text, "stop")) {
      post_command(app, "dexp-stop", -1.0);
    } else if (!strcmp(text, "quit")) {
      quit_main(app);
    }
  }
  return NULL;
}

/* ----------------------------------------------------------------- card -- */

static gboolean notice_finished(gpointer data) {
  App *app = data;
  if (app->window)
    DestroyWindow(app->window);
  return G_SOURCE_REMOVE;
}

static int run_notice(const char *code) {
  (void)code;
  App app;
  memset(&app, 0, sizeof app);
  g_app = &app;
  app.notice = TRUE;
  app.window = create_window(&app, L" ");
  if (!app.window) {
    fprintf(stderr, "cannot create the notice window\n");
    return 3;
  }
  InvalidateRect(app.window, NULL, TRUE);
  app.loop = g_main_loop_new(NULL, FALSE);
  g_timeout_add(10, pump_messages, &app);
  /* The receiver shows the sender's own error as well; the card is a hint,
   * not a playback state, so it dismisses itself. */
  g_timeout_add_seconds(12, notice_finished, &app);
  printf("READY\n");
  fflush(stdout);
  g_main_loop_run(app.loop);
  g_main_loop_unref(app.loop);
  if (app.window)
    DestroyWindow(app.window);
  release_control_resources(&app);
  if (app.title_font)
    DeleteObject(app.title_font);
  if (app.body_font)
    DeleteObject(app.body_font);
  if (app.hint_font)
    DeleteObject(app.hint_font);
  return 0;
}

/* ----------------------------------------------------------------- main -- */

int main(int argc, char **argv) {
  g_t0 = g_get_monotonic_time();
  setvbuf(stdout, NULL, _IOLBF, 0);
  SetProcessDPIAware();
  /* The receiver gives the player its own console; it must not be visible. */
  HWND console = GetConsoleWindow();
  if (console)
    ShowWindow(console, SW_HIDE);

  const char *uri = NULL;
  const char *notice = NULL;
  const char *audio_device = NULL;
  gboolean check = FALSE;
  gboolean wait = FALSE;
  gdouble start = 0.0;
  for (int i = 1; i < argc; i++) {
    if (!strncmp(argv[i], "--start=", 8)) {
      start = atof(argv[i] + 8);
    } else if (!strncmp(argv[i], "--notice=", 9)) {
      notice = argv[i] + 9;
    } else if (!strncmp(argv[i], "--audio-device=", 15)) {
      audio_device = argv[i] + 15;
    } else if (!strcmp(argv[i], "--check")) {
      check = TRUE;
    } else if (!strcmp(argv[i], "--wait")) {
      wait = TRUE;
    } else if (!uri) {
      uri = argv[i];
    }
  }
  if (notice)
    return run_notice(notice);
  if (!uri) {
    fprintf(stderr,
            "usage: %s <url> [--start=<seconds>] [--audio-device=<id>] "
            "[--check] [--wait]\n",
            argv[0]);
    return 2;
  }

  App app;
  memset(&app, 0, sizeof app);
  g_app = &app;
  app.start = start;
  app.check = check;
  app.wait = wait;
  app.layout_dirty = TRUE;
  app.volume = 1.0;

  /* The window needs no GStreamer work, so it goes up before the plugin
   * registry is loaded: the TV reacts the moment the phone sends the cast. */
  if (!check) {
    app.window = create_window(&app, L" ");
    if (!app.window) {
      fprintf(stderr, "cannot create the video window\n");
      return 3;
    }
    mark("handle");
  }

  gst_init(&argc, &argv);
  mark("gst-init");

  app.pipeline = gst_element_factory_make("playbin3", "dexp");
  if (!app.pipeline)
    app.pipeline = gst_element_factory_make("playbin", "dexp");
  if (!app.pipeline) {
    fprintf(stderr, "no playbin3/playbin element\n");
    return 3;
  }
  g_signal_connect(app.pipeline, "source-setup",
                   G_CALLBACK(relax_certificate), NULL);
  g_object_set(app.pipeline, "uri", uri, NULL);

  if (check) {
    GstElement *video = gst_element_factory_make("fakesink", "check-video");
    GstElement *audio = gst_element_factory_make("fakesink", "check-audio");
    if (video)
      g_object_set(video, "sync", TRUE, NULL);
    if (audio)
      g_object_set(audio, "sync", TRUE, NULL);
    if (video)
      g_object_set(app.pipeline, "video-sink", video, NULL);
    if (audio)
      g_object_set(app.pipeline, "audio-sink", audio, NULL);
  } else {
    app.video_sink = make_video_sink(&app);
    if (!app.video_sink) {
      fprintf(stderr, "no usable video sink\n");
      return 3;
    }
    g_object_set(app.pipeline, "video-sink", app.video_sink, NULL);
    GstElement *audio = make_audio_sink(audio_device);
    if (audio)
      g_object_set(app.pipeline, "audio-sink", audio, NULL);
  }

  GstBus *bus = gst_element_get_bus(app.pipeline);
  gst_bus_add_watch(bus, bus_message, &app);
  gst_object_unref(bus);
  app.loop = g_main_loop_new(NULL, FALSE);
  g_timeout_add(10, pump_messages, &app);

  /* Preroll runs on the main loop: blocking here would starve the window
   * messages the Direct3D sink needs, so the window stayed black and frozen
   * until the timeout. The seek and PLAYING happen on ASYNC_DONE, once the
   * HLS demuxer knows the playlist. */
  gst_element_set_state(app.pipeline, GST_STATE_PAUSED);
  mark("paused");

  printf("READY\n");
  fflush(stdout);

  g_timeout_add(200, print_status, &app);
  g_timeout_add(200, bar_tick, &app);
  g_timeout_add(120, pointer_tick, &app);
  g_thread_new("control", read_commands, &app);

  g_main_loop_run(app.loop);

  gst_element_set_state(app.pipeline, GST_STATE_NULL);
  gst_object_unref(app.pipeline);
  g_main_loop_unref(app.loop);
  if (app.window)
    DestroyWindow(app.window);
  release_control_resources(&app);
  if (app.title_font)
    DeleteObject(app.title_font);
  if (app.body_font)
    DeleteObject(app.body_font);
  if (app.hint_font)
    DeleteObject(app.hint_font);
  return 0;
}
