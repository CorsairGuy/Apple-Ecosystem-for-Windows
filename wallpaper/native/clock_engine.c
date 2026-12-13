/* The clock face of the rust-glass engine, drawn into the saver's frame.
 *
 * Two bands of the frame are touched, not the whole surface: the line of
 * digits and the date under it. For a band the picture comes back to the CPU,
 * the engine draws its glass digits over it, and the result is written into a
 * cached texture that is copied into the frame. The camera stays on the GPU.
 *
 * The band is read from the frame that is being presented, and the composite
 * of that same frame is waited for, so the digits bend the picture that is
 * under them at that instant. Both waits are short and bounded: one copy of a
 * few hundred kilobytes and one drawing of the digits, each with a limit. If
 * either takes longer than its limit, the frame keeps the last composite and
 * the saver is never held up by the glass.
 *
 * The bands and their layout come from the Rust side
 * (`glass_rt_region`), so there is one description of where the face sits.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "clock_engine.h"

/* ------------------------------------------------------------- rust face -- */

typedef struct GlassFace GlassFace;

GlassFace *glass_rt_create(void);
int glass_rt_warm(GlassFace *face, int band, const int *region,
                  const int *surface, double time);
unsigned long long glass_rt_submit(GlassFace *face, int band,
                                   const unsigned char *backdrop,
                                   const int *region, const int *surface,
                                   double time);
int glass_rt_take(GlassFace *face, int band, unsigned char *out, int len);
int glass_rt_wait(GlassFace *face, int band, unsigned char *out, int len,
                  unsigned long long at_least, int timeout_ms);
void glass_rt_destroy(GlassFace *face);
int glass_rt_region(int band, int width, int height, int *region);

/* ----------------------------------------------------------------- bands -- */

typedef struct Band {
  int x, y, w, h;
  /* The frame's pixels, for the CPU to read. */
  ID3D11Texture2D *staging;
  /* The last composite of the band, kept on the GPU. */
  ID3D11Texture2D *cache;
  /* Signalled by the GPU when the copy of this band into `staging` is done.
   * Without it a read that never waits finds the copy in flight every frame. */
  ID3D11Query *copied;
  /* 1 while a copy of this band is still on the GPU. */
  int in_flight;
  unsigned char *in;
  unsigned char *out;
  /* 1 once `cache` holds a face. */
  int have;
  /* 1 when the last draw copied the composite of that same frame. */
  int fresh;
} Band;

/* The date is text over the picture, so it is refreshed at a tenth of the
 * display rate: a strip of picture a hundred milliseconds old under thin
 * letters cannot be seen, and its band is small. */
#define DATE_EVERY 6

/* How long the copy of a band out of the frame may take. The band is a few
 * hundred kilobytes and the frame was just drawn, so this is generous; it is
 * bounded all the same, because the saver must never wait for the GPU. */
#define BAND_COPY_MS 6.0

/* How long the face may take to draw the band of the frame being presented.
 * A warm engine needs about ten milliseconds; past this the frame keeps the
 * last composite, so the glass is never what holds the picture up. */
#define BAND_WAIT_MS 16

typedef struct ClockEngine {
  ID3D11Device *device;
  ID3D11DeviceContext *context;
  GlassFace *face;
  Band time_band;
  Band date_band;
  int frames;
  /* Diagnostics: how many frames waited for the face, how many it delivered
   * in time, and what the wait cost on average. Only filled with
   * APPLE_CLOCK_TRACE set. */
  int probed;
  int probe_ok;
  double probe_ms;
  char error[256];
} ClockEngine;

/* One clock face per process: the saver owns a single window. */
static ClockEngine *engine;
static int engine_failed;

static void band_release(Band *band) {
  if (band->staging) band->staging->lpVtbl->Release(band->staging);
  if (band->cache) band->cache->lpVtbl->Release(band->cache);
  if (band->copied) band->copied->lpVtbl->Release(band->copied);
  free(band->in);
  free(band->out);
  memset(band, 0, sizeof *band);
}

