/* Portable glass material engine.
 *
 * The library has no platform headers and no renderer dependency: it works on
 * BGRA memory and reports premultiplied BGRA back. Anything that can allocate
 * memory and run a row loop can use it; the optional GlassAdapter supplies the
 * platform pieces (allocator, parallel row dispatch).
 *
 * Structure follows the two pass families recovered from the macOS binaries:
 *
 *   glass_background_*  face/blur pass: four blur levels with their own
 *                       weights and sample distances, inner and outer
 *                       refraction, edge bleed, shadows, a colour matrix, the
 *                       key/fill highlight pair and chromatic aberration.
 *   glass_foreground_*  lens/rim pass: signed distance to a smooth coverage
 *                       ramp, a refraction profile driven by
 *                       `amount * (1 - sqrt(t * (2 - t)))`, a per-channel
 *                       aberration offset, and the edge ramp
 *                       `mix(edge_opacity_start, edge_opacity_end,
 *                        saturate((d - edge_start) / (edge_end - edge_start)))`
 *                       applied as `1 - opacity`.
 *
 * Both recipes run the same passes; GLASS_RECIPE_TEXT and
 * GLASS_RECIPE_SURFACE differ in how lengths are resolved: text from the
 * measured stroke thickness and cap height, surfaces from their box and their
 * interaction state. Uniform names below use the recovered spellings
 * (face_opacity, inner_refraction_amount, key_fill_highlight_height,
 * ring_shadow_opacity, edge_bleed_amount, ...).
 *
 * Lengths are screen pixels at 1080p and scale with the surface height.
 */
#ifndef APPLE_GLASS_H
#define APPLE_GLASS_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  /* Frosted text: a matte face behind a bevelled, lens-like rim. */
  GLASS_STYLE_FROSTED = 0,
  /* Clear control: a transparent face, a strong lens and a crisp rim. */
  GLASS_STYLE_CLEAR = 1,
  /* TextLegacySpec: a flat, almost opaque face for the reading-first style. */
  GLASS_STYLE_LEGACY = 2,
  /* TextAODSpec: a dim, low-contrast face for an always-on display. */
  GLASS_STYLE_AOD = 3
};

enum {
  /* Digits and labels: refraction and highlights follow the stroke. */
  GLASS_RECIPE_TEXT = 0,
  /* Buttons, pills and panels: they follow the box and its state. */
  GLASS_RECIPE_SURFACE = 1
};

/* Interaction states. IDLE/ROLLOVER/PRESSED are the states the player already
 * used; the rest exist so a control does not have to fake them by editing
 * material fields. Their material deltas are AUTHORED: only the state names
 * and the spring timing come from the interface vocabulary, not from a
 * recovered recipe. */
enum {
  GLASS_STATE_IDLE = 0,
  GLASS_STATE_ROLLOVER = 1,
  /* Kept for callers written before the rollover name. */
  GLASS_STATE_HOVER = GLASS_STATE_ROLLOVER,
  GLASS_STATE_PRESSED = 2,
  GLASS_STATE_DEEPLY_PRESSED = 3,
  GLASS_STATE_DISABLED = 4,
  GLASS_STATE_FOCUS = 5,
  /* `materialize` is the appearance transition: the caller owns the geometry
   * and the opacity ramp, the material only brightens its key light. */
  GLASS_STATE_MATERIALIZE = 6,
  /* `matchedGeometry` moves the box between two layouts; the material is the
   * idle one because the movement is geometric, not optical. */
  GLASS_STATE_MATCHED_GEOMETRY = 7
};

/* One material configuration. Every field changes the rendered pixels; the
 * names follow the recovered uniforms so a value can be traced back to the
 * binary it came from. */
