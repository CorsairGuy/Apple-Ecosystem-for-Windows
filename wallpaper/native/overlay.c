/* Shared visual overlay. See overlay.h for the contract.
 *
 * The clock digits are drawn from this file's own rounded path outlines; no
 * Apple font file or outline is used. Auxiliary text (date, track metadata)
 * uses the installed Segoe UI family. The card and glyphs are composed into a
 * premultiplied layered surface. Digits, the card and the player controls use
 * a configurable glass material (see `glass.*` in overlay.ini): the reduced
 * frame the decoder publishes is frosted and sampled through a signed-distance
 * refraction profile, with chromatic aberration, an edge ramp and key/fill
 * highlights. The two profiles are independent.
 */
#define UNICODE
#define _UNICODE
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <winnls.h>
#include <gdiplus.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <math.h>
#include <limits.h>

#include "overlay.h"
#include "glass.h"

#define OVERLAY_CLASS L"AppleEcosystemOverlay"
#define CONFIG_NAME L"overlay.ini"
#define STATE_NAME L"overlay\\now-playing.ini"
#define SAVER_OVERLAY_PROPERTY L"AppleEcosystem.SaverGlassOverlay"

typedef struct {
  int clock, date, music, progress;
  int on_saver, on_mirroring, on_player;
  int hour24;
  int transition_ms;
  int opacity;
  GlassMaterial glass_clock;
  GlassMaterial glass_buttons;
  GlassMaterial glass_panel;
  wchar_t locale[LOCALE_NAME_MAX_LENGTH];
  int timezone_minutes; /* INT_MIN = system local time */
} Settings;

typedef struct {
  wchar_t title[512], artist[512], album[512], cover[MAX_PATH * 2];
  int playing;
  long long position_ms, duration_ms;
} NowPlaying;

/* The outline of one digit, rasterised once and cached by character and pixel
 * size: coverage plus a signed distance in full-resolution pixels. */
typedef struct GlassGlyph {
  wchar_t ch;
  int key;
  int width, height;       /* half-resolution mask */
  int full_width, full_height;
  float left, top;         /* offset from the glyph origin to the mask box */
  unsigned char *coverage;
  /* The distance field and the measured stroke are kept with the glyph: a
   * material render then only shades, it does not rebuild the geometry. */
  struct GlassShape *shape;
  float thickness, cap_height;
  /* Soft drop shadow: a blurred, padded copy of the coverage in premultiplied
   * black. The real clock reads against any picture because of it. */
  unsigned char *shadow;
  int shadow_width, shadow_height, shadow_pad;
  struct GlassGlyph *next;
} GlassGlyph;

typedef struct Overlay {
  HWND hwnd, owner;
  int context;
  int x, y, w, h;
  UINT dpi;
  HDC dc;
  HBITMAP dib;
  void *bits;
  int surface_w, surface_h;
  Settings settings;
  NowPlaying music;
  wchar_t current[64], previous[64], date[128];
  ULONGLONG changed_at;
  int started;
  int visible;
  GpImage *cover;
  wchar_t cover_path[MAX_PATH * 2];
  ULONGLONG settings_hash, music_hash;
  ULONGLONG last_settings_read, last_music_read;
  SRWLOCK frame_lock;
  unsigned char *frame_pixels;
  int frame_w, frame_h;
  unsigned frame_serial;
  GlassFrost glass_text_frost;
  GlassFrost glass_ui_frost;
  GlassFrost glass_panel_frost;
  GlassGlyph *glass_glyphs;
  GlassRenderer *glass_clock_renderer;
  GlassRenderer *glass_ui_renderer;
  GlassRenderer *glass_panel_renderer;
  /* Fullscreen music player: hit areas from the last paint, a pause asked for
   * on this screen, and the track it was dismissed for. */
  GlassBackdrop glass_panel_backdrop;
  /* The digits as the video thread shades them. `clock_layers` is built during
   * a paint and read by the video thread under `clock_lock`; the mask buffers
   * belong to the glyph cache and outlive every read. */
  SRWLOCK clock_lock;
  /* A paint builds the list here and publishes it under the lock, so the video
   * thread never reads a half-written frame. */
  GlassGpuLayer clock_build[12];
  float clock_build_clip[4];
  int clock_build_count;
  GlassGpuLayer clock_layers[12];
  float clock_clip[4];
  int clock_count;
  int gpu_clock;
  /* Signature of the last painted picture; equal means nothing to redraw. */
  unsigned long long paint_key;
  /* Whether the layered window currently carries anything. With the digits on
   * the GPU and no card and no date there is nothing to show, and a full
   * surface UpdateLayeredWindow in front of the video is compositor work for
   * an empty layer. */
  int layer_presented;
  RECT music_previous, music_play, music_next, music_progress, music_close;
  int music_hover_control, music_pressed_control, music_tracking_mouse;
  /* One spring transition per transport control, so a hover does not wait for
   * the pressed animation and vice versa. Times are seconds; the spring is the
   * one recovered from SwiftUI (see glass_ios_metrics.h). */
  GlassInteractionTiming music_timing;
  GlassStateTransition music_state[6];
  int music_paused;
  int music_hidden;
  wchar_t music_key[1024];
} Overlay;

/* Protects the saver property and the Overlay lifetime while the video thread
 * publishes a frame. Individual frame buffers have their own lock. */
static SRWLOCK saver_registry_lock = SRWLOCK_INIT;

void overlay_publish_saver_frame(HWND saver, const void *pixels, int width,
                                 int height, int stride) {
  if (!saver || !pixels || width <= 0 || height <= 0 || width > 16384 ||
      height > 16384 || stride < width * 4) return;
  size_t bytes = (size_t)width * (size_t)height * 4;
  if (bytes > 128u * 1024u * 1024u) return;
  unsigned char *copy = (unsigned char *)malloc(bytes);
  if (!copy) return;
  for (int y = 0; y < height; y++) {
    memcpy(copy + (size_t)y * width * 4,
           (const unsigned char *)pixels + (size_t)y * stride, (size_t)width * 4);
    /* Video BGRA is an opaque backdrop; decoder alpha is not meaningful. */
    for (int x = 0; x < width; x++) copy[((size_t)y * width + x) * 4 + 3] = 255;
  }
  AcquireSRWLockShared(&saver_registry_lock);
  HWND overlay = (HWND)GetPropW(saver, SAVER_OVERLAY_PROPERTY);
  Overlay *o = overlay ? (Overlay *)GetWindowLongPtrW(overlay, GWLP_USERDATA) : NULL;
  if (o && (o->context == OVERLAY_SAVER || o->context == OVERLAY_MUSIC)) {
    AcquireSRWLockExclusive(&o->frame_lock);
    unsigned char *old = o->frame_pixels;
    o->frame_pixels = copy; o->frame_w = width; o->frame_h = height;
    o->frame_serial++;
    ReleaseSRWLockExclusive(&o->frame_lock);
    free(old); copy = NULL;
  }
  ReleaseSRWLockShared(&saver_registry_lock);
  free(copy);
}

static ULONG_PTR gdiplus_token;
static int gdiplus_ready;
static wchar_t private_face[LF_FACESIZE];
static void *private_font_data;
static GpFontCollection *private_fonts;

static void copy_wide(wchar_t *dst, size_t cap, const wchar_t *src);
static void app_path(wchar_t *out, size_t cap, const wchar_t *leaf);
static void format_clock_time(long long ms, wchar_t *out, size_t cap);

static void *read_file_bytes(const wchar_t *path, DWORD *size_out) {
  HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, NULL);
  if (file == INVALID_HANDLE_VALUE) return NULL;
  LARGE_INTEGER size;
  if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || size.QuadPart > 8 * 1024 * 1024) {
    CloseHandle(file);
    return NULL;
  }
  DWORD bytes = (DWORD)size.QuadPart;
  void *data = malloc(bytes);
  DWORD read = 0;
  if (!data || !ReadFile(file, data, bytes, &read, NULL) || read != bytes) {
    free(data);
    CloseHandle(file);
    return NULL;
  }
  CloseHandle(file);
  if (size_out) *size_out = bytes;
  return data;
}

/* Optional private font for the date and track metadata. It is read from the
 * app data folder and kept in this process; nothing is installed system-wide.
 * The large clock digits never use it: they remain the paths below. */
static void load_private_font(void) {
  if (private_fonts) return;
  wchar_t path[MAX_PATH * 2] = {0};
  const wchar_t *override = _wgetenv(L"APPLE_OVERLAY_FONT");
  if (override && *override) {
    copy_wide(path, MAX_PATH * 2, override);
  } else {
    app_path(path, MAX_PATH * 2, L"wallpaper\\clock-font.ttf");
  }
  DWORD bytes = 0;
  void *data = read_file_bytes(path, &bytes);
  if (!data && !override) {
    app_path(path, MAX_PATH * 2, L"wallpaper\\clock-font.otf");
    data = read_file_bytes(path, &bytes);
  }
  if (!data) return;
  if (GdipNewPrivateFontCollection(&private_fonts) != Ok || !private_fonts) {
    free(data);
    private_fonts = NULL;
    return;
  }
  if (GdipPrivateAddMemoryFont(private_fonts, data, (INT)bytes) != Ok) {
    GdipDeletePrivateFontCollection(&private_fonts);
    free(data);
    return;
  }
  INT count = 0;
  if (GdipGetFontCollectionFamilyCount(private_fonts, &count) != Ok || count < 1) {
    GdipDeletePrivateFontCollection(&private_fonts);
    free(data);
    return;
  }
  GpFontFamily *families[1] = {0};
  INT found = 0;
  if (GdipGetFontCollectionFamilyList(private_fonts, 1, families, &found) != Ok || found < 1 ||
      !families[0]) {
    GdipDeletePrivateFontCollection(&private_fonts);
    free(data);
    return;
  }
  GpFontFamily *family = families[0];
  if (GdipGetFamilyName(family, private_face, LANG_NEUTRAL) != Ok) private_face[0] = 0;
  GdipDeleteFontFamily(family);
  private_font_data = data;
}

static void ensure_gdiplus(void) {
  if (gdiplus_ready) return;
  GdiplusStartupInput input;
  memset(&input, 0, sizeof input);
  input.GdiplusVersion = 1;
  if (GdiplusStartup(&gdiplus_token, &input, NULL) == Ok) {
    gdiplus_ready = 1;
    load_private_font();
  }
}

static void copy_wide(wchar_t *dst, size_t cap, const wchar_t *src) {
  if (!cap) return;
  if (!src) src = L"";
  wcsncpy(dst, src, cap - 1);
  dst[cap - 1] = 0;
}

static unsigned long long hash_text(const wchar_t *text) {
  unsigned long long hash = 1469598103934665603ULL;
  for (const wchar_t *p = text; p && *p; p++) {
    hash ^= (unsigned)(*p);
    hash *= 1099511628211ULL;
  }
  return hash;
}

static wchar_t *read_file_utf8(const wchar_t *path, DWORD *size_out) {
  HANDLE file = CreateFileW(path, GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (file == INVALID_HANDLE_VALUE) return NULL;
  LARGE_INTEGER size;
  if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || size.QuadPart > 1024 * 1024) {
    CloseHandle(file);
    return NULL;
  }
  DWORD bytes = (DWORD)size.QuadPart;
  char *raw = (char *)malloc(bytes + 1);
  if (!raw) { CloseHandle(file); return NULL; }
  DWORD read = 0;
  BOOL ok = ReadFile(file, raw, bytes, &read, NULL);
  CloseHandle(file);
  if (!ok) { free(raw); return NULL; }
  raw[read] = 0;
  int wide_len = MultiByteToWideChar(CP_UTF8, 0, raw, (int)read, NULL, 0);
  wchar_t *text = (wchar_t *)calloc((size_t)wide_len + 1, sizeof(wchar_t));
  if (text && wide_len > 0)
    MultiByteToWideChar(CP_UTF8, 0, raw, (int)read, text, wide_len);
  free(raw);
  if (size_out) *size_out = (DWORD)wide_len;
  return text;
}

static void app_path(wchar_t *out, size_t cap, const wchar_t *leaf) {
  wchar_t base[MAX_PATH] = {0};
  DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
  if (!n) copy_wide(base, MAX_PATH, L".");
  _snwprintf(out, cap, L"%ls\\AppleEcosystem\\%ls", base, leaf);
  out[cap - 1] = 0;
}

static int parse_bool(const wchar_t *value, int fallback) {
  if (!value) return fallback;
  if (!_wcsicmp(value, L"1") || !_wcsicmp(value, L"true") || !_wcsicmp(value, L"yes") ||
      !_wcsicmp(value, L"on"))
    return 1;
  if (!_wcsicmp(value, L"0") || !_wcsicmp(value, L"false") || !_wcsicmp(value, L"no") ||
      !_wcsicmp(value, L"off"))
    return 0;
  return fallback;
}

static void trim(wchar_t **text) {
  while (**text == L' ' || **text == L'\t' || **text == L'\r' || **text == L'\n') (*text)++;
  wchar_t *end = *text + wcslen(*text);
  while (end > *text && (end[-1] == L' ' || end[-1] == L'\t' || end[-1] == L'\r' ||
                         end[-1] == L'\n'))
    *--end = 0;
}

