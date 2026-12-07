/* Headless check of the saver chain's light probe.
 *
 * This is the product's saver path, not the preview: video.c decodes a clip,
 * copies every frame into the hidden saver window's composition swap chain and
 * clock.c draws the face over that frame, on the streaming thread, with the
 * saver marked as on screen. Nothing is shown: the saver window stays hidden
 * and the composition chain keeps presenting to DirectComposition.
 *
 * The direction the face used is read from the face itself (`clock_light`), so
 * a probe that never arrives shows up as the material's own light angle:
 * 136 degrees, i.e. (-0.719, 0.695). Two clips with different pictures must move
 * that direction away from the fallback and away from each other, which is the
 * whole point of the probe.
 *
 * Build (MSYS2 UCRT64, from the repository root):
 *
 *   export PATH="/c/msys64/ucrt64/bin:/c/msys64/usr/bin:$PATH"
 *   CF=$(pkg-config --cflags gstreamer-1.0 gstreamer-app-1.0 gstreamer-video-1.0 gstreamer-d3d11-1.0 glib-2.0)
 *   LF=$(pkg-config --libs gstreamer-1.0 gstreamer-app-1.0 gstreamer-video-1.0 gstreamer-d3d11-1.0 glib-2.0)
 *   gcc -O2 -Wall -Wextra $CF -I wallpaper/native -o build/clock-saver.exe \
 *     wallpaper/native/tests/clock-saver.c wallpaper/native/video.c \
 *     wallpaper/native/clock.c wallpaper/native/glass_clock.c \
 *     wallpaper/native/glass_v2.c \
 *     -ld3d11 -ldxgi -ldxguid -ldcomp -lwinhttp -lcrypt32 -lole32 -loleaut32 \
 *     -lwindowscodecs -lgdi32 -lmsimg32 -luser32 -ldwmapi -lwtsapi32 \
 *     -lcomctl32 -lm $LF
 *
 * Run: build/clock-saver.exe clip-a.mp4 clip-b.mp4 [seconds-per-clip]
 *
 * Exit status is 0 only when the face drew frames on the saver chain, its light
 * left the material's own angle at some point, and it moved as the pictures
 * changed.
 */
#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <windows.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <gst/gst.h>

#include "clock.h"
#include "video.h"

/* What the face uses when no probe has arrived: DEFAULT_MATERIAL_V2's 136°. */
static const float kFallback[2] = {-0.7193398f, 0.6946584f};

typedef struct {
  float x, y;
  int valid;
} Light;

/* What one plate did over a run: how far its direction got from the material's
 * fallback, and how far it moved at all. A low-contrast picture is supposed to
 * sit near the fallback at some frames (the reference blends towards it), so a
 * single sample proves nothing; the extremes do. */
typedef struct {
  float min_x, max_x, min_y, max_y;
  float away;
  int count;
} Track;

static void track(Track *track, Light light) {
  if (!light.valid) return;
  if (!track->count) {
    track->min_x = track->max_x = light.x;
    track->min_y = track->max_y = light.y;
    track->count = 1;
  } else {
    if (light.x < track->min_x) track->min_x = light.x;
    if (light.x > track->max_x) track->max_x = light.x;
    if (light.y < track->min_y) track->min_y = light.y;
    if (light.y > track->max_y) track->max_y = light.y;
    track->count++;
  }
  double away = hypot((double)light.x - (double)kFallback[0],
                      (double)light.y - (double)kFallback[1]);
  if ((float)away > track->away) track->away = (float)away;
}

static double spread(const Track *track) {
  double x = (double)track->max_x - (double)track->min_x;
  double y = (double)track->max_y - (double)track->min_y;
  return x > y ? x : y;
}

static Light read_light(void *clock, int index) {
  Light light = {0.0f, 0.0f, 0};
  float out[2] = {0.0f, 0.0f};
  if (clock_light(clock, index, out)) {
    light.x = out[0];
    light.y = out[1];
    light.valid = 1;
  }
  return light;
}

static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wp,
                                    LPARAM lp) {
  return DefWindowProcW(window, message, wp, lp);
}

static int open_clip(Video *video, const char *path) {
  char error[512];
  /* The same sequence the host runs for a new item. */
  video_close(video, 1);
  video_close(video, 0);
  video_clear_eos(video);
  if (!video_open(video, 0, path, 0, error, sizeof error)) {
    printf("open failed: %s\n", error);
    return 0;
  }
  video_set_active(video, 0);
  video_set_loop(video, 0);
  video_set_alpha(video, 0, 1.0);
  video_set_alpha(video, 1, 0.0);
  if (!video_play(video)) {
    printf("play failed: %s\n", video_error(video));
    return 0;
  }
  return 1;
}

