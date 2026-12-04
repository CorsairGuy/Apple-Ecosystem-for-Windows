/* Shared visual overlay. See overlay.h for the contract.
 *
 * The clock digits are drawn from this file's own rounded path outlines; no
 * Apple font file or outline is used. Auxiliary text (date, track metadata)
 * uses the installed Segoe UI family. The card and glyphs are composed into a
 * premultiplied layered surface and never read the wallpaper/video pixels.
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

#define OVERLAY_CLASS L"AppleEcosystemOverlay"
#define CONFIG_NAME L"overlay.ini"
#define STATE_NAME L"overlay\\now-playing.ini"

typedef struct {
  int clock, date, music, progress;
  int on_saver, on_mirroring, on_player;
  int hour24;
  int transition_ms;
  int opacity;
  wchar_t locale[LOCALE_NAME_MAX_LENGTH];
  int timezone_minutes; /* INT_MIN = system local time */
} Settings;

typedef struct {
  wchar_t title[512], artist[512], album[512], cover[MAX_PATH * 2];
  int playing;
  long long position_ms, duration_ms;
} NowPlaying;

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
} Overlay;

static ULONG_PTR gdiplus_token;
static int gdiplus_ready;
static wchar_t private_face[LF_FACESIZE];
static void *private_font_data;
static GpFontCollection *private_fonts;

static void copy_wide(wchar_t *dst, size_t cap, const wchar_t *src);
static void app_path(wchar_t *out, size_t cap, const wchar_t *leaf);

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