static void glass_defaults(GlassMaterial *material, int buttons) {
  glass_material_init(material, buttons ? GLASS_STYLE_CLEAR : GLASS_STYLE_FROSTED);
}

/* Forwards one `glass.clock.*` or `glass.buttons.*` key to the library, which
 * owns the parameter names and their ranges. */
static void glass_set(GlassMaterial *material, const wchar_t *prefix,
                      const wchar_t *key, const wchar_t *value) {
  size_t length = wcslen(prefix);
  char name[64] = {0};
  char text[64] = {0};
  if (_wcsnicmp(key, prefix, length)) return;
  WideCharToMultiByte(CP_UTF8, 0, key + length, -1, name, (int)sizeof name - 1,
                      NULL, NULL);
  WideCharToMultiByte(CP_UTF8, 0, value, -1, text, (int)sizeof text - 1, NULL,
                      NULL);
  /* A preset resets the profile; later keys in the same file refine it. */
  if (!strcmp(name, "style")) {
    int style = GLASS_STYLE_FROSTED;
    if (!_stricmp(text, "clear")) style = GLASS_STYLE_CLEAR;
    else if (!_stricmp(text, "legacy")) style = GLASS_STYLE_LEGACY;
    else if (!_stricmp(text, "aod")) style = GLASS_STYLE_AOD;
    glass_material_init(material, style);
    return;
  }
  glass_material_set(material, name, text);
}
static unsigned long long hash_memory(const void *data, size_t size) {
  const unsigned char *bytes = (const unsigned char *)data;
  unsigned long long hash = 1469598103934665603ull;
  for (size_t i = 0; i < size; i++) {
    hash ^= bytes[i];
    hash *= 1099511628211ull;
  }
  return hash;
}

static void settings_defaults(Settings *s) {
  memset(s, 0, sizeof *s);
  /* The clock matches the macOS reference: a bright frosted body. The player
   * controls use the clearer Liquid Glass profile. `glass.clock.style` switches
   * either profile at runtime. */
  glass_defaults(&s->glass_clock, 0);
  glass_defaults(&s->glass_buttons, 1);
  glass_defaults(&s->glass_panel, 1);
  /* The panel is the same clear family as the controls but wider and softer:
   * a card has no crisp 1 px rim to protect. */
  s->glass_panel.face_opacity = 0.34f;
  s->glass_panel.blur_radius = 46.0f;
  s->glass_panel.edge_light = 0.55f;
  s->glass_panel.edge_clarity = 0.70f;
  s->glass_panel.key_highlight = 0.70f;
  s->glass_panel.ring_shadow = 0.30f;
  s->glass_panel.edge_start = -7.0f;
  s->glass_panel.edge_end = -2.0f;
  s->clock = 1;
  s->date = 1;
  s->music = 1;
  s->progress = 1;
  s->on_saver = 1;
  s->on_mirroring = 1;
  s->on_player = 1;
  s->hour24 = -1;
  s->transition_ms = 560;
  s->opacity = 245;
  s->timezone_minutes = INT_MIN;
}

static void read_settings(Settings *s) {
  wchar_t path[MAX_PATH * 2];
  const wchar_t *override = _wgetenv(L"APPLE_OVERLAY_CONFIG");
  if (override && *override)
    copy_wide(path, MAX_PATH * 2, override);
  else
    app_path(path, MAX_PATH * 2, CONFIG_NAME);
  wchar_t *text = read_file_utf8(path, NULL);
  if (!text) {
    /* The settings window writes the file beside wallpaper.ini. */
    app_path(path, MAX_PATH * 2, L"wallpaper\\overlay.ini");
    text = read_file_utf8(path, NULL);
  }
  if (!text) return;
  for (wchar_t *line = text; line && *line;) {
    wchar_t *next = wcschr(line, L'\n');
    if (next) *next++ = 0;
    wchar_t *p = line;
    trim(&p);
    if (*p && *p != L'#' && *p != L';') {
      wchar_t *eq = wcschr(p, L'=');
      if (eq) {
        *eq = 0;
        wchar_t *key = p, *value = eq + 1;
        trim(&key);
        trim(&value);
        if (!_wcsicmp(key, L"clock")) s->clock = parse_bool(value, s->clock);
        else if (!_wcsicmp(key, L"date")) s->date = parse_bool(value, s->date);
        else if (!_wcsicmp(key, L"music")) s->music = parse_bool(value, s->music);
        else if (!_wcsicmp(key, L"progress")) s->progress = parse_bool(value, s->progress);
        else if (!_wcsicmp(key, L"on_saver")) s->on_saver = parse_bool(value, s->on_saver);
        else if (!_wcsicmp(key, L"on_mirroring"))
          s->on_mirroring = parse_bool(value, s->on_mirroring);
        else if (!_wcsicmp(key, L"on_player")) s->on_player = parse_bool(value, s->on_player);
        else if (!_wcsicmp(key, L"hour24")) {
          if (!_wcsicmp(value, L"auto")) s->hour24 = -1;
          else s->hour24 = parse_bool(value, s->hour24);
        } else if (!_wcsicmp(key, L"transition_ms")) {
          int value_ms = _wtoi(value);
          if (value_ms >= 120 && value_ms <= 2000) s->transition_ms = value_ms;
        } else if (!_wcsicmp(key, L"opacity")) {
          int value_alpha = _wtoi(value);
          if (value_alpha >= 40 && value_alpha <= 255) s->opacity = value_alpha;
        } else if (!_wcsicmp(key, L"locale")) {
          copy_wide(s->locale, LOCALE_NAME_MAX_LENGTH, value);
        } else if (!_wcsicmp(key, L"timezone_minutes")) {
          if (!_wcsicmp(value, L"auto")) s->timezone_minutes = INT_MIN;
          else if (*value) s->timezone_minutes = _wtoi(value);
        } else if (!_wcsnicmp(key, L"glass.", 6)) {
          glass_set(&s->glass_clock, L"glass.clock.", key, value);
          glass_set(&s->glass_buttons, L"glass.buttons.", key, value);
          glass_set(&s->glass_panel, L"glass.panel.", key, value);
        }
      }
    }
    line = next;
  }
  free(text);
}

static void read_now_playing(NowPlaying *m) {
  wchar_t path[MAX_PATH * 2];
  const wchar_t *override = _wgetenv(L"APPLE_NOW_PLAYING");
  if (override && *override)
    copy_wide(path, MAX_PATH * 2, override);
  else
    app_path(path, MAX_PATH * 2, STATE_NAME);
  wchar_t *text = read_file_utf8(path, NULL);
  memset(m, 0, sizeof *m);
  if (!text) return;
  for (wchar_t *line = text; line && *line;) {
    wchar_t *next = wcschr(line, L'\n');
    if (next) *next++ = 0;
    wchar_t *p = line;
    trim(&p);
    wchar_t *eq = wcschr(p, L'=');
    if (eq) {
      *eq = 0;
      wchar_t *key = p, *value = eq + 1;
      trim(&key);
      trim(&value);
      if (!_wcsicmp(key, L"title")) copy_wide(m->title, 512, value);
      else if (!_wcsicmp(key, L"artist")) copy_wide(m->artist, 512, value);
      else if (!_wcsicmp(key, L"album")) copy_wide(m->album, 512, value);
      else if (!_wcsicmp(key, L"cover")) copy_wide(m->cover, MAX_PATH * 2, value);
      else if (!_wcsicmp(key, L"playing")) m->playing = parse_bool(value, 0);
      else if (!_wcsicmp(key, L"position_ms")) m->position_ms = _wtoi64(value);
      else if (!_wcsicmp(key, L"duration_ms")) m->duration_ms = _wtoi64(value);
    }
    line = next;
  }
  free(text);
}

static void system_time_for(const Settings *s, SYSTEMTIME *out) {
  if (s->timezone_minutes == INT_MIN) {
    GetLocalTime(out);
    return;
  }
  SYSTEMTIME utc;
  GetSystemTime(&utc);
  FILETIME file;
  if (!SystemTimeToFileTime(&utc, &file)) {
    GetLocalTime(out);
    return;
  }
  ULARGE_INTEGER ticks;
  ticks.LowPart = file.dwLowDateTime;
  ticks.HighPart = file.dwHighDateTime;
  ticks.QuadPart += (LONGLONG)s->timezone_minutes * 60LL * 10000000LL;
  file.dwLowDateTime = ticks.LowPart;
  file.dwHighDateTime = ticks.HighPart;
  if (!FileTimeToSystemTime(&file, out)) GetLocalTime(out);
}

static void ensure_surface(Overlay *o) {
  if (o->dc && o->surface_w == o->w && o->surface_h == o->h) return;
  /* Delete the DC first: it deselects the bitmap, so the bitmap can then be
   * deleted instead of leaking on every resolution change. */
  if (o->dc) DeleteDC(o->dc);
  if (o->dib) DeleteObject(o->dib);
  o->dib = NULL;
  o->dc = NULL;
  o->bits = NULL;
  o->surface_w = o->surface_h = 0;
  if (o->w < 1 || o->h < 1) return;
  HDC screen = GetDC(NULL);
  if (!screen) return;
  o->dc = CreateCompatibleDC(screen);
  BITMAPINFO bi;
  memset(&bi, 0, sizeof bi);
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = o->w;
  bi.bmiHeader.biHeight = -o->h;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  o->dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &o->bits, NULL, 0);
  ReleaseDC(NULL, screen);
  if (o->dib && o->bits) {
    SelectObject(o->dc, o->dib);
    o->surface_w = o->w;
    o->surface_h = o->h;
  }
}

static void free_cover(Overlay *o) {
  if (o->cover) GdipDisposeImage(o->cover);
  o->cover = NULL;
  o->cover_path[0] = 0;
}

static void sync_cover(Overlay *o) {
  if (!_wcsicmp(o->cover_path, o->music.cover)) return;
  free_cover(o);
  if (!o->music.cover[0]) return;
  ensure_gdiplus();
  if (!gdiplus_ready) return;
  if (GdipLoadImageFromFile(o->music.cover, &o->cover) == Ok) {
    copy_wide(o->cover_path, MAX_PATH * 2, o->music.cover);
  } else {
    o->cover = NULL;
  }
}

/* A rounded rectangle as a GDI+ path, shared by the card and the cover clip. */
static GpPath *rounded_path(float x, float y, float w, float h, float radius) {
  GpPath *path = NULL;
  if (GdipCreatePath(FillModeAlternate, &path) != Ok) return NULL;
  float d = radius * 2;
  GdipAddPathArc(path, x, y, d, d, 180, 90);
  GdipAddPathArc(path, x + w - d, y, d, d, 270, 90);
  GdipAddPathArc(path, x + w - d, y + h - d, d, d, 0, 90);
  GdipAddPathArc(path, x, y + h - d, d, d, 90, 90);
  GdipClosePathFigure(path);
  return path;
}

static void draw_text(GpGraphics *g, const wchar_t *text, const wchar_t *face, float size,
                      GpRectF rect, int align, int alpha, int ellipsis, int bold) {
  if (!text || !*text || alpha <= 0 || size < 1) return;
  GpFontFamily *family = NULL;
  GpFont *font = NULL;
  GpStringFormat *format = NULL;
  GpBrush *brush = NULL;
  if (private_face[0] && !_wcsicmp(face, L"Segoe UI")) face = private_face;
  if (GdipCreateFontFamilyFromName(face, NULL, &family) != Ok || !family) {
    if (GdipCreateFontFamilyFromName(L"Segoe UI", NULL, &family) != Ok || !family) return;
  }
  if (GdipCreateFont(family, size, bold ? FontStyleBold : FontStyleRegular, UnitPixel, &font) !=
      Ok) {
    GdipDeleteFontFamily(family);
    return;
  }
  GdipCreateStringFormat(0, LANG_NEUTRAL, &format);
  if (format) {
    GdipSetStringFormatAlign(format, align);
    GdipSetStringFormatLineAlign(format, StringAlignmentCenter);
    GdipSetStringFormatFlags(format, StringFormatFlagsNoWrap | StringFormatFlagsNoClip);
    if (ellipsis) GdipSetStringFormatTrimming(format, StringTrimmingEllipsisCharacter);
  }
  GdipCreateSolidFill((ARGB)alpha << 24 | 0x00FFFFFF, &brush);
  if (brush) {
    GdipDrawString(g, text, -1, font, &rect, format, brush);
    GdipDeleteBrush(brush);
  }
  if (format) GdipDeleteStringFormat(format);
  GdipDeleteFont(font);
  GdipDeleteFontFamily(family);
}

/* A closed rounded rectangle, used as an outer contour or counter. */

static void add_round_rect(GpPath *p, float x, float y, float w, float h, float r) {
  const float k = 0.55228475f;
  if (r > w * .5f) r = w * .5f;
  if (r > h * .5f) r = h * .5f;
  GdipStartPathFigure(p);
  GdipAddPathLine(p, x+r,y, x+w-r,y);
  GdipAddPathBezier(p,x+w-r,y,x+w-r+k*r,y,x+w,y+r-k*r,x+w,y+r);
  GdipAddPathLine(p,x+w,y+r,x+w,y+h-r);
  GdipAddPathBezier(p,x+w,y+h-r,x+w,y+h-r+k*r,x+w-r+k*r,y+h,x+w-r,y+h);
  GdipAddPathLine(p,x+w-r,y+h,x+r,y+h);
  GdipAddPathBezier(p,x+r,y+h,x+r-k*r,y+h,x,y+h-r+k*r,x,y+h-r);
  GdipAddPathLine(p,x,y+h-r,x,y+r);
  GdipAddPathBezier(p,x,y+r,x,y+r-k*r,x+r-k*r,y,x+r,y);
  GdipClosePathFigure(p);
}

