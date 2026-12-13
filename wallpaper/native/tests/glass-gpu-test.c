/* Offscreen check of the GPU clock material.
 *
 * Build (Git Bash, MSYS2 UCRT64):
 *   gcc -O2 -I glass/include -I wallpaper/native -o glass-gpu-test.exe \
 *       wallpaper/native/tests/glass-gpu-test.c \
 *       wallpaper/native/glass_gpu.c glass/src/glass.c \
 *       glass/src/glass_ios_metrics.c \
 *       -ld3d11 -ldxgi -lgdi32 -luser32 -lole32 -lm
 *
 * It draws the digits over four synthetic pictures (light, dark, colour and a
 * fine moving pattern), writes one BMP per picture and prints the cost of a
 * present with and without the clock. The glyph mask is rasterised here with
 * GDI text, so the shapes are not the clock's own outlines: this checks the
 * shader, not the glyph vectors.
 */
#define _WIN32_WINNT 0x0A00
#define COBJMACROS
#include <windows.h>

#include <d3d11.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "glass_gpu.h"

#define WIDTH 1280
#define HEIGHT 720

static int write_bmp(const char *path, const unsigned char *bgra, int width,
                     int height, int stride) {
  FILE *file = fopen(path, "wb");
  if (!file) return 0;
  int row = width * 3;
  int pad = (4 - (row % 4)) % 4;
  int size = (row + pad) * height;
  unsigned char header[54];
  memset(header, 0, sizeof header);
  header[0] = 'B';
  header[1] = 'M';
  unsigned value = (unsigned)(54 + size);
  memcpy(header + 2, &value, 4);          /* bfSize */
  value = 54;
  memcpy(header + 10, &value, 4);         /* bfOffBits */
  value = 40;
  memcpy(header + 14, &value, 4);         /* biSize */
  memcpy(header + 18, &width, 4);         /* biWidth */
  memcpy(header + 22, &height, 4);        /* biHeight */
  short planes = 1, bits = 24;
  memcpy(header + 26, &planes, 2);
  memcpy(header + 28, &bits, 2);
  value = (unsigned)size;
  memcpy(header + 34, &value, 4);         /* biSizeImage */
  fwrite(header, 1, sizeof header, file);
  unsigned char *line = (unsigned char *)calloc((size_t)row + pad, 1);
  for (int y = height - 1; y >= 0; y--) {
    const unsigned char *source = bgra + (size_t)y * stride;
    for (int x = 0; x < width; x++) {
      line[x * 3 + 0] = source[x * 4 + 0];
      line[x * 3 + 1] = source[x * 4 + 1];
      line[x * 3 + 2] = source[x * 4 + 2];
    }
    fwrite(line, 1, (size_t)row + pad, file);
  }
  free(line);
  fclose(file);
  return 1;
}

static unsigned char *read_texture(ID3D11Device *device, ID3D11DeviceContext *context,
                                   ID3D11Texture2D *texture, int width, int height,
                                   int *stride_out) {
  D3D11_TEXTURE2D_DESC desc;
  texture->lpVtbl->GetDesc(texture, &desc);
  D3D11_TEXTURE2D_DESC staging = desc;
  staging.Usage = D3D11_USAGE_STAGING;
  staging.BindFlags = 0;
  staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  staging.MiscFlags = 0;
  staging.MipLevels = 1;
  ID3D11Texture2D *copy = NULL;
  if (FAILED(device->lpVtbl->CreateTexture2D(device, &staging, NULL, &copy)))
    return NULL;
  context->lpVtbl->CopyResource(context, (ID3D11Resource *)copy,
                                (ID3D11Resource *)texture);
  D3D11_MAPPED_SUBRESOURCE mapped;
  if (FAILED(context->lpVtbl->Map(context, (ID3D11Resource *)copy, 0,
                                  D3D11_MAP_READ, 0, &mapped))) {
    copy->lpVtbl->Release(copy);
    return NULL;
  }
  int stride = width * 4;
  unsigned char *pixels = (unsigned char *)malloc((size_t)stride * height);
  if (pixels) {
    for (int y = 0; y < height; y++)
      memcpy(pixels + (size_t)y * stride,
             (const unsigned char *)mapped.pData + (size_t)y * mapped.RowPitch,
             (size_t)stride);
  }
  context->lpVtbl->Unmap(context, (ID3D11Resource *)copy, 0);
  copy->lpVtbl->Release(copy);
  if (stride_out) *stride_out = stride;
  return pixels;
}

