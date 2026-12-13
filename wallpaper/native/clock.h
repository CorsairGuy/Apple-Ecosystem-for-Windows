/* The saver clock face, drawn by the video output into the saver's frame.
 *
 * clock.c owns the face: two glass plates from the V2 engine and the time and
 * date on top of them, from glass_clock.c. It has no window: it registers
 * itself with the decoder, so the face lands on the same frame the saver shows
 * and its glass refracts that frame.
 */
#ifndef APPLE_CLOCK_H
#define APPLE_CLOCK_H

#include <d3d11.h>

/* `video` is the decoder output the face draws on (see video.h); it may be
 * NULL until one exists, and clock_attach fills it in later. */
void *clock_create(void *video);
/* Points the face at another decoder, e.g. one that had to be reopened. */
void clock_attach(void *clock, void *video);
/* The face is drawn only while the clock is shown, so hiding the saver stops
 * the work as well as the picture. The saver surface has to be on screen as
 * well (video_saver_enabled), and the wallpaper surface never receives the
 * face: the clock exists on the saver only. */
void clock_show(void *clock, int show);

/* Draws the face over whatever is already in `target`: the wallpaper frame the
 * saver is about to present, at monitor size. `time` is monotonic seconds. This
 * is what the video overlay calls, and what the preview calls to save a frame
 * of the product's clock. Returns the plates drawn. */
int clock_render(void *clock, ID3D11Texture2D *target, int width, int height,
                 double time);

/* Hands the face the picture it is about to be drawn on, in system memory.
 * A still pack paints only a few frames, too few for the engine's own readback
 * from the GPU to settle, so the caller that already has the composed picture
 * supplies it. The pixels must stay valid until that frame has been presented;
 * applying them is the effect of the call, not a copy. */
void clock_set_probe(void *clock, const unsigned char *bgra, int width,
                     int height);

/* The key light direction one of the face's plates was drawn with on the last
 * frame (a unit vector), i.e. what the frame's own light probe resolved to.
 * Returns 0 before the first frame or for an index the face does not have. */
int clock_light(void *clock, int index, float out[2]);

const char *clock_error(void *clock);
/* Faces drawn since the clock was created: the count only grows while the
 * clock is shown and the saver is presenting frames. */
unsigned long long clock_draws(void *clock);
/* Clears the decoder reference after the decoder has stopped and been freed. */
void clock_video_gone(void *clock);
void clock_destroy(void *clock);

#endif /* APPLE_CLOCK_H */