#include "clock-outline.h"
#include "clock-union.h"

static GpPath *glass_silhouette(wchar_t ch, float size) {
  /* The separator is text too: the same text recipe and the same rim as a
   * digit. Two round dots, no control material. */
  if (ch == L':') {
    GpPath *p = NULL;
    if (GdipCreatePath(FillModeAlternate, &p) != Ok || !p) return NULL;
    for (int i = 0; i < 2; i++) {
      float cx = size * 0.18f, cy = size * (i ? 0.68f : 0.30f), r = size * 0.065f;
      if (GdipAddPathEllipse(p, cx - r, cy - r, r * 2.0f, r * 2.0f) != Ok) {
        GdipDeletePath(p);
        return NULL;
      }
    }
    return p;
  }
  if (ch == L'2' || ch == L'6' || ch == L'9') {
    unsigned digit=(unsigned)(ch-L'0');
    GpPath *p=NULL;
    if (GdipCreatePath(FillModeAlternate,&p)!=Ok || !p) return NULL;
    for (unsigned i=0;i<clock_digit_counts[digit];i++) {
      const ClockContour *c=&clock_digits[digit][i]; unsigned n=c->count;
      if (n>1 && c->points[0].x==c->points[n-1].x && c->points[0].y==c->points[n-1].y) n--;
      if (n<3) continue;
      GpPointF *pts=malloc(n*sizeof(*pts));
      if (!pts) { GdipDeletePath(p); return NULL; }
      for (unsigned j=0;j<n;j++) { pts[j].X=size*c->points[j].x/1000.f; pts[j].Y=size*c->points[j].y/1000.f; }
      GdipStartPathFigure(p); GdipAddPathClosedCurve2(p,pts,(INT)n,.15f); free(pts);
    }
    return p;
  }
  return clock_vector_glyph(ch,size);
}

/* --------------------------------------------------------------- glass -- */

/* The material itself lives in glass.c: this file only feeds it the decoded
 * frame, the digit outlines and the control shapes, and draws its output. */

static _Thread_local const GlassBackdrop *glass_clock_backdrop;
static _Thread_local const GlassBackdrop *glass_ui_backdrop;
static _Thread_local const GlassBackdrop *glass_panel_backdrop;

static void glass_free(Overlay *o) {
  if (o->glass_clock_renderer) glass_renderer_destroy(o->glass_clock_renderer);
  if (o->glass_ui_renderer) glass_renderer_destroy(o->glass_ui_renderer);
  if (o->glass_panel_renderer) glass_renderer_destroy(o->glass_panel_renderer);
  o->glass_clock_renderer = NULL;
  o->glass_ui_renderer = NULL;
  o->glass_panel_renderer = NULL;
  glass_frost_free(&o->glass_text_frost);
  glass_frost_free(&o->glass_ui_frost);
  glass_frost_free(&o->glass_panel_frost);
  GlassGlyph *glyph = o->glass_glyphs;
  while (glyph) {
    GlassGlyph *next = glyph->next;
    if (glyph->shape) glass_shape_free(glyph->shape);
    free(glyph->coverage);
    free(glyph->shadow);
    free(glyph);
    glyph = next;
  }
  o->glass_glyphs = NULL;
}

/* Rasterises one digit once per character and pixel size. The mask is kept at
 * full resolution so the material has a crisp edge to refract against; the
 * expensive part is the shading, and the renderer caches that. */
static int blur_clamp(int value, int limit) {
  if (value < 0) return 0;
  if (value >= limit) return limit - 1;
  return value;
}

/* One separable box blur on a single-channel mask; used once per glyph to make
 * the clock shadow, so a per-paint blur is never needed. */
static void blur_alpha(unsigned char *buffer, int width, int height, int radius) {
  if (radius < 1 || width < 1 || height < 1) return;
  unsigned char *temp = (unsigned char *)malloc((size_t)width * height);
  if (!temp) return;
  int window = radius * 2 + 1;
  for (int y = 0; y < height; y++) {
    const unsigned char *row = buffer + (size_t)y * width;
    unsigned char *out = temp + (size_t)y * width;
    int sum = 0;
    for (int i = -radius; i <= radius; i++) sum += row[blur_clamp(i, width)];
    for (int x = 0; x < width; x++) {
      out[x] = (unsigned char)(sum / window);
      sum += row[blur_clamp(x + radius + 1, width)] -
             row[blur_clamp(x - radius, width)];
    }
  }
  for (int x = 0; x < width; x++) {
    int sum = 0;
    for (int i = -radius; i <= radius; i++)
      sum += temp[(size_t)blur_clamp(i, height) * width + x];
    for (int y = 0; y < height; y++) {
      buffer[(size_t)y * width + x] = (unsigned char)(sum / window);
      sum += temp[(size_t)blur_clamp(y + radius + 1, height) * width + x] -
             temp[(size_t)blur_clamp(y - radius, height) * width + x];
    }
  }
  free(temp);
}

static GlassGlyph *glass_glyph_for(Overlay *o, wchar_t ch, float size) {
  int key = (int)(size + 0.5f);
  for (GlassGlyph *glyph = o->glass_glyphs; glyph; glyph = glyph->next)
    if (glyph->ch == ch && glyph->key == key) return glyph;
  GpPath *path = glass_silhouette(ch, size);
  if (!path) return NULL;
  GpRectF bounds;
  if (GdipGetPathWorldBounds(path, &bounds, NULL, NULL) != Ok) {
    GdipDeletePath(path);
    return NULL;
  }
  float pad = size * 0.055f + 4.0f;
  int full_w = (int)ceilf(bounds.Width + pad * 2.0f);
  int full_h = (int)ceilf(bounds.Height + pad * 2.0f);
  if (full_w < 2 || full_h < 2 || full_w > 4096 || full_h > 4096) {
    GdipDeletePath(path);
    return NULL;
  }
  unsigned char *pixels = (unsigned char *)calloc((size_t)full_w * full_h * 4, 1);
  GpBitmap *bitmap = NULL;
  GpGraphics *mask_g = NULL;
  GpSolidFill *white = NULL;
  GpMatrix *matrix = NULL;
  int ready = 0;
  if (pixels &&
      GdipCreateBitmapFromScan0(full_w, full_h, full_w * 4, PixelFormat32bppARGB,
                                pixels, &bitmap) == Ok && bitmap &&
      GdipGetImageGraphicsContext(bitmap, &mask_g) == Ok && mask_g &&
      GdipCreateSolidFill(0xFFFFFFFF, &white) == Ok && white &&
      GdipCreateMatrix(&matrix) == Ok && matrix) {
    GdipSetSmoothingMode(mask_g, SmoothingModeAntiAlias);
    GdipSetPixelOffsetMode(mask_g, PixelOffsetModeHalf);
    GdipTranslateMatrix(matrix, pad - bounds.X, pad - bounds.Y, MatrixOrderAppend);
    GdipTransformPath(path, matrix);
    GdipFillPath(mask_g, white, path);
    ready = 1;
  }
  if (white) GdipDeleteBrush(white);
  if (mask_g) GdipDeleteGraphics(mask_g);
  if (matrix) GdipDeleteMatrix(matrix);
  if (bitmap) GdipDisposeImage((GpImage *)bitmap);
  GdipDeletePath(path);
  if (!ready) {
    free(pixels);
    return NULL;
  }
  unsigned char *coverage = (unsigned char *)malloc((size_t)full_w * full_h);
  if (!coverage) {
    free(pixels);
    return NULL;
  }
  for (size_t i = 0; i < (size_t)full_w * full_h; i++)
    coverage[i] = pixels[i * 4 + 3];
  free(pixels);
  GlassGlyph *glyph = (GlassGlyph *)calloc(1, sizeof *glyph);
  if (!glyph) {
    free(coverage);
    return NULL;
  }
  glyph->ch = ch;
  glyph->key = key;
  glyph->width = full_w;
  glyph->height = full_h;
  glyph->full_width = full_w;
  glyph->full_height = full_h;
  glyph->left = bounds.X - pad;
  glyph->top = bounds.Y - pad;
  glyph->coverage = coverage;
  glyph->shape = glass_shape_create(glass_adapter_win32(), coverage, full_w, full_h, 1.0f);
  if (glyph->shape) glass_shape_metrics(glyph->shape, &glyph->thickness, &glyph->cap_height);
  /* Bake a soft shadow around the glyph once: black with a blurred alpha. */
  int shadow_pad = (int)(size * 0.030f + 6.0f);
  int shadow_w = full_w + shadow_pad * 2;
  int shadow_h = full_h + shadow_pad * 2;
  unsigned char *shadow = (unsigned char *)calloc((size_t)shadow_w * shadow_h * 4, 1);
  unsigned char *alpha = (unsigned char *)calloc((size_t)shadow_w * shadow_h, 1);
  if (shadow && alpha) {
    for (int y = 0; y < full_h; y++)
      memcpy(alpha + (size_t)(y + shadow_pad) * shadow_w + shadow_pad,
             coverage + (size_t)y * full_w, (size_t)full_w);
    int radius = (int)(size * 0.025f + 1.0f);
    blur_alpha(alpha, shadow_w, shadow_h, radius);
    blur_alpha(alpha, shadow_w, shadow_h, radius);
    /* The shadow is an outer one: the blurred alpha is masked by the glyph
     * itself, otherwise a transparent face shows the black blur through it and
     * the digits read grey instead of glass. */
    for (int y = 0; y < shadow_h; y++)
      for (int x = 0; x < shadow_w; x++) {
        int sx = x - shadow_pad, sy = y - shadow_pad;
        unsigned cover = 0;
        if (sx >= 0 && sy >= 0 && sx < full_w && sy < full_h)
          cover = coverage[(size_t)sy * full_w + sx];
        unsigned char value = alpha[(size_t)y * shadow_w + x];
        float outside = 1.0f - (float)cover / 255.0f;
        shadow[((size_t)y * shadow_w + x) * 4 + 3] =
            (unsigned char)((float)value * 0.42f * outside + 0.5f);
      }
    glyph->shadow = shadow;
    glyph->shadow_width = shadow_w;
    glyph->shadow_height = shadow_h;
    glyph->shadow_pad = shadow_pad;
  } else {
    free(shadow);
  }
  free(alpha);
  glyph->next = o->glass_glyphs;
  o->glass_glyphs = glyph;
  return glyph;
}

static unsigned long long glass_key(const void *data, size_t size) {
  const unsigned char *bytes = (const unsigned char *)data;
  unsigned long long hash = 1469598103934665603ull;
  for (size_t i = 0; i < size; i++) {
    hash ^= bytes[i];
    hash *= 1099511628211ull;
  }
  return hash;
}

/* Draws a cached material image with a global alpha, so the renderer never has
 * to re-render for a cross-fade. */
static void draw_glass_image(GpGraphics *g, const GlassImage *image, float x,
                             float y, float width, float height, int alpha) {
  if (!image || !image->pixels || alpha <= 0) return;
  GpBitmap *bitmap = NULL;
  if (GdipCreateBitmapFromScan0(image->width, image->height, image->width * 4,
                                PixelFormat32bppPARGB, image->pixels,
                                &bitmap) != Ok ||
      !bitmap)
    return;
  GpImageAttributes *attributes = NULL;
  if (alpha < 255 && GdipCreateImageAttributes(&attributes) == Ok && attributes) {
    REAL scale = (REAL)alpha / 255.0f;
    /* The image is premultiplied, so a fade scales every channel including
     * alpha; scaling alpha alone would darken out-of-gamut edges. */
    ColorMatrix matrix = {{{scale,0,0,0,0},{0,scale,0,0,0},{0,0,scale,0,0},
                           {0,0,0,scale,0},{0,0,0,0,1}}};
    GdipSetImageAttributesColorMatrix(attributes, ColorAdjustTypeDefault, TRUE,
                                      &matrix, NULL, ColorMatrixFlagsDefault);
    GdipDrawImageRectRect(g, (GpImage *)bitmap, x, y, width, height, 0, 0,
                          (REAL)image->width, (REAL)image->height, UnitPixel,
                          attributes, NULL, NULL);
  } else {
    GdipDrawImageRect(g, (GpImage *)bitmap, x, y, width, height);
  }
  if (attributes) GdipDisposeImageAttributes(attributes);
  GdipDisposeImage((GpImage *)bitmap);
}

