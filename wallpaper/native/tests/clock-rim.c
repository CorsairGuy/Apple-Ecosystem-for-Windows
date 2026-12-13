/* Renders the clock face over a grid of vertical lines and saves the frame, so
 * the shift inside a digit can be measured from the picture.
 *
 * The digits carry a bevel on the edge of each stroke: the grid inside a stroke
 * must bend near its walls and stay unbent in the middle. This tool draws the
 * same face the saver draws, with no window, and writes a PPM the measurement
 * script reads.
 *
 *   clock-rim.exe grid.ppm [width] [height]    lines every 32 px
 *   clock-rim.exe gray.ppm [width] [height] --gray   flat grey, for the mask
 *
 * Build (MSYS2 UCRT64, from the repository root):
 *
 *   export PATH="/c/msys64/ucrt64/bin/:$PATH"
 *   gcc -O2 -w -I wallpaper/native -o build/clock-rim.exe \
 *     wallpaper/native/tests/clock-rim.c wallpaper/native/glass_clock.c \
 *     wallpaper/native/glass_v2.c -ld3d11 -ldxgi -ldxguid -ldcomp -lgdi32 -lm
 */
#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <d3d11.h>

#include "glass_clock.h"

/* The line spacing the measurement script assumes; a build may set it. */
#ifndef GRID
#define GRID 32
#endif

static ID3D11Device *make_device(ID3D11DeviceContext **context) {
  ID3D11Device *device = NULL;
  D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0};
  D3D_FEATURE_LEVEL got;
  if (FAILED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, levels, 1,
                               D3D11_SDK_VERSION, &device, &got, context)))
    return NULL;
  return device;
}

static int save_ppm(ID3D11Device *device, ID3D11DeviceContext *context,
                    ID3D11Texture2D *target, int width, int height,
                    const char *path) {
  D3D11_TEXTURE2D_DESC desc;
  target->lpVtbl->GetDesc(target, &desc);
  desc.Usage = D3D11_USAGE_STAGING;
  desc.BindFlags = 0;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  desc.MiscFlags = 0;
  ID3D11Texture2D *staging = NULL;
  if (FAILED(device->lpVtbl->CreateTexture2D(device, &desc, NULL, &staging)))
    return 0;
  context->lpVtbl->CopyResource(context, (ID3D11Resource *)staging,
                                (ID3D11Resource *)target);
  D3D11_MAPPED_SUBRESOURCE map;
  if (FAILED(context->lpVtbl->Map(context, (ID3D11Resource *)staging, 0,
                                  D3D11_MAP_READ, 0, &map))) {
    staging->lpVtbl->Release(staging);
    return 0;
  }
  FILE *file = fopen(path, "wb");
  if (!file) {
    context->lpVtbl->Unmap(context, (ID3D11Resource *)staging, 0);
    staging->lpVtbl->Release(staging);
    return 0;
  }
  fprintf(file, "P6\n%d %d\n255\n", width, height);
  for (int y = 0; y < height; y++) {
    const unsigned char *row = (const unsigned char *)map.pData + (size_t)y * map.RowPitch;
    for (int x = 0; x < width; x++) {
      /* BGRA in, RGB out. */
      fputc(row[x * 4 + 2], file);
      fputc(row[x * 4 + 1], file);
      fputc(row[x * 4 + 0], file);
    }
  }
  fclose(file);
  context->lpVtbl->Unmap(context, (ID3D11Resource *)staging, 0);
  staging->lpVtbl->Release(staging);
  return 1;
}

/* The shift field the shader returns under GLASS_V2_LENS_DEBUG: red is the
 * shift in px over 48, green the refraction profile, blue the depth from the
 * edge in px over 16. Prints the shift against that depth. */
static void print_shift_field(ID3D11Device *device, ID3D11DeviceContext *context,
                              ID3D11Texture2D *target, int width, int height) {
  D3D11_TEXTURE2D_DESC desc;
  target->lpVtbl->GetDesc(target, &desc);
  desc.Usage = D3D11_USAGE_STAGING;
  desc.BindFlags = 0;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  desc.MiscFlags = 0;
  ID3D11Texture2D *staging = NULL;
  if (FAILED(device->lpVtbl->CreateTexture2D(device, &desc, NULL, &staging)))
    return;
  context->lpVtbl->CopyResource(context, (ID3D11Resource *)staging,
                                (ID3D11Resource *)target);
  D3D11_MAPPED_SUBRESOURCE map;
  if (FAILED(context->lpVtbl->Map(context, (ID3D11Resource *)staging, 0,
                                  D3D11_MAP_READ, 0, &map))) {
    staging->lpVtbl->Release(staging);
    return;
  }
  double sum[40] = {0};
  double profile[40] = {0};
  int count[40] = {0};
  double peak = 0.0;
  int peak_depth = -1;
  int covered = 0;
  for (int y = 0; y < height; y++) {
    const unsigned char *row =
        (const unsigned char *)map.pData + (size_t)y * map.RowPitch;
    for (int x = 0; x < width; x++) {
      const unsigned char *p = row + x * 4;
      if (p[0] == 0 && p[1] == 0 && p[2] == 0) continue;
      double shift = p[2] / 255.0 * 48.0; /* red */
      double depth = p[0] / 255.0 * 16.0; /* blue */
      double prof = p[1] / 255.0;         /* green */
      covered += 1;
      int bucket = (int)(depth + 0.5);
      if (bucket > 39) bucket = 39;
      sum[bucket] += shift;
      profile[bucket] += prof;
      count[bucket] += 1;
      if (shift > peak) {
        peak = shift;
        peak_depth = bucket;
      }
    }
  }
  printf("lens: %d glyph pixels, max shift %.2f px at %.1f px from the edge\n",
         covered, peak, peak_depth < 0 ? 0.0 : (double)peak_depth);
  for (int b = 0; b < 16; b++) {
    if (!count[b]) continue;
    printf("  depth %2d px: mean shift %+.2f px  mean profile %.2f  n=%d\n", b,
           sum[b] / count[b], profile[b] / count[b], count[b]);
  }
  context->lpVtbl->Unmap(context, (ID3D11Resource *)staging, 0);
  staging->lpVtbl->Release(staging);
}

