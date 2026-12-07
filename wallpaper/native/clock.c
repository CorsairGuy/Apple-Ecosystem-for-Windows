/* The saver clock: the Liquid Glass V2 face, drawn into the saver's frame.
 *
 * It used to be a layered window of its own that painted white text with GDI
 * over the wallpaper, with no glass under the glyphs. It is now an overlay of
 * the video output: the decoded picture is copied into the saver's swap chain,
 * the face is drawn over it, and only then is that frame presented. So the
 * plates refract the picture they are shown on, the pixels under the glass are
 * the same pixels as around it, and no part of the face leaves the GPU.
 *
 * The face itself (both plates and the time on top of them) comes from
 * glass_clock.c, the same module the preview draws, so the lock screen shows
 * the preview's frame and not a second approximation of it.
 *
 * The face belongs to the saver alone. The wallpaper surface is presented
 * without an overlay, and the saver's own chain is only painted while its
 * window is on screen, so the desktop never shows a clock.
 *
 * The surface is the monitor, not a small window: glass_clock lays the face out
 * in fractions of the surface height, the way the reference does for a
 * full-screen clock. Registering happens when the decoder exists, because the
 * overlay can only run on the device the frames are decoded with.
 */
#define UNICODE
#define _UNICODE
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "clock.h"
#include "glass_clock.h"
#include "glass_v2.h"
#include "video.h"

typedef struct Clock {
  /* The video output the face is registered with; NULL until it exists. */
  void *video;
  int shown;
  /* Created on the first frame it draws, from that frame's device. */
  GlassClock *glass;
  GlassV2Material material;
  int attempted;
  /* The picture handed over for the next frame's probe, while the face has no
   * engine to give it to yet; NULL when there is nothing waiting. See
   * clock_set_probe. */
  const unsigned char *probe;
  int probe_width, probe_height;
  unsigned long long draws;
  char error[256];
} Clock;

/* ---------------------------------------------------------------- face -- */

int clock_render(void *handle, ID3D11Texture2D *target, int width, int height,
                 double time) {
  Clock *clock = (Clock *)handle;
  if (!clock || !clock->shown || !target || width < 2 || height < 2) return 0;
  if (!clock->glass && !clock->attempted) {
    clock->attempted = 1;
    ID3D11Device *device = NULL;
    ID3D11DeviceContext *context = NULL;
    target->lpVtbl->GetDevice(target, &device);
    if (device) device->lpVtbl->GetImmediateContext(device, &context);
    if (device && context) clock->glass = glass_clock_create(device, context);
    if (!glass_clock_ready(clock->glass))
      snprintf(clock->error, sizeof clock->error, "%s",
               clock->glass ? glass_clock_error(clock->glass)
                            : "no device for the clock face");
    if (context) context->lpVtbl->Release(context);
    if (device) device->lpVtbl->Release(device);
  }
  if (!glass_clock_ready(clock->glass)) return 0;
  /* The engine samples the light gradient of the frame it draws; a picture
   * handed over before the engine existed is applied now, on the first frame
   * that has one. */
  if (clock->probe) {
    glass_clock_set_probe(clock->glass, clock->probe, clock->probe_width,
                          clock->probe_height);
    clock->probe = NULL;
  }
  if (!glass_clock_draw(clock->glass, target, width, height, &clock->material,
                        time, 1))
    return 0;
  clock->draws++;
  return 1;
}

/* The callback video.c runs between the frame copy and the present. */
static int clock_overlay(void *user, ID3D11Texture2D *target, int width,
                         int height, double time) {
  return clock_render(user, target, width, height, time);
}

/* --------------------------------------------------------------- clock -- */

void clock_attach(void *handle, void *video) {
  Clock *clock = (Clock *)handle;
  if (!clock || clock->video == video) return;
  if (clock->video) video_set_saver_overlay((Video *)clock->video, NULL, NULL);
  clock->video = video;
  /* A different decoder is a different device and context, so the face's
   * shaders, textures and views belong to the one that just went away. They are
   * rebuilt from the first frame of the new decoder. */
  if (clock->glass) glass_clock_destroy(clock->glass);
  clock->glass = NULL;
  clock->attempted = 0;
  clock->draws = 0;
  clock->probe = NULL;
  if (video) video_set_saver_overlay((Video *)video, clock_overlay, clock);
}

void *clock_create(void *video) {
  Clock *clock = (Clock *)calloc(1, sizeof *clock);
  if (!clock) return NULL;
  glass_v2_material_default(&clock->material);
  clock_attach(clock, video);
  return clock;
}

void clock_show(void *handle, int show) {
  Clock *clock = (Clock *)handle;
  if (!clock) return;
  clock->shown = show ? 1 : 0;
}

void clock_set_probe(void *handle, const unsigned char *bgra, int width,
                     int height) {
  Clock *clock = (Clock *)handle;
  if (!clock) return;
  if (clock->glass && glass_clock_ready(clock->glass)) {
    glass_clock_set_probe(clock->glass, bgra, width, height);
    clock->probe = NULL;
    return;
  }
  /* The first frame may not have created the engine yet. */
  clock->probe = bgra && width > 0 && height > 0 ? bgra : NULL;
  clock->probe_width = width;
  clock->probe_height = height;
}

int clock_light(void *handle, int index, float out[2]) {
  Clock *clock = (Clock *)handle;
  if (!clock || !clock->glass) return 0;
  return glass_clock_light(clock->glass, index, out);
}

const char *clock_error(void *handle) {
  Clock *clock = (Clock *)handle;
  return clock ? clock->error : "no clock";
}

unsigned long long clock_draws(void *handle) {
  Clock *clock = (Clock *)handle;
  return clock ? clock->draws : 0;
}

void clock_destroy(void *handle) {
  Clock *clock = (Clock *)handle;
  if (!clock) return;
  clock_attach(clock, NULL);
  if (clock->glass) glass_clock_destroy(clock->glass);
  free(clock);
}