typedef struct {
  int enabled;
  int recipe;                /* GLASS_RECIPE_TEXT or GLASS_RECIPE_SURFACE */
  int resolved;              /* set by for_text/for_surface, not authored */

  /* Face colour and grade. `tint` is 0xRRGGBB. */
  float face_opacity;        /* body alpha of the face */
  float fill_opacity;        /* extra flat fill on top of the graded face */
  unsigned tint;
  float tint_opacity;
  float saturation;          /* 1 = untouched */
  float contrast;            /* 1 = untouched */
  float brightness;          /* additive, -1..1 */
  float white;               /* mix toward white, 0..1 */
  float holding_tone;        /* darkens the face, 0..1 (holding_tone_opacity) */
  /* Affine RGB transforms: rows multiply (r,g,b,1). Identity by default.
   * They are independently adjustable for the face and edge bleed. */
  float face_cm[3][4];
  float bleed_cm[3][4];

  /* Blur: one radius and four levels, each with an opacity and a sample
   * distance (blur_alpha0..3 / blur_dist0..3). */
  float blur_radius;         /* screen pixels */
  float blur_alpha[4];
  float blur_dist[4];

  /* Refraction. Inside the shape the inner profile is used, outside the outer
   * one. Amounts are percentages of the resolved bevel width for both text and
   * surfaces; heights are screen pixels at 1080p. */
  float inner_refraction_amount; /* percent of bevel */
  float inner_refraction_height;
  /* Whole-body lens shift: fraction of stroke thickness for text, or fraction
   * of surface height for controls. */
  float body_refraction;
  float outer_refraction_amount; /* percent of bevel */
  float outer_refraction_height;
  float refraction_offset;   /* fraction of stroke (text) or bevel (surface) */
  float refraction_threshold0;
  float refraction_threshold1;

  /* Chromatic aberration, its own profile and direction. */
  float aberration_amount;
  float aberration_height;
  float aberration_offset;
  float aberration_angle;    /* degrees */

  /* Edge ramp: negative values are fractions of stroke thickness for text or
   * surface height for controls. The resolved distance is negative inside. */
  float edge_start;
  float edge_end;
  float edge_opacity_start;
  float edge_opacity_end;
  float edge_ratio;          /* rim band as a fraction of the stroke width */
  float edge_clarity;        /* how much sharp backdrop the lens shows, 0..1 */
  float edge_light;          /* white rim light, 0..1 */
  float edge_bleed;          /* colour pulled from just outside the rim */
  float edge_bleed_height;   /* px */

  /* Key and fill highlights. Angles in degrees, 0 = light from above. */
  float key_angle;
  float key_highlight;
  float key_height;          /* px band */
  float key_spread;          /* 0..1, how far the band wraps around the rim */
  float key_curve_amount;    /* key/fill SDF highlight response */
  float key_offset;          /* SDF highlight distance offset, px */
  float fill_angle;
  float fill_highlight;
  float fill_height;

  /* Shadows. */
  float shadow_opacity;      /* outer shadow under the shape */
  float shadow_height;       /* px falloff */
  float shadow_offset_x;
  float shadow_offset_y;
  float ring_shadow;         /* ring_shadow_opacity */
  float ring_shadow_width;   /* px */
  float ring_shadow_height;  /* px */
  float ring_shadow_offset_x;
  float ring_shadow_offset_y;
  float dark_specular;       /* dark rim on the shadow side, 0..1 */

  /* Size dependence: 1 follows the metric linearly, <1 damps it, >1
   * exaggerates it; 0 keeps the parameters fixed. */
  float height_curve;
  float size_gain;

  /* Animation. `time` is seconds; `shimmer` is the amplitude of the moving
   * key highlight (0 disables it). */
  float time;
  float shimmer;
} GlassMaterial;

/* One blur level set produced from the frame behind the glass. */
typedef struct {
  const struct GlassAdapter *owner;
  unsigned char *pixels[4];  /* BGRA, opaque */
  int width, height;
  int radius;
  unsigned version;
  int ready;
} GlassFrost;

/* The frame behind the glass, mapped onto the surface. `sharp` is optional;
 * the lens prefers it and falls back to the finest frost level. */
typedef struct {
  const unsigned char *pixels;  /* BGRA, frosted (kept for simple callers) */
  const unsigned char *sharp;   /* BGRA, unfrosted */
  const GlassFrost *frost;      /* optional four-level frost */
  int width, height;
  int surface_width, surface_height;
  float veil;                   /* how much of the backdrop reaches the glass */
  float lift;
} GlassBackdrop;

typedef struct {
  const struct GlassAdapter *owner;
  unsigned char *pixels;  /* premultiplied BGRA */
  int width, height;
} GlassImage;

/* Platform pieces. All fields are optional; a missing allocator falls back to
 * malloc/free and a missing row dispatcher to a serial loop. */
typedef struct GlassAdapter {
  void *context;
  void *(*allocate)(void *context, size_t bytes);
  void (*release)(void *context, void *pointer);
  void (*rows)(void *context, int row_count, void (*process)(void *job, int row),
               void *job);
} GlassAdapter;

const GlassAdapter *glass_adapter_cpu(void);
#if defined(_WIN32)
const GlassAdapter *glass_adapter_win32(void);
#endif

/* --- material ---------------------------------------------------------- */

void glass_material_init(GlassMaterial *material, int style);
/* Reads one named parameter. Returns 1 for a known name, 0 otherwise. */
int glass_material_set(GlassMaterial *material, const char *name, const char *value);
/* Writes one parameter as text into `out`; returns 0 for an unknown name. */
int glass_material_get(const GlassMaterial *material, const char *name, char *out,
                       size_t capacity);
float glass_material_scale(float surface_height);
unsigned long long glass_material_hash(const GlassMaterial *material);

/* Applies the text recipe: lengths follow the measured stroke thickness and
 * cap height, so a small label and a 300 px digit both look like the same
 * material. `thickness` and `height` are surface pixels. */
void glass_material_for_text(GlassMaterial *out, const GlassMaterial *in,
                             float thickness, float height);
/* Applies the surface recipe: lengths follow the box, and the interaction
 * state changes the face, the lens and the rim. */
void glass_material_for_surface(GlassMaterial *out, const GlassMaterial *in,
                                float width, float height, int state);