static void draw_glyph_glass(Overlay *o, GpGraphics *g, wchar_t ch, float x,
                             float y, float size, int alpha, float offset_y) {
  if (!glass_clock_backdrop || alpha <= 0) return;
  GlassGlyph *glyph = glass_glyph_for(o, ch, size);
  if (!glyph || !glyph->shape) return;
  float origin_x = x + glyph->left;
  float origin_y = y + glyph->top;
  if (glyph->shadow) {
    GpBitmap *block = NULL;
    if (GdipCreateBitmapFromScan0(glyph->shadow_width, glyph->shadow_height,
                                  glyph->shadow_width * 4,
                                  PixelFormat32bppPARGB, glyph->shadow,
                                  &block) == Ok && block) {
      GdipDrawImageRect(g, (GpImage *)block,
                        origin_x - glyph->shadow_pad,
                        origin_y - glyph->shadow_pad + offset_y + size * 0.018f,
                        (float)glyph->shadow_width,
                        (float)glyph->shadow_height);
      GdipDisposeImage((GpImage *)block);
    }
  }
  struct {
    wchar_t ch;
    float size;
    float x, y;
  } shape = {ch, size, origin_x, origin_y + offset_y};
  /* The image is drawn at `origin_y + offset_y`, so the backdrop has to be
   * sampled from that same place: a rolled digit must not refract the picture
   * at the position it has left. The renderer keys on the origin, so only the
   * two digits that actually move are re-shaded. */
  const GlassImage *image = glass_renderer_shape(
      o->glass_clock_renderer, &o->settings.glass_clock, glyph->shape, origin_x,
      origin_y + offset_y, glass_key(&shape, sizeof shape));
  if (!image) return;
  draw_glass_image(g, image, origin_x, origin_y + offset_y,
                   (float)glyph->full_width, (float)glyph->full_height, alpha);
}

/* Draws a panel from a material the caller already resolved (and possibly
 * blended). `phase` quantises the transition so the renderer cache keeps one
 * image per visible step instead of rebuilding on every repaint. */
static int draw_glass_panel_material(GpGraphics *g, GlassRenderer *renderer,
                                     const GlassMaterial *base,
                                     const GlassMaterial *material, float x,
                                     float y, float width, float height,
                                     float radius, int state, int phase) {
  if (!renderer || !material || !material->enabled) return 0;
  struct {
    float x, y, w, h, r;
    int state, phase;
    const GlassMaterial *base;
  } shape = {x, y, width, height, radius, state, phase, base};
  const GlassImage *image = glass_renderer_round_rect(
      renderer, material, x, y, width, height, radius, 1.0f,
      glass_key(&shape, sizeof shape));
  if (!image) return 0;
  draw_glass_image(g, image, x, y, (float)image->width, (float)image->height, 255);
  return 1;
}

/* Describes one glyph for the GPU: the same mask buffers and the same measured
 * stroke the CPU path shades, plus where this frame puts it. */
static void record_clock_glyph(Overlay *o, wchar_t ch, float x, float y,
                               float size, int alpha, float offset_y) {
  if (alpha <= 0) return;
  int capacity = (int)(sizeof o->clock_build / sizeof o->clock_build[0]);
  if (o->clock_build_count >= capacity) return;
  GlassGlyph *glyph = glass_glyph_for(o, ch, size);
  if (!glyph || !glyph->shape) return;
  GlassGpuLayer *layer = &o->clock_build[o->clock_build_count];
  memset(layer, 0, sizeof *layer);
  layer->key = glyph->shape;
  layer->coverage = glass_shape_coverage(glyph->shape);
  layer->distance = glass_shape_distance(glyph->shape);
  if (!glass_shape_extent(glyph->shape, &layer->width, &layer->height)) return;
  if (!layer->coverage || !layer->distance) return;
  layer->origin_x = x + glyph->left;
  layer->origin_y = y + glyph->top + offset_y;
  layer->scale = 1.0f;
  layer->opacity = (float)alpha / 255.0f;
  layer->thickness = glyph->thickness;
  layer->cap_height = glyph->cap_height;
  layer->material = &o->settings.glass_clock;
  o->clock_build_count++;
}

static void draw_glyph(Overlay *o, GpGraphics *g, wchar_t ch, float x, float y,
                       float size, int alpha) {
  if (alpha <= 0) return;
  if (o->gpu_clock) {
    /* The video thread shades these digits into the saver frame itself; the
     * layered window leaves the pixels transparent. */
    record_clock_glyph(o, ch, x, y, size, alpha, 0.0f);
    return;
  }
  if (glass_clock_backdrop && o->glass_clock_renderer &&
      o->settings.glass_clock.enabled) {
    /* The digits are the frosted text material: the backdrop is sampled with
     * the refraction and aberration profiles, not painted over with a flat
     * translucent fill. */
    draw_glyph_glass(o, g, ch, x, y, size, alpha, 0.0f);
    return;
  }
  GpPath *path = glass_silhouette(ch, size);
  if (!path) return;
  GpMatrix *matrix = NULL;
  if (GdipCreateMatrix(&matrix) == Ok && matrix) {
    GdipTranslateMatrix(matrix, x, y, MatrixOrderAppend);
    GdipTransformPath(path, matrix);
    GdipDeleteMatrix(matrix);
  }
  /* Fallback when the decoder has not published a frame yet: the original
   * translucent gradient and outline. */
  GpRectF box = {x, y, size, size};
  GpPen *rim = NULL;
  GpLineGradient *body = NULL, *edge = NULL;
  ARGB top = ((ARGB)(alpha * 24 / 100) << 24) | 0x00FFF1E3;
  ARGB bottom = ((ARGB)(alpha * 12 / 100) << 24) | 0x00E8BCA2;
  if (GdipCreateLineBrushFromRect(&box, top, bottom, LinearGradientModeVertical,
                                  WrapModeTile, &body) == Ok && body)
    GdipFillPath(g, (GpBrush *)body, path);
  ARGB light = ((ARGB)(alpha * 90 / 100) << 24) | 0x00FFF8EF;
  ARGB shade = ((ARGB)(alpha * 55 / 100) << 24) | 0x00F1CFBA;
  if (GdipCreateLineBrushFromRect(&box, light, shade, LinearGradientModeVertical,
                                  WrapModeTile, &edge) == Ok && edge &&
      GdipCreatePen2((GpBrush *)edge, size * 0.008f, UnitPixel, &rim) == Ok && rim) {
    GdipSetPenLineJoin(rim, LineJoinRound);
    GdipDrawPath(g, rim, path);
  }
  if (rim) GdipDeletePen(rim);
  if (edge) GdipDeleteBrush(edge);
  if (body) GdipDeleteBrush(body);
  GdipDeletePath(path);
}

/* Short vertical exposure used only while a digit rolls: three samples
 * approximate the motion blur without requiring a GDI+ effect object. */
static void draw_glyph_motion(Overlay *o, GpGraphics *g, wchar_t ch, float x,
                              float y, float size, int alpha, float offset) {
  if (alpha <= 0) return;
  if (o->gpu_clock) {
    record_clock_glyph(o, ch, x, y, size, alpha, offset);
    return;
  }
  if (glass_clock_backdrop && o->glass_clock_renderer &&
      o->settings.glass_clock.enabled) {
    /* The cached material image is translated; no second render and no motion
     * samples are needed, which keeps the roll at the paint rate. */
    draw_glyph_glass(o, g, ch, x, y, size, alpha, offset);
    return;
  }
  int share = alpha / 3;
  if (share <= 0) return;
  for (int i = -1; i <= 1; i++)
    draw_glyph(o, g, ch, x, y + offset + (float)i * size * 0.025f, size, share);
}

static float glyph_advance(wchar_t ch) {
  if (ch == L'1') return 0.64f;
  if (ch >= L'0' && ch <= L'9') return 0.85f;
  if (ch == L':') return 0.36f;
  if (ch == L'.' || ch == L',') return 0.32f;
  return 0.40f;
}

static void draw_clock(Overlay *o, GpGraphics *g, ULONGLONG now) {
  /* The clock and date belong to the saver only. Other contexts may still
   * display their now-playing card when independently enabled. */
  if (o->context != OVERLAY_SAVER) return;
  if (!o->settings.clock && !o->settings.date) return;
  SYSTEMTIME st;
  system_time_for(&o->settings, &st);
#ifdef OVERLAY_PREVIEW
  {
    wchar_t forced[16];
    unsigned hour = 0, minute = 0;
    if (GetEnvironmentVariableW(L"PREVIEW_TIME", forced, 16) > 0 &&
        swscanf(forced, L"%u:%u", &hour, &minute) == 2) {
      st.wHour = (WORD)hour;
      st.wMinute = (WORD)minute;
    }
  }
#endif
  wchar_t time[64] = {0};
  wchar_t date[128] = {0};
  const wchar_t *locale = o->settings.locale[0] ? o->settings.locale : LOCALE_NAME_USER_DEFAULT;
  DWORD flags = 0;
  if (o->settings.hour24 == 1)
    flags = TIME_NOSECONDS | TIME_FORCE24HOURFORMAT;
  else if (o->settings.hour24 == 0) {
    if (!GetTimeFormatEx(locale, 0, &st, L"h:mm tt", time, 64)) GetTimeFormatEx(locale, 0, &st, NULL, time, 64);
  } else
    flags = TIME_NOSECONDS;
  if (!time[0]) GetTimeFormatEx(locale, flags, &st, NULL, time, 64);
  if (o->settings.date)
    GetDateFormatEx(locale, 0, &st, L"dddd, d MMMM", date, 128, NULL);

  int changed = !o->started || wcscmp(time, o->current) != 0;
  if (!o->started) {
    copy_wide(o->current, 64, time);
    copy_wide(o->previous, 64, time);
    copy_wide(o->date, 128, date);
    o->started = 1;
    o->changed_at = 0;
  } else if (changed) {
    copy_wide(o->previous, 64, o->current);
    copy_wide(o->current, 64, time);
    o->changed_at = now;
  }
  if (wcscmp(date, o->date)) copy_wide(o->date, 128, date);

  float clock_size = (float)o->h * 0.25f;
  if (clock_size < 48) clock_size = 48;
  float date_size = (float)o->h * 0.021f;
  if (date_size < 12) date_size = 12;
  float top = (float)o->h * 0.04f;
  float date_h = o->settings.date ? date_size * 1.45f : 0;
  float gap = (float)o->h * 0.012f;
  float total_w = 0;
  for (const wchar_t *p = o->current; *p; p++) total_w += glyph_advance(*p) * clock_size;
  float max_w = (float)o->w * 0.86f;
  if (total_w > max_w && total_w > 0) {
    clock_size *= max_w / total_w;
    total_w = max_w;
  }
  float x = ((float)o->w - total_w) * 0.5f;
  float y = top + date_h + gap;

  if (o->settings.date && date[0]) {
    GpRectF r = {0, top, (float)o->w, date_size * 1.45f};
    draw_text(g, date, L"Segoe UI", date_size, r, StringAlignmentCenter, 250, 0, 1);
  }
  if (!o->settings.clock) return;

  double progress = 1.0;
  int animating = 0;
  if (o->changed_at && now >= o->changed_at) {
    ULONGLONG elapsed = now - o->changed_at;
    int duration = o->settings.transition_ms > 0 ? o->settings.transition_ms : 560;
    if (elapsed < (ULONGLONG)duration) {
      progress = (double)elapsed / (double)duration;
      progress = progress * progress * (3.0 - 2.0 * progress);
      animating = 1;
    }
  }
  float roll = clock_size;
  size_t previous_len = wcslen(o->previous);
  size_t current_len = wcslen(o->current);
  GpRectF clip = {x - clock_size * .1f, y - clock_size * .08f,
                  total_w + clock_size * .2f, clock_size * 1.16f};
  GdipSetClipRect(g, clip.X, clip.Y, clip.Width, clip.Height, CombineModeIntersect);
  o->clock_build_clip[0] = clip.X;
  o->clock_build_clip[1] = clip.Y;
  o->clock_build_clip[2] = clip.Width;
  o->clock_build_clip[3] = clip.Height;
#ifdef OVERLAY_PREVIEW
  /* The offscreen preview traces placement so a digit that fails to appear can
   * be told apart from one that is laid out in the wrong place. */
  static int trace_glyphs = -1;
  if (trace_glyphs < 0)
    trace_glyphs = GetEnvironmentVariableW(L"GLASS_PREVIEW_TRACE", NULL, 0) > 0;
  if (trace_glyphs)
    fprintf(stderr, "clock \"%ls\" size=%.1f x=%.1f y=%.1f width=%.1f\n",
            o->current, (double)clock_size, (double)x, (double)y,
            (double)total_w);
#endif
  for (size_t i = 0; i < current_len; i++) {
    wchar_t ch = o->current[i];
    float advance = glyph_advance(ch) * clock_size;
#ifdef OVERLAY_PREVIEW
    if (trace_glyphs)
      fprintf(stderr, "  glyph %zu '%lc' x=%.1f advance=%.1f\n", i, ch,
              (double)x, (double)advance);
#endif
    /* Right-align the old value so 9:59 -> 10:00 keeps the separator and
     * minutes in their own slots rather than rolling a colon as a digit. */
    ptrdiff_t old_index = (ptrdiff_t)i + (ptrdiff_t)previous_len - (ptrdiff_t)current_len;
    wchar_t old = old_index >= 0 && (size_t)old_index < previous_len
                      ? o->previous[old_index] : 0;
    int same = old == ch;
    if ((ch >= L'0' && ch <= L'9') || ch == L':') {
      if (!animating || same) {
        draw_glyph(o, g, ch, x, y, clock_size, o->settings.opacity);
      } else {
        if ((old >= L'0' && old <= L'9') || old == L':')
          draw_glyph_motion(o, g, old, x, y, clock_size,
                            (int)(o->settings.opacity * (1.0 - progress)),
                            -(float)(roll * progress));
        draw_glyph_motion(o, g, ch, x, y, clock_size,
                          (int)(o->settings.opacity * progress),
                          (float)(roll * (1.0 - progress)));
      }
    } else {
      GpRectF r = {x, y, advance, clock_size};
      draw_text(g, (wchar_t[]){ch, 0}, L"Segoe UI", clock_size * 0.72f, r,
                StringAlignmentCenter, o->settings.opacity, 0, 0);
    }
    x += advance;
  }
  GdipResetClip(g);
}

