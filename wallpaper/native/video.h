/* One decoded stream per display, presented to two surfaces.
 *
 * Playback goes through a d3d11compositor with two slots, so a cross-dissolve
 * is a GPU blend of two decoded pictures. The composited frame is copied into
 * a swap chain for the wallpaper window and into a DirectComposition swap chain
 * for the saver window: same picture, same instant, one decoder. No layered
 * windows and no per-window video sink are involved.
 */
#ifndef VIDEO_H
#define VIDEO_H

#include <windows.h>
#include <d3d11.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Video Video;

#define VIDEO_SLOTS 2

/* One decoded stream for two surfaces. `desktop` is the wallpaper window that
 * lives in the wallpaper layer; `saver` is the fullscreen window that is shown
 * without activation. Both receive the same decoded frame, so the saver can be
 * shown with the picture that is already on screen. Width and height are the
 * monitor size; both swap chains use it. */
Video *video_new(HWND desktop, HWND saver, int width, int height, char *error,
                 int error_cap);
void video_free(Video *v);
/* Records that the saver window is on screen. The frame feed does not depend on
 * it: the saver surface is kept current while hidden. */
void video_saver_enabled(Video *v, int enabled);
/* Detaches (1) or restores (0) the host's own composition visual on the saver
 * window. A media child draws into that window; a DirectComposition visual is
 * composed above the window's own content, so it has to be out of the way
 * while the child owns the screen. */
void video_saver_suspend(Video *v, int suspend);
/* True once the saver surface has presented a frame, so showing its window
 * cannot reveal an empty surface. */
int video_saver_ready(const Video *v);
/* Frames presented to the desktop surface since the pipeline started. */
int video_presented(const Video *v);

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

/* Gives the wallpaper window back to the caller: a swap chain bound to that
 * window owns its client area, so a still painted with GDI would be hidden
 * behind it. The saver surface is untouched. */
void video_drop_desktop(Video *v);

/* Presents one picture that did not come from a decoder (a still pack's
 * composed wallpaper) on the saver surface, so the saver overlay draws on it
 * like it does on a decoded frame. The wallpaper window is left alone: its
 * still is painted by the caller. `bgra` is `width * height` bytes, top row
 * first. Returns 1 when the saver surface was presented. */
int video_present_still(Video *v, const unsigned char *bgra, int width,
                        int height);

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

/* Called with the saver's back buffer after the decoded frame has been copied
 * into it and before that buffer is presented, so whatever it draws lands on
 * the very picture the saver shows. `width`/`height` are the surface size and
 * `time` is seconds from QueryPerformanceCounter, monotonic. It runs on the
 * streaming thread, with the D3D11 device locked, on every presented frame.
 * Returning 0 means nothing was drawn. */
typedef int (*VideoSaverOverlay)(void *user, ID3D11Texture2D *target, int width,
                                 int height, double time);
/* Sets (or with a NULL callback removes) the saver overlay. Register it before
 * playback starts: the streaming thread reads it without a lock. */
void video_set_saver_overlay(Video *v, VideoSaverOverlay draw, void *user);

/* Called once, on the streaming thread, at the moment the output gets its
 * Direct3D11 device -- before the first picture of it is presented. Whatever
 * has to be built on that device (the clock face's shaders) belongs here, so
 * that no presented frame waits for it. `width`/`height` are the surface size.
 * The pointers are borrowed; the callback must not release them. */
typedef void (*VideoSaverWarm)(void *user, ID3D11Device *device,
                               ID3D11DeviceContext *context, int width,
                               int height);
void video_set_saver_warm(Video *v, VideoSaverWarm warm, void *user);

/* The Direct3D11 device and immediate context the pictures are presented with,
 * borrowed: the caller must not release them and must not keep them past a
 * reopened pipeline. Returns 0 while the output has no device yet. */
int video_d3d11_device(Video *v, ID3D11Device **device,
                       ID3D11DeviceContext **context);

/* Last GStreamer error, empty when none. */
const char *video_error(Video *v);
/* Restart the active file from 0 after EOS (live wallpaper loop). */
void video_set_loop(Video *v, int loop);

#ifdef __cplusplus
}
#endif

#endif
