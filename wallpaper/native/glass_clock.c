/* The clock face: the time drawn as Liquid Glass glyphs, and the date above it.
 *
 * There are no plates. The digits themselves are the glass: the time string is
 * rasterized with the Clock Digits face, the hand-drawn outlines baked into a
 * TTF, turned into a signed distance field on the CPU (the reference's
 * `digits.js` does exactly this, with the same Felzenszwalb transform and the
 * same 3x3 smoothing) and handed to the V2 shader's glyph kind, which shades
 * the strokes with the reference clock's own material. The digits are
 * monospaced by hand, so the width of the clock never depends on which
 * numbers are showing.
 *
 * When the minute changes, the characters that differ roll: the old glyphs
 * leave upward and the new ones rise from below, 420 ms, the duration the
 * previous saver clock used for its crossfade.
 *
 * The field holds two distances per texel, red for the text being shown and
 * green for the text it replaced, so the roll is one draw and the digits never
 * double up.
 */
#if defined(_WIN32)

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include "glass_clock.h"

#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <windows.h>

/* The layout, as fractions of the surface height: the digits alone, in the
 * middle of the surface and 30% smaller than the first full-screen layout. */
#define CLOCK_TIME_CENTER 0.5000f
#define CLOCK_TIME_FONT 0.1750f
/* Padding around the glyphs in the distance field, in CSS pixels. */
#define CLOCK_FIELD_PAD 8
/* How long a changed digit takes to roll out and the new one in. */
#define CLOCK_ROLL_SECONDS 0.42
#define CLOCK_ROLL_CELLS 4

typedef struct {
  ID3D11ShaderResourceView *view;
  int width, height;
  int x, y;
} TextSprite;

typedef struct {
  float rect[4];
  float surface[4];
} TextConstants;

struct GlassClock {
  ID3D11Device *device;
  ID3D11DeviceContext *context;
  GlassV2 *glass;
  ID3D11VertexShader *text_vs;
  ID3D11PixelShader *text_ps;
  ID3D11Buffer *text_constants;
  ID3D11SamplerState *sampler;
  ID3D11BlendState *blend;
  TextSprite date_text;
  /* The glyphs: the field texture and the two distance fields it was built
   * from. `current` is the text on screen and becomes the old channel on the
   * next change. */
  ID3D11Texture2D *field_texture;
  ID3D11ShaderResourceView *field_view;
  int field_width, field_height;
  float *current_field;
  int current_width, current_height;
  GlassV2Shape glyph;
  wchar_t time_string[32];
  wchar_t date_string[64];
  float cells[CLOCK_ROLL_CELLS][4]; /* x0, x1, y0, y1: one rolled character */
  int cell_count;
  int roll_pending;
  int rolling;
  double roll_start;
  int width, height;
  float dpr;
  int ready;
  char error[256];
};

/* -------------------------------------------------------------- material -- */

void glass_clock_material(GlassV2Material *material) {
  if (!material) return;
  /* `MATERIAL` from the reference's clock/digits.js, value for value: the
   * package default is calibrated for cards, this one for letter strokes. */
  material->refraction = 104.0f;
  material->edgeReach = 0.4f;
  material->edgeWidth = 0.35f;
  material->dispersion = 3.6f;
  material->frost = 0.0f;
  material->backdropBlur = 0.0f;
  material->body = 1.0f;
  material->absorption = 1.2f;
  material->tint = 0.2f;
  material->rim = 1.0f;
  material->reflection = 1.0f;
  material->highlight = 0.8f;
  material->lightAngle = 136.0f;
  material->echo = 0.3f;
  material->hairline = 1.0f;
  material->hairWidth = 0.6f;
  material->roundness = 0.47f;
}

/* ---------------------------------------------------------------- field -- */

