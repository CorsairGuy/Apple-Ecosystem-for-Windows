/* The clock face: the time as Liquid Glass glyphs, the date as plain text.
 *
 * This is the piece of the application that uses Liquid Glass V2 for the
 * clock, so the wallpaper host, the saver and the test preview all draw the
 * same face instead of each having its own. It owns its D3D11 objects but not
 * the device: the caller passes the one it renders with, and the frame the
 * glass refracts is whatever is already in `target`.
 *
 * The digits themselves are the glass, the way the reference's clock/digits.js
 * draws them: the time is rasterized with the Clock Digits face, the
 * hand-drawn outlines baked into a TTF, turned into a signed distance field on
 * the CPU and shaded with the reference clock's own material. The digits are
 * monospaced by hand, so the width never depends on which numbers are showing.
 * There are no plates behind the text. A changed character rolls out and its
 * replacement rolls in over 420 ms.
 *
 * The face is the digits alone: no date line. They are centred in the middle
 * of the surface and set at 17.5% of its height, 30% smaller than the first
 * full-screen layout.
 */
#ifndef APPLE_GLASS_CLOCK_H
#define APPLE_GLASS_CLOCK_H

#include <d3d11.h>

#include "glass_v2.h"

typedef struct GlassClock GlassClock;

/* `MATERIAL` from the reference's clock/digits.js: the material tuned for
 * letter strokes rather than for cards. */
void glass_clock_material(GlassV2Material *material);

GlassClock *glass_clock_create(ID3D11Device *device, ID3D11DeviceContext *context);
void glass_clock_destroy(GlassClock *clock);
int glass_clock_ready(const GlassClock *clock);
const char *glass_clock_error(const GlassClock *clock);

/* Draws the face over the contents of `target`. The time comes from the system
 * clock; it is re-rasterized when the minute changes, and the characters that
 * differ roll. There is no date line, so `with_text` is no longer used.
 * Returns the glass shapes drawn. */
int glass_clock_draw(GlassClock *clock, ID3D11Texture2D *target, int width,
                     int height, const GlassV2Material *material, double time,
                     int with_text);

/* The saver is opening again. The face keeps the minute it drew on the last
 * visit, in this process and on screen; this forgets it so the first frame of
 * the new visit shows the current time at once, with no roll from the old one.
 * Digits that change after that frame roll as usual. */
void glass_clock_reset(GlassClock *clock);

/* The minute on the face, and what the last frame rolled: for the tests, which
 * check that a new visit rolls nothing and a later minute still does. */
const wchar_t *glass_clock_time_string(const GlassClock *clock);
int glass_clock_rolling(const GlassClock *clock);
int glass_clock_roll_cells(const GlassClock *clock);
/* Puts a minute on the face as if a previous visit had left it there. */
void glass_clock_set_shown_time(GlassClock *clock, const wchar_t *text);

/* The state the material cannot express per frame. */
void glass_clock_set_dpr(GlassClock *clock, float dpr);
void glass_clock_set_probe(GlassClock *clock, const unsigned char *bgra,
                           int width, int height);
/* The key light direction the glyphs were drawn with on the last frame. */
int glass_clock_light(const GlassClock *clock, int index, float out[2]);

#endif /* APPLE_GLASS_CLOCK_H */