int main(int argc, char **argv) {
  if (argc < 2) {
    printf("usage: %s out.ppm [width] [height] [--gray|--bright|--lens]\n",
           argv[0]);
    return 2;
  }
  int width = argc > 2 ? atoi(argv[2]) : 1920;
  int height = argc > 3 ? atoi(argv[3]) : 1080;
  int gray = argc > 4 && !strcmp(argv[4], "--gray");
  /* Bright lines for the measurement: they stay the brightest thing inside a
   * stroke, so a peak is a line and not the rim light of the glass. */
  int bright = argc > 4 && !strcmp(argv[4], "--bright");
  int lens = argc > 4 && !strcmp(argv[4], "--lens");
  /* The shader reads this once, when the engine is created. */
  if (lens) _putenv("GLASS_V2_LENS_DEBUG=1");
  if (width < 64) width = 1920;
  if (height < 64) height = 1080;

  ID3D11DeviceContext *context = NULL;
  ID3D11Device *device = make_device(&context);
  if (!device || !context) {
    printf("rim: no D3D11 device\n");
    return 2;
  }
  D3D11_TEXTURE2D_DESC desc;
  memset(&desc, 0, sizeof desc);
  desc.Width = (UINT)width;
  desc.Height = (UINT)height;
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  ID3D11Texture2D *target = NULL;
  if (FAILED(device->lpVtbl->CreateTexture2D(device, &desc, NULL, &target))) {
    printf("rim: no render target\n");
    return 2;
  }

  /* The backdrop: dark with vertical lines, or one flat grey for the mask. */
  unsigned int *pixels = (unsigned int *)malloc((size_t)width * height * 4);
  if (!pixels) return 2;
  for (int y = 0; y < height; y++) {
    for (int x = 0; x < width; x++) {
      unsigned char r, g, b;
      if (lens) {
        /* Black: an uncovered pixel returns zero, so the field is only where
         * the face drew. */
        r = g = b = 0;
      } else if (gray) {
        r = g = b = 128;
      } else if (x % GRID == 0) {
        r = g = b = bright ? 255 : 154;
      } else {
        r = bright ? 0 : 11;
        g = bright ? 0 : 14;
        b = bright ? 0 : 20;
      }
      pixels[(size_t)y * width + x] = (unsigned)b | ((unsigned)g << 8) |
                                      ((unsigned)r << 16) | 0xFF000000u;
    }
  }
  D3D11_TEXTURE2D_DESC bg = desc;
  bg.Usage = D3D11_USAGE_IMMUTABLE;
  bg.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA data;
  memset(&data, 0, sizeof data);
  data.pSysMem = pixels;
  data.SysMemPitch = (UINT)width * 4;
  ID3D11Texture2D *backdrop = NULL;
  ID3D11ShaderResourceView *view = NULL;
  if (FAILED(device->lpVtbl->CreateTexture2D(device, &bg, &data, &backdrop))) {
    printf("rim: no backdrop\n");
    return 2;
  }
  D3D11_SHADER_RESOURCE_VIEW_DESC srv;
  memset(&srv, 0, sizeof srv);
  srv.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  srv.Texture2D.MipLevels = 1;
  if (FAILED(device->lpVtbl->CreateShaderResourceView(
          device, (ID3D11Resource *)backdrop, &srv, &view))) {
    printf("rim: no backdrop view\n");
    return 2;
  }

  /* The face refracts what is in the target, so the backdrop goes in first. */
  context->lpVtbl->CopyResource(context, (ID3D11Resource *)target,
                                (ID3D11Resource *)backdrop);
  glass_clock_set_probe(NULL, NULL, 0, 0);
  GlassClock *clock = glass_clock_create(device, context);
  if (!glass_clock_ready(clock)) {
    printf("rim: glass clock unavailable: %s\n", glass_clock_error(clock));
    return 2;
  }
  GlassV2Material material;
  glass_clock_material(&material);
  int drawn = glass_clock_draw(clock, target, width, height, &material, 0.0, 1);
  if (!drawn) {
    printf("rim: nothing drawn\n");
    return 2;
  }
  if (lens) print_shift_field(device, context, target, width, height);
  int saved = save_ppm(device, context, target, width, height, argv[1]);
  printf("rim: %dx%d %s %s shown=%ls\n", width, height,
         gray ? "grey" : bright ? "bright grid" : "grid",
         saved ? "saved" : "NOT saved", glass_clock_time_string(clock));

  glass_clock_destroy(clock);
  view->lpVtbl->Release(view);
  backdrop->lpVtbl->Release(backdrop);
  free(pixels);
  target->lpVtbl->Release(target);
  context->lpVtbl->Release(context);
  device->lpVtbl->Release(device);
  return saved ? 0 : 1;
}