/* Felzenszwalb's exact squared distance transform, one dimension. */
static void distance_1d(const float *f, int n, float *d, int *v, float *z) {
  int k = 0;
  v[0] = 0;
  z[0] = -FLT_MAX;
  z[1] = FLT_MAX;
  for (int q = 1; q < n; q++) {
    float s = ((f[q] + (float)q * (float)q) -
               (f[v[k]] + (float)v[k] * (float)v[k])) /
              (2.0f * (float)q - 2.0f * (float)v[k]);
    while (s <= z[k]) {
      k--;
      s = ((f[q] + (float)q * (float)q) -
           (f[v[k]] + (float)v[k] * (float)v[k])) /
          (2.0f * (float)q - 2.0f * (float)v[k]);
    }
    k += 1;
    v[k] = q;
    z[k] = s;
    z[k + 1] = FLT_MAX;
  }
  k = 0;
  for (int q = 0; q < n; q++) {
    while (z[k + 1] < (float)q) k += 1;
    float delta = (float)(q - v[k]);
    d[q] = delta * delta + f[v[k]];
  }
}

/* Squared distance from every texel to the nearest seed, the reference's
 * distanceField(). */
static float *distance_transform(const unsigned char *seed, int w, int h) {
  const float beyond = 1.0e20f;
  int extent = w > h ? w : h;
  float *grid = (float *)malloc(sizeof(float) * (size_t)w * (size_t)h);
  float *f = NULL, *d = NULL, *z = NULL;
  int *v = NULL;
  if (grid) {
    f = (float *)calloc((size_t)extent, sizeof(float));
    d = (float *)calloc((size_t)extent, sizeof(float));
    v = (int *)calloc((size_t)extent, sizeof(int));
    z = (float *)calloc((size_t)extent + 1, sizeof(float));
  }
  if (!grid || !f || !d || !v || !z) {
    free(grid);
    free(f);
    free(d);
    free(v);
    free(z);
    return NULL;
  }
  for (size_t i = 0, n = (size_t)w * (size_t)h; i < n; i++)
    grid[i] = seed[i] ? 0.0f : beyond;
  for (int x = 0; x < w; x++) {
    for (int y = 0; y < h; y++) f[y] = grid[(size_t)y * w + x];
    distance_1d(f, h, d, v, z);
    for (int y = 0; y < h; y++) grid[(size_t)y * w + x] = d[y];
  }
  for (int y = 0; y < h; y++) {
    for (int x = 0; x < w; x++) f[x] = grid[(size_t)y * w + x];
    distance_1d(f, w, d, v, z);
    for (int x = 0; x < w; x++) grid[(size_t)y * w + x] = d[x];
  }
  free(f);
  free(d);
  free(v);
  free(z);
  return grid;
}

/* Signed distance in pixels: negative inside the glyphs, positive outside. */
static float *signed_field(const unsigned char *mask, int w, int h) {
  unsigned char *inverted = (unsigned char *)malloc((size_t)w * (size_t)h);
  if (inverted) memset(inverted, 0, (size_t)w * (size_t)h);
  float *to_foreground = distance_transform(mask, w, h);
  float *to_background = NULL;
  float *sdf = (float *)malloc(sizeof(float) * (size_t)w * (size_t)h);
  if (inverted) {
    for (size_t i = 0, n = (size_t)w * (size_t)h; i < n; i++)
      inverted[i] = mask[i] ? 0 : 1;
    to_background = distance_transform(inverted, w, h);
  }
  if (!to_foreground || !to_background || !sdf) {
    free(inverted);
    free(to_foreground);
    free(to_background);
    free(sdf);
    return NULL;
  }
  for (size_t i = 0, n = (size_t)w * (size_t)h; i < n; i++)
    sdf[i] = mask[i] ? -sqrtf(to_background[i]) : sqrtf(to_foreground[i]);
  free(inverted);
  free(to_foreground);
  free(to_background);

  /* The hard mask leaves a one-pixel staircase; the specular term would turn
   * that into beads along the contour, so soften it like the reference. */
  float *smoothed = (float *)malloc(sizeof(float) * (size_t)w * (size_t)h);
  if (!smoothed) {
    free(sdf);
    return NULL;
  }
  for (int y = 0; y < h; y++) {
    for (int x = 0; x < w; x++) {
      float sum = 0.0f;
      int count = 0;
      for (int j = -1; j <= 1; j++) {
        int yy = y + j;
        if (yy < 0 || yy >= h) continue;
        for (int i = -1; i <= 1; i++) {
          int xx = x + i;
          if (xx < 0 || xx >= w) continue;
          sum += sdf[(size_t)yy * w + xx];
          count += 1;
        }
      }
      smoothed[(size_t)y * w + x] = sum / (float)count;
    }
  }
  free(sdf);
  return smoothed;
}