/* --- interaction -------------------------------------------------------- */

/* Timing of one state change. Times are seconds and `bounce` is the SwiftUI
 * 0..1 parameter; the recovered spring (0x1884d5688) rejects bounce <= 0 and
 * bounce >= 1, so those values fall back to a smooth ramp. `delay_factor` is
 * seconds per pixel of travel, bounded by `min_delay` and `max_delay`; it is
 * AUTHORED, not a recovered constant. */
typedef struct {
  float duration;
  float bounce;
  float delay_factor;
  float min_delay;
  float max_delay;
} GlassInteractionTiming;

void glass_interaction_timing_init(GlassInteractionTiming *timing);
/* Delay before a transition that travels `travel_px`, in seconds. */
float glass_interaction_delay(const GlassInteractionTiming *timing,
                              float travel_px);

/* A pending state change. `started` and `now` are seconds on the caller's
 * clock; the delay is measured from `started`. */
typedef struct {
  int from, to;
  int settled;
  double started;
  double begins;
} GlassStateTransition;

/* Starts a transition at `now` (seconds), delayed by travel_px. A change to the
 * same state settles immediately. */
void glass_state_transition_begin(GlassStateTransition *transition, int from,
                                  int to, double now, float travel_px,
                                  const GlassInteractionTiming *timing);
/* 0 before the delay, the spring value between from and to afterwards, 1 once
 * settled. Never overshoots past 1: the visual blend is clamped. */
float glass_state_transition_progress(GlassStateTransition *transition,
                                      double now,
                                      const GlassInteractionTiming *timing);

/* Blends the two resolved surface materials with `progress`. */
void glass_material_blend(GlassMaterial *out, const GlassMaterial *from,
                          const GlassMaterial *to, float progress);
/* Convenience: resolves both ends from the same authored material and blends
 * them. This is the function a control calls each frame. */
void glass_material_for_transition(GlassMaterial *out, const GlassMaterial *in,
                                   float width, float height,
                                   GlassStateTransition *transition,
                                   double now,
                                   const GlassInteractionTiming *timing);

/* --- frost ------------------------------------------------------------- */

int glass_frost_prepare(GlassFrost *frost, const GlassAdapter *adapter,
                        const unsigned char *bgra, int width, int height,
                        int surface_width, float radius_screen, unsigned version);
void glass_frost_free(GlassFrost *frost);

/* --- shape ------------------------------------------------------------- */

/* A coverage mask plus its signed distance field and measured metrics, kept
 * once per glyph or control instead of being rebuilt for every frame. */
typedef struct GlassShape GlassShape;

GlassShape *glass_shape_create(const GlassAdapter *adapter,
                               const unsigned char *coverage, int width,
                               int height, float mask_scale);
void glass_shape_free(GlassShape *shape);
/* Measured stroke thickness and cap height, in surface pixels. */
void glass_shape_metrics(const GlassShape *shape, float *thickness, float *height);

/* The two buffers `glass_render_shape` consumes, for a caller that shades the
 * same shape itself (the GPU path uploads them as a texture). `coverage` is
 * width * height bytes, `distance` is width * height floats whose sign says
 * inside and whose magnitude is surface pixels. Borrowed, not copied; they
 * live as long as the shape does. */
const unsigned char *glass_shape_coverage(const GlassShape *shape);
const float *glass_shape_distance(const GlassShape *shape);
int glass_shape_extent(const GlassShape *shape, int *width, int *height);

/* --- direct rendering -------------------------------------------------- */

int glass_render_shape(const GlassMaterial *material, const GlassBackdrop *backdrop,
                       const GlassAdapter *adapter, const GlassShape *shape,
                       float origin_x, float origin_y, float opacity,
                       GlassImage *image);

int glass_render_round_rect(const GlassMaterial *material,
                            const GlassBackdrop *backdrop,
                            const GlassAdapter *adapter, float x, float y,
                            float width, float height, float radius, float opacity,
                            GlassImage *image);

void glass_image_free(GlassImage *image);

/* --- cached renderer --------------------------------------------------- */

/* A renderer keeps the backdrop and the most recent results, so a repaint of
 * an unchanged shape costs a lookup. Returned images belong to the renderer
 * and stay valid until the next call. */
typedef struct GlassRenderer GlassRenderer;

GlassRenderer *glass_renderer_create(const GlassAdapter *adapter);
void glass_renderer_destroy(GlassRenderer *renderer);
void glass_renderer_set_backdrop(GlassRenderer *renderer,
                                 const GlassBackdrop *backdrop, unsigned version);
const GlassImage *glass_renderer_shape(GlassRenderer *renderer,
                                       const GlassMaterial *material,
                                       const GlassShape *shape, float origin_x,
                                       float origin_y, unsigned long long shape_key);
const GlassImage *glass_renderer_round_rect(GlassRenderer *renderer,
                                            const GlassMaterial *material, float x,
                                            float y, float width, float height,
                                            float radius, float opacity,
                                            unsigned long long shape_key);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_GLASS_H */
