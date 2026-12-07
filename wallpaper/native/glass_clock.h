/* The clock face: two glass plates and the time on top of them.
 *
 * This is the piece of the application that uses Liquid Glass V2 for the
 * clock, so the wallpaper host, the saver and the test preview all draw the
 * same face instead of each having its own. It owns its D3D11 objects but not
 * the device: the caller passes the one it renders with, and the frame the
 * glass refracts is whatever is already in `target`.
 *
 * The layout is the one the preview established at 960x540, expressed as
 * fractions of the surface height so the same face is drawn on a 1080p lock
 * screen: the time at 43.7% of the height, the date at 73.7%, the plates sized
 * from the measured text and the material's roundness, and the text in
 * Segoe UI, white, on top of the glass.
 */
#ifndef APPLE_GLASS_CLOCK_H
#define APPLE_GLASS_CLOCK_H

#include <d3d11.h>

#include "glass_v2.h"

typedef struct GlassClock GlassClock;

GlassClock *glass_clock_create(ID3D11Device *device, ID3D11DeviceContext *context);
void glass_clock_destroy(GlassClock *clock);
int glass_clock_ready(const GlassClock *clock);
const char *glass_clock_error(const GlassClock *clock);

/* Draws the face over the contents of `target`. `with_text` 0 draws only the
 * plates (used when a frame has to be compared with the reference renderer).
 * The time comes from the system clock and is re-rasterized when the minute
 * changes. Returns the number of plates drawn. */
int glass_clock_draw(GlassClock *clock, ID3D11Texture2D *target, int width,
                     int height, const GlassV2Material *material, double time,
                     int with_text);

/* The state the material cannot express per frame. */
void glass_clock_set_dpr(GlassClock *clock, float dpr);
void glass_clock_set_probe(GlassClock *clock, const unsigned char *bgra,
                           int width, int height);
/* The key light direction a plate was drawn with on the last frame. */
int glass_clock_light(const GlassClock *clock, int index, float out[2]);

#endif /* APPLE_GLASS_CLOCK_H */