/* --------------------------------------------------------------- glyphs -- */

static void release_field(GlassClock *clock) {
  if (clock->field_view) {
    clock->field_view->lpVtbl->Release(clock->field_view);
    clock->field_view = NULL;
  }
  if (clock->field_texture) {
    clock->field_texture->lpVtbl->Release(clock->field_texture);
    clock->field_texture = NULL;
  }
  clock->field_width = clock->field_height = 0;
}

/* One texture, two distances: red is the text on screen, green the text it
 * replaced. Rows are written bottom-up, the fragment space the shader samples
 * in. */
static int upload_field(GlassClock *clock, const float *fresh,
                        const float *previous) {
  int w = clock->field_width, h = clock->field_height;
  if (w < 2 || h < 2) return 0;
  float *pixels = (float *)malloc(sizeof(float) * 2 * (size_t)w * (size_t)h);
  if (!pixels) return 0;
  for (int y = 0; y < h; y++) {
    const float *new_row = fresh + (size_t)(h - 1 - y) * w;
    const float *old_row = previous ? previous + (size_t)(h - 1 - y) * w
                                    : new_row;
    float *out = pixels + (size_t)y * w * 2;
    for (int x = 0; x < w; x++) {
      out[2 * x + 0] = new_row[x];
      out[2 * x + 1] = old_row[x];
    }
  }

  if (!clock->field_texture) {
    D3D11_TEXTURE2D_DESC desc;
    memset(&desc, 0, sizeof desc);
    desc.Width = (UINT)w;
    desc.Height = (UINT)h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R32G32_FLOAT;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data;
    memset(&data, 0, sizeof data);
    data.pSysMem = pixels;
    data.SysMemPitch = (UINT)w * 8;
    if (FAILED(clock->device->lpVtbl->CreateTexture2D(
            clock->device, &desc, &data, &clock->field_texture)) ||
        !clock->field_texture) {
      free(pixels);
      snprintf(clock->error, sizeof clock->error,
               "the glyph field was refused");
      return 0;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC srv;
    memset(&srv, 0, sizeof srv);
    srv.Format = DXGI_FORMAT_R32G32_FLOAT;
    srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1;
    if (FAILED(clock->device->lpVtbl->CreateShaderResourceView(
            clock->device, (ID3D11Resource *)clock->field_texture, &srv,
            &clock->field_view)) ||
        !clock->field_view) {
      free(pixels);
      snprintf(clock->error, sizeof clock->error,
               "the glyph field view was refused");
      return 0;
    }
  } else {
    clock->context->lpVtbl->UpdateSubresource(
        clock->context, (ID3D11Resource *)clock->field_texture, 0, NULL, pixels,
        (UINT)w * 8, 0);
  }
  free(pixels);
  return 1;
}

/* Rasterizes the time with GDI into a coverage mask, and measures where each
 * character starts so a changed one has a cell to roll in. */
static int rasterize_time(GlassClock *clock, const wchar_t *text, int font_px,
                          unsigned char **mask_out, int *width_out,
                          int *height_out, int *text_left, int *prefix,
                          int prefix_cap) {
  HDC screen = GetDC(NULL);
  HDC dc = CreateCompatibleDC(screen);
  /* The clock's own face: the hand-drawn outlines baked into ClockDigits.ttf.
   * It is a regular font now, so the glass engine draws it like any other. */
  HFONT font = CreateFontW(-font_px, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                           DEFAULT_PITCH, L"Clock Digits");
  HGDIOBJ old = SelectObject(dc, font);
  int length = (int)wcslen(text);
  /* Monospaced by hand: Nunito's figures are proportional, so every digit gets
   * the widest digit's cell and the colon its own. "14:07" and "14:11" are
   * then exactly as wide as each other, so the field never moves under the
   * face and the roll always finds a previous field of the same size. */
  int digit_cell = 0;
  for (wchar_t digit = L'0'; digit <= L'9'; digit++) {
    SIZE size;
    if (GetTextExtentPoint32W(dc, &digit, 1, &size) && size.cx > digit_cell)
      digit_cell = size.cx;
  }
  SIZE colon;
  if (!GetTextExtentPoint32W(dc, L":", 1, &colon)) colon.cx = digit_cell;
  int count = length < 63 ? length : 63;
  int offsets[64];
  int cells[64];
  int total = 0;
  for (int i = 0; i < count; i++) {
    offsets[i] = total;
    cells[i] = text[i] == L':' ? colon.cx : digit_cell;
    total += cells[i];
  }
  SIZE extent;
  int ok = 0;
  if (digit_cell > 1 && total > 1 &&
      GetTextExtentPoint32W(dc, text, length, &extent) && extent.cy > 1) {
    int w = total + 2 * CLOCK_FIELD_PAD;
    int h = extent.cy + 2 * CLOCK_FIELD_PAD;
    int left = CLOCK_FIELD_PAD;
    BITMAPINFO info;
    memset(&info, 0, sizeof info);
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = w;
    info.bmiHeader.biHeight = -h;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    unsigned char *dib = NULL;
    HBITMAP bitmap =
        CreateDIBSection(screen, &info, DIB_RGB_COLORS, (void **)&dib, NULL, 0);
    if (bitmap && dib) {
      HGDIOBJ old_bitmap = SelectObject(dc, bitmap);
      RECT all = {0, 0, w, h};
      HBRUSH black = CreateSolidBrush(RGB(0, 0, 0));
      FillRect(dc, &all, black);
      DeleteObject(black);
      SetBkMode(dc, TRANSPARENT);
      SetTextColor(dc, RGB(255, 255, 255));
      SetTextAlign(dc, TA_LEFT | TA_TOP);
      for (int i = 0; i < count; i++) {
        SIZE glyph;
        if (!GetTextExtentPoint32W(dc, text + i, 1, &glyph)) continue;
        TextOutW(dc, left + offsets[i] + (cells[i] - glyph.cx) / 2,
                 CLOCK_FIELD_PAD, text + i, 1);
      }
      GdiFlush();

      unsigned char *mask = (unsigned char *)malloc((size_t)w * (size_t)h);
      if (mask) {
        for (size_t i = 0, n = (size_t)w * (size_t)h; i < n; i++)
          mask[i] = dib[i * 4] > 127 ? 1 : 0;
        int prefix_count = length < prefix_cap ? length : prefix_cap;
        prefix[0] = 0;
        for (int i = 1; i <= prefix_count; i++)
          prefix[i] = offsets[i - 1] + cells[i - 1];
        *mask_out = mask;
        *width_out = w;
        *height_out = h;
        *text_left = left;
        ok = 1;
      }
      SelectObject(dc, old_bitmap);
      DeleteObject(bitmap);
    }
  }
  SelectObject(dc, old);
  DeleteObject(font);
  DeleteDC(dc);
  ReleaseDC(NULL, screen);
  if (!ok) snprintf(clock->error, sizeof clock->error, "time rasterization failed");
  return ok;
}

/* --------------------------------------------------------------- layout -- */

static void release_sprite(TextSprite *sprite) {
  if (sprite->view) sprite->view->lpVtbl->Release(sprite->view);
  sprite->view = NULL;
}

/* Rasterizes the date into an R8 coverage texture: plain text, no glass. */
static int rasterize_date(GlassClock *clock, const wchar_t *text, int pixels) {
  HDC screen = GetDC(NULL);
  HDC dc = CreateCompatibleDC(screen);
  HFONT font = CreateFontW(-pixels, 0, 0, 0, FW_MEDIUM, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                           DEFAULT_PITCH, L"Inter");
  HGDIOBJ old = SelectObject(dc, font);
  TextSprite *sprite = &clock->date_text;
  SIZE extent;
  int ok = 0;
  if (GetTextExtentPoint32W(dc, text, (int)wcslen(text), &extent)) {
    int w = extent.cx + 8;
    int h = extent.cy + 8;
    if (w >= 2 && h >= 2) {
      BITMAPINFO info;
      memset(&info, 0, sizeof info);
      info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
      info.bmiHeader.biWidth = w;
      info.bmiHeader.biHeight = -h;
      info.bmiHeader.biPlanes = 1;
      info.bmiHeader.biBitCount = 32;
      info.bmiHeader.biCompression = BI_RGB;
      unsigned char *dib = NULL;
      HBITMAP bitmap = CreateDIBSection(screen, &info, DIB_RGB_COLORS,
                                        (void **)&dib, NULL, 0);
      if (bitmap && dib) {
        HGDIOBJ old_bitmap = SelectObject(dc, bitmap);
        RECT all = {0, 0, w, h};
        HBRUSH black = CreateSolidBrush(RGB(0, 0, 0));
        FillRect(dc, &all, black);
        DeleteObject(black);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        DrawTextW(dc, text, -1, &all,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        GdiFlush();
        unsigned char *coverage = (unsigned char *)malloc((size_t)w * h);
        if (coverage) {
          for (size_t i = 0; i < (size_t)w * h; i++) coverage[i] = dib[i * 4];
          D3D11_TEXTURE2D_DESC desc;
          memset(&desc, 0, sizeof desc);
          desc.Width = (UINT)w;
          desc.Height = (UINT)h;
          desc.MipLevels = 1;
          desc.ArraySize = 1;
          desc.Format = DXGI_FORMAT_R8_UNORM;
          desc.SampleDesc.Count = 1;
          desc.Usage = D3D11_USAGE_DEFAULT;
          desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
          D3D11_SUBRESOURCE_DATA data;
          memset(&data, 0, sizeof data);
          data.pSysMem = coverage;
          data.SysMemPitch = (UINT)w;
          ID3D11Texture2D *texture = NULL;
          if (SUCCEEDED(clock->device->lpVtbl->CreateTexture2D(
                  clock->device, &desc, &data, &texture)) &&
              texture) {
            D3D11_SHADER_RESOURCE_VIEW_DESC srv;
            memset(&srv, 0, sizeof srv);
            srv.Format = DXGI_FORMAT_R8_UNORM;
            srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srv.Texture2D.MipLevels = 1;
            release_sprite(sprite);
            ok = SUCCEEDED(clock->device->lpVtbl->CreateShaderResourceView(
                clock->device, (ID3D11Resource *)texture, &srv,
                &sprite->view));
            texture->lpVtbl->Release(texture);
          }
          free(coverage);
        }
        SelectObject(dc, old_bitmap);
        DeleteObject(bitmap);
      }
      sprite->width = ok ? w : 0;
      sprite->height = ok ? h : 0;
    }
  }
  SelectObject(dc, old);
  DeleteObject(font);
  DeleteDC(dc);
  ReleaseDC(NULL, screen);
  if (!ok) snprintf(clock->error, sizeof clock->error, "date rasterization failed");
  return ok;
}

static int layout(GlassClock *clock, int width, int height) {
  SYSTEMTIME now;
  GetLocalTime(&now);
  static const wchar_t *days[7] = {L"Sunday",   L"Monday", L"Tuesday",
                                   L"Wednesday", L"Thursday", L"Friday",
                                   L"Saturday"};
  static const wchar_t *months[12] = {L"January",   L"February", L"March",
                                      L"April",     L"May",      L"June",
                                      L"July",      L"August",   L"September",
                                      L"October",   L"November", L"December"};
  wchar_t previous[32];
  wcscpy(previous, clock->time_string);
  swprintf(clock->time_string, 32, L"%02d:%02d", now.wHour, now.wMinute);
  swprintf(clock->date_string, 64, L"%s, %s %d", days[now.wDayOfWeek],
           months[now.wMonth - 1], now.wDay);

  float scale = (float)height;
  int time_font = (int)(scale * CLOCK_TIME_FONT);
  if (time_font < 8) time_font = 8;

  unsigned char *mask = NULL;
  int field_width = 0, field_height = 0, text_left = CLOCK_FIELD_PAD;
  int prefix[64];
  memset(prefix, 0, sizeof prefix);
  if (!rasterize_time(clock, clock->time_string, time_font, &mask, &field_width,
                      &field_height, &text_left, prefix, 63))
    return 0;
  float *fresh = signed_field(mask, field_width, field_height);
  free(mask);
  if (!fresh) {
    snprintf(clock->error, sizeof clock->error, "the glyph field could not be built");
    return 0;
  }

  float box_x = ((float)width - (float)field_width) * 0.5f;
  float box_y = scale * CLOCK_TIME_CENTER - (float)field_height * 0.5f;

  /* Which characters changed, and from where to where they are drawn. A
   * different length (a new format, not a new minute) just replaces the text. */
  int length = (int)wcslen(clock->time_string);
  int previous_length = (int)wcslen(previous);
  int reuse = clock->current_field &&
              clock->current_width == field_width &&
              clock->current_height == field_height &&
              previous_length == length;
  clock->cell_count = 0;
  if (reuse) {
    /* The band is the line of digits itself, so the outgoing glyph is cut off
     * by it instead of floating above the clock. */
    float band_top = box_y + (float)CLOCK_FIELD_PAD;
    float band_bottom = box_y + (float)field_height - (float)CLOCK_FIELD_PAD;
    for (int i = 0; i < length && clock->cell_count < CLOCK_ROLL_CELLS; i++) {
      if (previous[i] == clock->time_string[i]) continue;
      clock->cells[clock->cell_count][0] =
          box_x + (float)(text_left + prefix[i]);
      clock->cells[clock->cell_count][1] =
          box_x + (float)(text_left + prefix[i + 1]);
      clock->cells[clock->cell_count][2] = band_top;
      clock->cells[clock->cell_count][3] = band_bottom;
      clock->cell_count += 1;
    }
  }

  const float *old_field = reuse ? clock->current_field : NULL;
  if (clock->field_width != field_width || clock->field_height != field_height)
    release_field(clock);
  clock->field_width = field_width;
  clock->field_height = field_height;
  if (!upload_field(clock, fresh, old_field)) {
    free(fresh);
    return 0;
  }
  free(clock->current_field);
  clock->current_field = fresh;
  clock->current_width = field_width;
  clock->current_height = field_height;
  clock->roll_pending = clock->cell_count > 0;

  glass_v2_shape_init(&clock->glyph, box_x, box_y, (float)field_width,
                      (float)field_height);
  clock->glyph.kind = GLASS_V2_GLYPH;

  clock->width = width;
  clock->height = height;
  return 1;
}

/* ---------------------------------------------------------------- setup -- */

typedef HRESULT(WINAPI *ClockCompile)(const void *source, size_t size,
                                      const char *name, const void *macros,
                                      void *include, const char *entry,
                                      const char *target, unsigned flags1,
                                      unsigned flags2, ID3DBlob **blob,
                                      ID3DBlob **errors);

/* The date's coverage pass: white glyphs over the glass. */
static const char *kTextShader =
    "cbuffer Text : register(b0) { float4 rect; float4 surface; };\n"
    "struct VsOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VsOut VSMain(uint id : SV_VertexID)\n"
    "{\n"
    "  float2 corner = float2(id & 1u, id >> 1u);\n"
    "  float2 p = rect.xy + corner * rect.zw;\n"
    "  VsOut o;\n"
    "  o.pos = float4(p.x * surface.z * 2.0 - 1.0,\n"
    "                 1.0 - p.y * surface.w * 2.0, 0.0, 1.0);\n"
    "  o.uv = corner;\n"
    "  return o;\n"
    "}\n"
    "Texture2D TextTex : register(t0);\n"
    "SamplerState TextSampler : register(s0);\n"
    "float4 PSMain(VsOut vertex) : SV_Target\n"
    "{\n"
    "  float coverage = TextTex.Sample(TextSampler, vertex.uv).r;\n"
    "  return float4(1.0, 1.0, 1.0, coverage);\n"
    "}\n";

static int compile_stage(GlassClock *clock, ClockCompile compile,
                         const char *entry, const char *profile, void **out) {
  ID3DBlob *code = NULL;
  ID3DBlob *errors = NULL;
  HRESULT hr = compile(kTextShader, strlen(kTextShader), "glass-clock", NULL,
                       NULL, entry, profile, 0, 0, &code, &errors);
  if (FAILED(hr) || !code) {
    if (errors) {
      const char *text = (const char *)errors->lpVtbl->GetBufferPointer(errors);
      snprintf(clock->error, sizeof clock->error, "text %s: %.160s", profile,
               text ? text : "");
      errors->lpVtbl->Release(errors);
    }
    return 0;
  }
  if (errors) errors->lpVtbl->Release(errors);
  if (!strcmp(entry, "VSMain"))
    hr = clock->device->lpVtbl->CreateVertexShader(
        clock->device, code->lpVtbl->GetBufferPointer(code),
        code->lpVtbl->GetBufferSize(code), NULL, (ID3D11VertexShader **)out);
  else
    hr = clock->device->lpVtbl->CreatePixelShader(
        clock->device, code->lpVtbl->GetBufferPointer(code),
        code->lpVtbl->GetBufferSize(code), NULL, (ID3D11PixelShader **)out);
  code->lpVtbl->Release(code);
  return SUCCEEDED(hr);
}

GlassClock *glass_clock_create(ID3D11Device *device,
                               ID3D11DeviceContext *context) {
  if (!device || !context) return NULL;
  GlassClock *clock = (GlassClock *)calloc(1, sizeof *clock);
  if (!clock) return NULL;
  clock->device = device;
  clock->context = context;
  clock->dpr = 1.0f;
  clock->glass = glass_v2_create(device, context);
  if (!glass_v2_ready(clock->glass)) {
    snprintf(clock->error, sizeof clock->error, "%s",
             glass_v2_error(clock->glass));
    return clock;
  }

  HMODULE library = LoadLibraryW(L"d3dcompiler_47.dll");
  ClockCompile compile = library
                             ? (ClockCompile)(void *)GetProcAddress(
                                   library, "D3DCompile")
                             : NULL;
  if (!compile) {
    snprintf(clock->error, sizeof clock->error, "D3DCompile is missing");
    return clock;
  }
  if (!compile_stage(clock, compile, "VSMain", "vs_5_0",
                     (void **)&clock->text_vs) ||
      !compile_stage(clock, compile, "PSMain", "ps_5_0",
                     (void **)&clock->text_ps))
    return clock;

  D3D11_BUFFER_DESC buffer;
  memset(&buffer, 0, sizeof buffer);
  buffer.ByteWidth = sizeof(TextConstants);
  buffer.Usage = D3D11_USAGE_DEFAULT;
  buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  if (FAILED(device->lpVtbl->CreateBuffer(device, &buffer, NULL,
                                          &clock->text_constants))) {
    snprintf(clock->error, sizeof clock->error,
             "the text constant buffer was refused");
    return clock;
  }

  D3D11_SAMPLER_DESC sampler;
  memset(&sampler, 0, sizeof sampler);
  sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  sampler.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampler.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampler.MaxLOD = D3D11_FLOAT32_MAX;
  if (FAILED(device->lpVtbl->CreateSamplerState(device, &sampler,
                                                &clock->sampler))) {
    snprintf(clock->error, sizeof clock->error, "the text sampler was refused");
    return clock;
  }

  /* Straight alpha: the coverage is the glyph's own alpha. */
  D3D11_BLEND_DESC blend;
  memset(&blend, 0, sizeof blend);
  blend.RenderTarget[0].BlendEnable = TRUE;
  blend.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
  blend.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
  blend.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
  blend.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
  blend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
  blend.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
  blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  if (FAILED(device->lpVtbl->CreateBlendState(device, &blend,
                                              &clock->blend))) {
    snprintf(clock->error, sizeof clock->error,
             "the text blend state was refused");
    return clock;
  }
  clock->ready = 1;
  return clock;
}

int glass_clock_ready(const GlassClock *clock) { return clock && clock->ready; }

const char *glass_clock_error(const GlassClock *clock) {
  return clock ? clock->error : "no glass clock";
}

void glass_clock_set_dpr(GlassClock *clock, float dpr) {
  if (!clock) return;
  if (dpr > 0.0f) clock->dpr = dpr;
  glass_v2_set_dpr(clock->glass, clock->dpr);
}

void glass_clock_set_probe(GlassClock *clock, const unsigned char *bgra,
                           int width, int height) {
  if (clock) glass_v2_set_probe(clock->glass, bgra, width, height);
}

/* --------------------------------------------------------------- appear -- */

void glass_clock_reset(GlassClock *clock) {
  if (!clock) return;
  /* The text and the field belong to an earlier visit of the saver, which may
   * be minutes old. Dropping the text makes the next layout find no previous
   * minute: no character is marked to roll and the field is built again, so the
   * current time is drawn as a still picture. A minute that changes after this
   * point still rolls. */
  clock->time_string[0] = 0;
  clock->cell_count = 0;
  clock->roll_pending = 0;
  clock->rolling = 0;
  clock->roll_start = 0.0;
}

const wchar_t *glass_clock_time_string(const GlassClock *clock) {
  return clock ? clock->time_string : L"";
}

int glass_clock_rolling(const GlassClock *clock) {
  return clock ? clock->rolling : 0;
}

int glass_clock_roll_cells(const GlassClock *clock) {
  return clock ? clock->cell_count : 0;
}

void glass_clock_set_shown_time(GlassClock *clock, const wchar_t *text) {
  if (!clock || !text) return;
  wcsncpy(clock->time_string, text, 31);
  clock->time_string[31] = 0;
}

int glass_clock_light(const GlassClock *clock, int index, float out[2]) {
  if (!clock || !clock->glass) return 0;
  return glass_v2_light(clock->glass, index, out);
}

/* ---------------------------------------------------------------- draw -- */

static void draw_date(GlassClock *clock) {
  const TextSprite *sprite = &clock->date_text;
  if (!sprite->view) return;
  TextConstants constants;
  memset(&constants, 0, sizeof constants);
  constants.rect[0] = (float)sprite->x;
  constants.rect[1] = (float)sprite->y;
  constants.rect[2] = (float)sprite->width;
  constants.rect[3] = (float)sprite->height;
  constants.surface[0] = (float)clock->width;
  constants.surface[1] = (float)clock->height;
  constants.surface[2] = 1.0f / (float)clock->width;
  constants.surface[3] = 1.0f / (float)clock->height;
  clock->context->lpVtbl->UpdateSubresource(
      clock->context, (ID3D11Resource *)clock->text_constants, 0, NULL,
      &constants, 0, 0);
  clock->context->lpVtbl->PSSetConstantBuffers(clock->context, 0, 1,
                                               &clock->text_constants);
  clock->context->lpVtbl->VSSetConstantBuffers(clock->context, 0, 1,
                                               &clock->text_constants);
  clock->context->lpVtbl->PSSetShaderResources(clock->context, 0, 1,
                                               &clock->date_text.view);
  clock->context->lpVtbl->Draw(clock->context, 4, 0);
}

int glass_clock_draw(GlassClock *clock, ID3D11Texture2D *target, int width,
                     int height, const GlassV2Material *material, double time,
                     int with_text) {
  if (!clock || !clock->ready || !target || !material || width < 2 ||
      height < 2)
    return 0;

  SYSTEMTIME now;
  GetLocalTime(&now);
  wchar_t current[32];
  swprintf(current, 32, L"%02d:%02d", now.wHour, now.wMinute);
  if (clock->width != width || clock->height != height || !clock->field_view ||
      wcscmp(current, clock->time_string)) {
    if (!layout(clock, width, height)) return 0;
  }

  float progress = 1.0f;
  if (clock->roll_pending) {
    clock->roll_start = time;
    clock->rolling = 1;
    clock->roll_pending = 0;
  }
  if (clock->rolling) {
    double elapsed = time - clock->roll_start;
    if (elapsed >= (double)CLOCK_ROLL_SECONDS) {
      clock->rolling = 0;
    } else {
      float t = (float)(elapsed / (double)CLOCK_ROLL_SECONDS);
      if (t < 0.0f) t = 0.0f;
      progress = t * t * (3.0f - 2.0f * t);
    }
  }

  glass_v2_set_glyph(clock->glass, clock->field_view, clock->glyph.x,
                     clock->glyph.y, clock->glyph.w, clock->glyph.h, progress,
                     clock->cells, clock->rolling ? clock->cell_count : 0);
  int drawn = glass_v2_draw(clock->glass, target, width, height, material,
                            &clock->glyph, 1, time);
  /* The face is the digits alone: no date line, no second pass. */
  (void)with_text;
  return drawn;
}

void glass_clock_destroy(GlassClock *clock) {
  if (!clock) return;
  release_sprite(&clock->date_text);
  release_field(clock);
  free(clock->current_field);
  if (clock->glass) glass_v2_destroy(clock->glass);
  if (clock->text_constants)
    clock->text_constants->lpVtbl->Release(clock->text_constants);
  if (clock->sampler) clock->sampler->lpVtbl->Release(clock->sampler);
  if (clock->blend) clock->blend->lpVtbl->Release(clock->blend);
  if (clock->text_vs) clock->text_vs->lpVtbl->Release(clock->text_vs);
  if (clock->text_ps) clock->text_ps->lpVtbl->Release(clock->text_ps);
  free(clock);
}

#endif /* _WIN32 */
