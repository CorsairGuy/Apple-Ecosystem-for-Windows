/* Internal preview for the clock face on the Liquid Glass V2 engine. It is a
 * test tool, not product UI: one window, a backdrop (live video, a still or a
 * procedural field), and the clock face from glass_clock.c over it.
 *
 *   glass-preview.exe                        live window
 *   glass-preview.exe --capture out.png      render over live video, save, exit
 *   glass-preview.exe --still-bg bg.png out.png   the face over one still, exit
 *   glass-preview.exe --clock bg.png out.png      the saver's clock over one still, exit
 *   glass-preview.exe --set refraction=104   override a material parameter
 *   glass-preview.exe --no-text              plates only, for a reference diff
 *
 * `--clock` does not compose the face here: it calls clock.c, the module the
 * product's saver draws with, so the saved frame is the frame the saver shows.
 *
 * Material parameters are the reference's own names: refraction, edgeReach,
 * edgeWidth, dispersion, frost, backdropBlur, body, absorption, tint, rim,
 * reflection, highlight, lightAngle, echo, hairline, hairWidth, roundness.
 * They can also be written one per line as `name=value` in glass-v2.cfg next
 * to the executable. Without either, the reference defaults are used.
 *
 * Keys: S save the frame, Esc quit.
 */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <d3d11.h>
#include <dxgi.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <windows.h>
#include <wincodec.h>

#include "clock.h"
#include "glass_clock.h"
#include "glass_v2.h"
#include <gst/gst.h>
#include <gst/app/gstappsink.h>

/* The preview has no decoder, so the video output it would register with is
 * absent; -clock calls clock_render with the same frame instead. */
void video_set_saver_overlay(void *video, void *draw, void *user);
void video_set_saver_overlay(void *video, void *draw, void *user) {
  (void)video;
  (void)draw;
  (void)user;
}

/* Likewise for the device the face would be warmed on: the preview builds the
 * face lazily from the first frame it draws instead. */
void video_set_saver_warm(void *video, void *warm, void *user);
void video_set_saver_warm(void *video, void *warm, void *user) {
  (void)video;
  (void)warm;
  (void)user;
}
int video_d3d11_device(void *video, void **device, void **context);
int video_d3d11_device(void *video, void **device, void **context) {
  (void)video;
  (void)device;
  (void)context;
  return 0;
}

#define PREVIEW_WIDTH 960
#define PREVIEW_HEIGHT 540

typedef HRESULT(WINAPI *PreviewCompile)(const void *source, size_t size,
                                        const char *name, const void *macros,
                                        void *include, const char *entry,
                                        const char *target, unsigned flags1,
                                        unsigned flags2, ID3DBlob **blob,
                                        ID3DBlob **errors);

typedef struct {
  HWND hwnd;
  ID3D11Device *device;
  ID3D11DeviceContext *context;
  IDXGISwapChain *swap;
  ID3D11Texture2D *target;
  ID3D11RenderTargetView *rtv;
  ID3D11VertexShader *bg_vs;
  ID3D11PixelShader *bg_ps;
  ID3D11PixelShader *bg_video_ps;
  ID3D11Buffer *bg_constants;
  ID3D11SamplerState *sampler;
  GlassClock *clock;
  void *app_clock;
  GlassV2Material material;
  int mode;
  double time;
  int text;
  int video_ready;
  int video_w, video_h;
  char video_path[512];
  GstElement *video_pipeline;
  GstElement *video_sink;
  ID3D11Texture2D *video_tex;
  ULONGLONG last_tick;
  wchar_t *set_arguments[32];
  int set_count;
  char out_path[512];
  char bg_path[512];
} Preview;

typedef struct {
  float time, mode;
  float pad[2];
} BackdropConstants;

/* The procedural field the window falls back to when no video or still is
 * loaded. */
