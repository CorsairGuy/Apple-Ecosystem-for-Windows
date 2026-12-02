/* One video surface per display, decoded by GStreamer into Direct3D11.
 *
 * Playback goes through a d3d11compositor with two slots, so a cross-dissolve
 * is a GPU blend of two decoded pictures inside one swap chain. No layered
 * windows are involved: there is no second HWND to map, no alpha applied by
 * DWM to a swap chain, and therefore no frame that can appear at full opacity
 * before the dissolve starts.
 */
#ifndef VIDEO_H
#define VIDEO_H

#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Video Video;

#define VIDEO_SLOTS 2

Video *video_new(HWND window, char *error, int error_cap);
void video_free(Video *v);

/* Starts slot (0 or 1) with this file. The previous file in that slot is
 * released. Slot alpha starts at 0; the caller raises it. `align` shifts the
 * new pad to the pipeline's current running time; it is required when the
 * slot joins an already playing compositor, and must be 0 when the whole
 * pipeline (re)starts. */
int video_open(Video *v, int slot, const char *path, int align,
                  char *error, int error_cap);
void video_close(Video *v, int slot);
/* Mix weight of a slot: 0 invisible, 1 fully covers the other slot. */
void video_set_alpha(Video *v, int slot, double alpha);

int video_play(Video *v);
int video_pause(Video *v);
/* Rate 0 pauses. Rates other than 1 are applied with an instant rate seek,
 * which is how the saver decelerates instead of stepping frames. */
int video_set_rate(Video *v, double rate);
/* Presents `frames` decoded frames on a paused pipeline: the saver's slow
 * motion and its stop on the last painted frame are built from this. */
int video_step(Video *v, int frames);
int video_seek_ms(Video *v, double ms);

/* The slot the wallpaper is playing. */
double video_frame_ms(const Video *v);
double video_duration_ms(const Video *v);
/* Per-slot values: used to wait for the incoming picture and to animate it. */
double video_slot_frame_ms(const Video *v, int slot);
double video_slot_duration_ms(const Video *v, int slot);
void video_set_active(Video *v, int slot);
int video_active(const Video *v);

/* Pump the bus; returns 1 when the active slot reached EOS since the last
 * call. Other slots only set their own flag, read with take_eos. */
int video_pump(Video *v);
int video_take_eos(Video *v, int slot);
/* Forget pending EOS flags, e.g. from the slot that just faded out. */
void video_clear_eos(Video *v);

/* Redraw the last presented frame. A Direct3D swap chain is not repainted by
 * Windows when the window is restacked or uncovered, so the saver asks for an
 * expose instead of leaving a stale or torn picture on screen. */
void video_redraw(Video *v);

/* Declared frame rate of a decoded stream (0 when unknown yet) and how many
 * pictures the slot has produced. The saver steps whole frames, so its cadence
 * has to follow the clip's own rate. */
double video_slot_fps(const Video *v, int slot);
unsigned long long video_slot_presented(const Video *v, int slot);

/* One diagnostic line: what the pipeline clock, the queue probe and the
 * element state report right now. */
void video_stats(const Video *v, char *out, int cap);

/* Last GStreamer error, empty when none. */
const char *video_error(Video *v);
/* Restart the active file from 0 after EOS (live wallpaper loop). */
void video_set_loop(Video *v, int loop);

#ifdef __cplusplus
}
#endif

#endif