static void draw_music(Overlay *o, GpGraphics *g) {
  if (!o->settings.music) return;
  if (!o->music.title[0] && !o->music.artist[0]) return;
  float margin = (float)o->h * 0.055f;
  float card_h = (float)o->h * 0.17f;
  if (card_h < 96) card_h = 96;
  float card_w = card_h * 3.0f;
  float max_w = (float)o->w * 0.55f;
  if (card_w > max_w) card_w = max_w;
  float card_x = margin;
  /* The saver follows the Apple TV card at the lower left; the video and
   * mirroring surfaces keep the playback controls at the bottom clear. */
  float card_y = o->context == OVERLAY_SAVER ? (float)o->h - card_h - margin : margin * 1.2f;
  float radius = card_h * 0.075f;
  GpPath *card = rounded_path(card_x, card_y, card_w, card_h, radius);
  if (!card) return;
  /* The panel is its own recipe: a wide, soft clear surface behind the
   * metadata. A scrim stays on top so white text keeps its contrast on any
   * picture; without a published frame the old flat scrim is used alone. */
  int glass_card = 0;
  if (glass_panel_backdrop) {
    const GlassImage *image = NULL;
    GlassMaterial material;
    glass_material_for_surface(&material, &o->settings.glass_panel, card_w,
                               card_h, GLASS_STATE_IDLE);
    struct {
      float x, y, w, h, r;
    } shape = {card_x, card_y, card_w, card_h, radius};
    image = glass_renderer_round_rect(o->glass_panel_renderer, &material, card_x,
                                      card_y, card_w, card_h, radius, 1.0f,
                                      glass_key(&shape, sizeof shape));
    if (image) {
      draw_glass_image(g, image, card_x, card_y, (float)image->width,
                       (float)image->height, 255);
      glass_card = 1;
    }
  }
  GpSolidFill *fill = NULL;
  GdipCreateSolidFill(glass_card ? 0x5814181E : 0x9A14181E, &fill);
  if (fill) {
    GdipFillPath(g, fill, card);
    GdipDeleteBrush(fill);
  }
  GpPen *border = NULL;
  GdipCreatePen1(0x38FFFFFF, 1.0f, UnitPixel, &border);
  if (border) {
    GdipDrawPath(g, border, card);
    GdipDeletePen(border);
  }
  GdipDeletePath(card);

  float pad = card_h * 0.085f;
  float cover = card_h - pad * 2;
  float cover_x = card_x + pad;
  float cover_y = card_y + pad;
  GpPath *clip = rounded_path(cover_x, cover_y, cover, cover, cover * 0.10f);
  if (clip) {
    GpRegion *region = NULL;
    if (GdipCreateRegionPath(clip, &region) == Ok && region) {
      GdipSetClipRegion(g, region, CombineModeReplace);
      if (o->cover) {
        GdipDrawImageRect(g, o->cover, cover_x, cover_y, cover, cover);
      } else {
        GpSolidFill *art = NULL;
        GdipCreateSolidFill(0xFF3A3F48, &art);
        if (art) {
          GdipFillRectangle(g, art, cover_x, cover_y, cover, cover);
          GdipDeleteBrush(art);
        }
        GpRectF note = {cover_x, cover_y, cover, cover};
        draw_text(g, L"♪", L"Segoe UI Symbol", cover * 0.45f, note, StringAlignmentCenter, 180,
                  0, 0);
      }
      GdipResetClip(g);
      GdipDeleteRegion(region);
    }
    GdipDeletePath(clip);
  }

  float text_x = cover_x + cover + pad * 0.85f;
  float text_w = card_x + card_w - pad - text_x;
  if (text_w < 20) text_w = 20;
  float title_size = card_h * 0.185f;
  if (title_size < 15) title_size = 15;
  float artist_size = card_h * 0.145f;
  if (artist_size < 12) artist_size = 12;
  float top = card_y + pad * 0.55f;
  GpRectF title_rect = {text_x, top, text_w - 22, title_size * 1.35f};
  draw_text(g, o->music.title[0] ? o->music.title : L"Неизвестный трек",
            L"Segoe UI", title_size, title_rect, StringAlignmentNear, 245, 1, 0);
  GpRectF artist_rect = {text_x, top + title_size * 1.42f, text_w - 22, artist_size * 1.4f};
  draw_text(g, o->music.artist, L"Segoe UI", artist_size, artist_rect,
            StringAlignmentNear, 175, 1, 0);

  /* Play/pause mark at the trailing edge of the title. */
  float icon_h = card_h * 0.085f;
  float icon_x = text_x + text_w - icon_h * 0.9f;
  float icon_y = top + title_size * 0.45f;
  GpSolidFill *icon = NULL;
  GdipCreateSolidFill(0xE6FFFFFF, &icon);
  if (icon) {
    if (o->music.playing) {
      GdipFillRectangle(g, icon, icon_x - icon_h * 0.32f, icon_y, icon_h * 0.25f, icon_h);
      GdipFillRectangle(g, icon, icon_x + icon_h * 0.16f, icon_y, icon_h * 0.25f, icon_h);
    } else {
      GpPointF pts[3] = {{icon_x - icon_h * 0.32f, icon_y},
                         {icon_x - icon_h * 0.32f, icon_y + icon_h},
                         {icon_x + icon_h * 0.55f, icon_y + icon_h * 0.5f}};
      GdipFillPolygon(g, icon, pts, 3, FillModeWinding);
    }
    GdipDeleteBrush(icon);
  }

  if (o->settings.progress && o->music.duration_ms > 0) {
    float bar_y = card_y + card_h - pad * 0.7f;
    float bar_w = card_w - pad * 2;
    float bar_h = card_h * 0.012f;
    if (bar_h < 2) bar_h = 2;
    GpSolidFill *track = NULL, *played = NULL;
    GdipCreateSolidFill(0x45FFFFFF, &track);
    GdipCreateSolidFill(0xE6FFFFFF, &played);
    if (track && played) {
      GdipFillRectangle(g, track, card_x + pad, bar_y, bar_w, bar_h);
      double fraction = (double)o->music.position_ms / (double)o->music.duration_ms;
      if (fraction < 0) fraction = 0;
      if (fraction > 1) fraction = 1;
      GdipFillRectangle(g, played, card_x + pad, bar_y, (float)(bar_w * fraction), bar_h);
    }
    if (track) GdipDeleteBrush(track);
    if (played) GdipDeleteBrush(played);
  }
}

/* ------------------------------------------------ fullscreen music player -- */

/* The music player is a mode of the same window, not a card over the saver:
 * its own layout, its own hit areas. The backdrop is the saver frame the
 * decoder published, so the screen belongs to the same surface as everything
 * else and needs no second decoder or capture of the layered window. */

enum { MUSIC_CONTROL_NONE, MUSIC_CONTROL_PREVIOUS, MUSIC_CONTROL_PLAY,
       MUSIC_CONTROL_NEXT, MUSIC_CONTROL_CLOSE, MUSIC_CONTROL_PROGRESS };

static void gallery_pill(Overlay *o, GpGraphics *g, float x, float y, float w, float h,
                         float radius, int primary, int control) {
  /* The transport controls are the clear `glass_background` material: the pill
   * refracts the blurred picture at its rim. The primary control carries the
   * hover state of the surface recipe. The flat fill below stays as the
   * fallback for a surface without a published frame. */
  int state = o->music_pressed_control == control && o->music_hover_control == control
                  ? GLASS_STATE_PRESSED
                  : (o->music_hover_control == control || primary
                         ? GLASS_STATE_ROLLOVER : GLASS_STATE_IDLE);
  /* Interaction is a spring, not a step: the control keeps one transition and
   * the material is blended from its two endpoint states each frame. The
   * transport does not travel, so the spatial delay stays at zero. */
  int index = control > 0 && control < (int)(sizeof o->music_state /
                                             sizeof o->music_state[0])
                  ? control : 0;
  GlassStateTransition *transition = &o->music_state[index];
  double now = (double)GetTickCount64() / 1000.0;
  if (transition->to != state) {
    int from = transition->settled ? transition->to : transition->from;
    glass_state_transition_begin(transition, from, state, now, 0.0f,
                                 &o->music_timing);
  }
  GlassMaterial material;
  glass_material_for_transition(&material, &o->settings.glass_buttons, w, h,
                                transition, now, &o->music_timing);
  int phase = (int)(glass_state_transition_progress(transition, now,
                                                    &o->music_timing) *
                        60.0f + 0.5f);
  if (draw_glass_panel_material(g, o->glass_ui_renderer,
                                &o->settings.glass_buttons, &material, x, y, w,
                                h, radius, state, phase))
    return;
  GpPath *path = rounded_path(x, y, w, h, radius);
  if (!path) return;
  GpSolidFill *fill = NULL;
  GdipCreateSolidFill(primary ? 0xF2FFFFFF : 0x38FFFFFF, &fill);
  if (fill) {
    GdipFillPath(g, fill, path);
    GdipDeleteBrush(fill);
  }
  GpPen *border = NULL;
  GdipCreatePen1(primary ? 0x66FFFFFF : 0x55FFFFFF, 1.0f, UnitPixel, &border);
  if (border) {
    GdipDrawPath(g, border, path);
    GdipDeletePen(border);
  }
  GdipDeletePath(path);
}

static void music_arrow(GpGraphics *g, float cx, float cy, float size, int back) {
  GpSolidFill *ink = NULL;
  GdipCreateSolidFill(0xE6FFFFFF, &ink);
  if (!ink) return;
  GpPointF pts[3] = {{cx + (back ? size * .38f : -size * .38f), cy - size * .5f},
                     {cx + (back ? size * .38f : -size * .38f), cy + size * .5f},
                     {cx - (back ? size * .38f : -size * .38f), cy}};
  GdipFillPolygon(g, ink, pts, 3, FillModeWinding);
  /* The bar makes it a skip glyph rather than a plain play triangle. */
  float bar = size * .16f;
  GdipFillRectangle(g, ink, back ? cx + size * .46f : cx - size * .62f,
                    cy - size * .5f, bar, size);
  GdipDeleteBrush(ink);
}