static const char *kBackdropShader =
    "cbuffer Params : register(b0) { float4 params; }; struct VsOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; }; VsOut VSMain(uint id : SV_VertexID) { float2 c = float2(id & 1u, id >> 1u); VsOut o; o.pos = float4(c.x * 2.0 - 1.0, 1.0 - c.y * 2.0, 0.0, 1.0); o.uv = c; return o; } float4 PSMain(VsOut i) : SV_Target { float2 uv = i.uv; float t = params.x; int mode = (int)params.y; float a = sin(uv.x * 3.4 + t * 0.7) * 0.5 + 0.5; float b = cos(uv.y * 2.6 - t * 0.5) * 0.5 + 0.5; float3 light = lerp(float3(0.52,0.58,0.70), float3(0.95,0.96,0.99), uv.y); light += 0.05 * sin((uv.x + uv.y) * 9.0 - t * 0.8) * a; float3 dark = lerp(float3(0.02,0.03,0.05), float3(0.13,0.17,0.24), uv.y); dark += 0.04 * b * (1.0 - uv.y); float3 colour = float3(0.12 + 0.80 * a, 0.18 + 0.65 * b, 0.92 - 0.55 * a * b); colour = lerp(colour, float3(1.0,0.35,0.55), 0.35 * (1.0 - uv.y)); float2 np = uv * float2(40.0, 24.0); float2 ni = floor(np); float2 nf = frac(np); nf = nf*nf*(3.0-2.0*nf); float h00 = frac(sin(dot(ni,float2(127.1,311.7)))*43758.5453); float h10 = frac(sin(dot(ni+float2(1,0),float2(127.1,311.7)))*43758.5453); float h01 = frac(sin(dot(ni+float2(0,1),float2(127.1,311.7)))*43758.5453); float h11 = frac(sin(dot(ni+float2(1,1),float2(127.1,311.7)))*43758.5453); float nv = lerp(lerp(h00,h10,nf.x),lerp(h01,h11,nf.x),nf.y); float3 noise = nv*0.82+0.09; float3 c = mode == 0 ? light : (mode == 1 ? dark : (mode == 2 ? colour : noise)); return float4(saturate(c), 1.0); }";

/* ------------------------------------------------------------- utilities -- */

static void wide_from_utf8(wchar_t *out, size_t capacity, const char *text) {
  if (!out || capacity == 0) return;
  out[0] = 0;
  if (!text) return;
  MultiByteToWideChar(CP_UTF8, 0, text, -1, out, (int)capacity);
}

/* Decodes any image WIC knows (BMP, PNG, JPEG, WebP with the platform codec)
 * into top-down BGRA. */
static int load_image(const char *path, unsigned char **pixels, int *width,
                      int *height) {
  wchar_t wpath[512];
  wide_from_utf8(wpath, 512, path);
  IWICImagingFactory *factory = NULL;
  IWICBitmapDecoder *decoder = NULL;
  IWICBitmapFrameDecode *frame = NULL;
  IWICFormatConverter *converter = NULL;
  int ok = 0;
  if (FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL,
                              CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory,
                              (void **)&factory)))
    return 0;
  if (SUCCEEDED(factory->lpVtbl->CreateDecoderFromFilename(
          factory, wpath, NULL, GENERIC_READ, WICDecodeMetadataCacheOnLoad,
          &decoder)) &&
      SUCCEEDED(decoder->lpVtbl->GetFrame(decoder, 0, &frame)) &&
      SUCCEEDED(factory->lpVtbl->CreateFormatConverter(factory, &converter)) &&
      SUCCEEDED(converter->lpVtbl->Initialize(
          converter, (IWICBitmapSource *)frame, &GUID_WICPixelFormat32bppBGRA,
          WICBitmapDitherTypeNone, NULL, 0.0, WICBitmapPaletteTypeCustom))) {
    UINT w = 0, h = 0;
    if (SUCCEEDED(converter->lpVtbl->GetSize(converter, &w, &h)) && w && h) {
      size_t bytes = (size_t)w * h * 4;
      unsigned char *buffer = (unsigned char *)malloc(bytes);
      if (buffer && SUCCEEDED(converter->lpVtbl->CopyPixels(
                        converter, NULL, w * 4, (UINT)bytes, buffer))) {
        *pixels = buffer;
        *width = (int)w;
        *height = (int)h;
        ok = 1;
      } else {
        free(buffer);
      }
    }
  }
  if (converter) converter->lpVtbl->Release(converter);
  if (frame) frame->lpVtbl->Release(frame);
  if (decoder) decoder->lpVtbl->Release(decoder);
  if (factory) factory->lpVtbl->Release(factory);
  return ok;
}