static int band_resize(Band *band, ID3D11Device *device, const int *region) {
  int x = region[0], y = region[1], w = region[2], h = region[3];
  if (w < 2 || h < 2) return 0;
  if (band->staging && band->w == w && band->h == h) {
    band->x = x;
    band->y = y;
    return 1;
  }
  band_release(band);
  D3D11_TEXTURE2D_DESC desc;
  memset(&desc, 0, sizeof desc);
  desc.Width = (UINT)w;
  desc.Height = (UINT)h;
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_STAGING;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  if (FAILED(device->lpVtbl->CreateTexture2D(device, &desc, NULL, &band->staging)))
    return 0;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.CPUAccessFlags = 0;
  if (FAILED(device->lpVtbl->CreateTexture2D(device, &desc, NULL, &band->cache)))
    return 0;
  D3D11_QUERY_DESC query;
  memset(&query, 0, sizeof query);
  query.Query = D3D11_QUERY_EVENT;
  if (FAILED(device->lpVtbl->CreateQuery(device, &query, &band->copied)))
    return 0;
  size_t bytes = (size_t)w * (size_t)h * 4;
  band->in = (unsigned char *)malloc(bytes);
  band->out = (unsigned char *)malloc(bytes);
  if (!band->in || !band->out) return 0;
  band->x = x;
  band->y = y;
  band->w = w;
  band->h = h;
  band->have = 0;
  return 1;
}

/* Milliseconds of a monotonic counter, for the short waits below. */
static double now_ms(void) {
  LARGE_INTEGER frequency, counter;
  QueryPerformanceFrequency(&frequency);
  QueryPerformanceCounter(&counter);
  return frequency.QuadPart > 0
             ? (double)counter.QuadPart * 1000.0 / (double)frequency.QuadPart
             : 0.0;
}

/* Waits up to `deadline` for the band's copy to land. Returns 1 when it did,
 * 0 when the limit passed first. Nothing is ever read while the copy is still
 * in flight: the staging texture would then hold the band of an earlier frame. */
static int band_copied(ClockEngine *e, Band *band, double deadline) {
  HRESULT ready = e->context->lpVtbl->GetData(
      e->context, (ID3D11Asynchronous *)band->copied, NULL, 0,
      D3D11_ASYNC_GETDATA_DONOTFLUSH);
  if (ready == S_FALSE) {
    /* Nothing has run yet, so the copy needs a flush to reach the GPU. */
    e->context->lpVtbl->Flush(e->context);
    while ((ready = e->context->lpVtbl->GetData(
                e->context, (ID3D11Asynchronous *)band->copied, NULL, 0,
                D3D11_ASYNC_GETDATA_DONOTFLUSH)) == S_FALSE) {
      if (now_ms() > deadline) return 0;
      Sleep(0);
    }
  }
  return ready == S_OK;
}

/* Copies this frame's band into `in` and returns 1 when its pixels are there.
 * The band is copied out of the frame that is about to be presented, so the
 * glass bends that frame and not one from before it.
 *
 * Every call copies and reads this frame only. A copy left unfinished by an
 * earlier frame is written over by this one instead of being read: reading it
 * would hand the face a band one frame old and label it as the current one,
 * which is what put the picture inside the digits a frame or two behind the
 * picture around them. The wait for the copy is bounded; a band that misses
 * the limit is skipped and the face keeps its last composite. */