static void draw_music_screen(Overlay *o, GpGraphics *g, GpImage *frame) {
  float w = (float)o->w, h = (float)o->h;
  /* Backdrop: the decoded saver frame, dimmed enough for text, or a neutral
   * gradient when the decoder has not published one yet. */
  if (frame) {
    GpImageAttributes *attributes = NULL;
    if (GdipCreateImageAttributes(&attributes) == Ok && attributes) {
      ColorMatrix dim = {{{.72f,0,0,0,0},{0,.72f,0,0,0},{0,0,.76f,0,0},
                          {0,0,0,.72f,0},{0,0,0,0,1}}};
      GdipSetImageAttributesColorMatrix(attributes, ColorAdjustTypeBitmap, TRUE,
                                        &dim, NULL, ColorMatrixFlagsDefault);
      GdipDrawImageRectRect(g, frame, 0, 0, w, h, 0, 0,
                            (REAL)o->frame_w, (REAL)o->frame_h,
                            UnitPixel, attributes, NULL, NULL);
      GdipDisposeImageAttributes(attributes);
    }
  }
  GpRectF all = {0, 0, w, h};
  GpLineGradient *veil = NULL;
  if (GdipCreateLineBrushFromRect(&all, 0xC806080A, 0xD40B0D10,
                                  LinearGradientModeVertical, WrapModeTile,
                                  &veil) == Ok && veil) {
    GdipFillRectangle(g, (GpBrush *)veil, 0, 0, w, h);
    GdipDeleteBrush(veil);
  }

  float margin = h * 0.085f;
  if (margin < 26) margin = 26;
  float cover = h * 0.46f;
  if (cover > w * 0.34f) cover = w * 0.34f;
  float left = margin * 1.2f;
  float cover_y = (h - cover) * 0.5f - h * 0.02f;
  float text_x = left + cover + margin * 0.95f;
  float text_w = w - text_x - margin;
  if (text_w < 120) text_w = 120;

  /* Artwork, rounded and slightly shadowed. */
  GpPath *clip = rounded_path(left, cover_y, cover, cover, cover * 0.035f);
  if (clip) {
    GpRegion *region = NULL;
    if (GdipCreateRegionPath(clip, &region) == Ok && region) {
      GdipSetClipRegion(g, region, CombineModeReplace);
      if (o->cover) {
        GdipDrawImageRect(g, o->cover, left, cover_y, cover, cover);
      } else {
        GpRectF art = {left, cover_y, cover, cover};
        GpLineGradient *shade = NULL;
        if (GdipCreateLineBrushFromRect(&art, 0xFF2C3238, 0xFF14181C,
                                        LinearGradientModeVertical, WrapModeTile,
                                        &shade) == Ok && shade) {
          GdipFillRectangle(g, (GpBrush *)shade, left, cover_y, cover, cover);
          GdipDeleteBrush(shade);
        }
        draw_text(g, L"\u266A", L"Segoe UI Symbol", cover * 0.36f, art,
                  StringAlignmentCenter, 120, 0, 0);
      }
      GdipResetClip(g);
      GdipDeleteRegion(region);
    }
    GdipDeletePath(clip);
  }

  float caption = h * 0.019f;
  if (caption < 11) caption = 11;
  float title_size = h * 0.052f;
  if (title_size < 24) title_size = 24;
  float artist_size = h * 0.026f;
  if (artist_size < 15) artist_size = 15;
  float album_size = h * 0.021f;
  if (album_size < 12) album_size = 12;
  float y = cover_y + cover * 0.06f;

  wchar_t caption_text[64];
  if (o->music_paused)
    copy_wide(caption_text, 64, L"\u041F\u0410\u0423\u0417\u0410");
  else
    copy_wide(caption_text, 64, L"\u0421\u0415\u0419\u0427\u0410\u0421 \u0418\u0413\u0420\u0410\u0415\u0422");
  GpRectF caption_rect = {text_x, y, text_w, caption * 1.6f};
  draw_text(g, caption_text, L"Segoe UI", caption, caption_rect,
            StringAlignmentNear, 140, 0, 1);
  y += caption * 1.9f;

  GpRectF title_rect = {text_x, y, text_w, title_size * 1.28f};
  draw_text(g, o->music.title[0] ? o->music.title : L"\u041D\u0435\u0438\u0437\u0432\u0435\u0441\u0442\u043D\u044B\u0439 \u0442\u0440\u0435\u043A",
            L"Segoe UI", title_size, title_rect, StringAlignmentNear, 250, 1, 1);
  y += title_size * 1.34f;
  GpRectF artist_rect = {text_x, y, text_w, artist_size * 1.5f};
  draw_text(g, o->music.artist, L"Segoe UI", artist_size, artist_rect,
            StringAlignmentNear, 205, 1, 0);
  y += artist_size * 1.6f;
  if (o->music.album[0]) {
    GpRectF album_rect = {text_x, y, text_w, album_size * 1.5f};
    draw_text(g, o->music.album, L"Segoe UI", album_size, album_rect,
              StringAlignmentNear, 130, 1, 0);
  }

  /* Progress and times sit at the bottom of the cover, so the transport does
   * not float in the middle of the screen. */
  float bar_y = cover_y + cover - h * 0.075f;
  float bar_h = h * 0.006f;
  if (bar_h < 3) bar_h = 3;
  float fraction = 0.0f;
  if (o->music.duration_ms > 0) {
    fraction = (float)((double)o->music.position_ms / (double)o->music.duration_ms);
    if (fraction < 0) fraction = 0;
    if (fraction > 1) fraction = 1;
  }
  GpSolidFill *track = NULL, *played = NULL;
  GdipCreateSolidFill(0x3DFFFFFF, &track);
  GdipCreateSolidFill(0xE6FFFFFF, &played);
  if (track) {
    GpPath *line = rounded_path(text_x, bar_y, text_w, bar_h, bar_h * .5f);
    if (line) {
      GdipFillPath(g, track, line);
      GdipDeletePath(line);
    }
  }
  if (played && fraction > 0.001f) {
    GpPath *line = rounded_path(text_x, bar_y, text_w * fraction, bar_h, bar_h * .5f);
    if (line) {
      GdipFillPath(g, played, line);
      GdipDeletePath(line);
    }
  }
  if (track) GdipDeleteBrush(track);
  if (played) GdipDeleteBrush(played);
  o->music_progress =
      (RECT){(int)text_x, (int)(bar_y - h * 0.03f), (int)(text_x + text_w),
             (int)(bar_y + h * 0.03f)};

  wchar_t elapsed[32], total[32];
  format_clock_time(o->music.position_ms, elapsed, 32);
  format_clock_time(o->music.duration_ms, total, 32);
  float stamp = h * 0.018f;
  if (stamp < 11) stamp = 11;
  GpRectF elapsed_rect = {text_x, bar_y + bar_h + h * 0.012f, text_w * .5f, stamp * 1.6f};
  draw_text(g, elapsed, L"Segoe UI", stamp, elapsed_rect, StringAlignmentNear, 150, 0, 0);
  GpRectF total_rect = {text_x + text_w * .5f, elapsed_rect.Y, text_w * .5f, stamp * 1.6f};
  draw_text(g, total, L"Segoe UI", stamp, total_rect, StringAlignmentFar, 150, 0, 0);

  float button = h * 0.078f;
  if (button < 46) button = 46;
  if (button > cover * 0.30f) button = cover * 0.30f;
  float gap = button * 0.42f;
  float center = text_x + text_w * 0.5f;
  float button_y = elapsed_rect.Y + stamp * 1.9f + h * 0.012f;
  if (button_y + button > h - margin * 0.6f)
    button_y = h - margin * 0.6f - button;
  o->music_previous =
      (RECT){(int)(center - button * 1.5f - gap), (int)button_y,
             (int)(center - button * .5f - gap), (int)(button_y + button)};
  o->music_play =
      (RECT){(int)(center - button * .5f), (int)button_y,
             (int)(center + button * .5f), (int)(button_y + button)};
  o->music_next =
      (RECT){(int)(center + button * .5f + gap), (int)button_y,
             (int)(center + button * 1.5f + gap), (int)(button_y + button)};

  gallery_pill(o, g, (float)o->music_previous.left, button_y, button, button,
               button * .5f, 0, MUSIC_CONTROL_PREVIOUS);
  gallery_pill(o, g, (float)o->music_play.left, button_y, button, button,
               button * .5f, 1, MUSIC_CONTROL_PLAY);
  gallery_pill(o, g, (float)o->music_next.left, button_y, button, button,
               button * .5f, 0, MUSIC_CONTROL_NEXT);
  music_arrow(g, (float)(o->music_previous.left + o->music_previous.right) * .5f,
              button_y + button * .5f, button * .30f, 1);
  music_arrow(g, (float)(o->music_next.left + o->music_next.right) * .5f,
              button_y + button * .5f, button * .30f, 0);
  if (o->music_paused) {
    GpSolidFill *ink = NULL;
    GdipCreateSolidFill(0xE014181C, &ink);
    if (ink) {
      GpPointF pts[3] = {{center - button * .10f, button_y + button * .30f},
                         {center - button * .10f, button_y + button * .70f},
                         {center + button * .18f, button_y + button * .50f}};
      GdipFillPolygon(g, ink, pts, 3, FillModeWinding);
      GdipDeleteBrush(ink);
    }
  } else {
    GpSolidFill *ink = NULL;
    GdipCreateSolidFill(0xE014181C, &ink);
    if (ink) {
      GdipFillRectangle(g, ink, center - button * .13f, button_y + button * .31f,
                        button * .09f, button * .38f);
      GdipFillRectangle(g, ink, center + button * .04f, button_y + button * .31f,
                        button * .09f, button * .38f);
      GdipDeleteBrush(ink);
    }
  }

  /* The player can be put away without stopping the sender. */
  float close_w = h * 0.075f;
  if (close_w < 84) close_w = 84;
  float close_h = h * 0.040f;
  if (close_h < 30) close_h = 30;
  float close_x = w - margin - close_w;
  float close_y = margin * 0.55f;
  o->music_close = (RECT){(int)close_x, (int)close_y, (int)(close_x + close_w),
                          (int)(close_y + close_h)};
  gallery_pill(o, g, close_x, close_y, close_w, close_h, close_h * .5f, 0,
               MUSIC_CONTROL_CLOSE);
  GpRectF close_rect = {close_x, close_y, close_w, close_h};
  draw_text(g, L"\u0421\u043A\u0440\u044B\u0442\u044C", L"Segoe UI", close_h * 0.40f, close_rect,
            StringAlignmentCenter, 225, 0, 0);
}

static void format_clock_time(long long ms, wchar_t *out, size_t cap) {
  if (ms < 0) ms = 0;
  long long total = ms / 1000;
  long long hours = total / 3600;
  long long minutes = (total / 60) % 60;
  long long seconds = total % 60;
  if (hours > 0)
    swprintf(out, cap, L"%lld:%02lld:%02lld", hours, minutes, seconds);
  else
    swprintf(out, cap, L"%lld:%02lld", minutes, seconds);
}

static void paint(Overlay *o) {
  /* Whatever paint decides, the published list is rebuilt for this frame. */
  o->clock_build_count = 0;
  if (!o->visible || o->w < 1 || o->h < 1) return;
  ensure_gdiplus();
  if (!gdiplus_ready) return;
  ensure_surface(o);
  if (!o->dc || !o->bits) return;
  GpGraphics *g = NULL;
  if (GdipCreateFromHDC(o->dc, &g) != Ok || !g) return;
  GdipSetSmoothingMode(g, SmoothingModeAntiAlias);
  GdipSetTextRenderingHint(g, TextRenderingHintAntiAliasGridFit);
  GdipSetInterpolationMode(g, InterpolationModeHighQualityBicubic);
  GdipSetPixelOffsetMode(g, PixelOffsetModeHalf);
  /* What this paint puts on the layered window at all. The video thread shades
   * the digits into the saver frame, so with no now-playing card and no date
   * the layer stays fully transparent: no clear, no frost pyramids for a
   * backdrop nobody samples, and no present. The frost of the whole frame ran
   * three times per tick and was thrown away every tick. */
  int music_screen = o->context == OVERLAY_MUSIC;
  int card = o->settings.music && o->music.title[0] && !o->music_hidden;
  int date_text = o->context == OVERLAY_SAVER && o->settings.date;
  int layer_used = music_screen || card || date_text || !o->gpu_clock;
  /* Each glass recipe is frosted for one consumer: the digits, the player's
   * controls and the now-playing panel. A recipe nobody draws must not build
   * its pyramid: three full-surface pyramids per tick were the largest part
   * of a repaint that changed nothing on screen. */
  int want_text_frost = !o->gpu_clock;
  int want_ui_frost = music_screen;
  int want_panel_frost = music_screen || card;
  int present = layer_used || o->layer_presented;
  if (present) GdipGraphicsClear(g, 0x00000000);
  ULONGLONG now = GetTickCount64();
  GpBitmap *frame = NULL;
  GlassBackdrop clock_glass, ui_glass;
  memset(&clock_glass, 0, sizeof clock_glass);
  memset(&ui_glass, 0, sizeof ui_glass);
  memset(&o->glass_panel_backdrop, 0, sizeof o->glass_panel_backdrop);
  AcquireSRWLockShared(&o->frame_lock);
  if (layer_used && o->frame_pixels && o->frame_w > 0 && o->frame_h > 0 &&
      (o->context == OVERLAY_SAVER || o->context == OVERLAY_MUSIC) &&
      GdipCreateBitmapFromScan0(o->frame_w, o->frame_h, o->frame_w * 4,
          PixelFormat32bppARGB, o->frame_pixels, &frame) == Ok && frame) {
    /* The decoder publishes a reduced copy of the same frame the screen shows.
     * Each recipe froths it with its own radius: digits, controls and the
     * panel each keep four levels, so one profile never changes another. */
    const GlassAdapter *adapter = glass_adapter_win32();
    int text_ok =
        want_text_frost &&
        glass_frost_prepare(
            &o->glass_text_frost, adapter, o->frame_pixels, o->frame_w,
            o->frame_h, o->w, o->settings.glass_clock.blur_radius,
            o->frame_serial);
    int ui_ok =
        want_ui_frost &&
        glass_frost_prepare(&o->glass_ui_frost, adapter, o->frame_pixels,
                            o->frame_w, o->frame_h, o->w,
                            o->settings.glass_buttons.blur_radius,
                            o->frame_serial);
    int panel_ok =
        want_panel_frost &&
        glass_frost_prepare(&o->glass_panel_frost, adapter, o->frame_pixels,
                            o->frame_w, o->frame_h, o->w,
                            o->settings.glass_panel.blur_radius,
                            o->frame_serial);
    if (text_ok) {
      clock_glass.pixels = o->glass_text_frost.pixels[1];
      clock_glass.sharp = o->frame_pixels;
      clock_glass.frost = &o->glass_text_frost;
      clock_glass.width = o->frame_w;
      clock_glass.height = o->frame_h;
      clock_glass.surface_width = o->w;
      clock_glass.surface_height = o->h;
      clock_glass.veil = 1.0f;
      clock_glass.lift = 0.0f;
      glass_clock_backdrop = &clock_glass;
      if (o->glass_clock_renderer)
        glass_renderer_set_backdrop(o->glass_clock_renderer, &clock_glass,
                                    o->frame_serial);
    }
    if (ui_ok) {
      int music = o->context == OVERLAY_MUSIC;
      ui_glass.pixels = o->glass_ui_frost.pixels[1];
      ui_glass.sharp = o->frame_pixels;
      ui_glass.frost = &o->glass_ui_frost;
      ui_glass.width = o->frame_w;
      ui_glass.height = o->frame_h;
      ui_glass.surface_width = o->w;
      ui_glass.surface_height = o->h;
      /* The player draws a dim veil over the picture; the glass samples what
       * is actually behind it, so the same veil is applied to the backdrop. */
      ui_glass.veil = music ? 0.20f : 1.0f;
      ui_glass.lift = music ? 0.012f : 0.0f;
      glass_ui_backdrop = &ui_glass;
      if (o->glass_ui_renderer)
        glass_renderer_set_backdrop(o->glass_ui_renderer, &ui_glass,
                                    o->frame_serial);
    }
    if (panel_ok) {
      int music = o->context == OVERLAY_MUSIC;
      o->glass_panel_backdrop.pixels = o->glass_panel_frost.pixels[1];
      o->glass_panel_backdrop.sharp = o->frame_pixels;
      o->glass_panel_backdrop.frost = &o->glass_panel_frost;
      o->glass_panel_backdrop.width = o->frame_w;
      o->glass_panel_backdrop.height = o->frame_h;
      o->glass_panel_backdrop.surface_width = o->w;
      o->glass_panel_backdrop.surface_height = o->h;
      o->glass_panel_backdrop.veil = music ? 0.20f : 1.0f;
      o->glass_panel_backdrop.lift = music ? 0.012f : 0.0f;
      glass_panel_backdrop = &o->glass_panel_backdrop;
      if (o->glass_panel_renderer)
        glass_renderer_set_backdrop(o->glass_panel_renderer,
                                    &o->glass_panel_backdrop, o->frame_serial);
    }
  }
  if (o->context == OVERLAY_MUSIC) {
    draw_music_screen(o, g, (GpImage *)frame);
  } else {
    /* Card first, then the date/time: information stays legible if a small
     * surface makes the card and clock overlap. The clock runs even when the
     * layer is empty: that call is what lays out the digits and records them
     * for the video thread. */
    if (card) draw_music(o, g);
    draw_clock(o, g, now);
  }
  glass_clock_backdrop = NULL;
  glass_ui_backdrop = NULL;
  glass_panel_backdrop = NULL;
  if (frame) GdipDisposeImage((GpImage *)frame);
  ReleaseSRWLockShared(&o->frame_lock);
  GdipDeleteGraphics(g);
  if (!present) {
    o->layer_presented = 0;
    return;
  }
  GdiFlush();
  POINT dst = {o->x, o->y};
  POINT src = {0, 0};
  SIZE size = {o->w, o->h};
  HDC screen = GetDC(NULL);
  BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
  UpdateLayeredWindow(o->hwnd, screen, &dst, &size, o->dc, &src, 0, &blend, ULW_ALPHA);
  if (screen) ReleaseDC(NULL, screen);
  /* A layer that was just emptied still needs this one present to take the
   * old pixels away; from then on it is skipped until something is drawn. */
  o->layer_presented = layer_used;
}