static int save_image(Preview *p, const char *path) {
  D3D11_TEXTURE2D_DESC desc;
  p->target->lpVtbl->GetDesc(p->target, &desc);
  desc.Usage = D3D11_USAGE_STAGING;
  desc.BindFlags = 0;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  desc.MiscFlags = 0;
  ID3D11Texture2D *staging = NULL;
  if (FAILED(p->device->lpVtbl->CreateTexture2D(p->device, &desc, NULL,
                                                &staging)))
    return 0;
  p->context->lpVtbl->CopyResource(p->context, (ID3D11Resource *)staging,
                                   (ID3D11Resource *)p->target);
  D3D11_MAPPED_SUBRESOURCE map;
  memset(&map, 0, sizeof map);
  if (FAILED(p->context->lpVtbl->Map(p->context, (ID3D11Resource *)staging, 0,
                                     D3D11_MAP_READ, 0, &map))) {
    staging->lpVtbl->Release(staging);
    return 0;
  }

  wchar_t wpath[512];
  wide_from_utf8(wpath, 512, path);
  IWICImagingFactory *factory = NULL;
  IWICStream *stream = NULL;
  IWICBitmapEncoder *encoder = NULL;
  IWICBitmapFrameEncode *frame = NULL;
  IPropertyBag2 *options = NULL;
  int ok = 0;
  if (SUCCEEDED(CoCreateInstance(&CLSID_WICImagingFactory, NULL,
                                 CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory,
                                 (void **)&factory)) &&
      SUCCEEDED(factory->lpVtbl->CreateStream(factory, &stream)) &&
      SUCCEEDED(stream->lpVtbl->InitializeFromFilename(stream, wpath,
                                                       GENERIC_WRITE)) &&
      SUCCEEDED(factory->lpVtbl->CreateEncoder(factory,
                                               &GUID_ContainerFormatPng, NULL,
                                               &encoder)) &&
      SUCCEEDED(encoder->lpVtbl->Initialize(encoder, (IStream *)stream,
                                            WICBitmapEncoderNoCache)) &&
      SUCCEEDED(encoder->lpVtbl->CreateNewFrame(encoder, &frame, &options)) &&
      SUCCEEDED(frame->lpVtbl->Initialize(frame, options)) &&
      SUCCEEDED(frame->lpVtbl->SetSize(frame, (UINT)desc.Width,
                                       (UINT)desc.Height))) {
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    frame->lpVtbl->SetPixelFormat(frame, &format);
    if (IsEqualGUID(&format, &GUID_WICPixelFormat32bppBGRA) &&
        SUCCEEDED(frame->lpVtbl->WritePixels(frame, (UINT)desc.Height,
                                             map.RowPitch,
                                             map.RowPitch * (UINT)desc.Height,
                                             (BYTE *)map.pData)) &&
        SUCCEEDED(frame->lpVtbl->Commit(frame)) &&
        SUCCEEDED(encoder->lpVtbl->Commit(encoder)))
      ok = 1;
  }
  if (options) options->lpVtbl->Release(options);
  if (frame) frame->lpVtbl->Release(frame);
  if (encoder) encoder->lpVtbl->Release(encoder);
  if (stream) stream->lpVtbl->Release(stream);
  if (factory) factory->lpVtbl->Release(factory);
  p->context->lpVtbl->Unmap(p->context, (ID3D11Resource *)staging, 0);
  staging->lpVtbl->Release(staging);
  return ok;
}

/* ---------------------------------------------------------------- video -- */

