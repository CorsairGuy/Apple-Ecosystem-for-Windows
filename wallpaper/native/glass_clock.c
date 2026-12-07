/* The clock face: two glass plates from the V2 engine, and the time on top.
 *
 * The plates are the engine's rounded rectangles with the material's own
 * roundness, so their geometry is the reference's, not a shape of ours. The
 * text is plain text: it is rasterized by GDI into a coverage texture and
 * composited after the glass, which is the only thing that goes on top.
 */
#if defined(_WIN32)

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include "glass_clock.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <windows.h>

/* The preview's 960x540 layout, as fractions of the surface height. */
#define CLOCK_TIME_CENTER 0.4370f
#define CLOCK_DATE_CENTER 0.7370f
#define CLOCK_TIME_PLATE 0.4444f
#define CLOCK_DATE_PLATE 0.1037f
#define CLOCK_SIDE_PAD 0.0889f
#define CLOCK_TIME_FONT 0.2778f
#define CLOCK_DATE_FONT 0.0556f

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
  TextSprite time_text;
  TextSprite date_text;
  GlassV2Shape shapes[2];
  wchar_t time_string[32];
  wchar_t date_string[64];
  int width, height;
  float dpr;
  int ready;
  char error[256];
};

/* Text on top of the glass: a coverage texture composited as white glyphs. */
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

typedef HRESULT(WINAPI *ClockCompile)(const void *source, size_t size,
                                      const char *name, const void *macros,
                                      void *include, const char *entry,
                                      const char *target, unsigned flags1,
                                      unsigned flags2, ID3DBlob **blob,
                                      ID3DBlob **errors);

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

int glass_clock_light(const GlassClock *clock, int index, float out[2]) {
  if (!clock || !clock->glass) return 0;
  return glass_v2_light(clock->glass, index, out);
}

/* -------------------------------------------------------------- text -- */

static void release_sprite(TextSprite *sprite) {
  if (sprite->view) sprite->view->lpVtbl->Release(sprite->view);
  sprite->view = NULL;
}

/* Rasterizes one text line into an R8 coverage texture with GDI. */
static int rasterize_text(GlassClock *clock, const wchar_t *text, int pixels,
                          int weight, TextSprite *sprite) {
  HDC screen = GetDC(NULL);
  HDC dc = CreateCompatibleDC(screen);
  HFONT font = CreateFontW(-pixels, 0, 0, 0, weight, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                           DEFAULT_PITCH, L"Segoe UI");
  HGDIOBJ old = SelectObject(dc, font);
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
        /* The DIB is 32 bits per pixel; the texture is one channel. */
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
  if (!ok) snprintf(clock->error, sizeof clock->error, "text rasterization failed");
  return ok;
}

static void place_text(const TextSprite *sprite, float cx, float cy, int *x,
                       int *y) {
  *x = (int)(cx - sprite->width * 0.5f);
  *y = (int)(cy - sprite->height * 0.5f);
}

/* The clock and its date, at the fractions of the surface height above. */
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
  swprintf(clock->time_string, 32, L"%02d:%02d", now.wHour, now.wMinute);
  swprintf(clock->date_string, 64, L"%s, %s %d", days[now.wDayOfWeek],
           months[now.wMonth - 1], now.wDay);

  float scale = (float)height;
  int time_font = (int)(scale * CLOCK_TIME_FONT);
  int date_font = (int)(scale * CLOCK_DATE_FONT);
  if (time_font < 8) time_font = 8;
  if (date_font < 6) date_font = 6;
  if (!rasterize_text(clock, clock->time_string, time_font, FW_SEMIBOLD,
                      &clock->time_text) ||
      !rasterize_text(clock, clock->date_string, date_font, FW_MEDIUM,
                      &clock->date_text))
    return 0;

  float center_x = width * 0.5f;
  float pad = scale * CLOCK_SIDE_PAD;
  float time_plate_h = scale * CLOCK_TIME_PLATE;
  float date_plate_h = scale * CLOCK_DATE_PLATE;
  float time_center_y = scale * CLOCK_TIME_CENTER;
  float date_center_y = scale * CLOCK_DATE_CENTER;

  glass_v2_shape_init(&clock->shapes[0],
                      center_x - (clock->time_text.width + 2.0f * pad) * 0.5f,
                      time_center_y - time_plate_h * 0.5f,
                      clock->time_text.width + 2.0f * pad, time_plate_h);
  glass_v2_shape_init(&clock->shapes[1],
                      center_x - (clock->date_text.width + 2.0f * pad) * 0.5f,
                      date_center_y - date_plate_h * 0.5f,
                      clock->date_text.width + 2.0f * pad, date_plate_h);
  place_text(&clock->time_text, center_x, time_center_y, &clock->time_text.x,
             &clock->time_text.y);
  place_text(&clock->date_text, center_x, date_center_y, &clock->date_text.x,
             &clock->date_text.y);
  clock->width = width;
  clock->height = height;
  return 1;
}

