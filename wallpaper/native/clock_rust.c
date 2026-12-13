#include <stdlib.h>
#include "clock_engine.h"
#include "video.h"

typedef struct {
  Video *video;
  ClockEngine *engine;
  volatile LONG shown;
  volatile LONG64 draws;
} SaverClock;

static int draw_clock(void *handle, ID3D11Texture2D *target, int width,
                      int height, double time) {
  SaverClock *clock = handle;
  if (!InterlockedCompareExchange(&clock->shown, 0, 0)) return 0;
  int drawn = clock_engine_draw(clock->engine, target, width, height, time);
  if (drawn) InterlockedIncrement64(&clock->draws);
  return drawn;
}

void clock_attach(SaverClock *clock, Video *video) {
  if (!clock || clock->video == video) return;
  if (clock->video) video_set_saver_overlay(clock->video, NULL, NULL);
  clock_engine_destroy(clock->engine);
  clock->engine = clock_engine_create();
  clock->video = video;
  if (video) video_set_saver_overlay(video, draw_clock, clock);
}

SaverClock *clock_create(Video *video) {
  SaverClock *clock = calloc(1, sizeof *clock);
  if (!clock) return NULL;
  if (video) clock_attach(clock, video);
  else clock->engine = clock_engine_create();
  return clock;
}

void clock_show(SaverClock *clock, int show) {
  if (clock) InterlockedExchange(&clock->shown, show);
}

void clock_warm(SaverClock *clock, int width, int height) {
  if (clock) clock_engine_warm(clock->engine, width, height);
}

unsigned long long clock_draws(SaverClock *clock) {
  return clock ? (unsigned long long)InterlockedCompareExchange64(&clock->draws, 0, 0) : 0;
}

void clock_destroy(SaverClock *clock) {
  if (!clock) return;
  clock_engine_destroy(clock->engine);
  free(clock);
}