static int compile_backdrop(Preview *p) {
  HMODULE library = LoadLibraryW(L"d3dcompiler_47.dll");
  if (!library) return 0;
  PreviewCompile compile =
      (PreviewCompile)(void *)GetProcAddress(library, "D3DCompile");
  if (!compile) return 0;
  ID3DBlob *code = NULL, *errors = NULL;
  HRESULT hr = compile(kBackdropShader, strlen(kBackdropShader), "preview",
                       NULL, NULL, "VSMain", "vs_5_0", 0, 0, &code, &errors);
  if (errors) {
    errors->lpVtbl->Release(errors);
    errors = NULL;
  }
  if (FAILED(hr) || !code) return 0;
  hr = p->device->lpVtbl->CreateVertexShader(
      p->device, code->lpVtbl->GetBufferPointer(code),
      code->lpVtbl->GetBufferSize(code), NULL, &p->bg_vs);
  code->lpVtbl->Release(code);
  if (FAILED(hr)) return 0;

  hr = compile(kBackdropShader, strlen(kBackdropShader), "preview", NULL, NULL,
               "PSMain", "ps_5_0", 0, 0, &code, &errors);
  if (errors) {
    errors->lpVtbl->Release(errors);
    errors = NULL;
  }
  if (FAILED(hr) || !code) return 0;
  hr = p->device->lpVtbl->CreatePixelShader(
      p->device, code->lpVtbl->GetBufferPointer(code),
      code->lpVtbl->GetBufferSize(code), NULL, &p->bg_ps);
  code->lpVtbl->Release(code);
  if (FAILED(hr)) return 0;

  const char *video_source =
      "Texture2D tex : register(t0); SamplerState samp : register(s0);\n"
      "float4 PSMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target\n"
      "{ return tex.Sample(samp, uv); }\n";
  hr = compile(video_source, strlen(video_source), "preview_video", NULL, NULL,
               "PSMain", "ps_5_0", 0, 0, &code, &errors);
  if (errors) {
    errors->lpVtbl->Release(errors);
    errors = NULL;
  }
  if (SUCCEEDED(hr) && code) {
    p->device->lpVtbl->CreatePixelShader(
        p->device, code->lpVtbl->GetBufferPointer(code),
        code->lpVtbl->GetBufferSize(code), NULL, &p->bg_video_ps);
    code->lpVtbl->Release(code);
  }

  D3D11_BUFFER_DESC desc;
  memset(&desc, 0, sizeof desc);
  desc.ByteWidth = sizeof(BackdropConstants);
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  if (FAILED(p->device->lpVtbl->CreateBuffer(p->device, &desc, NULL,
                                             &p->bg_constants)))
    return 0;

  D3D11_SAMPLER_DESC sampler;
  memset(&sampler, 0, sizeof sampler);
  sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  sampler.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampler.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampler.MaxLOD = D3D11_FLOAT32_MAX;
  return SUCCEEDED(p->device->lpVtbl->CreateSamplerState(p->device, &sampler,
                                                         &p->sampler));
}

static int init_video(Preview *p) {
  if (!p->video_path[0])
    snprintf(p->video_path, sizeof p->video_path,
             "C:/Users/admin/Desktop/video_2026-07-05_01-09-30.mp4");
  char pipeline_desc[1024];
  snprintf(pipeline_desc, sizeof pipeline_desc,
           "filesrc location=\"%s\" ! decodebin ! videoconvert ! "
           "video/x-raw,format=BGRA ! appsink name=sink sync=true "
           "max-buffers=2",
           p->video_path);
  GError *err = NULL;
  p->video_pipeline = gst_parse_launch(pipeline_desc, &err);
  if (err) {
    fprintf(stderr, "video pipeline: %s\n", err->message);
    g_error_free(err);
    return 0;
  }
  p->video_sink = gst_bin_get_by_name(GST_BIN(p->video_pipeline), "sink");
  if (!p->video_sink) return 0;
  g_object_set(p->video_sink, "emit-signals", TRUE, NULL);
  GstStateChangeReturn rc =
      gst_element_set_state(p->video_pipeline, GST_STATE_PLAYING);
  if (rc == GST_STATE_CHANGE_FAILURE) {
    fprintf(stderr, "video: failed to play\n");
    return 0;
  }
  p->video_tex = NULL;
  p->video_w = 0;
  p->video_h = 0;
  p->video_ready = 0;
  return 1;
}

/* Uploads one BGRA frame. The clock's light probe is not fed from here: the
 * engine reads it back from the frame it draws, as the reference does. */