/* Hands the digits of this paint to the video thread. The published copy is
 * replaced under the lock, so a reader sees one complete frame; the mask
 * buffers belong to the glyph cache and stay valid until the overlay dies. */
static void clock_publish(Overlay *o) {
  AcquireSRWLockExclusive(&o->clock_lock);
  o->clock_count = o->clock_build_count;
  memcpy(o->clock_layers, o->clock_build,
         (size_t)o->clock_count * sizeof o->clock_layers[0]);
  memcpy(o->clock_clip, o->clock_build_clip, sizeof o->clock_clip);
  ReleaseSRWLockExclusive(&o->clock_lock);
}

static void paint_and_publish(Overlay *o) {
  o->clock_build_clip[2] = 0.0f;
  o->clock_build_clip[3] = 0.0f;
  paint(o);
  clock_publish(o);
}

static void follow_owner(Overlay *o) {
  if (!o->owner || !IsWindow(o->owner)) return;
  RECT r;
  if (!GetClientRect(o->owner, &r)) return;
  POINT p = {0, 0};
  ClientToScreen(o->owner, &p);
  int w = r.right - r.left, h = r.bottom - r.top;
  if (w > 0 && h > 0 && (p.x != o->x || p.y != o->y || w != o->w || h != o->h)) {
    o->x = p.x;
    o->y = p.y;
    o->w = w;
    o->h = h;
    SetWindowPos(o->hwnd, HWND_TOP, o->x, o->y, o->w, o->h,
                 SWP_NOACTIVATE | SWP_NOOWNERZORDER);
  }
}

static void refresh(Overlay *o, int force) {
  ULONGLONG now = GetTickCount64();
  if (force || now - o->last_settings_read > 2000) {
    o->last_settings_read = now;
    Settings fresh;
    settings_defaults(&fresh);
    read_settings(&fresh);
    unsigned long long hash = 0;
    hash = hash * 31 + (unsigned)fresh.clock;
    hash = hash * 31 + (unsigned)fresh.date;
    hash = hash * 31 + (unsigned)fresh.music;
    hash = hash * 31 + (unsigned)fresh.progress;
    hash = hash * 31 + (unsigned)fresh.on_saver;
    hash = hash * 31 + (unsigned)fresh.on_mirroring;
    hash = hash * 31 + (unsigned)fresh.on_player;
    hash = hash * 31 + (unsigned)fresh.hour24;
    hash = hash * 31 + (unsigned)fresh.transition_ms;
    hash = hash * 31 + (unsigned)fresh.opacity;
    hash = hash * 31 + (unsigned)fresh.timezone_minutes;
    hash ^= hash_text(fresh.locale);
    hash ^= hash_memory(&fresh.glass_clock, sizeof fresh.glass_clock);
    hash ^= hash_memory(&fresh.glass_buttons, sizeof fresh.glass_buttons);
    if (hash != o->settings_hash || force) {
      o->settings = fresh;
      o->settings_hash = hash;
      o->started = 0;
    }
  }
  if (force || now - o->last_music_read > 700) {
    o->last_music_read = now;
    NowPlaying fresh;
    read_now_playing(&fresh);
    unsigned long long hash = hash_text(fresh.title);
    hash = hash * 131 + hash_text(fresh.artist);
    hash = hash * 131 + hash_text(fresh.album);
    hash = hash * 131 + hash_text(fresh.cover);
    hash = hash * 131 + (unsigned)fresh.playing;
    hash = hash * 131 + (unsigned long long)fresh.position_ms;
    hash = hash * 131 + (unsigned long long)fresh.duration_ms;
    if (hash != o->music_hash || force) {
      /* A different track clears the local pause and the dismissal: those
       * belong to the item that was on screen, not to the player. */
      wchar_t key[1024];
      _snwprintf(key, 1024, L"%ls|%ls", fresh.title, fresh.artist);
      key[1023] = 0;
      if (wcscmp(key, o->music_key)) {
        copy_wide(o->music_key, 1024, key);
        o->music_paused = 0;
        o->music_hidden = 0;
      }
      if (fresh.playing) o->music_paused = 0;
      o->music = fresh;
      o->music_hash = hash;
      sync_cover(o);
    }
  }
}

static int context_enabled(const Overlay *o) {
  if (o->context == OVERLAY_SAVER) {
    if (!o->settings.clock && !o->settings.date && !o->settings.music) return 0;
  } else if (o->context == OVERLAY_MUSIC) {
    if (!o->settings.music || !o->settings.on_saver) return 0;
  } else if (!o->settings.music) {
    return 0;
  }
  switch (o->context) {
    case OVERLAY_SAVER: return o->settings.on_saver;
    case OVERLAY_MUSIC: return o->settings.on_saver;
    case OVERLAY_MIRROR: return o->settings.on_mirroring;
    case OVERLAY_PLAYER: return o->settings.on_player;
    default: return 0;
  }
}

/* What the layered window can show: the clock text of this minute, the date,
 * the card, the settings and the digits' owner. Equal keys mean a repaint
 * would draw exactly the same picture. */
static unsigned long long paint_key(Overlay *o) {
  SYSTEMTIME st;
  GetLocalTime(&st);
  int card = o->settings.music && o->music.title[0] && !o->music_hidden;
  unsigned long long key = (unsigned long long)st.wHour * 131 +
                           (unsigned long long)st.wMinute * 4099 +
                           (unsigned long long)st.wDay * 131071;
  key = key * 31 + o->settings_hash;
  key = key * 31 + (unsigned long long)o->gpu_clock;
  key = key * 31 + (unsigned long long)(o->w * 4096 + o->h);
  key = key * 31 + (unsigned long long)o->context;
  /* Only a visible card depends on the track, and its progress bar moves. */
  if (card) key = key * 31 + o->music_hash;
  return key;
}

static void tick(Overlay *o) {
  follow_owner(o);
  refresh(o, 0);
  if (!o->visible) return;
  if (!context_enabled(o)) {
    ShowWindow(o->hwnd, SW_HIDE);
    o->clock_build_count = 0;
    clock_publish(o);
    return;
  }
  if (!IsWindowVisible(o->hwnd))
    SetWindowPos(o->hwnd, HWND_TOP, o->x, o->y, o->w, o->h,
                 SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
  /* paint detects a minute change and starts the transition. Determine the
   * next timer interval afterwards, otherwise the first 350 ms are skipped. */
  int animating = 0;
  {
    /* A control whose spring has not settled keeps repainting at 60 Hz. */
    double now = (double)GetTickCount64() / 1000.0;
    /* Index 0 is unused: controls are numbered from 1. */
    for (int i = 1; i < (int)(sizeof o->music_state / sizeof o->music_state[0]);
         i++) {
      if (o->music_state[i].settled) continue;
      /* Also repaint the tick that settles: progress() marks the transition
       * settled, so testing its return value here would skip the last frame
       * and leave the control one step short of its target. */
      glass_state_transition_progress(&o->music_state[i], now,
                                      &o->music_timing);
      animating = 1;
    }
  }
  if (o->changed_at) {
    ULONGLONG now = GetTickCount64();
    int duration = o->settings.transition_ms > 0 ? o->settings.transition_ms : 560;
    if (now - o->changed_at < (ULONGLONG)duration) animating = 1;
    else o->changed_at = 0;
  }
  /* A repaint costs a full-surface clear and a layered-window present, and
   * both sit in front of the video. Between two minute changes with a still
   * card there is nothing new to draw, so the tick keeps the layer it has. */
  unsigned long long key = paint_key(o);
  if (animating || key != o->paint_key) {
    paint_and_publish(o);
    o->paint_key = paint_key(o);
  }
  SetTimer(o->hwnd, 1, animating ? 16 : 350, NULL);
}

/* The player's buttons are local to the shared surface: the click is written
 * to a small file the receiver's process forwards to the sender, so this UI
 * owns no network code and no second audio path. */
static void music_command(Overlay *o, const wchar_t *text) {
  wchar_t path[MAX_PATH * 2];
  app_path(path, MAX_PATH * 2, L"overlay\\music-command.ini");
  wchar_t directory[MAX_PATH * 2];
  copy_wide(directory, MAX_PATH * 2, path);
  wchar_t *slash = wcsrchr(directory, L'\\');
  if (slash) {
    *slash = 0;
    CreateDirectoryW(directory, NULL);
  }
  char utf8[256];
  int bytes = WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8, sizeof utf8, NULL, NULL);
  if (bytes <= 1) return;
  wchar_t temporary[MAX_PATH * 2];
  _snwprintf(temporary, MAX_PATH * 2, L"%ls.tmp", path);
  temporary[MAX_PATH * 2 - 1] = 0;
  HANDLE file = CreateFileW(temporary, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, NULL);
  if (file == INVALID_HANDLE_VALUE) return;
  DWORD written = 0;
  WriteFile(file, utf8, (DWORD)(bytes - 1), &written, NULL);
  CloseHandle(file);
  MoveFileExW(temporary, path, MOVEFILE_REPLACE_EXISTING);
  (void)o;
}

static int music_controls(const Overlay *o, POINT p) {
  return PtInRect(&o->music_play, p) || PtInRect(&o->music_previous, p) ||
         PtInRect(&o->music_next, p) || PtInRect(&o->music_progress, p) ||
         PtInRect(&o->music_close, p);
}

static int music_control_at(const Overlay *o, POINT p) {
  if (PtInRect(&o->music_play, p)) return MUSIC_CONTROL_PLAY;
  if (PtInRect(&o->music_previous, p)) return MUSIC_CONTROL_PREVIOUS;
  if (PtInRect(&o->music_next, p)) return MUSIC_CONTROL_NEXT;
  if (PtInRect(&o->music_close, p)) return MUSIC_CONTROL_CLOSE;
  if (PtInRect(&o->music_progress, p)) return MUSIC_CONTROL_PROGRESS;
  return MUSIC_CONTROL_NONE;
}

static void music_click(Overlay *o, POINT p) {
  if (PtInRect(&o->music_close, p)) {
    /* Put the screen away; the sender keeps playing. */
    o->music_hidden = 1;
    return;
  }
  if (PtInRect(&o->music_play, p)) {
    o->music_paused = !o->music_paused;
    music_command(o, L"playpause");
  } else if (PtInRect(&o->music_previous, p)) {
    music_command(o, L"previous");
  } else if (PtInRect(&o->music_next, p)) {
    music_command(o, L"next");
  } else if (PtInRect(&o->music_progress, p)) {
    RECT track = o->music_progress;
    int width = track.right - track.left;
    if (width > 0) {
      double fraction = (double)(p.x - track.left) / (double)width;
      if (fraction < 0) fraction = 0;
      if (fraction > 1) fraction = 1;
      wchar_t command[64];
      double seconds = (double)o->music.duration_ms / 1000.0 * fraction;
      swprintf(command, 64, L"seek %.3f", seconds);
      music_command(o, command);
      o->music.position_ms = (long long)(seconds * 1000.0);
    }
  }
  paint(o);
}

