/* The saver clock: the Liquid Glass V2 face, drawn into the saver's frame.
 *
 * The decoded picture is copied into the saver's swap chain, the face is drawn
 * over it, and only then is that frame presented. Both happen on the device
 * that presents the frame and inside the same drawing: the glass engine copies
 * the texture it is about to show into its own mipmapped scene on the GPU and
 * samples it from there, so the digits bend the very frame that is presented,
 * not one from before it. Every pixel on both sides of the glass is BGRA
 * display data, so the picture under the glass has exactly the colour and the
 * brightness of the picture around it, and nothing of a frame goes through the
 * CPU.
 *
 * It used to work another way: bands of the frame were copied out to the CPU,
 * drawn by a second engine on its own device, read back, brightness-corrected
 * and uploaded again. That round trip took longer than a frame, so the band
 * under the digits was often one to three frames old, and its colour never
 * matched the picture around it exactly. The direct path replaces it.
 *
 * The face itself (the glass digits and the date above them) comes from
 * glass_clock.c, the same module the preview draws, so the lock screen shows the
 * preview's frame and not a second approximation of it.
 *
 * The face belongs to the saver alone. The wallpaper surface is presented
 * without an overlay, and the saver's own chain is only painted while its
 * window is on screen, so the desktop never shows a clock.
 *
 * The surface is the monitor, not a small window: glass_clock lays the face out
 * in fractions of the surface height, the way the reference does for a
 * full-screen clock. Registering happens when the decoder exists, because the
 * face can only run on the device the frames are presented with.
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

/* Milliseconds of a monotonic counter. */
static double clock_now_ms(void) {
  LARGE_INTEGER frequency, counter;
  QueryPerformanceFrequency(&frequency);
  QueryPerformanceCounter(&counter);
  return frequency.QuadPart > 0
             ? (double)counter.QuadPart * 1000.0 / (double)frequency.QuadPart
             : 0.0;
}

typedef struct Clock {
  /* The video output the face is registered with; NULL until it exists. */
  void *video;
  int shown;
  /* The device and context the face draws with, owned by the clock. They are
   * the ones of the video output, or of the target when none was known. */
  ID3D11Device *device;
  ID3D11DeviceContext *context;
  int checked;
  GlassClock *glass;
  GlassV2Material material;
  int attempted;
  /* The picture handed over for the first frame's light probe, while the face
   * has no engine to give it to yet; NULL when there is nothing waiting. See
   * clock_set_probe. */
  const unsigned char *probe;
  int probe_width, probe_height;
  int width, height;
  unsigned long long draws;
  int trace_frames;
  double trace_ms, trace_max;
  char error[256];
} Clock;

/* With APPLE_CLOCK_TRACE set, the face measures itself and appends one line per
 * sixty frames to `clock-trace.log` next to the host's own log: what one frame
 * of glass costs, against the 33 ms a 30 frames a second picture has. */
static void clock_trace(Clock *clock, double spent) {
  static int tracing = -1;
  if (tracing < 0) tracing = getenv("APPLE_CLOCK_TRACE") != NULL ? 1 : 0;
  if (!tracing) return;
  clock->trace_frames++;
  clock->trace_ms += spent;
  if (spent > clock->trace_max) clock->trace_max = spent;
  if (clock->trace_frames % 60) return;
  const char *base = getenv("LOCALAPPDATA");
  char path[512];
  if (!base) return;
  snprintf(path, sizeof path, "%s\\AppleEcosystem\\wallpaper\\clock-trace.log",
           base);
  FILE *file = fopen(path, "a");
  if (!file) return;
  fprintf(file, "clock: %d frames, draw avg %.1f ms max %.1f ms, %dx%d\n",
          clock->trace_frames, clock->trace_ms / (double)clock->trace_frames,
          clock->trace_max, clock->width, clock->height);
  fclose(file);
}

/* ---------------------------------------------------------------- face -- */

/* Takes owned references to the device and context the face will draw with. */
static void clock_use(Clock *clock, ID3D11Device *device,
                      ID3D11DeviceContext *context) {
  if (!device || !context) return;
  device->lpVtbl->AddRef(device);
  context->lpVtbl->AddRef(context);
  if (clock->context) clock->context->lpVtbl->Release(clock->context);
  if (clock->device) clock->device->lpVtbl->Release(clock->device);
  clock->device = device;
  clock->context = context;
}

static void clock_build(Clock *clock) {
  if (clock->glass || !clock->device || !clock->context) return;
  clock->attempted = 1;
  clock->glass = glass_clock_create(clock->device, clock->context);
  if (!glass_clock_ready(clock->glass))
    snprintf(clock->error, sizeof clock->error, "%s",
             clock->glass ? glass_clock_error(clock->glass)
                          : "no device for the clock face");
}

/* Drops the face so the next frame builds it again on the current device. */
static void clock_release_face(Clock *clock) {
  if (clock->glass) glass_clock_destroy(clock->glass);
  clock->glass = NULL;
  clock->attempted = 0;
}

/* Draws the face once into a surface of its own, so the shaders are compiled
 * and the first glyph field is built now instead of on the frame that opens the
 * saver. The picture is painted over and thrown away. */
static void clock_practice(Clock *clock, int width, int height) {
  if (!glass_clock_ready(clock->glass) || width < 2 || height < 2) return;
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
  ID3D11Texture2D *practice = NULL;
  if (FAILED(clock->device->lpVtbl->CreateTexture2D(clock->device, &desc, NULL,
                                                    &practice)) ||
      !practice)
    return;
  glass_clock_draw(clock->glass, practice, width, height, &clock->material, 0.0,
                   1);
  practice->lpVtbl->Release(practice);
}