static void upload_frame(Preview *p, const unsigned char *bgra, int w, int h) {
  if (!p->video_tex || p->video_w != w || p->video_h != h) {
    if (p->video_tex) p->video_tex->lpVtbl->Release(p->video_tex);
    D3D11_TEXTURE2D_DESC desc;
    memset(&desc, 0, sizeof desc);
    desc.Width = (UINT)w;
    desc.Height = (UINT)h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    p->device->lpVtbl->CreateTexture2D(p->device, &desc, NULL, &p->video_tex);
    p->video_w = w;
    p->video_h = h;
  }
  if (!p->video_tex) return;
  D3D11_MAPPED_SUBRESOURCE mapped;
  memset(&mapped, 0, sizeof mapped);
  if (SUCCEEDED(p->context->lpVtbl->Map(p->context,
                                        (ID3D11Resource *)p->video_tex, 0,
                                        D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
    for (int y = 0; y < h; y++)
      memcpy((unsigned char *)mapped.pData + (size_t)y * mapped.RowPitch,
             bgra + (size_t)y * w * 4, (size_t)w * 4);
    p->context->lpVtbl->Unmap(p->context, (ID3D11Resource *)p->video_tex, 0);
    p->video_ready = 1;
  }
}

/* Pump GStreamer and pull the latest frame; loops on EOS. */
static void pump_video(Preview *p) {
  if (!p->video_pipeline) return;
  GstBus *bus = gst_element_get_bus(p->video_pipeline);
  if (bus) {
    GstMessage *m;
    while ((m = gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR | GST_MESSAGE_EOS))) {
      if (GST_MESSAGE_TYPE(m) == GST_MESSAGE_ERROR) {
        GError *e = NULL;
        gchar *dbg = NULL;
        gst_message_parse_error(m, &e, &dbg);
        if (e) g_error_free(e);
        g_free(dbg);
      } else if (GST_MESSAGE_TYPE(m) == GST_MESSAGE_EOS) {
        gst_element_seek_simple(p->video_pipeline, GST_FORMAT_TIME,
                                GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE, 0);
      }
      gst_message_unref(m);
    }
    gst_object_unref(bus);
  }
  GstSample *sample = gst_app_sink_try_pull_sample(GST_APP_SINK(p->video_sink), 0);
  if (!sample) return;
  GstBuffer *buffer = gst_sample_get_buffer(sample);
  GstCaps *caps = gst_sample_get_caps(sample);
  GstStructure *structure = gst_caps_get_structure(caps, 0);
  int w = 0, h = 0;
  gst_structure_get_int(structure, "width", &w);
  gst_structure_get_int(structure, "height", &h);
  GstMapInfo map;
  if (w > 0 && h > 0 && gst_buffer_map(buffer, &map, GST_MAP_READ)) {
    upload_frame(p, map.data, w, h);
    gst_buffer_unmap(buffer, &map);
  }
  gst_sample_unref(sample);
}

static int load_still(Preview *p, const char *path) {
  unsigned char *pixels = NULL;
  int w = 0, h = 0;
  if (!load_image(path, &pixels, &w, &h)) return 0;
  upload_frame(p, pixels, w, h);
  free(pixels);
  return 1;
}

/* ---------------------------------------------------------------- scene -- */

static int create_device(Preview *p, HWND hwnd) {
  DXGI_SWAP_CHAIN_DESC swap;
  memset(&swap, 0, sizeof swap);
  swap.BufferCount = 2;
  swap.BufferDesc.Width = PREVIEW_WIDTH;
  swap.BufferDesc.Height = PREVIEW_HEIGHT;
  swap.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  swap.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  swap.OutputWindow = hwnd;
  swap.SampleDesc.Count = 1;
  swap.Windowed = TRUE;
  swap.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0,
                                      D3D_FEATURE_LEVEL_10_1,
                                      D3D_FEATURE_LEVEL_10_0};
  D3D_FEATURE_LEVEL level = 0;
  HRESULT hr = D3D11CreateDeviceAndSwapChain(
      NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
      levels, 3, D3D11_SDK_VERSION, &swap, &p->swap, &p->device, &level,
      &p->context);
  if (FAILED(hr)) return 0;
  if (FAILED(p->swap->lpVtbl->GetBuffer(p->swap, 0, &IID_ID3D11Texture2D,
                                        (void **)&p->target)))
    return 0;
  if (FAILED(p->device->lpVtbl->CreateRenderTargetView(
          p->device, (ID3D11Resource *)p->target, NULL, &p->rtv)))
    return 0;
  return compile_backdrop(p);
}