/* -------------------------------------------------------------- draw -- */

static void draw_text(GlassClock *clock, const TextSprite *sprite) {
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
                                               &sprite->view);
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
  if (clock->width != width || clock->height != height ||
      !clock->time_text.view || wcscmp(current, clock->time_string)) {
    if (!layout(clock, width, height)) return 0;
  }

  int drawn = glass_v2_draw(clock->glass, target, width, height, material,
                            clock->shapes, 2, time);
  if (!with_text) return drawn;

  /* The engine put the pipeline state back; the text needs its own pass over
   * the same target. */
  ID3D11DeviceContext *c = clock->context;
  ID3D11RenderTargetView *rtv = NULL;
  D3D11_RENDER_TARGET_VIEW_DESC desc;
  memset(&desc, 0, sizeof desc);
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
  if (FAILED(clock->device->lpVtbl->CreateRenderTargetView(
          clock->device, (ID3D11Resource *)target, &desc, &rtv)) ||
      !rtv)
    return drawn;

  ID3D11RenderTargetView *saved_rtv = NULL;
  ID3D11DepthStencilView *saved_dsv = NULL;
  ID3D11VertexShader *saved_vs = NULL;
  ID3D11PixelShader *saved_ps = NULL;
  ID3D11BlendState *saved_blend = NULL;
  float saved_factor[4];
  UINT saved_mask = 0;
  D3D11_VIEWPORT saved_viewport;
  UINT viewports = 1;
  D3D11_PRIMITIVE_TOPOLOGY saved_topology;
  c->lpVtbl->OMGetRenderTargets(c, 1, &saved_rtv, &saved_dsv);
  c->lpVtbl->VSGetShader(c, &saved_vs, NULL, NULL);
  c->lpVtbl->PSGetShader(c, &saved_ps, NULL, NULL);
  c->lpVtbl->OMGetBlendState(c, &saved_blend, saved_factor, &saved_mask);
  c->lpVtbl->RSGetViewports(c, &viewports, &saved_viewport);
  c->lpVtbl->IAGetPrimitiveTopology(c, &saved_topology);

  D3D11_VIEWPORT viewport = {0.0f, 0.0f, (float)width, (float)height, 0.0f,
                             1.0f};
  c->lpVtbl->OMSetRenderTargets(c, 1, &rtv, NULL);
  c->lpVtbl->RSSetViewports(c, 1, &viewport);
  c->lpVtbl->IASetPrimitiveTopology(c, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  c->lpVtbl->IASetInputLayout(c, NULL);
  c->lpVtbl->VSSetShader(c, clock->text_vs, NULL, 0);
  c->lpVtbl->PSSetShader(c, clock->text_ps, NULL, 0);
  c->lpVtbl->PSSetSamplers(c, 0, 1, &clock->sampler);
  float factor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  c->lpVtbl->OMSetBlendState(c, clock->blend, factor, 0xFFFFFFFF);
  draw_text(clock, &clock->time_text);
  draw_text(clock, &clock->date_text);

  ID3D11ShaderResourceView *none = NULL;
  c->lpVtbl->PSSetShaderResources(c, 0, 1, &none);
  c->lpVtbl->OMSetRenderTargets(c, 1, &saved_rtv, saved_dsv);
  c->lpVtbl->VSSetShader(c, saved_vs, NULL, 0);
  c->lpVtbl->PSSetShader(c, saved_ps, NULL, 0);
  c->lpVtbl->OMSetBlendState(c, saved_blend, saved_factor, saved_mask);
  if (viewports > 0) c->lpVtbl->RSSetViewports(c, 1, &saved_viewport);
  c->lpVtbl->IASetPrimitiveTopology(c, saved_topology);
  if (saved_rtv) saved_rtv->lpVtbl->Release(saved_rtv);
  if (saved_dsv) saved_dsv->lpVtbl->Release(saved_dsv);
  if (saved_vs) saved_vs->lpVtbl->Release(saved_vs);
  if (saved_ps) saved_ps->lpVtbl->Release(saved_ps);
  if (saved_blend) saved_blend->lpVtbl->Release(saved_blend);
  rtv->lpVtbl->Release(rtv);
  return drawn;
}

void glass_clock_destroy(GlassClock *clock) {
  if (!clock) return;
  release_sprite(&clock->time_text);
  release_sprite(&clock->date_text);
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
