/* The clock face of the rust-glass engine, composited into the saver's frame.
 *
 * The host hands over the frame it is about to present; the digits and the
 * date are drawn into the two bands of it and copied back. No window, no swap
 * chain, no copy of the whole frame: see `src/clock_engine.rs` for the face.
 */
#ifndef APPLE_CLOCK_ENGINE_H
#define APPLE_CLOCK_ENGINE_H

#include <d3d11.h>

/* Draws the face over `target`, a `width` by `height` frame. Returns 1 when
 * the engine handled the frame, 0 when it cannot run at all, in which case the
 * caller keeps its own face. Never waits for the GPU: a band whose readback is
 * still in flight is presented from the last composite. */
int clock_engine_draw(ID3D11Texture2D *target, int width, int height,
                      double time);

/* Builds the face's device and shaders before the saver opens, so the first
 * frame it presents already carries the clock. Returns without a frame. */
void clock_engine_warm(int width, int height);

/* 1 when the engine could not be created, so the caller falls back to its own
 * face. A face that is merely warming up is not a failure. */
int clock_engine_failed(void);

/* Releases the engine, its textures and its buffers. */
void clock_engine_destroy(void);

#endif /* APPLE_CLOCK_ENGINE_H */