/* Plays for `seconds`, reporting what the face used as it goes, and returns
 * the last light of each plate. */
static void run_clip(Video *video, void *clock, const char *label,
                     double seconds, Track tracks[2]) {
  ULONGLONG start = GetTickCount64();
  ULONGLONG next_report = 0;
  do {
    video_pump(video);
    Sleep(10);
    ULONGLONG elapsed = GetTickCount64() - start;
    Light first = read_light(clock, 0);
    Light second = read_light(clock, 1);
    track(&tracks[0], first);
    track(&tracks[1], second);
    if (elapsed >= next_report) {
      printf("%-6s t=%4llums draws=%llu saver-ready=%d "
             "light0=(%+.3f,%+.3f)%s light1=(%+.3f,%+.3f)%s\n",
             label, (unsigned long long)elapsed, clock_draws(clock),
             video_saver_ready(video), first.x, first.y,
             first.valid ? "" : " (none)", second.x, second.y,
             second.valid ? "" : " (none)");
      next_report = elapsed + 400;
    }
  } while (GetTickCount64() - start < (ULONGLONG)(seconds * 1000.0));
  track(&tracks[0], read_light(clock, 0));
  track(&tracks[1], read_light(clock, 1));
}

int main(int argc, char **argv) {
  if (argc < 3) {
    printf("usage: %s clip-a.mp4 clip-b.mp4 [seconds-per-clip]\n", argv[0]);
    return 2;
  }
  double seconds = argc > 3 ? atof(argv[3]) : 2.5;
  if (seconds < 1.0) seconds = 1.0;

  CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
  gst_init(&argc, &argv);

  HINSTANCE instance = GetModuleHandleW(NULL);
  WNDCLASSW cls = {0};
  cls.lpfnWndProc = window_proc;
  cls.hInstance = instance;
  cls.lpszClassName = L"ClockSaverCheck";
  RegisterClassW(&cls);
  /* The saver window is never shown: a composition swap chain presents to
   * DirectComposition, so the chain is fed and the face is drawn without a
   * visible window. */
  HWND desktop = CreateWindowExW(0, cls.lpszClassName, L"wallpaper", WS_POPUP,
                                 0, 0, 640, 360, NULL, NULL, instance, NULL);
  HWND saver = CreateWindowExW(0, cls.lpszClassName, L"saver", WS_POPUP, 0, 0,
                               640, 360, NULL, NULL, instance, NULL);
  if (!desktop || !saver) {
    printf("windows: %lu\n", GetLastError());
    return 2;
  }

  char error[512];
  Video *video = video_new(desktop, saver, 640, 360, error, sizeof error);
  if (!video) {
    printf("video: %s\n", error);
    return 2;
  }
  void *clock = clock_create(video);
  clock_show(clock, 1);
  video_saver_enabled(video, 1);

  Track tracks[2];
  memset(tracks, 0, sizeof tracks);
  printf("fallback: (%+.3f,%+.3f) from the material's 136 degrees\n",
         kFallback[0], kFallback[1]);

  if (!open_clip(video, argv[1])) return 2;
  run_clip(video, clock, "clip-a", seconds, tracks);
  printf("clip-a done: draws=%llu saver=%d\n", clock_draws(clock),
         video_saver_ready(video));

  if (!open_clip(video, argv[2])) return 2;
  run_clip(video, clock, "clip-b", seconds, tracks);
  printf("clip-b done: draws=%llu saver=%d\n", clock_draws(clock),
         video_saver_ready(video));

  int failures = 0;
  if (clock_draws(clock) == 0) {
    printf("FAIL: the face never drew on the saver chain\n");
    failures++;
  }
  for (int i = 0; i < 2; i++) {
    if (tracks[i].count < 2) {
      printf("FAIL plate %d: the face never reported a light direction\n", i);
      failures++;
      continue;
    }
    printf("plate %d: max %.3f away from the fallback, %.3f of movement "
           "across %d samples\n",
           i, tracks[i].away, spread(&tracks[i]), tracks[i].count);
    if (tracks[i].away < 0.05) {
      printf("FAIL plate %d: light stayed on the material's 136 degrees\n", i);
      failures++;
    }
    if (spread(&tracks[i]) < 0.05) {
      printf("FAIL plate %d: light did not follow the picture\n", i);
      failures++;
    }
  }
  printf(failures ? "RESULT: FAIL\n" : "RESULT: PASS\n");
  return failures ? 1 : 0;
}
