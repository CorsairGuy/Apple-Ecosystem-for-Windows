/* Headless check that a new visit of the saver draws the current minute at once.
 *
 * The face outlives the saver: the host keeps it and it still holds the minute
 * of the last visit. A stale minute on screen used to make the first frame of
 * the next visit roll from the old digits to the current ones. This test puts a
 * stale minute on the face, checks that it does roll (so the check can see a
 * roll at all), then resets the face the way the host does when the saver
 * appears and checks that the next frame rolls nothing. The minute after that
 * must roll, so the fix does not turn the animation off.
 *
 * Build (MSYS2 UCRT64, from the repository root):
 *
 *   export PATH="/c/msys64/ucrt64/bin:/c/msys64/usr/bin:$PATH"
 *   gcc -O2 -Wall -Wextra -I wallpaper/native -o build/clock-appear.exe \
 *     wallpaper/native/tests/clock-appear.c wallpaper/native/glass_clock.c \
 *     wallpaper/native/glass_v2.c \
 *     -ld3d11 -ldxgi -ldxguid -ldcomp -lgdi32 -lm
 *
 * Run: build/clock-appear.exe [width] [height]
 *
 * Exit status is 0 only when the frame after the reset drew the current minute
 * with no roll, and a changed minute after it still rolled.
 */
#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <windows.h>

#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include <d3d11.h>

#include "glass_clock.h"

static ID3D11Device *make_device(ID3D11DeviceContext **context) {
  ID3D11Device *device = NULL;
  D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0};
  D3D_FEATURE_LEVEL got;
  /* WARP runs without a window and without a GPU, which is what a headless
   * check needs. */
  HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, levels, 1,
                                 D3D11_SDK_VERSION, &device, &got, context);
  if (FAILED(hr)) return NULL;
  return device;
}

static ID3D11Texture2D *make_target(ID3D11Device *device, int width,
                                    int height) {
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
  if (FAILED(device->lpVtbl->CreateTexture2D(device, &desc, NULL, &target)))
    return NULL;
  return target;
}

static void current_minute(wchar_t *out, size_t size) {
  SYSTEMTIME now;
  GetLocalTime(&now);
  swprintf(out, size, L"%02d:%02d", now.wHour, now.wMinute);
}

int main(int argc, char **argv) {
  int width = argc > 1 ? atoi(argv[1]) : 1280;
  int height = argc > 2 ? atoi(argv[2]) : 720;
  if (width < 64) width = 1280;
  if (height < 64) height = 720;

  ID3D11DeviceContext *context = NULL;
  ID3D11Device *device = make_device(&context);
  if (!device || !context) {
    printf("appear: no D3D11 device\n");
    return 2;
  }
  ID3D11Texture2D *target = make_target(device, width, height);
  if (!target) {
    printf("appear: no render target\n");
    return 2;
  }
  GlassClock *clock = glass_clock_create(device, context);
  if (!glass_clock_ready(clock)) {
    printf("appear: glass clock unavailable: %s\n", glass_clock_error(clock));
    return 2;
  }
  GlassV2Material material;
  glass_clock_material(&material);

  /* The last visit drew a minute and went away. */
  if (!glass_clock_draw(clock, target, width, height, &material, 0.0, 1)) {
    printf("appear: the first frame drew nothing\n");
    return 2;
  }

  /* A stale minute must roll: the check has to be able to see a roll. */
  const wchar_t *stale = L"23:30";
  glass_clock_set_shown_time(clock, stale);
  glass_clock_draw(clock, target, width, height, &material, 5.0, 1);
  int stale_rolling = glass_clock_rolling(clock);
  int stale_cells = glass_clock_roll_cells(clock);

  /* The saver appears: the host resets the face before the first frame. */
  glass_clock_reset(clock);
  glass_clock_draw(clock, target, width, height, &material, 10.0, 1);
  int appear_rolling = glass_clock_rolling(clock);
  int appear_cells = glass_clock_roll_cells(clock);
  wchar_t shown[32];
  wcscpy(shown, glass_clock_time_string(clock));
  wchar_t now[32];
  current_minute(now, 32);

  /* A minute that changes after the appearance still rolls. */
  glass_clock_set_shown_time(clock, L"00:00");
  glass_clock_draw(clock, target, width, height, &material, 15.0, 1);
  int later_rolling = glass_clock_rolling(clock);

  printf("appear: stale=%ls rolling=%d cells=%d\n", stale, stale_rolling,
         stale_cells);
  printf("appear: first frame after reset shown=%ls now=%ls rolling=%d "
         "cells=%d\n",
         shown, now, appear_rolling, appear_cells);
  printf("appear: a later minute rolling=%d\n", later_rolling);

  int ok = stale_rolling && stale_cells > 0 && !appear_rolling &&
           appear_cells == 0 && wcscmp(shown, now) == 0 && later_rolling;
  printf("appear: %s\n", ok ? "ok" : "FAILED");

  glass_clock_destroy(clock);
  target->lpVtbl->Release(target);
  context->lpVtbl->Release(context);
  device->lpVtbl->Release(device);
  return ok ? 0 : 1;
}