static ID3D11Texture2D *make_picture(ID3D11Device *device, int width, int height,
                                     const unsigned char *bgra) {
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
  D3D11_SUBRESOURCE_DATA data;
  memset(&data, 0, sizeof data);
  data.pSysMem = bgra;
  data.SysMemPitch = (UINT)width * 4;
  ID3D11Texture2D *texture = NULL;
  if (FAILED(device->lpVtbl->CreateTexture2D(device, &desc, &data, &texture)))
    return NULL;
  return texture;
}

/* Four pictures: a bright hazy one, a dark one, saturated colour and a fine
 * checkerboard that shows the frost and any lag behind the picture. */
static void paint_background(unsigned char *bgra, int width, int height, int kind,
                             int shift) {
  for (int y = 0; y < height; y++) {
    for (int x = 0; x < width; x++) {
      float fx = (float)x / (float)width, fy = (float)y / (float)height;
      float r = 0, g = 0, b = 0;
      switch (kind) {
        case 0: { /* light: sky above, sunlit ground below */
          r = 150 + 90 * (1 - fy);
          g = 175 + 70 * (1 - fy);
          b = 205 + 40 * (1 - fy);
          float glow = 60.0f * expf(-((fx - 0.72f) * (fx - 0.72f) * 22.0f +
                                      (fy - 0.18f) * (fy - 0.18f) * 40.0f));
          r += glow; g += glow * 0.95f; b += glow * 0.8f;
          if (fy > 0.55f) {
            float grass = (fy - 0.55f) / 0.45f;
            r = 120 - 60 * grass + 30 * sinf(fx * 30.0f);
            g = 160 - 55 * grass + 20 * cosf(fx * 25.0f);
            b = 70 - 30 * grass;
          }
          break;
        }
        case 1: { /* dark: night sky with a warm lamp */
          r = 12 + 10 * fy;
          g = 16 + 12 * fy;
          b = 30 + 24 * fy;
          float lamp = 150.0f * expf(-((fx - 0.3f) * (fx - 0.3f) * 60.0f +
                                       (fy - 0.7f) * (fy - 0.7f) * 90.0f));
          r += lamp; g += lamp * 0.7f; b += lamp * 0.25f;
          break;
        }
        case 2: { /* saturated blocks, to show the lens and the grade */
          int band = (int)(fx * 5.0f);
          r = band == 0 || band == 3 ? 210 : 30;
          g = band == 1 || band == 3 ? 190 : 60;
          b = band == 2 || band == 3 ? 220 : 90;
          r += 40 * sinf(fy * 9.0f);
          break;
        }
        default: { /* fine pattern: structure inside the digits */
          int cell = ((x + shift) / 16 + y / 16) & 1;
          r = cell ? 235 : 20;
          g = cell ? 225 : 40;
          b = cell ? 200 : 70;
          r += 30 * sinf((x + shift) * 0.05f);
          break;
        }
      }
      if (r < 0) r = 0;
      if (g < 0) g = 0;
      if (b < 0) b = 0;
      if (r > 255) r = 255;
      if (g > 255) g = 255;
      if (b > 255) b = 255;
      unsigned char *pixel = bgra + ((size_t)y * width + x) * 4;
      pixel[0] = (unsigned char)b;
      pixel[1] = (unsigned char)g;
      pixel[2] = (unsigned char)r;
      pixel[3] = 255;
    }
  }
}