static LRESULT CALLBACK overlay_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  Overlay *o = (Overlay *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
  if (msg == WM_NCCREATE) {
    o = (Overlay *)((CREATESTRUCTW *)lp)->lpCreateParams;
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)o);
  }
  if (msg == WM_TIMER && o) {
    tick(o);
    return 0;
  }
  if (msg == WM_NCHITTEST) {
    if (o && o->context == OVERLAY_MUSIC && o->visible) {
      POINT p = {(short)LOWORD(lp), (short)HIWORD(lp)};
      ScreenToClient(hwnd, &p);
      if (music_controls(o, p)) return HTCLIENT;
    }
    return HTTRANSPARENT;
  }
  if (msg == WM_MOUSEMOVE && o && o->context == OVERLAY_MUSIC && o->visible) {
    POINT p = {(short)LOWORD(lp), (short)HIWORD(lp)};
    int control = music_control_at(o, p);
    if (!o->music_tracking_mouse) {
      TRACKMOUSEEVENT track = {sizeof track, TME_LEAVE, hwnd, 0};
      o->music_tracking_mouse = TrackMouseEvent(&track) ? 1 : 0;
    }
    if (control != o->music_hover_control) {
      o->music_hover_control = control;
      paint(o);
    }
    return 0;
  }
  if (msg == WM_MOUSELEAVE && o) {
    o->music_tracking_mouse = 0;
    if (o->music_hover_control != MUSIC_CONTROL_NONE) {
      o->music_hover_control = MUSIC_CONTROL_NONE;
      paint(o);
    }
    return 0;
  }
  if (msg == WM_LBUTTONDOWN && o && o->context == OVERLAY_MUSIC && o->visible) {
    POINT p = {(short)LOWORD(lp), (short)HIWORD(lp)};
    int control = music_control_at(o, p);
    if (control != MUSIC_CONTROL_NONE) {
      o->music_pressed_control = control;
      o->music_hover_control = control;
      SetCapture(hwnd);
      paint(o);
      return 0;
    }
  }
  if (msg == WM_LBUTTONUP && o && o->music_pressed_control != MUSIC_CONTROL_NONE) {
    POINT p = {(short)LOWORD(lp), (short)HIWORD(lp)};
    int pressed = o->music_pressed_control;
    int control = music_control_at(o, p);
    o->music_pressed_control = MUSIC_CONTROL_NONE;
    o->music_hover_control = control;
    if (GetCapture() == hwnd) ReleaseCapture();
    if (control == pressed && o->context == OVERLAY_MUSIC && o->visible)
      music_click(o, p);
    else
      paint(o);
    return 0;
  }
  if (msg == WM_CAPTURECHANGED && o && o->music_pressed_control != MUSIC_CONTROL_NONE) {
    o->music_pressed_control = MUSIC_CONTROL_NONE;
    paint(o);
    return 0;
  }
  if (msg == WM_ERASEBKGND) return 1;
  if (msg == WM_DESTROY && o) {
    AcquireSRWLockExclusive(&saver_registry_lock);
    if (o->owner && GetPropW(o->owner, SAVER_OVERLAY_PROPERTY) == hwnd)
      RemovePropW(o->owner, SAVER_OVERLAY_PROPERTY);
    KillTimer(hwnd, 1);
    free_cover(o);
    if (o->dc) DeleteDC(o->dc);
    if (o->dib) DeleteObject(o->dib);
    o->dib = NULL;
    o->dc = NULL;
    o->bits = NULL;
    glass_free(o);
    free(o->frame_pixels);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    free(o);
    ReleaseSRWLockExclusive(&saver_registry_lock);
    return 0;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

HWND overlay_create(HWND owner, int x, int y, int width, int height, int context) {
  HINSTANCE instance = GetModuleHandleW(NULL);
  WNDCLASSW cls;
  memset(&cls, 0, sizeof cls);
  cls.lpfnWndProc = overlay_proc;
  cls.hInstance = instance;
  cls.lpszClassName = OVERLAY_CLASS;
  RegisterClassW(&cls);
  Overlay *o = (Overlay *)calloc(1, sizeof *o);
  if (!o) return NULL;
  InitializeSRWLock(&o->frame_lock);
  InitializeSRWLock(&o->clock_lock);
  o->owner = owner;
  o->context = context;
  o->x = x;
  o->y = y;
  o->w = width;
  o->h = height;
  o->dpi = 96;
  settings_defaults(&o->settings);
  read_settings(&o->settings);
  glass_interaction_timing_init(&o->music_timing);
  read_now_playing(&o->music);
  sync_cover(o);
  o->last_settings_read = o->last_music_read = GetTickCount64();
  o->hwnd = CreateWindowExW(
      WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, OVERLAY_CLASS,
      L"Apple Ecosystem overlay", WS_POPUP, x, y, width, height, owner, NULL, instance, o);
  if (!o->hwnd) {
    free_cover(o);
    free(o);
    return NULL;
  }
  o->glass_clock_renderer = glass_renderer_create(glass_adapter_win32());
  o->glass_ui_renderer = glass_renderer_create(glass_adapter_win32());
  o->glass_panel_renderer = glass_renderer_create(glass_adapter_win32());
  if (owner && context == OVERLAY_SAVER) {
    AcquireSRWLockExclusive(&saver_registry_lock);
    SetPropW(owner, SAVER_OVERLAY_PROPERTY, o->hwnd);
    ReleaseSRWLockExclusive(&saver_registry_lock);
  }
  o->visible = 0;
  return o->hwnd;
}

void overlay_show(HWND hwnd, int show) {
  Overlay *o = (Overlay *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
  if (!o) return;
  if (show) {
    refresh(o, 1);
    o->visible = 1;
    o->started = 0;
    if (!context_enabled(o)) {
      ShowWindow(hwnd, SW_HIDE);
      /* Keep polling so enabling a layer later revives the overlay without
       * re-entering the saver or reopening the video. */
      SetTimer(hwnd, 1, 350, NULL);
      return;
    }
    follow_owner(o);
    SetWindowPos(hwnd, HWND_TOP, o->x, o->y, o->w, o->h,
                 SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
    paint_and_publish(o);
    SetTimer(hwnd, 1, 350, NULL);
  } else {
    o->visible = 0;
    KillTimer(hwnd, 1);
    ShowWindow(hwnd, SW_HIDE);
    /* Nothing shades the digits while the overlay is away. */
    o->clock_build_count = 0;
    clock_publish(o);
  }
}

void overlay_move(HWND hwnd, int x, int y, int width, int height) {
  Overlay *o = (Overlay *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
  if (!o) return;
  o->x = x;
  o->y = y;
  o->w = width;
  o->h = height;
  SetWindowPos(hwnd, HWND_TOP, x, y, width, height, SWP_NOACTIVATE | SWP_NOOWNERZORDER);
  if (o->visible) paint_and_publish(o);
}

void overlay_set_context(HWND hwnd, int context) {
  Overlay *o = (Overlay *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
  if (!o || o->context == context) return;
  o->context = context;
  /* Only the player takes the pointer; every other context stays click
   * through so the desktop and a media surface keep their own input. */
  LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  if (context == OVERLAY_MUSIC)
    style &= ~(LONG_PTR)WS_EX_TRANSPARENT;
  else
    style |= (LONG_PTR)WS_EX_TRANSPARENT;
  SetWindowLongPtrW(hwnd, GWL_EXSTYLE, style);
  o->started = 0;
}

void overlay_destroy(HWND hwnd) {
  if (hwnd) DestroyWindow(hwnd);
}

/* Media children have their own decoder process, but the fullscreen window,
 * its monitor bounds and z-order remain owned by the wallpaper host. */
#define PRESENTATION_MEDIA L"AppleEcosystem.PresentationMedia"
#define PRESENTATION_SAVER L"AppleEcosystem.PresentationSaver"

int presentation_active(HWND saver) {
  HWND media = (HWND)GetPropW(saver, PRESENTATION_MEDIA);
  return media && IsWindow(media) && GetParent(media) == saver;
}

static void presentation_restore(HWND saver) {
  RemovePropW(saver, PRESENTATION_MEDIA);
  HWND clock = (HWND)GetPropW(saver, SAVER_OVERLAY_PROPERTY);
  if (GetPropW(saver, PRESENTATION_SAVER)) {
    if (clock) overlay_show(clock, 1);
  } else {
    if (clock) overlay_show(clock, 0);
    ShowWindow(saver, SW_HIDE);
  }
}

void presentation_reap(HWND saver) {
  if (GetPropW(saver, PRESENTATION_MEDIA) && !presentation_active(saver))
    presentation_restore(saver);
}

void presentation_saver_state(HWND saver, int active) {
  if (active) SetPropW(saver, PRESENTATION_SAVER, (HANDLE)1);
  else RemovePropW(saver, PRESENTATION_SAVER);
}

int overlay_saver_frame_wanted(HWND saver) {
  if (!saver) return 0;
  AcquireSRWLockShared(&saver_registry_lock);
  HWND overlay = (HWND)GetPropW(saver, SAVER_OVERLAY_PROPERTY);
  Overlay *o = overlay ? (Overlay *)GetWindowLongPtrW(overlay, GWLP_USERDATA) : NULL;
  int wanted = 0;
  if (o && o->visible) {
    if (o->context == OVERLAY_MUSIC) {
      /* The player screen shades its panel and its controls on the CPU. */
      wanted = o->settings.music && o->settings.on_saver;
    } else if (o->context == OVERLAY_SAVER) {
      /* The now-playing card still shades on the CPU. The digits do not when
       * the video thread has them: that is what took a picture copy out of the
       * per-frame path. */
      int card = o->settings.music && o->music.title[0] && !o->music_hidden;
      wanted = card || ((o->settings.clock || o->settings.date) && !o->gpu_clock);
    }
  }
  ReleaseSRWLockShared(&saver_registry_lock);
  return wanted;
}

int overlay_clock_gpu(HWND saver,
                      int (*visit)(void *context, const GlassGpuLayer *layers,
                                   int count, const float clip[4]),
                      void *context) {
  if (!saver || !visit) return 0;
  int seen = 0;
  AcquireSRWLockShared(&saver_registry_lock);
  HWND overlay = (HWND)GetPropW(saver, SAVER_OVERLAY_PROPERTY);
  Overlay *o = overlay ? (Overlay *)GetWindowLongPtrW(overlay, GWLP_USERDATA) : NULL;
  if (o && o->gpu_clock) {
    AcquireSRWLockShared(&o->clock_lock);
    if (o->clock_count > 0) seen = visit(context, o->clock_layers, o->clock_count,
                                         o->clock_clip);
    ReleaseSRWLockShared(&o->clock_lock);
  }
  ReleaseSRWLockShared(&saver_registry_lock);
  return seen;
}

void overlay_clock_gpu_active(HWND saver, int active) {
  if (!saver) return;
  AcquireSRWLockShared(&saver_registry_lock);
  HWND overlay = (HWND)GetPropW(saver, SAVER_OVERLAY_PROPERTY);
  Overlay *o = overlay ? (Overlay *)GetWindowLongPtrW(overlay, GWLP_USERDATA) : NULL;
  int changed = o && o->gpu_clock != (active ? 1 : 0);
  if (o) o->gpu_clock = active ? 1 : 0;
  ReleaseSRWLockShared(&saver_registry_lock);
  /* Repaint now rather than on the next timer: until it happens the layer
   * still carries the digits the CPU drew, and they would sit on top of the
   * ones the video thread is already shading. */
  if (changed) PostMessageW(overlay, WM_TIMER, 1, 0);
}

int overlay_wants_music(HWND hwnd) {
  Overlay *o = (Overlay *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
  if (!o) return 0;
  refresh(o, 0);
  if (!o->settings.music || !o->settings.on_saver) return 0;
  if (!o->music.title[0] || o->music_hidden) return 0;
  /* A media surface owns the window: the player must not cover the picture. */
  if (o->owner && presentation_active(o->owner)) return 0;
  if (!o->music.playing && !o->music_paused) return 0;
  return 1;
}

int presentation_message(HWND saver, UINT message, HWND media) {
  if (message == PRESENTATION_BEGIN) {
    presentation_reap(saver);
    if (!media || !IsWindow(media) || GetParent(media) != saver ||
        presentation_active(saver)) return 0;
    if (!SetPropW(saver, PRESENTATION_MEDIA, media)) return 0;
    HWND clock = (HWND)GetPropW(saver, SAVER_OVERLAY_PROPERTY);
    if (clock) overlay_show(clock, 0);
    RECT rect;
    if (!GetWindowRect(saver, &rect) ||
        !SetWindowPos(saver, HWND_TOPMOST, rect.left, rect.top,
                      rect.right - rect.left, rect.bottom - rect.top,
                      SWP_NOACTIVATE | SWP_SHOWWINDOW)) {
      presentation_restore(saver);
      return 0;
    }
    return 1;
  }
  if (message == PRESENTATION_END &&
      GetPropW(saver, PRESENTATION_MEDIA) == media) {
    presentation_restore(saver);
    return 1;
  }
  return 0;
}