/* Built on the output's device the moment that device exists, before the first
 * picture of it is presented: compiling the glass shaders and laying out the
 * first glyphs on a frame would hold that frame back by about a second. */
static void clock_device_ready(void *user, ID3D11Device *device,
                               ID3D11DeviceContext *context, int width,
                               int height) {
  Clock *clock = (Clock *)user;
  if (!clock || clock->glass) return;
  clock_use(clock, device, context);
  clock_build(clock);
  clock_practice(clock, width, height);
}

int clock_render(void *handle, ID3D11Texture2D *target, int width, int height,
                 double time) {
  Clock *clock = (Clock *)handle;
  if (!clock || !clock->shown || !target || width < 2 || height < 2) return 0;
  /* A diagnostic switch: the saver then runs with no face at all, which tells
   * a clock cost apart from a present cost. */
  if (getenv("APPLE_CLOCK_OFF")) return 0;
  /* The face must draw with the device of the surface it paints on. The video
   * output's device is the same one in practice; this check is what keeps a
   * mismatch (a still pack, a reopened pipeline) from leaving the saver without
   * a clock. It runs on the first frame only. */
  if (!clock->checked) {
    clock->checked = 1;
    ID3D11Device *device = NULL;
    ID3D11DeviceContext *context = NULL;
    target->lpVtbl->GetDevice(target, &device);
    if (device) device->lpVtbl->GetImmediateContext(device, &context);
    if (device != clock->device && device && context) {
      clock_release_face(clock);
      clock_use(clock, device, context);
    }
    if (context) context->lpVtbl->Release(context);
    if (device) device->lpVtbl->Release(device);
  }
  clock_build(clock);
  if (!glass_clock_ready(clock->glass)) return 0;
  /* The engine samples the light gradient of the frame it draws; a picture
   * handed over before the face existed is applied now. */
  if (clock->probe) {
    glass_clock_set_probe(clock->glass, clock->probe, clock->probe_width,
                          clock->probe_height);
    clock->probe = NULL;
  }
  clock->width = width;
  clock->height = height;
  double started = clock_now_ms();
  int drawn = glass_clock_draw(clock->glass, target, width, height,
                               &clock->material, time, 1);
  clock_trace(clock, clock_now_ms() - started);
  if (!drawn) return 0;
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
  if (clock->video) {
    video_set_saver_overlay((Video *)clock->video, NULL, NULL);
    video_set_saver_warm((Video *)clock->video, NULL, NULL);
  }
  clock->video = video;
  /* A different decoder is a different device, so the face's shaders, textures
   * and views belong to the one that just went away. They are rebuilt from the
   * device of the output that arrives, or from the first frame. */
  clock_release_face(clock);
  clock->checked = 0;
  clock->draws = 0;
  clock->probe = NULL;
  if (clock->context) clock->context->lpVtbl->Release(clock->context);
  if (clock->device) clock->device->lpVtbl->Release(clock->device);
  clock->context = NULL;
  clock->device = NULL;
  if (!video) return;
  video_set_saver_overlay((Video *)video, clock_overlay, clock);
  video_set_saver_warm((Video *)video, clock_device_ready, clock);
  ID3D11Device *device = NULL;
  ID3D11DeviceContext *context = NULL;
  if (video_d3d11_device((Video *)video, &device, &context))
    clock_use(clock, device, context);
}

void *clock_create(void *video) {
  Clock *clock = (Clock *)calloc(1, sizeof *clock);
  if (!clock) return NULL;
  glass_clock_material(&clock->material);
  clock_attach(clock, video);
  return clock;
}

/* Builds the face now, so the saver opens on a clock instead of waiting a frame
 * or two for the glass to compile its shaders and lay out its glyphs. */
void clock_warm(void *handle, int width, int height) {
  Clock *clock = (Clock *)handle;
  if (!clock) return;
  clock_build(clock);
  clock_practice(clock, width, height);
}

void clock_show(void *handle, int show) {
  Clock *clock = (Clock *)handle;
  if (!clock) return;
  int was_shown = clock->shown;
  clock->shown = show ? 1 : 0;
  /* The face outlives the saver: it still holds the minute of the last visit.
   * A new visit draws the current time at once instead of rolling from it. */
  if (clock->shown && !was_shown) glass_clock_reset(clock->glass);
}

void clock_set_probe(void *handle, const unsigned char *bgra, int width,
                     int height) {
  Clock *clock = (Clock *)handle;
  if (!clock) return;
  if (glass_clock_ready(clock->glass)) {
    glass_clock_set_probe(clock->glass, bgra, width, height);
    clock->probe = NULL;
    return;
  }
  /* The face may not exist yet: it takes the picture on its first frame. */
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

/* The host stops and destroys the video pipeline before destroying its clock.
 * The decoder no longer has callbacks, and its pointer must not be used. */
void clock_video_gone(void *handle) {
  Clock *clock = (Clock *)handle;
  if (clock) clock->video = NULL;
}

void clock_destroy(void *handle) {
  Clock *clock = (Clock *)handle;
  if (!clock) return;
  clock_attach(clock, NULL);
  clock_release_face(clock);
  if (clock->context) clock->context->lpVtbl->Release(clock->context);
  if (clock->device) clock->device->lpVtbl->Release(clock->device);
  free(clock);
}