static int band_read(ClockEngine *e, Band *band, ID3D11Texture2D *target) {
  if (!band->copied) return 0;
  /* A copy left by an earlier frame belongs to that frame. It is never read as
   * this one: while it runs, this frame gets no band and keeps the last
   * composite. The check does not wait; waiting here for the old copy as well
   * as for the new one was the cost that slowed the picture down. */
  if (band->in_flight) {
    HRESULT ready = e->context->lpVtbl->GetData(
        e->context, (ID3D11Asynchronous *)band->copied, NULL, 0,
        D3D11_ASYNC_GETDATA_DONOTFLUSH);
    if (ready != S_OK) return 0;
    /* Done, and one frame old: the pixels are dropped unread. */
    band->in_flight = 0;
  }
  double deadline = now_ms() + BAND_COPY_MS;
  D3D11_BOX box;
  box.left = (UINT)band->x;
  box.top = (UINT)band->y;
  box.front = 0;
  box.right = (UINT)(band->x + band->w);
  box.bottom = (UINT)(band->y + band->h);
  box.back = 1;
  e->context->lpVtbl->CopySubresourceRegion(
      e->context, (ID3D11Resource *)band->staging, 0, 0, 0, 0,
      (ID3D11Resource *)target, 0, &box);
  e->context->lpVtbl->End(e->context, (ID3D11Asynchronous *)band->copied);
  band->in_flight = 1;
  if (!band_copied(e, band, deadline)) return 0;
  band->in_flight = 0;
  D3D11_MAPPED_SUBRESOURCE map;
  HRESULT hr = e->context->lpVtbl->Map(e->context, (ID3D11Resource *)band->staging, 0,
                                       D3D11_MAP_READ, 0, &map);
  if (FAILED(hr)) return 0;
  int row = band->w * 4;
  const unsigned char *src = (const unsigned char *)map.pData;
  for (int y = 0; y < band->h; y++)
    memcpy(band->in + (size_t)y * (size_t)row, src + (size_t)y * map.RowPitch, (size_t)row);
  e->context->lpVtbl->Unmap(e->context, (ID3D11Resource *)band->staging, 0);
  return 1;
}

/* Draws one band over the frame. Returns 1 once the band has something to
 * show, 0 when it has never been drawn.
 *
 * `current` asks for the band of this very frame: the composite is waited for,
 * up to BAND_WAIT_MS, so the digits bend the picture that is under them right
 * now instead of one from two or three frames back. The date band is thin text
 * over a strip that is refreshed less often, and it does not wait: its picture
 * a frame older than the rest cannot be seen. */
static int band_draw(ClockEngine *e, Band *band, int index, ID3D11Texture2D *target,
                     int width, int height, double time, int current) {
  if (!band->staging) return 0;
  int region[4] = {band->x, band->y, band->w, band->h};
  int surface[2] = {width, height};
  int len = band->w * band->h * 4;
  unsigned long long wanted = 0;
  if (band_read(e, band, target))
    wanted = glass_rt_submit(e->face, index, band->in, region, surface, time);
  int fresh = 0;
  if (wanted) {
    fresh = current
                ? glass_rt_wait(e->face, index, band->out, len, wanted, BAND_WAIT_MS)
                : glass_rt_take(e->face, index, band->out, len);
  }
  band->fresh = fresh;
  if (fresh) {
    e->context->lpVtbl->UpdateSubresource(e->context, (ID3D11Resource *)band->cache, 0,
                                          NULL, band->out, (UINT)(band->w * 4), 0);
    band->have = 1;
  }
  if (!band->have) return 0;
  e->context->lpVtbl->CopySubresourceRegion(e->context, (ID3D11Resource *)target, 0,
                                            (UINT)band->x, (UINT)band->y, 0,
                                            (ID3D11Resource *)band->cache, 0, NULL);
  return 1;
}

/* The device the bands are copied with. It comes from the frame that is being
 * presented, so a face warmed up before any frame has one only gets it later. */
static int engine_take_device(ClockEngine *e, ID3D11Texture2D *target) {
  ID3D11Device *device = NULL;
  ID3D11DeviceContext *context = NULL;
  target->lpVtbl->GetDevice(target, &device);
  if (!device) return 0;
  device->lpVtbl->GetImmediateContext(device, &context);
  if (!context) {
    device->lpVtbl->Release(device);
    return 0;
  }
  e->device = device;
  e->context = context;
  return 1;
}