/* Coverage of "10:09" drawn with GDI, then a two-pass chamfer distance. */
static int build_mask(int width, int height, unsigned char **coverage_out,
                      float **distance_out, int *left_out, int *top_out) {
  HDC screen = GetDC(NULL);
  HDC dc = CreateCompatibleDC(screen);
  BITMAPINFO info;
  memset(&info, 0, sizeof info);
  info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  info.bmiHeader.biWidth = width;
  info.bmiHeader.biHeight = -height;
  info.bmiHeader.biPlanes = 1;
  info.bmiHeader.biBitCount = 32;
  info.bmiHeader.biCompression = BI_RGB;
  void *bits = NULL;
  HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, NULL, 0);
  ReleaseDC(NULL, screen);
  if (!bitmap || !bits) {
    DeleteDC(dc);
    return 0;
  }
  HGDIOBJ previous = SelectObject(dc, bitmap);
  memset(bits, 0, (size_t)width * height * 4);
  HFONT font = CreateFontW(-260, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                           ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
  HGDIOBJ old_font = SelectObject(dc, font);
  SetBkMode(dc, TRANSPARENT);
  SetTextColor(dc, RGB(255, 255, 255));
  RECT rect = {60, 40, width - 60, height - 40};
  DrawTextW(dc, L"10:09", -1, &rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
  SelectObject(dc, old_font);
  DeleteObject(font);
  SelectObject(dc, previous);

  unsigned char *coverage = (unsigned char *)malloc((size_t)width * height);
  float *distance = (float *)malloc((size_t)width * height * sizeof(float));
  if (!coverage || !distance) {
    free(coverage);
    free(distance);
    return 0;
  }
  int min_x = width, min_y = height, max_x = -1, max_y = -1;
  const float far_value = 4096.0f;
  for (int y = 0; y < height; y++)
    for (int x = 0; x < width; x++) {
      /* GDI text on a DIB leaves the alpha byte at zero: white text on black
       * carries its coverage in the colour channels instead. */
      const unsigned char *pixel = (const unsigned char *)bits + ((size_t)y * width + x) * 4;
      unsigned char value = pixel[0] > pixel[1] ? pixel[0] : pixel[1];
      if (pixel[2] > value) value = pixel[2];
      coverage[(size_t)y * width + x] = value;
      distance[(size_t)y * width + x] = far_value;
      if (value >= 128) {
        if (x < min_x) min_x = x;
        if (y < min_y) min_y = y;
        if (x > max_x) max_x = x;
        if (y > max_y) max_y = y;
      }
    }
  DeleteObject(bitmap);
  DeleteDC(dc);
  if (max_x < 0) {
    free(coverage);
    free(distance);
    return 0;
  }
  for (int y = min_y; y <= max_y; y++)
    for (int x = min_x; x <= max_x; x++) {
      int index = y * width + x;
      int solid = coverage[index] >= 128;
      int edge = !solid;
      if (solid) {
        if (x == min_x || x == max_x || y == min_y || y == max_y) edge = 1;
        else if (coverage[index - 1] < 128 || coverage[index + 1] < 128 ||
                 coverage[index - width] < 128 || coverage[index + width] < 128)
          edge = 1;
      }
      if (edge) distance[index] = 0.0f;
    }
  for (int y = min_y; y <= max_y; y++)
    for (int x = min_x; x <= max_x; x++) {
      int index = y * width + x;
      float best = distance[index];
      if (x > min_x) best = fminf(best, distance[index - 1] + 1.0f);
      if (y > min_y) best = fminf(best, distance[index - width] + 1.0f);
      if (x > min_x && y > min_y)
        best = fminf(best, distance[index - width - 1] + 1.4142f);
      if (x < max_x && y > min_y)
        best = fminf(best, distance[index - width + 1] + 1.4142f);
      distance[index] = best;
    }
  for (int y = max_y; y >= min_y; y--)
    for (int x = max_x; x >= min_x; x--) {
      int index = y * width + x;
      float best = distance[index];
      if (x < max_x) best = fminf(best, distance[index + 1] + 1.0f);
      if (y < max_y) best = fminf(best, distance[index + width] + 1.0f);
      if (x < max_x && y < max_y)
        best = fminf(best, distance[index + width + 1] + 1.4142f);
      if (x > min_x && y < max_y)
        best = fminf(best, distance[index + width - 1] + 1.4142f);
      distance[index] = best;
    }
  for (int i = 0; i < width * height; i++)
    distance[i] = coverage[i] >= 128 ? -distance[i] : distance[i];
  *coverage_out = coverage;
  *distance_out = distance;
  *left_out = min_x;
  *top_out = min_y;
  return 1;
}

static double now_ms(void) {
  static LARGE_INTEGER frequency;
  static int ready;
  if (!ready) {
    QueryPerformanceFrequency(&frequency);
    ready = 1;
  }
  LARGE_INTEGER counter;
  QueryPerformanceCounter(&counter);
  return (double)counter.QuadPart * 1000.0 / (double)frequency.QuadPart;
}

int main(int argc, char **argv) {
  const char *prefix = argc > 1 ? argv[1] : "glass-gpu";
  ID3D11Device *device = NULL;
  ID3D11DeviceContext *context = NULL;
  HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0,
                                 D3D11_SDK_VERSION, &device, NULL, &context);
  if (FAILED(hr)) {
    hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0,
                           D3D11_SDK_VERSION, &device, NULL, &context);
  }
  if (FAILED(hr) || !device) {
    printf("no Direct3D11 device (0x%08lx)\n", (unsigned long)hr);
    return 1;
  }
  GlassGpu *gpu = glass_gpu_create(device, context);
  if (!glass_gpu_ready(gpu)) {
    printf("the material did not compile: %s\n",
           gpu ? glass_gpu_error(gpu) : "no object");
    return 1;
  }
  printf("shader ready\n");

  unsigned char *coverage = NULL;
  float *distance = NULL;
  int left = 0, top = 0;
  if (!build_mask(WIDTH, HEIGHT, &coverage, &distance, &left, &top)) {
    printf("the glyph mask could not be built\n");
    return 1;
  }
  printf("mask origin=%d,%d\n", left, top);

  GlassMaterial authored;
  glass_material_init(&authored, GLASS_STYLE_FROSTED);
  const char *style = getenv("GLASS_GPU_STYLE");
  if (style && !_stricmp(style, "clear"))
    glass_material_init(&authored, GLASS_STYLE_CLEAR);
  /* Parameter sweep for comparison runs, same syntax as the CPU preview:
   * GLASS_GPU_SET="inner_refraction_amount=0,edge_clarity=0" */
  const char *overrides = getenv("GLASS_GPU_SET");
  if (overrides && *overrides) {
    char text[1024];
    snprintf(text, sizeof text, "%s", overrides);
    char *cursor = text;
    while (cursor && *cursor) {
      char *comma = strchr(cursor, ',');
      if (comma) *comma = '\0';
      char *equals = strchr(cursor, '=');
      if (equals) {
        *equals = '\0';
        if (!glass_material_set(&authored, cursor, equals + 1))
          printf("unknown glass parameter %s\n", cursor);
      }
      cursor = comma ? comma + 1 : NULL;
    }
  }

  static const char *names[4] = {"light", "dark", "colour", "pattern"};
  unsigned char *background = (unsigned char *)malloc((size_t)WIDTH * HEIGHT * 4);
  unsigned char *shifted = (unsigned char *)malloc((size_t)WIDTH * HEIGHT * 4);
  if (!background || !shifted) return 1;

  for (int kind = 0; kind < 4; kind++) {
    paint_background(background, WIDTH, HEIGHT, kind, 0);
    paint_background(shifted, WIDTH, HEIGHT, kind, 37);
    ID3D11Texture2D *frame = make_picture(device, WIDTH, HEIGHT, background);
    ID3D11Texture2D *other = make_picture(device, WIDTH, HEIGHT, shifted);
    if (!frame || !other) {
      printf("picture %s was refused\n", names[kind]);
      continue;
    }
    GlassGpuLayer layer;
    memset(&layer, 0, sizeof layer);
    layer.key = coverage;
    layer.coverage = coverage;
    layer.distance = distance;
    layer.width = WIDTH;
    layer.height = HEIGHT;
    /* The mask is the whole surface here, so its origin is the surface's. */
    layer.origin_x = 0.0f;
    layer.origin_y = 0.0f;
    layer.scale = 1.0f;
    layer.opacity = 1.0f;
    layer.thickness = 26.0f;
    layer.cap_height = 200.0f;
    layer.material = &authored;

    /* The decoder's frame first, exactly as the saver presents it. */
    context->lpVtbl->CopyResource(context, (ID3D11Resource *)frame,
                                  (ID3D11Resource *)other);
    context->lpVtbl->CopyResource(context, (ID3D11Resource *)frame,
                                  (ID3D11Resource *)other);
    int drawn = glass_gpu_draw(gpu, frame, WIDTH, HEIGHT, 0.0f, 0.0f, (float)WIDTH,
                               (float)HEIGHT, &layer, 1, 0.0);
    if (!drawn) {
      printf("%s: nothing was drawn (%s)\n", names[kind], glass_gpu_error(gpu));
      frame->lpVtbl->Release(frame);
      other->lpVtbl->Release(other);
      continue;
    }
    int stride = 0;
    unsigned char *pixels = read_texture(device, context, frame, WIDTH, HEIGHT,
                                         &stride);
    if (pixels) {
      char path[256];
      snprintf(path, sizeof path, "%s-%s.bmp", prefix, names[kind]);
      write_bmp(path, pixels, WIDTH, HEIGHT, stride);
      printf("%s: %s\n", names[kind], path);
      free(pixels);
    }
    frame->lpVtbl->Release(frame);
    other->lpVtbl->Release(other);
  }

  /* Cost of one present: the copy into the backdrop chain, the mip build and
   * two glyph draws, measured on the same context the decoder uses. */
  paint_background(background, WIDTH, HEIGHT, 3, 0);
  ID3D11Texture2D *frame = make_picture(device, WIDTH, HEIGHT, background);
  GlassGpuLayer layers[6];
  memset(layers, 0, sizeof layers);
  for (int i = 0; i < 6; i++) {
    layers[i] = (GlassGpuLayer){0};
    layers[i].key = coverage;
    layers[i].coverage = coverage;
    layers[i].distance = distance;
    layers[i].width = WIDTH;
    layers[i].height = HEIGHT;
    layers[i].origin_x = 0.0f;
    layers[i].origin_y = 0.0f;
    layers[i].scale = 1.0f;
    layers[i].opacity = 1.0f;
    layers[i].thickness = 26.0f;
    layers[i].cap_height = 200.0f;
    layers[i].material = &authored;
  }
  const int runs = 120;
  double start = now_ms();
  for (int i = 0; i < runs; i++)
    glass_gpu_draw(gpu, frame, WIDTH, HEIGHT, 0.0f, 0.0f, (float)WIDTH,
                   (float)HEIGHT, layers, 6, i * 0.016);
  double with_clock = (now_ms() - start) / runs;
  start = now_ms();
  for (int i = 0; i < runs; i++)
    glass_gpu_draw(gpu, frame, WIDTH, HEIGHT, 0.0f, 0.0f, (float)WIDTH,
                   (float)HEIGHT, NULL, 0, 0.0);
  double without = (now_ms() - start) / runs;
  printf("cpu submit: %.3f ms with the clock, %.3f ms without "
         "(copy+mips only), last draw %llu us\n",
         with_clock, without, glass_gpu_last_micros(gpu));
  printf("draws=%llu uploads=%llu\n", glass_gpu_draws(gpu),
         glass_gpu_uploads(gpu));
  frame->lpVtbl->Release(frame);
  glass_gpu_destroy(gpu);
  context->lpVtbl->Release(context);
  device->lpVtbl->Release(device);
  free(background);
  free(shifted);
  free(coverage);
  free(distance);
  return 0;
}