static void draw_backdrop(Preview *p) {
  D3D11_VIEWPORT viewport = {0.0f, 0.0f, PREVIEW_WIDTH, PREVIEW_HEIGHT, 0.0f,
                             1.0f};
  p->context->lpVtbl->RSSetViewports(p->context, 1, &viewport);
  p->context->lpVtbl->OMSetRenderTargets(p->context, 1, &p->rtv, NULL);
  p->context->lpVtbl->IASetInputLayout(p->context, NULL);
  p->context->lpVtbl->IASetPrimitiveTopology(
      p->context, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  p->context->lpVtbl->VSSetShader(p->context, p->bg_vs, NULL, 0);
  if (p->video_ready && p->video_tex && p->bg_video_ps) {
    ID3D11ShaderResourceView *srv = NULL;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd;
    memset(&sd, 0, sizeof sd);
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    p->device->lpVtbl->CreateShaderResourceView(p->device,
                                                (ID3D11Resource *)p->video_tex,
                                                &sd, &srv);
    if (srv) {
      p->context->lpVtbl->PSSetShader(p->context, p->bg_video_ps, NULL, 0);
      p->context->lpVtbl->PSSetShaderResources(p->context, 0, 1, &srv);
      p->context->lpVtbl->PSSetSamplers(p->context, 0, 1, &p->sampler);
      p->context->lpVtbl->Draw(p->context, 4, 0);
      srv->lpVtbl->Release(srv);
      return;
    }
  }
  BackdropConstants constants = {(float)p->time, (float)p->mode, {0.0f, 0.0f}};
  p->context->lpVtbl->UpdateSubresource(p->context,
                                        (ID3D11Resource *)p->bg_constants, 0,
                                        NULL, &constants, 0, 0);
  p->context->lpVtbl->PSSetShader(p->context, p->bg_ps, NULL, 0);
  p->context->lpVtbl->PSSetConstantBuffers(p->context, 0, 1, &p->bg_constants);
  p->context->lpVtbl->Draw(p->context, 4, 0);
}

static void draw_scene(Preview *p) {
  draw_backdrop(p);
  if (p->app_clock)
    clock_render(p->app_clock, p->target, PREVIEW_WIDTH, PREVIEW_HEIGHT,
                 p->time);
  else if (p->clock)
    glass_clock_draw(p->clock, p->target, PREVIEW_WIDTH, PREVIEW_HEIGHT,
                     &p->material, p->time, p->text);
  /* Presenting paces the capture loop too: the engine reads its light probe
   * back from the GPU, and a readback only settles once a frame has been
   * submitted. With the still this changes nothing but the timing. */
  p->swap->lpVtbl->Present(p->swap, 1, 0);
}

/* -------------------------------------------------------------- material -- */

static void apply_material_arguments(Preview *p) {
  for (int i = 0; i < p->set_count; i++) {
    wchar_t *argument = p->set_arguments[i];
    wchar_t *equals = wcschr(argument, L'=');
    if (!equals) {
      printf("material: ignored \"%ls\" (expected name=value)\n", argument);
      continue;
    }
    *equals = 0;
    char name[64];
    WideCharToMultiByte(CP_UTF8, 0, argument, -1, name, sizeof name, NULL, NULL);
    float value = (float)_wtof(equals + 1);
    if (!glass_v2_material_set(&p->material, name, value))
      printf("material: unknown parameter \"%s\"\n", name);
    *equals = L'=';
  }
}

static void load_material_file(Preview *p, const char *path) {
  FILE *file = fopen(path, "r");
  if (!file) return;
  char line[256];
  while (fgets(line, sizeof line, file)) {
    char *hash = strchr(line, '#');
    if (hash) *hash = 0;
    char *equals = strchr(line, '=');
    if (!equals) continue;
    *equals = 0;
    char *name = line;
    while (*name == ' ' || *name == '\t') name++;
    char *end = name + strlen(name);
    while (end > name && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r'))
      *--end = 0;
    float value = (float)atof(equals + 1);
    if (*name && glass_v2_material_set(&p->material, name, value))
      printf("material: %s=%g\n", name, value);
  }
  fclose(file);
}

static void print_material(const GlassV2Material *m) {
  printf("material: refraction=%g edgeReach=%g edgeWidth=%g dispersion=%g "
         "frost=%g backdropBlur=%g body=%g absorption=%g tint=%g rim=%g "
         "reflection=%g highlight=%g lightAngle=%g echo=%g hairline=%g "
         "hairWidth=%g roundness=%g\n",
         m->refraction, m->edgeReach, m->edgeWidth, m->dispersion, m->frost,
         m->backdropBlur, m->body, m->absorption, m->tint, m->rim,
         m->reflection, m->highlight, m->lightAngle, m->echo, m->hairline,
         m->hairWidth, m->roundness);
}

/* ----------------------------------------------------------------- main -- */

static LRESULT CALLBACK preview_proc(HWND hwnd, UINT message, WPARAM wp,
                                     LPARAM lp) {
  Preview *p = (Preview *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
  if (message == WM_NCCREATE) {
    p = (Preview *)((CREATESTRUCTW *)lp)->lpCreateParams;
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)p);
  }
  if (!p) return DefWindowProcW(hwnd, message, wp, lp);
  switch (message) {
    case WM_TIMER: {
      ULONGLONG now = GetTickCount64();
      float dt = p->last_tick ? (float)(now - p->last_tick) / 1000.0f : 0.016f;
      p->last_tick = now;
      if (dt < 0.001f) dt = 0.001f;
      if (dt > 0.05f) dt = 0.05f;
      p->time += dt;
      pump_video(p);
      draw_scene(p);
      return 0;
    }
    case WM_KEYDOWN:
      switch (wp) {
        case 'S': save_image(p, "glass-v2.png"); break;
        case VK_ESCAPE: DestroyWindow(hwnd); break;
        default: break;
      }
      return 0;
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
    default:
      return DefWindowProcW(hwnd, message, wp, lp);
  }
}

static void destroy_scene(Preview *p) {
  if (p->video_tex) p->video_tex->lpVtbl->Release(p->video_tex);
  if (p->video_pipeline) {
    gst_element_set_state(p->video_pipeline, GST_STATE_NULL);
    gst_object_unref(p->video_pipeline);
  }
  if (p->clock) glass_clock_destroy(p->clock);
  if (p->app_clock) clock_destroy(p->app_clock);
  if (p->sampler) p->sampler->lpVtbl->Release(p->sampler);
  if (p->rtv) p->rtv->lpVtbl->Release(p->rtv);
  if (p->target) p->target->lpVtbl->Release(p->target);
  if (p->swap) p->swap->lpVtbl->Release(p->swap);
  if (p->bg_vs) p->bg_vs->lpVtbl->Release(p->bg_vs);
  if (p->bg_ps) p->bg_ps->lpVtbl->Release(p->bg_ps);
  if (p->bg_video_ps) p->bg_video_ps->lpVtbl->Release(p->bg_video_ps);
  if (p->bg_constants) p->bg_constants->lpVtbl->Release(p->bg_constants);
  if (p->context) p->context->lpVtbl->Release(p->context);
  if (p->device) p->device->lpVtbl->Release(p->device);
}

int main(int argc, char **argv) {
  CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
  gst_init(&argc, &argv);
  int capture = argc > 1 && !strcmp(argv[1], "--capture");
  int stillbg = argc > 1 && !strcmp(argv[1], "--still-bg");
  int appclock = argc > 1 && !strcmp(argv[1], "--clock");
  int stillfile = stillbg || appclock;
  Preview preview;
  memset(&preview, 0, sizeof preview);
  preview.text = 1;
  /* The face is set in Nunito (digits) and Inter (date); the product registers
   * the embedded copies, this tool takes the ones in the tree when it runs from
   * the checkout. */
  if (!AddFontResourceExW(L"wallpaper/assets/Nunito.ttf", FR_PRIVATE, 0)) {
    AddFontResourceExW(L"assets/Nunito.ttf", FR_PRIVATE, 0);
    AddFontResourceExW(L"../wallpaper/assets/Nunito.ttf", FR_PRIVATE, 0);
  }
  if (!AddFontResourceExW(L"wallpaper/assets/Inter.ttf", FR_PRIVATE, 0)) {
    AddFontResourceExW(L"assets/Inter.ttf", FR_PRIVATE, 0);
    AddFontResourceExW(L"../wallpaper/assets/Inter.ttf", FR_PRIVATE, 0);
  }
  glass_clock_material(&preview.material);
  load_material_file(&preview, "glass-v2.cfg");
  snprintf(preview.out_path, sizeof preview.out_path, "glass-v2.png");

  int arg = 1;
  if (capture || stillfile) arg = stillfile ? 3 : 2;
  if ((capture && argc > 2) || (stillfile && argc > 3))
    snprintf(preview.out_path, sizeof preview.out_path, "%s",
             stillfile ? argv[3] : argv[2]);
  if (stillfile && argc > 2)
    snprintf(preview.bg_path, sizeof preview.bg_path, "%s", argv[2]);
  for (; arg < argc; arg++) {
    if (!strcmp(argv[arg], "--set") && arg + 1 < argc) {
      wchar_t wide[128];
      wide_from_utf8(wide, 128, argv[++arg]);
      if (preview.set_count < 32)
        preview.set_arguments[preview.set_count++] = _wcsdup(wide);
    } else if (!strcmp(argv[arg], "--video") && arg + 1 < argc) {
      snprintf(preview.video_path, sizeof preview.video_path, "%s",
               argv[++arg]);
    } else if (!strcmp(argv[arg], "--mode") && arg + 1 < argc) {
      preview.mode = atoi(argv[++arg]);
    } else if (!strcmp(argv[arg], "--no-text")) {
      preview.text = 0;
    }
  }
  apply_material_arguments(&preview);

  HINSTANCE instance = GetModuleHandleW(NULL);
  WNDCLASSW cls = {0};
  cls.lpfnWndProc = preview_proc;
  cls.hInstance = instance;
  cls.lpszClassName = L"GlassV2Preview";
  cls.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
  RegisterClassW(&cls);
  RECT rect = {0, 0, PREVIEW_WIDTH, PREVIEW_HEIGHT};
  AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
  preview.hwnd = CreateWindowExW(0, cls.lpszClassName, L"Liquid Glass V2",
                                 WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                                 CW_USEDEFAULT, rect.right - rect.left,
                                 rect.bottom - rect.top, NULL, NULL, instance,
                                 &preview);
  if (!preview.hwnd) {
    printf("preview: CreateWindow failed (%lu)\n", GetLastError());
    return 1;
  }
  if (!create_device(&preview, preview.hwnd)) {
    printf("preview: no D3D11 window\n");
    return 1;
  }
  preview.clock = glass_clock_create(preview.device, preview.context);
  if (!glass_clock_ready(preview.clock)) {
    printf("glass clock unavailable: %s\n", glass_clock_error(preview.clock));
    return 1;
  }
  print_material(&preview.material);

  if (appclock) {
    /* The product's own clock module, over the still this frame stands in for
     * the decoded wallpaper picture. */
    preview.app_clock = clock_create(NULL);
    clock_show(preview.app_clock, 1);
  }

  if (stillfile) {
    if (!preview.bg_path[0] || !load_still(&preview, preview.bg_path)) {
      printf("still-bg: could not load %s\n",
             preview.bg_path[0] ? preview.bg_path : "(none)");
      return 1;
    }
    preview.time = 0.05;
  } else {
    init_video(&preview);
    preview.time = 0.0;
    if (capture) {
      for (int i = 0; i < 400 && !preview.video_ready; i++) {
        pump_video(&preview);
        if (!preview.video_ready) Sleep(10);
      }
    }
  }

  if (capture || stillfile) {
    for (int frame = 0; frame < 12; frame++) {
      if (!stillfile) pump_video(&preview);
      preview.time += 0.016;
      draw_scene(&preview);
    }
    if (!save_image(&preview, preview.out_path)) {
      printf("capture: could not write %s\n", preview.out_path);
      return 1;
    }
    preview.context->lpVtbl->Flush(preview.context);
    printf("capture: %s video_ready=%d\n", preview.out_path,
           preview.video_ready);
    destroy_scene(&preview);
    CoUninitialize();
    return 0;
  }

  ShowWindow(preview.hwnd, SW_SHOW);
  SetWindowPos(preview.hwnd, HWND_TOPMOST, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  SetTimer(preview.hwnd, 1, 8, NULL);
  MSG message;
  while (GetMessageW(&message, NULL, 0, 0) > 0) {
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }
  KillTimer(preview.hwnd, 1);
  destroy_scene(&preview);
  CoUninitialize();
  return 0;
}
