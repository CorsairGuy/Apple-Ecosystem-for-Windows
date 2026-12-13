/* Liquid Glass V2 on D3D11.
 *
 * The pixel shader in glass_v2.c is a direct port of the reference WebGL2
 * fragment shader `FS_GLASS_V2` (apple-liquid-glass-webgl 2.6.0) and the
 * material below is its `DEFAULT_MATERIAL_V2`: same names, same units, same
 * defaults, same equations, in the same order. Nothing in the optical model is
 * tuned here; a change is a change to the reference.
 *
 * The one adaptation is the backdrop texture. The reference keeps its backdrop
 * pyramid in SRGB8_ALPHA8 with linear radiance stored, so its sampler converts
 * every fetch back to display values. Our copy already holds the display
 * values the compositor wrote, so the conversion is dropped; the rest of the
 * sampling path (clamp, mip level, the five-tap pre-blur) is unchanged.
 *
 * Shapes are the reference's silhouettes: a rounded box, a capsule, a circle
 * and the clock's glyphs, a signed distance field built from the text (the
 * reference's own `digits.js` adds that fourth kind to the same shader). Up to
 * GLASS_V2_MAX_SHAPES are drawn in one pass, in list order; the last shape
 * covering a pixel is the one that shades it, exactly like the reference loop.
 *
 * Coordinates are CSS pixels with y down from the window's top-left corner.
 */
#ifndef APPLE_GLASS_V2_H
#define APPLE_GLASS_V2_H

#include <d3d11.h>

#define GLASS_V2_MAX_SHAPES 16

/* `DEFAULT_MATERIAL_V2`, field for field. */
typedef struct GlassV2Material {
  float refraction;    /* 84 */
  float edgeReach;     /* 0.14, fraction of the component's short side */
  float edgeWidth;     /* 0.21 */
  float dispersion;    /* 2.0, pixels */
  float frost;         /* 0, ratio of the short side */
  float backdropBlur;  /* 0, absolute CSS pixels */
  float body;          /* 0.72 */
  float absorption;    /* 0.58 */
  float tint;          /* 0, 0..1.5 */
  float rim;           /* 0.24 */
  float reflection;    /* 0.31 */
  float highlight;     /* 0.34 */
  float lightAngle;    /* 136, degrees */
  float echo;          /* 0.28 */
  float hairline;      /* 0.92 */
  float hairWidth;     /* 0.52 */
  float roundness;     /* 0.47, corner radius / short side */
} GlassV2Material;

enum {
  GLASS_V2_RECT = 0,  /* rounded box (`rect`, `folder`) */
  GLASS_V2_PILL = 1,  /* capsule */
  GLASS_V2_CIRCLE = 2,
  /* Text, shaded as glass: the silhouette is the distance field set with
   * glass_v2_set_glyph. The box is that field's rect; the reference scales the
   * optics against the stroke, not the box, so the kind reads its short half as
   * max(10, height * 0.11) rather than half the height. */
  GLASS_V2_GLYPH = 4
};

/* One surface. A negative optional field means "take the material value"; an
 * opacity of 1, a pressure of 0 and pressure axes of 1 are the reference
 * defaults, which glass_v2_shape_init writes. */
typedef struct GlassV2Shape {
  float x, y, w, h;      /* CSS pixels, y down */
  int kind;              /* GLASS_V2_RECT / PILL / CIRCLE */
  float radius;          /* < 0: roundness * half the short side */
  float tint;            /* < 0: material tint */
  float tintLight;       /* 1 light (the element default), 0 dark, < 0: sampled
                          * around the centre (the reference's `auto` tone) */
  float frost;           /* < 0: material frost */
  float opacity;         /* 1 */
  float pressure;        /* 0, 0..1 */
  float pressureAxes[2]; /* 1, 1 */
  int hasLight;          /* 1: use lightDir instead of the light model */
  float lightDir[2];     /* unit vector, both axes required */
} GlassV2Shape;

void glass_v2_material_default(GlassV2Material *material);
/* Sets one parameter by its reference name. Returns 1, or 0 for a name that
 * the reference material does not have. */
int glass_v2_material_set(GlassV2Material *material, const char *name,
                          float value);
int glass_v2_material_get(const GlassV2Material *material, const char *name,
                          float *value);
/* Writes the fields a caller usually leaves alone. */
void glass_v2_shape_init(GlassV2Shape *shape, float x, float y, float w,
                         float h);

typedef struct GlassV2 GlassV2;

GlassV2 *glass_v2_create(ID3D11Device *device, ID3D11DeviceContext *context);
void glass_v2_destroy(GlassV2 *glass);
int glass_v2_ready(const GlassV2 *glass);
const char *glass_v2_error(const GlassV2 *glass);

/* Device pixels per CSS pixel. The reference scales the refraction and the
 * absolute pre-blur by it, and uses it in the caustic blur. Default 1. */
void glass_v2_set_dpr(GlassV2 *glass, float dpr);

/* The 64x64 luminance probe the reference samples to choose the key light
 * direction and the tint tone.
 *
 * The engine keeps it current by itself: every 84 ms, the reference's cadence,
 * it reads one small mip level of the backdrop pyramid it has just built back
 * through a staging texture, so the probe is always the frame being drawn.
 * This call is only for a caller that already holds the backdrop in system
 * memory; `bgra` is `width * height` BGRA bytes, top row first, or NULL to
 * fall back to the material's light angle. */
void glass_v2_set_probe(GlassV2 *glass, const unsigned char *bgra, int width,
                        int height);

/* The distance field a GLASS_V2_GLYPH shape shades, and the roll it plays when
 * the text changes.
 *
 * `field` holds the reference's two distances per texel, in device pixels, top
 * row first: red is the current text, green the text it replaced. `x`, `y`,
 * `w`, `h` are the field's box in CSS pixels, y down; the shape that uses the
 * kind carries the same box. While `progress` is below 1 every cell in `cells`
 * (`x0`, `x1`, `y0`, `y1` in CSS pixels, one per changed character) rolls
 * inside its own band: the old text leaves upward and the new text rises from
 * below, and nothing shows outside the band, the way a mechanical counter rolls
 * behind its window. Outside those cells the field is the new text. */
void glass_v2_set_glyph(GlassV2 *glass, ID3D11ShaderResourceView *field,
                        float x, float y, float w, float h, float progress,
                        const float cells[][4], int cell_count);

/* Draws the shapes over whatever is already in `target`. `time` drives the
 * reference's 280 ms light-direction easing. Returns the shapes drawn. */
int glass_v2_draw(GlassV2 *glass, ID3D11Texture2D *target, int width,
                  int height, const GlassV2Material *material,
                  const GlassV2Shape *shapes, int count, double time);

/* The key light direction a shape was drawn with on the last frame (a unit
 * vector in the reference's fragment space), after its 280 ms easing. Returns
 * 0 when that shape has not been drawn yet. */
int glass_v2_light(const GlassV2 *glass, int index, float out[2]);

unsigned long long glass_v2_draws(const GlassV2 *glass);
unsigned long long glass_v2_copies(const GlassV2 *glass);
unsigned long long glass_v2_mip_chains(const GlassV2 *glass);
unsigned long long glass_v2_last_micros(const GlassV2 *glass);
unsigned long long glass_v2_gpu_micros(const GlassV2 *glass);
unsigned long long glass_v2_collect(GlassV2 *glass);

#endif /* APPLE_GLASS_V2_H */