static void settings_defaults(Settings *s) {
  memset(s, 0, sizeof *s);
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

/* Own rounded numerals. The paths live in a 0..1 box; `size` is the box height. */
static GpPath *glyph_path(wchar_t ch, float size) {
  GpPath *p = NULL;
  if (GdipCreatePath(FillModeAlternate, &p) != Ok || !p) return NULL;
  float s = size;
  #define P(x, y) (GpPointF){ (float)(x) * s, (float)(y) * s }
  if (ch == L'0') {
    GdipAddPathEllipse(p, 0.055f * s, 0.045f * s, 0.66f * s, 0.91f * s);
  } else if (ch == L'1') {
    GdipAddPathLine(p, 0.07f * s, 0.32f * s, 0.50f * s, 0.045f * s);
    GdipAddPathLine(p, 0.50f * s, 0.045f * s, 0.50f * s, 0.955f * s);
  } else if (ch == L'2') {
    GdipAddPathBezier(p, 0.08f * s, 0.29f * s, 0.07f * s, 0.08f * s, 0.30f * s, 0.025f * s,
                      0.46f * s, 0.045f * s);
    GdipAddPathBezier(p, 0.46f * s, 0.045f * s, 0.66f * s, 0.07f * s, 0.64f * s, 0.30f * s,
                      0.50f * s, 0.46f * s);
    GdipAddPathBezier(p, 0.50f * s, 0.46f * s, 0.34f * s, 0.62f * s, 0.11f * s, 0.71f * s,
                      0.08f * s, 0.945f * s);
    GdipAddPathLine(p, 0.08f * s, 0.945f * s, 0.62f * s, 0.945f * s);
  } else if (ch == L'3') {
    GdipAddPathBezier(p, 0.10f * s, 0.20f * s, 0.12f * s, 0.025f * s, 0.57f * s, 0.02f * s,
                      0.57f * s, 0.235f * s);
    GdipAddPathBezier(p, 0.57f * s, 0.235f * s, 0.57f * s, 0.42f * s, 0.37f * s, 0.47f * s,
                      0.28f * s, 0.47f * s);
    GdipAddPathBezier(p, 0.28f * s, 0.47f * s, 0.42f * s, 0.47f * s, 0.61f * s, 0.54f * s,
                      0.61f * s, 0.745f * s);
    GdipAddPathBezier(p, 0.61f * s, 0.745f * s, 0.61f * s, 0.975f * s, 0.12f * s, 0.985f * s,
                      0.08f * s, 0.80f * s);
  } else if (ch == L'4') {
    GdipAddPathLine(p, 0.43f * s, 0.955f * s, 0.43f * s, 0.045f * s);
    GdipAddPathLine(p, 0.43f * s, 0.045f * s, 0.055f * s, 0.64f * s);
    GdipAddPathLine(p, 0.055f * s, 0.64f * s, 0.625f * s, 0.64f * s);
  } else if (ch == L'5') {
    GdipAddPathLine(p, 0.58f * s, 0.05f * s, 0.18f * s, 0.05f * s);
    GdipAddPathLine(p, 0.18f * s, 0.05f * s, 0.14f * s, 0.43f * s);
    GdipAddPathBezier(p, 0.14f * s, 0.43f * s, 0.32f * s, 0.36f * s, 0.62f * s, 0.42f * s,
                      0.62f * s, 0.69f * s);
    GdipAddPathBezier(p, 0.62f * s, 0.69f * s, 0.62f * s, 0.98f * s, 0.10f * s, 0.99f * s,
                      0.08f * s, 0.80f * s);
  } else if (ch == L'6') {
    GdipAddPathBezier(p, 0.55f * s, 0.06f * s, 0.20f * s, 0.10f * s, 0.075f * s, 0.36f * s,
                      0.09f * s, 0.65f * s);
    GdipAddPathBezier(p, 0.09f * s, 0.65f * s, 0.11f * s, 0.92f * s, 0.30f * s, 0.995f * s,
                      0.42f * s, 0.98f * s);
    GdipAddPathBezier(p, 0.42f * s, 0.98f * s, 0.62f * s, 0.955f * s, 0.64f * s, 0.66f * s,
                      0.50f * s, 0.56f * s);
    GdipAddPathBezier(p, 0.50f * s, 0.56f * s, 0.36f * s, 0.46f * s, 0.12f * s, 0.56f * s,
                      0.10f * s, 0.74f * s);
  } else if (ch == L'7') {
    GdipAddPathLine(p, 0.06f * s, 0.05f * s, 0.62f * s, 0.05f * s);
    GdipAddPathLine(p, 0.62f * s, 0.05f * s, 0.30f * s, 0.955f * s);
  } else if (ch == L'8') {
    GdipAddPathEllipse(p, 0.10f * s, 0.035f * s, 0.48f * s, 0.45f * s);
    GdipAddPathEllipse(p, 0.065f * s, 0.47f * s, 0.55f * s, 0.49f * s);
  } else if (ch == L'9') {
    GdipAddPathBezier(p, 0.10f * s, 0.92f * s, 0.45f * s, 0.88f * s, 0.58f * s, 0.62f * s,
                      0.56f * s, 0.33f * s);
    GdipAddPathBezier(p, 0.56f * s, 0.33f * s, 0.54f * s, 0.06f * s, 0.36f * s, 0.0f,
                      0.24f * s, 0.02f * s);
    GdipAddPathBezier(p, 0.24f * s, 0.02f * s, 0.04f * s, 0.05f * s, 0.02f * s, 0.34f * s,
                      0.16f * s, 0.44f * s);
    GdipAddPathBezier(p, 0.16f * s, 0.44f * s, 0.30f * s, 0.54f * s, 0.54f * s, 0.44f * s,
                      0.56f * s, 0.26f * s);
  } else if (ch == L':') {
    GdipAddPathEllipse(p, 0.42f * s, 0.29f * s, 0.105f * s, 0.105f * s);
    GdipAddPathEllipse(p, 0.42f * s, 0.625f * s, 0.105f * s, 0.105f * s);
  }
  #undef P
  return p;
}

static void draw_glyph(GpGraphics *g, wchar_t ch, float x, float y, float size, int alpha) {
  if (alpha <= 0) return;
  if (ch == L':') {
    GpSolidFill *dots = NULL;
    GdipCreateSolidFill(((ARGB)alpha << 24) | 0x00F2F7FF, &dots);
    if (dots) {
      float r = size * 0.07f;
      GdipFillEllipse(g, dots, x + size * 0.50f - r, y + size * 0.30f - r, r * 2, r * 2);
      GdipFillEllipse(g, dots, x + size * 0.50f - r, y + size * 0.68f - r, r * 2, r * 2);
      GdipDeleteBrush(dots);
    }
    return;
  }
  GpPath *path = glyph_path(ch, size);
  if (!path) return;
  GpMatrix *matrix = NULL;
  if (GdipCreateMatrix(&matrix) == Ok && matrix) {
    GdipTranslateMatrix(matrix, x, y, MatrixOrderAppend);
    GdipTransformPath(path, matrix);
    GdipDeleteMatrix(matrix);
  }
  GpRectF box = {x, y, size, size};
  GpLineGradient *gradient = NULL;
  GpPen *pen = NULL;
  ARGB top = ((ARGB)alpha << 24) | 0x00FFFFFF;
  ARGB bottom = ((ARGB)(alpha * 88 / 100) << 24) | 0x00C5D3E2;
  if (GdipCreateLineBrushFromRect(&box, top, bottom, LinearGradientModeVertical, WrapModeTile,
                                  &gradient) == Ok &&
      gradient) {
    if (GdipCreatePen2((GpBrush *)gradient, size * 0.22f, UnitPixel, &pen) == Ok && pen) {
      GdipSetPenLineCap197819(pen, LineCapRound, LineCapRound, DashCapRound);
      GdipSetPenLineJoin(pen, LineJoinRound);
      GdipDrawPath(g, pen, path);
      GdipDeletePen(pen);
    }
    GdipDeleteBrush(gradient);
  }
  GdipDeletePath(path);
}

/* Short vertical exposure used only while a digit rolls: three samples
 * approximate the motion blur without requiring a GDI+ effect object. */
static void draw_glyph_motion(GpGraphics *g, wchar_t ch, float x, float y, float size,
                              int alpha) {
  if (alpha <= 0) return;
  int share = alpha / 3;
  if (share <= 0) return;
  for (int i = -1; i <= 1; i++)
    draw_glyph(g, ch, x, y + (float)i * size * 0.025f, size, share);
}

static float glyph_advance(wchar_t ch) {
  if (ch >= L'0' && ch <= L'9') return 0.86f;
  if (ch == L':') return 0.40f;
  if (ch == L'.' || ch == L',') return 0.32f;
  return 0.40f;
}

static void draw_clock(Overlay *o, GpGraphics *g, ULONGLONG now) {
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

  float clock_size = (float)o->h * 0.08f;
  if (clock_size < 48) clock_size = 48;
  float date_size = (float)o->h * 0.021f;
  if (date_size < 12) date_size = 12;
  float top = (float)o->h * 0.089f;
  float date_h = o->settings.date ? date_size * 1.45f : 0;
  float gap = (float)o->h * 0.030f;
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
  GpRectF clip = {x, y, total_w, clock_size};
  GdipSetClipRect(g, clip.X, clip.Y, clip.Width, clip.Height, CombineModeIntersect);
  for (size_t i = 0; i < current_len; i++) {
    wchar_t ch = o->current[i];
    float advance = glyph_advance(ch) * clock_size;
    int same = i < previous_len && o->previous[i] == ch;
    if ((ch >= L'0' && ch <= L'9') || ch == L':') {
      if (!animating || same) {
        draw_glyph(g, ch, x, y, clock_size, o->settings.opacity);
      } else {
        if (i < previous_len)
          draw_glyph_motion(g, o->previous[i], x, y - (float)(roll * progress), clock_size,
                            (int)(o->settings.opacity * (1.0 - progress)));
        draw_glyph_motion(g, ch, x, y + (float)(roll * (1.0 - progress)), clock_size,
                          (int)(o->settings.opacity * progress));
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
  GpSolidFill *fill = NULL;
  GdipCreateSolidFill(0x9A14181E, &fill);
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

static void paint(Overlay *o) {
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
  GdipGraphicsClear(g, 0x00000000);
  ULONGLONG now = GetTickCount64();
  /* Card first, then the date/time: information stays legible if a small
   * surface makes the card and clock overlap. */
  draw_music(o, g);
  draw_clock(o, g, now);
  GdipDeleteGraphics(g);
  GdiFlush();
  POINT dst = {o->x, o->y};
  POINT src = {0, 0};
  SIZE size = {o->w, o->h};
  HDC screen = GetDC(NULL);
  BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
  UpdateLayeredWindow(o->hwnd, screen, &dst, &size, o->dc, &src, 0, &blend, ULW_ALPHA);
  if (screen) ReleaseDC(NULL, screen);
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
      o->music = fresh;
      o->music_hash = hash;
      sync_cover(o);
    }
  }
}

static int context_enabled(const Overlay *o) {
  if (!o->settings.clock && !o->settings.date && !o->settings.music) return 0;
  switch (o->context) {
    case OVERLAY_SAVER: return o->settings.on_saver;
    case OVERLAY_MIRROR: return o->settings.on_mirroring;
    case OVERLAY_PLAYER: return o->settings.on_player;
    default: return 0;
  }
}

static void tick(Overlay *o) {
  follow_owner(o);
  refresh(o, 0);
  int animating = 0;
  if (o->changed_at) {
    ULONGLONG now = GetTickCount64();
    int duration = o->settings.transition_ms > 0 ? o->settings.transition_ms : 560;
    if (now - o->changed_at < (ULONGLONG)duration) animating = 1;
    else o->changed_at = 0;
  }
  if (!o->visible) return;
  if (!context_enabled(o)) {
    ShowWindow(o->hwnd, SW_HIDE);
    return;
  }
  if (!IsWindowVisible(o->hwnd))
    SetWindowPos(o->hwnd, HWND_TOP, o->x, o->y, o->w, o->h,
                 SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
  paint(o);
  SetTimer(o->hwnd, 1, animating ? 16 : 350, NULL);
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
  if (msg == WM_NCHITTEST) return HTTRANSPARENT;
  if (msg == WM_ERASEBKGND) return 1;
  if (msg == WM_DESTROY && o) {
    KillTimer(hwnd, 1);
    free_cover(o);
    if (o->dc) DeleteDC(o->dc);
    if (o->dib) DeleteObject(o->dib);
    o->dib = NULL;
    o->dc = NULL;
    o->bits = NULL;
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    free(o);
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
  o->owner = owner;
  o->context = context;
  o->x = x;
  o->y = y;
  o->w = width;
  o->h = height;
  o->dpi = 96;
  settings_defaults(&o->settings);
  read_settings(&o->settings);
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
    paint(o);
    SetTimer(hwnd, 1, 350, NULL);
  } else {
    o->visible = 0;
    KillTimer(hwnd, 1);
    ShowWindow(hwnd, SW_HIDE);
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
  if (o->visible) paint(o);
}

void overlay_set_context(HWND hwnd, int context) {
  Overlay *o = (Overlay *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
  if (o) o->context = context;
}

void overlay_destroy(HWND hwnd) {
  if (hwnd) DestroyWindow(hwnd);
}