static ClockEngine *engine_create(ID3D11Texture2D *target) {
  ClockEngine *e = (ClockEngine *)calloc(1, sizeof *e);
  if (!e) return NULL;
  e->face = glass_rt_create();
  if (!e->face || !engine_take_device(e, target)) {
    engine = e;
    clock_engine_destroy();
    return NULL;
  }
  return e;
}

int clock_engine_draw(ID3D11Texture2D *target, int width, int height,
                      double time) {
  if (engine_failed || !target || width < 8 || height < 8) return 0;
  if (!engine) {
    engine = engine_create(target);
    if (!engine) {
      engine_failed = 1;
      return 0;
    }
  } else if (!engine->context && !engine_take_device(engine, target)) {
    engine_failed = 1;
    return 0;
  }
  int time_region[4], date_region[4];
  if (!glass_rt_region(0, width, height, time_region)) return 0;
  if (!glass_rt_region(1, width, height, date_region)) return 0;
  if (!band_resize(&engine->time_band, engine->device, time_region)) return 0;
  band_resize(&engine->date_band, engine->device, date_region);
  static int trace;
  static int traced;
  if (!traced) {
    trace = getenv("APPLE_CLOCK_TRACE") != NULL;
    traced = 1;
  }
  double started = trace ? now_ms() : 0.0;
  int drawn = band_draw(engine, &engine->time_band, 0, target, width, height, time, 1);
  if (trace) {
    engine->probed++;
    engine->probe_ms += now_ms() - started;
    engine->probe_ok += engine->time_band.fresh;
    if (engine->probed % 30 == 0)
      fprintf(stderr,
              "clock trace: %d frames, current band %d, wait avg %.1f ms\n",
              engine->probed, engine->probe_ok, engine->probe_ms / engine->probed);
  }
  if (!drawn) return 0;
  if (engine->frames % DATE_EVERY == 0)
    band_draw(engine, &engine->date_band, 1, target, width, height, time, 0);
  else if (engine->date_band.have)
    /* The band that is already there is copied into this frame too. */
    engine->context->lpVtbl->CopySubresourceRegion(
        engine->context, (ID3D11Resource *)target, 0, (UINT)engine->date_band.x,
        (UINT)engine->date_band.y, 0, (ID3D11Resource *)engine->date_band.cache, 0, NULL);
  engine->frames++;
  return 1;
}

/* Builds the face before any frame is shown: the first frame of the glass
 * compiles its shaders, and a saver that opened on that frame waited for it.
 * The practice frame's pixels are thrown away by the engine. */
void clock_engine_warm(int width, int height) {
  if (engine_failed || width < 8 || height < 8) return;
  if (!engine) {
    engine = (ClockEngine *)calloc(1, sizeof *engine);
    if (!engine) {
      engine_failed = 1;
      return;
    }
    engine->face = glass_rt_create();
    if (!engine->face) {
      free(engine);
      engine = NULL;
      engine_failed = 1;
      return;
    }
  }
  int surface[2] = {width, height};
  for (int band = 0; band < 2; band++) {
    int region[4];
    if (!glass_rt_region(band, width, height, region)) continue;
    glass_rt_warm(engine->face, band, region, surface, 0.0);
  }
}

/* 1 when the engine could not be created at all, so the caller may use its
 * own face instead. */
int clock_engine_failed(void) { return engine_failed; }

void clock_engine_destroy(void) {
  if (!engine) return;
  band_release(&engine->time_band);
  band_release(&engine->date_band);
  if (engine->face) glass_rt_destroy(engine->face);
  if (engine->context) engine->context->lpVtbl->Release(engine->context);
  if (engine->device) engine->device->lpVtbl->Release(engine->device);
  free(engine);
  engine = NULL;
  engine_failed = 0;
}
