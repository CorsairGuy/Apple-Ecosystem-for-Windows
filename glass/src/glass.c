/* Portable glass core. No platform headers: allocation and row dispatch come
 * from the adapter, everything else is plain C on BGRA memory.
 *
 * The two recipes share one pipeline:
 *
 *   1. face    four blur levels of the backdrop, mixed with their own
 *              weights and sampled at their own distances (blur_alpha[4],
 *              blur_dist[4]); graded by saturation, contrast, brightness,
 *              white, tint and holding tone.
 *   2. lens    the sharp backdrop through the refraction profile recovered
 *              from glass_foreground_sdf: t = saturate((-d - offset) * inv_h),
 *              offset = amount * (1 - sqrt(t * (2 - t))). Inside uses the
 *              inner amount/height, outside the outer pair. Chromatic
 *              aberration repeats the profile per channel.
 *   3. edge    mix(edge_opacity_start, edge_opacity_end,
 *              saturate((d - edge_start) / (edge_end - edge_start))) and the
 *              body weighted by 1 - that value, exactly as the foreground
 *              shader does. The rim light (key/fill highlights, edge light,
 *              dark specularity, ring shadow) lives in that band.
 *   4. output  premultiplied BGRA, colour never above alpha.
 *
 * Lengths are screen pixels at 1080p; the surface height scales them. Text
 * resolves its lengths from the measured stroke thickness, surfaces from their
 * box, which is the difference between the two recipes.
 */
#include "glass.h"

#include <math.h>
#include <stddef.h>

#include "glass_ios_metrics.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GLASS_PI 3.14159265358979f
#define GLASS_FAR 1e5f
#define GLASS_CACHE_SLOTS 32
#define GLASS_BLUR_LEVELS 4

static float glass_clampf(float value, float low, float high) {
  return value < low ? low : (value > high ? high : value);
}

static float glass_saturate(float value) { return glass_clampf(value, 0.0f, 1.0f); }

static float glass_mixf(float a, float b, float t) { return a + (b - a) * t; }

static float glass_maxf(float a, float b) { return a > b ? a : b; }

static void *glass_alloc(const GlassAdapter *adapter, size_t bytes) {
  if (!bytes) bytes = 1;
  if (adapter && adapter->allocate) return adapter->allocate(adapter->context, bytes);
  return malloc(bytes);
}

static void glass_release(const GlassAdapter *adapter, void *pointer) {
  if (!pointer) return;
  if (adapter && adapter->release)
    adapter->release(adapter->context, pointer);
  else
    free(pointer);
}

static void glass_rows(const GlassAdapter *adapter, int rows,
                       void (*process)(void *job, int row), void *job) {
  if (rows <= 0) return;
  if (adapter && adapter->rows)
    adapter->rows(adapter->context, rows, process, job);
  else
    for (int y = 0; y < rows; y++) process(job, y);
}

/* ------------------------------------------------------------ material -- */

static int parse_bool(const char *value, int fallback) {
  if (!value) return fallback;
  if (!strcmp(value, "1") || !strcmp(value, "true") || !strcmp(value, "yes") ||
      !strcmp(value, "on"))
    return 1;
  if (!strcmp(value, "0") || !strcmp(value, "false") || !strcmp(value, "no") ||
      !strcmp(value, "off"))
    return 0;
  return fallback;
}

static float parse_float(const char *value, float fallback) {
  char *end = NULL;
  float parsed;
  if (!value || !*value) return fallback;
  parsed = strtof(value, &end);
  if (end == value) return fallback;
  return parsed;
}

static unsigned parse_color(const char *value, unsigned fallback) {
  char *end = NULL;
  unsigned long parsed;
  if (!value || !*value) return fallback;
  if (*value == '#') value++;
  parsed = strtoul(value, &end, 16);
  if (end == value || parsed > 0xFFFFFFul) return fallback;
  return (unsigned)parsed;
}

void glass_material_init(GlassMaterial *material, int style) {
  if (!material) return;
  memset(material, 0, sizeof *material);
  for (int i = 0; i < 3; i++) {
    material->face_cm[i][i] = 1.0f;
    material->bleed_cm[i][i] = 1.0f;
  }
  material->enabled = 1;
  material->tint = 0xFFFFFF;
  material->contrast = 1.0f;
  material->height_curve = 0.75f;
  material->size_gain = 1.0f;
  /* The curve is recovered from the iOS background shader; this default is
   * locally tuned, not a recovered recipe value. */
  material->key_curve_amount = 1.0f;
  material->recipe = style == GLASS_STYLE_CLEAR ? GLASS_RECIPE_SURFACE
                                                : GLASS_RECIPE_TEXT;
  /* Distances are in surface pixels at 1080p, like every other length. */
  material->blur_alpha[0] = 0.52f;
  material->blur_alpha[1] = 0.26f;
  material->blur_alpha[2] = 0.14f;
  material->blur_alpha[3] = 0.08f;
  material->blur_dist[0] = 0.0f;
  material->blur_dist[1] = 0.7f;
  material->blur_dist[2] = 1.6f;
  material->blur_dist[3] = 2.6f;
  material->body_refraction = 0.0f;

  if (style == GLASS_STYLE_LEGACY) {
    /* TextLegacySpec: a flat reading-first face with almost no lens. It is
     * the most opaque of the four presets; the frosted text sits at 0.90. */
    material->face_opacity = 0.96f;
    material->fill_opacity = 0.06f;
    material->blur_radius = 10.0f;
    material->saturation = 1.02f;
    material->brightness = 0.07f;
    material->white = 0.30f;
    material->tint_opacity = 0.02f;
    material->inner_refraction_amount = 1.5f;
    material->inner_refraction_height = 30.0f;
    material->outer_refraction_amount = 2.0f;
    material->outer_refraction_height = 20.0f;
    material->refraction_offset = -3.0f;
    material->refraction_threshold0 = 0.0f;
    material->refraction_threshold1 = 1.0f;
    material->aberration_amount = 0.1f;
    material->aberration_height = 12.0f;
    material->aberration_offset = -1.0f;
    material->edge_start = -0.14f;
    material->edge_end = -0.06f;
    material->edge_opacity_start = 0.05f;
    material->edge_opacity_end = 0.45f;
    material->edge_ratio = 0.14f;
    material->edge_clarity = 0.10f;
    material->edge_light = 0.22f;
    material->edge_bleed = 0.04f;
    material->edge_bleed_height = 4.0f;
    material->key_highlight = 0.30f;
    material->key_height = 2.0f;
    material->key_spread = 0.30f;
    material->fill_highlight = 0.04f;
    material->fill_height = 12.0f;
    material->fill_angle = 180.0f;
    material->shadow_opacity = 0.10f;
    material->shadow_height = 8.0f;
    material->ring_shadow = 0.10f;
    material->ring_shadow_width = 4.0f;
    material->ring_shadow_height = 8.0f;
    material->dark_specular = 0.20f;
  } else if (style == GLASS_STYLE_AOD) {
    /* TextAODSpec: dim, low contrast, no moving highlight. The face reads
     * dimmer than the regular clock even though its edge stays visible. */
    material->face_opacity = 0.16f;
    material->fill_opacity = 0.02f;
    material->blur_radius = 10.0f;
    material->saturation = 0.95f;
    material->brightness = -0.02f;
    material->white = 0.06f;
    material->tint_opacity = 0.03f;
    material->inner_refraction_amount = 2.0f;
    material->inner_refraction_height = 40.0f;
    material->outer_refraction_amount = 3.0f;
    material->outer_refraction_height = 26.0f;
    material->refraction_offset = -4.0f;
    material->refraction_threshold0 = 0.0f;
    material->refraction_threshold1 = 1.0f;
    material->aberration_amount = 0.15f;
    material->aberration_height = 14.0f;
    material->aberration_offset = -1.5f;
    material->edge_start = -0.20f;
    material->edge_end = -0.09f;
    material->edge_opacity_start = 0.05f;
    material->edge_opacity_end = 0.62f;
    material->edge_ratio = 0.20f;
    material->edge_clarity = 0.15f;
    material->edge_light = 0.30f;
    material->edge_bleed = 0.05f;
    material->edge_bleed_height = 5.0f;
    material->key_highlight = 0.35f;
    material->key_height = 2.0f;
    material->key_spread = 0.35f;
    material->fill_highlight = 0.03f;
    material->fill_height = 14.0f;
    material->fill_angle = 180.0f;
    material->shadow_opacity = 0.14f;
    material->shadow_height = 8.0f;
    material->ring_shadow = 0.16f;
    material->ring_shadow_width = 5.0f;
    material->ring_shadow_height = 9.0f;
    material->dark_specular = 0.45f;
  } else if (style == GLASS_STYLE_CLEAR) {
    /* Clear control: the Liquid Glass profile. A nearly transparent face, a
     * strong thin lens, a crisp top light and a shaded bottom rim. */
    material->face_opacity = 0.42f;
    material->fill_opacity = 0.0f;
    material->blur_radius = 18.0f;
    material->saturation = 1.40f;
    material->brightness = 0.07f;
    material->white = 0.02f;
    material->tint_opacity = 0.02f;
    /* The clear control must bend more than frosted text, measured on the
     * bevel: this percentage is taken from a ~17 px bevel, the text one from
     * a ~2.5 px stroke. */
    material->inner_refraction_amount = 120.0f;
    material->body_refraction = 0.045f;
    material->inner_refraction_height = 60.0f;
    material->outer_refraction_amount = 70.0f;
    material->outer_refraction_height = 22.0f;
    material->refraction_offset = 0.0f;
    material->refraction_threshold0 = 0.0f;
    material->refraction_threshold1 = 1.0f;
    material->aberration_amount = 0.6f;
    material->aberration_height = 16.0f;
    material->aberration_offset = -2.0f;
    /* The bevel of a pill: about an eighth of a 96 px control. A 5 px band
     * read as a drawn outline with no bend (see the reference clip, where the
     * edge bends the scene over a good part of the control's thickness). */
    material->edge_start = -0.18f;
    material->edge_end = -0.02f;
    material->edge_opacity_start = 0.04f;
    material->edge_opacity_end = 0.92f;
    material->edge_ratio = 0.30f;
    material->edge_clarity = 0.97f;
    /* A control usually sits on a dimmed picture (the player screen leaves
     * about 15 % of it), so the lens alone does not read: the bevel has to be
     * carried by its shading. A narrow, bright key arc and a narrow dark arc
     * opposite, with a weak broad wash between them, read as an edge on a flat
     * backdrop; a wide soft glow there just looks smeared. */
    material->edge_light = 0.55f;
    material->edge_bleed = 0.12f;
    material->edge_bleed_height = 7.0f;
    material->key_angle = 20.0f;
    material->key_highlight = 0.55f;
    material->key_height = 3.0f;
    material->key_spread = 0.30f;
    material->fill_angle = 200.0f;
    material->fill_highlight = 0.05f;
    material->fill_height = 18.0f;
    material->shadow_opacity = 0.05f;
    material->shadow_height = 10.0f;
    material->ring_shadow = 0.20f;
    material->ring_shadow_width = 6.0f;
    material->ring_shadow_height = 12.0f;
    material->dark_specular = 0.55f;
  } else {
    /* Transparent clock glass: preserve the scene through the digits, with a
     * small lens shift and a narrow, readable bevel. The clock reference has
     * visible picture detail through most of each stroke; large displacements
     * and a broad frost turn it into a faceted crystal instead.
     *
     * The intended face is translucent: scene detail remains legible through
     * the stroke, with only a small softening and a faint lift. The rim carries
     * the optical cue; there is no opaque outline or drop shadow.
     *
     * The clip shows what the still picture cannot: the boundary carries a
     * bevel. Over that band the picture is seen sharp and displaced, with a
     * per-channel fringe, so a stroke bends the scene like a lens; the middle
     * of the stroke stays matte. `edge_start` is the bevel width as a fraction
     * of the measured stroke thickness, and `inner_refraction_height` is the
     * distance over which the bend decays, so both follow a 40 px label and a
     * 300 px digit. `edge_clarity` is applied with the same rim falloff in the
     * shader, which is why the sharp image stays inside the bevel and never
     * floods the face.
     *
     * The profile arithmetic and material controls are documented in glass.h;
     * the preset values below are implementation tuning and are not constants
     * extracted from an Apple binary. */
    /* The face samples the scene itself. A high composite opacity preserves
     * the optical displacement; transparency is provided by that sample. */
    material->face_opacity = 0.90f;
    material->fill_opacity = 0.0f;
    material->blur_radius = 1.5f;
    material->saturation = 1.0f;
    material->brightness = 0.025f;
    material->white = 0.025f;
    material->tint = 0xF1F6FC;
    material->tint_opacity = 0.04f;
    /* Refraction strengths are percentages of the bevel width, just like the
     * surface recipe. The body amount is a fraction of the stroke thickness;
     * neither parameter grows with the full digit height. */
    material->inner_refraction_amount = 110.0f;
    material->body_refraction = 0.18f;
    material->inner_refraction_height = 24.0f;
    material->outer_refraction_amount = 42.0f;
    material->outer_refraction_height = 18.0f;
    material->refraction_offset = -0.05f;
    material->refraction_threshold0 = 0.0f;
    material->refraction_threshold1 = 1.0f;
    material->aberration_amount = 0.45f;
    material->aberration_height = 18.0f;
    material->aberration_offset = -0.5f;
    /* Narrow bevel: the line carries the glass cue while the center remains
     * transparent and legible, including on narrow strokes. */
    material->edge_start = -0.25f;
    material->edge_end = -0.012f;
    material->edge_opacity_start = 0.02f;
    material->edge_opacity_end = 0.20f;
    material->edge_ratio = 0.25f;
    material->edge_clarity = 0.95f;
    material->edge_light = 0.50f;
    material->edge_bleed = 0.06f;
    material->edge_bleed_height = 4.0f;
    material->key_angle = 0.0f;
    material->key_highlight = 0.65f;
    material->key_height = 5.0f;
    material->key_spread = 0.40f;
    material->fill_angle = 175.0f;
    material->fill_highlight = 0.025f;
    material->fill_height = 16.0f;
    /* The inner shadow of the rim, on the side away from the key light. It is
     * a 1 px band (`line`), so it darkens the outline itself rather than
     * tinting the face; the reference picture has no outer shadow. */
    material->dark_specular = 0.22f;
    material->shadow_opacity = 0.0f;
    material->shadow_height = 7.0f;
    material->ring_shadow = 0.0f;
    material->ring_shadow_width = 5.0f;
    material->ring_shadow_height = 9.0f;
  }
}

typedef struct {
  const char *name;
  float *field;
  float low, high;
} GlassFloatKey;

/* face_cmRC / bleed_cmRC, with row 0..2 and column 0..3. */
static int glass_matrix_index(const char *name, int *which, int *row, int *col) {
  size_t prefix;
  if (!strncmp(name, "face_cm", 7)) { *which = 0; prefix = 7; }
  else if (!strncmp(name, "bleed_cm", 8)) { *which = 1; prefix = 8; }
  else return 0;
  if (strlen(name) != prefix + 2 || name[prefix] < '0' || name[prefix] > '2' ||
      name[prefix + 1] < '0' || name[prefix + 1] > '3') return 0;
  *row = name[prefix] - '0';
  *col = name[prefix + 1] - '0';
  return 1;
}

int glass_material_set(GlassMaterial *material, const char *name, const char *value) {
  if (!material || !name) return 0;
  int which, row, col;
  if (glass_matrix_index(name, &which, &row, &col)) {
    float *field = which ? &material->bleed_cm[row][col] : &material->face_cm[row][col];
    *field = glass_clampf(parse_float(value, *field), -8.0f, 8.0f);
    return 1;
  }
  /* Aliases keep existing configuration files working; the canonical names are
   * the ones in the recovered uniforms. */
  if (!strcmp(name, "enabled")) {
    material->enabled = parse_bool(value, material->enabled);
    return 1;
  }
  if (!strcmp(name, "style")) return 0; /* handled by the caller */
  if (!strcmp(name, "recipe")) {
    const char *text = value ? value : "";
    material->recipe = !strcmp(text, "surface") ? GLASS_RECIPE_SURFACE
                                                : GLASS_RECIPE_TEXT;
    return 1;
  }
  if (!strcmp(name, "tint")) {
    material->tint = parse_color(value, material->tint);
    return 1;
  }
  if (!strcmp(name, "opacity")) name = "face_opacity";
  if (!strcmp(name, "blur")) name = "blur_radius";
  if (!strcmp(name, "refraction_amount")) name = "inner_refraction_amount";
  if (!strcmp(name, "refraction_height")) name = "inner_refraction_height";
  if (!strcmp(name, "fresnel")) name = "edge_light";
  if (!strcmp(name, "edge_light_amount")) name = "edge_light";

  GlassFloatKey keys[] = {
      {"face_opacity", &material->face_opacity, 0.0f, 1.0f},
      {"fill_opacity", &material->fill_opacity, 0.0f, 1.0f},
      {"tint_opacity", &material->tint_opacity, 0.0f, 1.0f},
      {"saturation", &material->saturation, 0.0f, 3.0f},
      {"contrast", &material->contrast, 0.0f, 3.0f},
      {"brightness", &material->brightness, -1.0f, 1.0f},
      {"white", &material->white, 0.0f, 1.0f},
      {"holding_tone", &material->holding_tone, 0.0f, 1.0f},
      {"blur_radius", &material->blur_radius, 0.0f, 120.0f},
      {"inner_refraction_amount", &material->inner_refraction_amount, -400.0f, 400.0f},
      {"body_refraction", &material->body_refraction, 0.0f, 0.3f},
      {"inner_refraction_height", &material->inner_refraction_height, 0.0f, 400.0f},
      {"outer_refraction_amount", &material->outer_refraction_amount, -400.0f, 400.0f},
      {"outer_refraction_height", &material->outer_refraction_height, 0.0f, 400.0f},
      {"refraction_offset", &material->refraction_offset, -200.0f, 200.0f},
      {"refraction_threshold0", &material->refraction_threshold0, 0.0f, 1.0f},
      {"refraction_threshold1", &material->refraction_threshold1, 0.0f, 1.0f},
      {"aberration_amount", &material->aberration_amount, -80.0f, 80.0f},
      {"aberration_height", &material->aberration_height, 0.0f, 400.0f},
      {"aberration_offset", &material->aberration_offset, -400.0f, 400.0f},
      {"aberration_angle", &material->aberration_angle, -360.0f, 360.0f},
      {"edge_start", &material->edge_start, -200.0f, 200.0f},
      {"edge_end", &material->edge_end, -200.0f, 200.0f},
      {"edge_opacity_start", &material->edge_opacity_start, 0.0f, 1.0f},
      {"edge_opacity_end", &material->edge_opacity_end, 0.0f, 1.0f},
      {"edge_ratio", &material->edge_ratio, 0.0f, 1.0f},
      {"edge_clarity", &material->edge_clarity, 0.0f, 1.0f},
      {"edge_light", &material->edge_light, 0.0f, 1.0f},
      {"edge_bleed", &material->edge_bleed, 0.0f, 1.0f},
      {"edge_bleed_height", &material->edge_bleed_height, 0.0f, 200.0f},
      {"key_angle", &material->key_angle, -360.0f, 360.0f},
      {"key_highlight", &material->key_highlight, 0.0f, 1.0f},
      {"key_height", &material->key_height, 0.0f, 200.0f},
      {"key_spread", &material->key_spread, 0.0f, 1.0f},
      {"key_curve_amount", &material->key_curve_amount, 0.0f, 8.0f},
      {"key_offset", &material->key_offset, -200.0f, 200.0f},
      {"fill_angle", &material->fill_angle, -360.0f, 360.0f},
      {"fill_highlight", &material->fill_highlight, 0.0f, 1.0f},
      {"fill_height", &material->fill_height, 0.0f, 200.0f},
      {"shadow_opacity", &material->shadow_opacity, 0.0f, 1.0f},
      {"shadow_height", &material->shadow_height, 0.0f, 200.0f},
      {"shadow_offset_x", &material->shadow_offset_x, -200.0f, 200.0f},
      {"shadow_offset_y", &material->shadow_offset_y, -200.0f, 200.0f},
      {"ring_shadow", &material->ring_shadow, 0.0f, 1.0f},
      {"ring_shadow_width", &material->ring_shadow_width, 0.0f, 200.0f},
      {"ring_shadow_height", &material->ring_shadow_height, 0.0f, 200.0f},
      {"ring_shadow_offset_x", &material->ring_shadow_offset_x, -200.0f, 200.0f},
      {"ring_shadow_offset_y", &material->ring_shadow_offset_y, -200.0f, 200.0f},
      {"dark_specular", &material->dark_specular, 0.0f, 1.0f},
      {"height_curve", &material->height_curve, 0.0f, 3.0f},
      {"size_gain", &material->size_gain, 0.0f, 3.0f},
      {"time", &material->time, -1e6f, 1e6f},
      {"shimmer", &material->shimmer, 0.0f, 1.0f},
  };
  if (!strncmp(name, "blur_alpha", 10) && name[10] >= '0' && name[10] <= '3') {
    int index = name[10] - '0';
    material->blur_alpha[index] =
        glass_clampf(parse_float(value, material->blur_alpha[index]), 0.0f, 1.0f);
    return 1;
  }
  if (!strncmp(name, "blur_dist", 9) && name[9] >= '0' && name[9] <= '3') {
    int index = name[9] - '0';
    material->blur_dist[index] = glass_clampf(
        parse_float(value, material->blur_dist[index]), 0.0f, 200.0f);
    return 1;
  }
  for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
    if (strcmp(name, keys[i].name)) continue;
    *keys[i].field = glass_clampf(parse_float(value, *keys[i].field), keys[i].low,
                                  keys[i].high);
    return 1;
  }
  return 0;
}

typedef struct {
  const char *name;
  const float *field;
} GlassReadKey;

int glass_material_get(const GlassMaterial *material, const char *name, char *out,
                       size_t capacity) {
  if (!material || !name || !out || capacity < 4) return 0;
  int which, row, col;
  if (glass_matrix_index(name, &which, &row, &col)) {
    float value = which ? material->bleed_cm[row][col] : material->face_cm[row][col];
    snprintf(out, capacity, "%.6g", value);
    return 1;
  }
  if (!strcmp(name, "enabled")) {
    snprintf(out, capacity, "%d", material->enabled);
    return 1;
  }
  if (!strcmp(name, "recipe")) {
    snprintf(out, capacity, "%s",
             material->recipe == GLASS_RECIPE_SURFACE ? "surface" : "text");
    return 1;
  }
  if (!strcmp(name, "tint")) {
    snprintf(out, capacity, "%06X", material->tint & 0xFFFFFFu);
    return 1;
  }
  if (!strncmp(name, "blur_alpha", 10) && name[10] >= '0' && name[10] <= '3') {
    snprintf(out, capacity, "%.3f", material->blur_alpha[name[10] - '0']);
    return 1;
  }
  if (!strncmp(name, "blur_dist", 9) && name[9] >= '0' && name[9] <= '3') {
    snprintf(out, capacity, "%.3f", material->blur_dist[name[9] - '0']);
    return 1;
  }
  GlassReadKey keys[] = {
      {"face_opacity", &material->face_opacity},
      {"fill_opacity", &material->fill_opacity},
      {"tint_opacity", &material->tint_opacity},
      {"saturation", &material->saturation},
      {"contrast", &material->contrast},
      {"brightness", &material->brightness},
      {"white", &material->white},
      {"holding_tone", &material->holding_tone},
      {"blur_radius", &material->blur_radius},
      {"inner_refraction_amount", &material->inner_refraction_amount},
      {"body_refraction", &material->body_refraction},
      {"inner_refraction_height", &material->inner_refraction_height},
      {"outer_refraction_amount", &material->outer_refraction_amount},
      {"outer_refraction_height", &material->outer_refraction_height},
      {"refraction_offset", &material->refraction_offset},
      {"refraction_threshold0", &material->refraction_threshold0},
      {"refraction_threshold1", &material->refraction_threshold1},
      {"aberration_amount", &material->aberration_amount},
      {"aberration_height", &material->aberration_height},
      {"aberration_offset", &material->aberration_offset},
      {"aberration_angle", &material->aberration_angle},
      {"edge_start", &material->edge_start},
      {"edge_end", &material->edge_end},
      {"edge_opacity_start", &material->edge_opacity_start},
      {"edge_opacity_end", &material->edge_opacity_end},
      {"edge_ratio", &material->edge_ratio},
      {"edge_clarity", &material->edge_clarity},
      {"edge_light", &material->edge_light},
      {"edge_bleed", &material->edge_bleed},
      {"edge_bleed_height", &material->edge_bleed_height},
      {"key_angle", &material->key_angle},
      {"key_highlight", &material->key_highlight},
      {"key_height", &material->key_height},
      {"key_spread", &material->key_spread},
      {"key_curve_amount", &material->key_curve_amount},
      {"key_offset", &material->key_offset},
      {"fill_angle", &material->fill_angle},
      {"fill_highlight", &material->fill_highlight},
      {"fill_height", &material->fill_height},
      {"shadow_opacity", &material->shadow_opacity},
      {"shadow_height", &material->shadow_height},
      {"shadow_offset_x", &material->shadow_offset_x},
      {"shadow_offset_y", &material->shadow_offset_y},
      {"ring_shadow", &material->ring_shadow},
      {"ring_shadow_width", &material->ring_shadow_width},
      {"ring_shadow_height", &material->ring_shadow_height},
      {"ring_shadow_offset_x", &material->ring_shadow_offset_x},
      {"ring_shadow_offset_y", &material->ring_shadow_offset_y},
      {"dark_specular", &material->dark_specular},
      {"height_curve", &material->height_curve},
      {"size_gain", &material->size_gain},
      {"time", &material->time},
      {"shimmer", &material->shimmer},
  };
  for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
    if (strcmp(name, keys[i].name)) continue;
    snprintf(out, capacity, "%.4f", *keys[i].field);
    return 1;
  }
  return 0;
}

float glass_material_scale(float surface_height) {
  return glass_clampf(surface_height / 1080.0f, 0.6f, 2.5f);
}

unsigned long long glass_material_hash(const GlassMaterial *material) {
  unsigned long long hash = 1469598103934665603ull;
  const unsigned char *bytes = (const unsigned char *)material;
  if (!material) return 0;
  for (size_t i = 0; i < sizeof *material; i++) {
    hash ^= bytes[i];
    hash *= 1099511628211ull;
  }
  return hash;
}

void glass_material_for_text(GlassMaterial *out, const GlassMaterial *in,
                             float thickness, float height) {
  if (!out || !in) return;
  *out = *in;
  out->recipe = GLASS_RECIPE_TEXT;
  out->resolved = 1;
  float scale = glass_clampf(height / 240.0f, 0.35f, 3.0f);
  float reference = glass_maxf(56.0f * scale, 1.0f);
  float ratio = glass_maxf(thickness, 0.5f) / reference;
  if (in->height_curve > 0.0f) {
    float gain = powf(ratio, in->height_curve);
    gain = glass_clampf(gain, 0.35f, 3.0f);
    out->blur_radius *= gain;
    out->inner_refraction_height *= gain;
    out->outer_refraction_height *= gain;
    out->aberration_height *= gain;
    out->edge_bleed_height *= gain;
    out->key_height *= gain;
    out->fill_height *= gain;
    out->shadow_height *= gain;
    out->ring_shadow_width *= gain;
    out->ring_shadow_height *= gain;
    /* Refraction strengths are percentages of the resolved bevel width, so
     * they already scale with the stroke and must not be scaled again. */
    out->aberration_amount *= sqrtf(gain);
    /* A thin stroke carries less light per pixel: keep its face readable. */
    out->face_opacity *= glass_clampf(powf(ratio, -0.22f), 0.7f, 1.6f);
    out->edge_light *= glass_clampf(powf(ratio, -0.12f), 0.8f, 1.3f);
  }
  if (out->face_opacity > 1.0f) out->face_opacity = 1.0f;
  if (out->edge_light > 1.0f) out->edge_light = 1.0f;
}

void glass_material_for_surface(GlassMaterial *out, const GlassMaterial *in,
                                float width, float height, int state) {
  if (!out || !in) return;
  *out = *in;
  out->recipe = GLASS_RECIPE_SURFACE;
  out->resolved = 1;
  float box = glass_maxf(glass_maxf(width, height), 1.0f);
  float reference = 220.0f;
  float ratio = box / reference;
  if (in->size_gain > 0.0f && in->height_curve > 0.0f) {
    float gain = glass_clampf(powf(ratio, in->height_curve * in->size_gain), 0.5f,
                              2.6f);
    out->blur_radius *= gain;
    out->inner_refraction_height *= gain;
    out->outer_refraction_height *= gain;
    out->aberration_height *= gain;
    out->edge_bleed_height *= gain;
    out->key_height *= gain;
    out->fill_height *= gain;
    out->ring_shadow_width *= gain;
    out->ring_shadow_height *= gain;
  }
  /* Interaction state. Pressed glass closes its lens and loses its top light;
   * rollover lifts the face and the rim. The deltas of the states below are
   * AUTHORED: only the state vocabulary and the spring timing are borrowed.
   * None of them changes `enabled`, so two states can be blended by the
   * transition helper. */
  switch (state) {
  case GLASS_STATE_PRESSED:
    out->face_opacity = glass_saturate(out->face_opacity + 0.16f);
    out->inner_refraction_amount *= 1.5f;
    out->edge_light *= 0.75f;
    out->key_highlight *= 0.6f;
    out->saturation *= 0.9f;
    break;
  case GLASS_STATE_DEEPLY_PRESSED:
    out->face_opacity = glass_saturate(out->face_opacity + 0.24f);
    out->inner_refraction_amount *= 1.8f;
    out->edge_light *= 0.60f;
    out->key_highlight *= 0.35f;
    out->saturation *= 0.85f;
    out->shadow_opacity *= 0.6f;
    break;
  case GLASS_STATE_ROLLOVER:
    out->face_opacity = glass_saturate(out->face_opacity + 0.07f);
    out->edge_light = glass_saturate(out->edge_light + 0.10f);
    out->key_highlight = glass_saturate(out->key_highlight + 0.05f);
    break;
  case GLASS_STATE_DISABLED:
    out->face_opacity *= 0.60f;
    out->saturation *= 0.35f;
    out->key_highlight *= 0.25f;
    out->fill_highlight *= 0.25f;
    out->edge_light *= 0.40f;
    out->ring_shadow *= 0.5f;
    out->dark_specular *= 0.5f;
    break;
  case GLASS_STATE_FOCUS:
    out->edge_light = glass_saturate(out->edge_light + 0.15f);
    out->key_highlight = glass_saturate(out->key_highlight + 0.08f);
    out->ring_shadow = glass_saturate(out->ring_shadow + 0.10f);
    out->edge_opacity_end = glass_saturate(out->edge_opacity_end + 0.05f);
    break;
  case GLASS_STATE_MATERIALIZE:
    /* The opacity and the box come from the caller; the material only lifts
     * its key light while the surface appears. */
    out->key_highlight = glass_saturate(out->key_highlight * 1.10f);
    out->fill_opacity = glass_saturate(out->fill_opacity + 0.03f);
    break;
  case GLASS_STATE_MATCHED_GEOMETRY:
  case GLASS_STATE_IDLE:
  default:
    break;
  }
}

/* ----------------------------------------------------------- interaction -- */

void glass_interaction_timing_init(GlassInteractionTiming *timing) {
  if (!timing) return;
  /* Seconds. `duration` is the settling time of the underdamped spring, not a
   * frame count; `bounce` stays inside the range the recovered SwiftUI
   * function accepts. */
  timing->duration = 0.34f;
  timing->bounce = 0.26f;
  timing->delay_factor = 0.0006f;
  timing->min_delay = 0.0f;
  timing->max_delay = 0.08f;
}

float glass_interaction_delay(const GlassInteractionTiming *timing,
                              float travel_px) {
  GlassInteractionTiming fallback;
  if (!timing) {
    glass_interaction_timing_init(&fallback);
    timing = &fallback;
  }
  if (travel_px < 0.0f) travel_px = -travel_px;
  float delay = travel_px * timing->delay_factor;
  if (delay < timing->min_delay) delay = timing->min_delay;
  if (delay > timing->max_delay) delay = timing->max_delay;
  return delay;
}

void glass_state_transition_begin(GlassStateTransition *transition, int from,
                                  int to, double now, float travel_px,
                                  const GlassInteractionTiming *timing) {
  if (!transition) return;
  transition->from = from;
  transition->to = to;
  transition->started = now;
  transition->settled = from == to;
  transition->begins = now + (from == to ? 0.0 : glass_interaction_delay(timing, travel_px));
}

float glass_state_transition_progress(GlassStateTransition *transition,
                                      double now,
                                      const GlassInteractionTiming *timing) {
  GlassInteractionTiming fallback;
  if (!transition) return 1.0f;
  if (transition->settled) return 1.0f;
  if (!timing) {
    glass_interaction_timing_init(&fallback);
    timing = &fallback;
  }
  if (now < transition->begins) return 0.0f;
  double duration = timing->duration > 0.0f ? timing->duration : 0.001;
  double elapsed = now - transition->begins;
  if (elapsed >= duration) {
    transition->settled = 1;
    return 1.0f;
  }
  double value = 0.0;
  if (!glass_ios_spring_value_underdamped(duration, timing->bounce, 1.0, 0.0,
                                          elapsed, &value)) {
    /* Critical or invalid spring: a smooth, monotonic ramp instead of a
     * guessed overshoot. */
    double t = elapsed / duration;
    value = t * t * (3.0 - 2.0 * t);
  }
  if (value < 0.0) value = 0.0;
  if (value > 1.0) value = 1.0;
  return (float)value;
}

/* The blend below treats every field after `resolved` (except the packed
 * `tint`) as a float, so a future non-float field must not be added silently. */
_Static_assert(sizeof(GlassMaterial) % sizeof(float) == 0,
               "GlassMaterial must stay float-aligned for the blend");
_Static_assert(offsetof(GlassMaterial, tint) % sizeof(float) == 0,
               "the packed tint must keep the float stride");

void glass_material_blend(GlassMaterial *out, const GlassMaterial *from,
                          const GlassMaterial *to, float progress) {
  if (!out || !from || !to) return;
  if (progress <= 0.0f) {
    *out = *from;
    return;
  }
  if (progress >= 1.0f) {
    *out = *to;
    return;
  }
  *out = *to;
  /* `tint` is packed 0xRRGGBB, so it cannot be blended as a float; every
   * other field after `resolved` is a float (checked below). */
  size_t tint_at = offsetof(GlassMaterial, tint);
  size_t tint_opacity_at = offsetof(GlassMaterial, tint_opacity);
  size_t begin = offsetof(GlassMaterial, face_opacity);
  size_t end = sizeof(GlassMaterial);
  const char *a = (const char *)from;
  const char *b = (const char *)to;
  char *o = (char *)out;
  for (size_t at = begin; at + sizeof(float) <= tint_at; at += sizeof(float)) {
    float va = *(const float *)(a + at), vb = *(const float *)(b + at);
    *(float *)(o + at) = va + (vb - va) * progress;
  }
  for (size_t at = tint_opacity_at; at + sizeof(float) <= end;
       at += sizeof(float)) {
    float va = *(const float *)(a + at), vb = *(const float *)(b + at);
    *(float *)(o + at) = va + (vb - va) * progress;
  }
  unsigned tint_a = from->tint, tint_b = to->tint;
  float mix[3];
  for (int c = 0; c < 3; c++) {
    float ca = (float)((tint_a >> (16 - 8 * c)) & 0xFFu);
    float cb = (float)((tint_b >> (16 - 8 * c)) & 0xFFu);
    unsigned value = (unsigned)(ca + (cb - ca) * progress + 0.5f);
    if (value > 255u) value = 255u;
    mix[c] = (float)value;
  }
  out->tint = ((unsigned)mix[0] << 16) | ((unsigned)mix[1] << 8) | (unsigned)mix[2];
  out->enabled = to->enabled;
  out->recipe = to->recipe;
  out->resolved = to->resolved;
}

void glass_material_for_transition(GlassMaterial *out, const GlassMaterial *in,
                                   float width, float height,
                                   GlassStateTransition *transition, double now,
                                   const GlassInteractionTiming *timing) {
  if (!out || !in || !transition) return;
  float progress = glass_state_transition_progress(transition, now, timing);
  if (progress >= 1.0f) {
    glass_material_for_surface(out, in, width, height, transition->to);
    return;
  }
  GlassMaterial from, to;
  glass_material_for_surface(&from, in, width, height, transition->from);
  glass_material_for_surface(&to, in, width, height, transition->to);
  glass_material_blend(out, &from, &to, progress);
}

/* --------------------------------------------------------------- frost -- */

typedef struct {
  const unsigned char *src;
  unsigned char *dst;
  int width, height, radius;
  int horizontal;
} BlurJob;

static void blur_row(void *job, int row) {
  BlurJob *blur = (BlurJob *)job;
  int window = blur->radius * 2 + 1;
  if (blur->horizontal) {
    const unsigned char *source = blur->src + (size_t)row * blur->width * 4;
    unsigned char *out = blur->dst + (size_t)row * blur->width * 4;
    int sum[4] = {0, 0, 0, 0};
    for (int i = -blur->radius; i <= blur->radius; i++) {
      int x = i < 0 ? 0 : (i >= blur->width ? blur->width - 1 : i);
      for (int c = 0; c < 4; c++) sum[c] += source[(size_t)x * 4 + c];
    }
    for (int x = 0; x < blur->width; x++) {
      for (int c = 0; c < 4; c++)
        out[(size_t)x * 4 + c] = (unsigned char)(sum[c] / window);
      int add = x + blur->radius + 1;
      if (add >= blur->width) add = blur->width - 1;
      int sub = x - blur->radius;
      if (sub < 0) sub = 0;
      for (int c = 0; c < 4; c++)
        sum[c] += source[(size_t)add * 4 + c] - source[(size_t)sub * 4 + c];
    }
  } else {
    size_t stride = (size_t)blur->width * 4;
    int x = row;
    int sum[4] = {0, 0, 0, 0};
    for (int i = -blur->radius; i <= blur->radius; i++) {
      int y = i < 0 ? 0 : (i >= blur->height ? blur->height - 1 : i);
      const unsigned char *pixel = blur->src + (size_t)y * stride + (size_t)x * 4;
      for (int c = 0; c < 4; c++) sum[c] += pixel[c];
    }
    for (int y = 0; y < blur->height; y++) {
      unsigned char *out = blur->dst + (size_t)y * stride + (size_t)x * 4;
      for (int c = 0; c < 4; c++) out[c] = (unsigned char)(sum[c] / window);
      int add = y + blur->radius + 1;
      if (add >= blur->height) add = blur->height - 1;
      int sub = y - blur->radius;
      if (sub < 0) sub = 0;
      const unsigned char *add_row = blur->src + (size_t)add * stride + (size_t)x * 4;
      const unsigned char *sub_row = blur->src + (size_t)sub * stride + (size_t)x * 4;
      for (int c = 0; c < 4; c++) sum[c] += add_row[c] - sub_row[c];
    }
  }
}

static int blur_level(const unsigned char *source, unsigned char *target,
                      unsigned char *scratch, int width, int height, int radius,
                      const GlassAdapter *adapter) {
  BlurJob job = {0};
  job.width = width;
  job.height = height;
  job.radius = radius;
  job.src = source;
  job.dst = scratch;
  job.horizontal = 1;
  glass_rows(adapter, height, blur_row, &job);
  job.src = scratch;
  job.dst = target;
  job.horizontal = 0;
  glass_rows(adapter, width, blur_row, &job);
  return 1;
}

int glass_frost_prepare(GlassFrost *frost, const GlassAdapter *adapter,
                        const unsigned char *bgra, int width, int height,
                        int surface_width, float radius_screen, unsigned version) {
  if (!frost || !bgra || width < 2 || height < 2 || surface_width < 2) return 0;
  int radius = (int)(radius_screen * (float)width / (float)surface_width + 0.5f);
  if (radius < 1) radius = 1;
  if (radius > 64) radius = 64;
  if (frost->ready && frost->version == version && frost->width == width &&
      frost->height == height && frost->radius == radius && frost->owner == adapter)
    return 1;
  if (frost->width != width || frost->height != height) {
    for (int i = 0; i < GLASS_BLUR_LEVELS; i++) {
      glass_release(frost->owner, frost->pixels[i]);
      frost->pixels[i] = NULL;
    }
    frost->ready = 0;
    frost->width = frost->height = 0;
  }
  size_t bytes = (size_t)width * height * 4;
  for (int i = 0; i < GLASS_BLUR_LEVELS; i++)
    if (!frost->pixels[i]) frost->pixels[i] = (unsigned char *)glass_alloc(adapter, bytes);
  unsigned char *scratch = (unsigned char *)glass_alloc(adapter, bytes);
  if (!scratch) {
    frost->ready = 0;
    return 0;
  }
  for (int i = 0; i < GLASS_BLUR_LEVELS; i++)
    if (!frost->pixels[i]) {
      glass_release(adapter, scratch);
      frost->ready = 0;
      return 0;
    }
  frost->owner = adapter;
  /* Four progressively wider frosts, all from the same sharp frame: the
   * material mixes them per pixel, so one level can keep a little structure
   * while the widest one carries the milkiness. */
  static const float spread[GLASS_BLUR_LEVELS] = {0.0f, 0.55f, 1.35f, 2.4f};
  for (int i = 0; i < GLASS_BLUR_LEVELS; i++) {
    int level_radius = (int)((float)radius * (1.0f + spread[i]) + 0.5f);
    if (level_radius < 1) level_radius = 1;
    if (level_radius > 96) level_radius = 96;
    blur_level(bgra, frost->pixels[i], scratch, width, height, level_radius, adapter);
  }
  glass_release(adapter, scratch);
  frost->width = width;
  frost->height = height;
  frost->radius = radius;
  frost->version = version;
  frost->ready = 1;
  return 1;
}

void glass_frost_free(GlassFrost *frost) {
  if (!frost) return;
  for (int i = 0; i < GLASS_BLUR_LEVELS; i++) glass_release(frost->owner, frost->pixels[i]);
  memset(frost, 0, sizeof *frost);
}

void glass_image_free(GlassImage *image) {
  if (!image) return;
  glass_release(image->owner, image->pixels);
  memset(image, 0, sizeof *image);
}

/* ---------------------------------------------------------- geometry -- */

struct GlassShape {
  const GlassAdapter *owner;
  int width, height;
  float mask_scale;
  float *sdf;
  unsigned char *coverage;
  float thickness;
  float height_px;
  unsigned long long stamp;
};

/* Two-pass chamfer distance transform over the coverage mask, in surface
 * pixels. Photo-grade accuracy is not needed: the profile only consumes the
 * first few pixels from the edge. */
static float *build_sdf(const unsigned char *coverage, int width, int height,
                        float scale, const GlassAdapter *adapter) {
  float *sdf = (float *)glass_alloc(adapter, (size_t)width * height * sizeof(float));
  if (!sdf) return NULL;
  for (int i = 0; i < width * height; i++) sdf[i] = GLASS_FAR;
  for (int y = 0; y < height; y++)
    for (int x = 0; x < width; x++) {
      int inside = coverage[(size_t)y * width + x] >= 128;
      int edge = x == 0 || y == 0 || x == width - 1 || y == height - 1;
      if (!edge)
        edge = (coverage[(size_t)y * width + x - 1] >= 128) != inside ||
               (coverage[(size_t)y * width + x + 1] >= 128) != inside ||
               (coverage[(size_t)(y - 1) * width + x] >= 128) != inside ||
               (coverage[(size_t)(y + 1) * width + x] >= 128) != inside;
      if (edge) sdf[(size_t)y * width + x] = 0.0f;
    }
  const float diagonal = 1.41421356f;
  for (int y = 0; y < height; y++)
    for (int x = 0; x < width; x++) {
      float best = sdf[(size_t)y * width + x];
      if (x > 0) best = fminf(best, sdf[(size_t)y * width + x - 1] + 1.0f);
      if (y > 0) best = fminf(best, sdf[(size_t)(y - 1) * width + x] + 1.0f);
      if (x > 0 && y > 0)
        best = fminf(best, sdf[(size_t)(y - 1) * width + x - 1] + diagonal);
      if (x + 1 < width && y > 0)
        best = fminf(best, sdf[(size_t)(y - 1) * width + x + 1] + diagonal);
      sdf[(size_t)y * width + x] = best;
    }
  for (int y = height - 1; y >= 0; y--)
    for (int x = width - 1; x >= 0; x--) {
      float best = sdf[(size_t)y * width + x];
      if (x + 1 < width) best = fminf(best, sdf[(size_t)y * width + x + 1] + 1.0f);
      if (y + 1 < height)
        best = fminf(best, sdf[(size_t)(y + 1) * width + x] + 1.0f);
      if (x + 1 < width && y + 1 < height)
        best = fminf(best, sdf[(size_t)(y + 1) * width + x + 1] + diagonal);
      if (x > 0 && y + 1 < height)
        best = fminf(best, sdf[(size_t)(y + 1) * width + x - 1] + diagonal);
      sdf[(size_t)y * width + x] = best;
    }
  for (int i = 0; i < width * height; i++) {
    float distance = sdf[i] > GLASS_FAR ? GLASS_FAR : sdf[i];
    sdf[i] = coverage[i] >= 128 ? -distance * scale : distance * scale;
  }
  return sdf;
}

/* Stroke thickness and cap height of a mask, from the distance field: the
 * deepest inside point is half the stroke, so twice its 95th percentile is a
 * stable measure even when a corner reaches deeper. */
static void measure_shape(const float *sdf, int width, int height, float scale,
                          float *thickness, float *cap_height) {
  int histogram[512];
  memset(histogram, 0, sizeof histogram);
  int inside = 0, top = height, bottom = -1;
  for (int y = 0; y < height; y++)
    for (int x = 0; x < width; x++) {
      float d = sdf[(size_t)y * width + x];
      if (d >= 0.0f) continue;
      inside++;
      if (y < top) top = y;
      if (y > bottom) bottom = y;
      int depth = (int)(-d / glass_maxf(scale, 0.0001f) + 0.5f);
      if (depth < 0) depth = 0;
      if (depth > 511) depth = 511;
      histogram[depth]++;
    }
  *thickness = glass_maxf(2.0f * scale, 1.0f);
  *cap_height = glass_maxf((float)(bottom - top + 1) * scale, 1.0f);
  if (!inside) return;
  int target = (int)((float)inside * 0.95f);
  int running = 0;
  for (int depth = 0; depth < 512; depth++) {
    running += histogram[depth];
    if (running >= target) {
      *thickness = glass_maxf(2.0f * (float)depth * scale, scale);
      break;
    }
  }
}

GlassShape *glass_shape_create(const GlassAdapter *adapter,
                               const unsigned char *coverage, int width,
                               int height, float mask_scale) {
  if (!coverage || width < 2 || height < 2 || width > 4096 || height > 4096)
    return NULL;
  GlassShape *shape = (GlassShape *)glass_alloc(adapter, sizeof *shape);
  if (!shape) return NULL;
  memset(shape, 0, sizeof *shape);
  shape->owner = adapter;
  shape->width = width;
  shape->height = height;
  shape->mask_scale = mask_scale > 0.0f ? mask_scale : 1.0f;
  shape->sdf = build_sdf(coverage, width, height, shape->mask_scale, adapter);
  if (!shape->sdf) {
    glass_release(adapter, shape);
    return NULL;
  }
  shape->coverage = (unsigned char *)glass_alloc(adapter, (size_t)width * height);
  if (!shape->coverage) {
    glass_release(adapter, shape->sdf);
    glass_release(adapter, shape);
    return NULL;
  }
  memcpy(shape->coverage, coverage, (size_t)width * height);
  measure_shape(shape->sdf, width, height, shape->mask_scale, &shape->thickness,
                &shape->height_px);
  return shape;
}

const unsigned char *glass_shape_coverage(const GlassShape *shape) {
  return shape ? shape->coverage : NULL;
}

const float *glass_shape_distance(const GlassShape *shape) {
  return shape ? shape->sdf : NULL;
}

int glass_shape_extent(const GlassShape *shape, int *width, int *height) {
  if (!shape || shape->width < 1 || shape->height < 1) return 0;
  if (width) *width = shape->width;
  if (height) *height = shape->height;
  return 1;
}

void glass_shape_free(GlassShape *shape) {
  if (!shape) return;
  glass_release(shape->owner, shape->sdf);
  glass_release(shape->owner, shape->coverage);
  glass_release(shape->owner, shape);
}

void glass_shape_metrics(const GlassShape *shape, float *thickness, float *height) {
  if (thickness) *thickness = shape ? shape->thickness : 0.0f;
  if (height) *height = shape ? shape->height_px : 0.0f;
}

/* -------------------------------------------------------------- shader -- */

/* Bilinear sample in RGB order. BGRA memory holds B,G,R,A; the shader works in
 * linear RGB so every colour term (tint, luminance, highlights) applies to the
 * channel it names. */
static void sample_bgra(const unsigned char *pixels, int width, int height,
                        float x, float y, float out[3]) {
  out[0] = out[1] = out[2] = 0.0f;
  if (!pixels || width < 1 || height < 1) return;
  x = glass_clampf(x, 0.0f, (float)(width - 1));
  y = glass_clampf(y, 0.0f, (float)(height - 1));
  int x0 = (int)x, y0 = (int)y;
  int x1 = x0 + 1 < width ? x0 + 1 : x0;
  int y1 = y0 + 1 < height ? y0 + 1 : y0;
  float fx = x - (float)x0, fy = y - (float)y0;
  const unsigned char *p00 = pixels + ((size_t)y0 * width + x0) * 4;
  const unsigned char *p10 = pixels + ((size_t)y0 * width + x1) * 4;
  const unsigned char *p01 = pixels + ((size_t)y1 * width + x0) * 4;
  const unsigned char *p11 = pixels + ((size_t)y1 * width + x1) * 4;
  for (int channel = 0; channel < 3; channel++) {
    int source = 2 - channel; /* 0 -> B, 1 -> G, 2 -> R in BGRA memory */
    float top = p00[source] + (p10[source] - p00[source]) * fx;
    float bottom = p01[source] + (p11[source] - p01[source]) * fx;
    out[channel] = (top + (bottom - top) * fy) * (1.0f / 255.0f);
  }
}

static void sample_layer(const GlassBackdrop *backdrop, const unsigned char *layer,
                         float x, float y, float out[3]) {
  out[0] = out[1] = out[2] = 0.0f;
  if (!backdrop || !layer || backdrop->surface_width < 2 ||
      backdrop->surface_height < 2 || backdrop->width < 2 || backdrop->height < 2)
    return;
  float fx = x * (float)(backdrop->width - 1) / (float)(backdrop->surface_width - 1);
  float fy = y * (float)(backdrop->height - 1) / (float)(backdrop->surface_height - 1);
  sample_bgra(layer, backdrop->width, backdrop->height, fx, fy, out);
  for (int channel = 0; channel < 3; channel++)
    out[channel] = glass_saturate(out[channel] * backdrop->veil + backdrop->lift);
}

typedef struct {
  const GlassBackdrop *backdrop;
  const GlassMaterial *material;
  float scale;
  float thickness;
  float cap_height;
  /* Edge ramp in surface pixels, already resolved for the recipe. */
  float edge_start;
  float edge_end;
  float rim_band;
  float refraction_offset_px;
  float shadow_offset_px;
  float ring_offset_px;
  float inv_inner_height;
  float inv_outer_height;
  float body_amount;
  float body_height;
  float inv_aberration_height;
  float blur_dist[GLASS_BLUR_LEVELS];
  float blur_weight[GLASS_BLUR_LEVELS];
  float blur_weight_sum;
  float key_x, key_y;
  float fill_x, fill_y;
  float shimmer_phase;
  float opacity;
} Resolved;

static void resolve(Resolved *r, const GlassMaterial *material,
                    const GlassBackdrop *backdrop, float scale, float thickness,
                    float cap_height) {
  memset(r, 0, sizeof *r);
  r->backdrop = backdrop;
  r->material = material;
  r->scale = scale;
  r->thickness = thickness;
  r->cap_height = cap_height;

  /* Text lengths are fractions of the measured stroke, so the same material
   * fits a 40 px label and a 300 px digit. Surfaces use whole pixels from
   * their box. */
  float stroke = glass_maxf(thickness, 1.0f);
  if (material->recipe == GLASS_RECIPE_TEXT) {
    r->edge_start = material->edge_start * stroke;
    r->edge_end = material->edge_end * stroke;
  } else {
    /* A surface bevel is a fraction of the control's own height, so a 96 px
     * pill and a 300 px panel bend the same way: an absolute number of pixels
     * made the band cover a whole small control and vanish on a large one. */
    r->edge_start = material->edge_start * cap_height;
    r->edge_end = material->edge_end * cap_height;
  }
  /* Preserve the configured direction of the ramp. Only separate equal (or
   * nearly equal) endpoints to keep the division well-defined. */
  if (fabsf(r->edge_end - r->edge_start) < 0.05f)
    r->edge_end = r->edge_start + (r->edge_end < r->edge_start ? -0.05f : 0.05f);
  r->rim_band = glass_maxf(-r->edge_start, 0.6f);
  /* The offset starts the lens inside the rim: a fraction of the stroke for
   * text, plain pixels for a surface. */
  r->body_amount = material->body_refraction *
                   (material->recipe == GLASS_RECIPE_TEXT ? stroke : cap_height);
  r->body_height = glass_maxf(
      material->recipe == GLASS_RECIPE_TEXT ? 0.5f * stroke : 0.5f * cap_height, 1.0f);
  r->refraction_offset_px = material->recipe == GLASS_RECIPE_TEXT
                                ? material->refraction_offset * stroke
                                : material->refraction_offset * r->rim_band;
  r->shadow_offset_px = material->shadow_offset_y * scale;
  r->ring_offset_px = material->ring_shadow_offset_y * scale;

  /* The lens profile spans the bevel itself: full strength at the edge, zero
   * at the inner end of the band, which is what stretches the picture. */
  r->inv_inner_height =
      material->recipe == GLASS_RECIPE_SURFACE
          ? 1.0f / glass_maxf(r->rim_band, 0.5f)
          : 1.0f / glass_maxf(material->inner_refraction_height * scale, 0.5f);
  r->inv_outer_height =
      1.0f / glass_maxf(material->outer_refraction_height * scale, 0.5f);
  r->inv_aberration_height =
      1.0f / glass_maxf(material->aberration_height * scale, 0.5f);

  /* The frost radius also widens each level's sample distance, so raising the
   * radius softens the face even before the four levels are rebuilt. */
  float radius_gain = glass_clampf(material->blur_radius / 24.0f, 0.25f, 3.0f);
  for (int i = 0; i < GLASS_BLUR_LEVELS; i++) {
    r->blur_weight[i] = glass_maxf(material->blur_alpha[i], 0.0f);
    r->blur_dist[i] = material->blur_dist[i] * scale * radius_gain;
    r->blur_weight_sum += r->blur_weight[i];
  }
  if (r->blur_weight_sum <= 0.0001f) {
    r->blur_weight[1] = 1.0f;
    r->blur_weight_sum = 1.0f;
  }

  float key_angle = (material->key_angle + material->shimmer * 18.0f *
                     sinf(material->time * 1.7f)) * GLASS_PI / 180.0f;
  r->key_x = sinf(key_angle);
  r->key_y = -cosf(key_angle);
  float fill_angle = material->fill_angle * GLASS_PI / 180.0f;
  r->fill_x = sinf(fill_angle);
  r->fill_y = -cosf(fill_angle);
  r->shimmer_phase = material->time * 2.3f;
}

/* The material at one point. `d` is the signed distance in surface pixels
 * (negative inside), `n` the outward normal, `sx`,`sy` the surface position of
 * the sample, and `coverage` the mask alpha. Writes premultiplied BGRA. */
static void glass_apply_color_matrix(const float matrix[3][4], float color[3]) {
  float input[3] = {color[0], color[1], color[2]};
  for (int row = 0; row < 3; row++)
    color[row] = matrix[row][0] * input[0] + matrix[row][1] * input[1] +
                 matrix[row][2] * input[2] + matrix[row][3];
}

/* Key/fill SDF factor from iOS 27.2 glass_background_sdf_all_lpf. The CPU
 * path uses a one-pixel derivative estimate; the GPU uses fwidth(distance).
 * This is only the factor: the surrounding composite remains our own. */
static float glass_key_sdf_factor(float d, float width, float nx, float ny,
                                  float dir_x, float dir_y, float height,
                                  float spread, float amount, float offset) {
  width = glass_maxf(width, 0.0001f);
  if (height <= 0.0f) return 0.0f;
  float signed_distance = d + offset;
  float inward = -signed_distance;
  if (signed_distance >= 0.5f * width || inward >= height + 0.5f * width)
    return 0.0f;
  float v = 1.0f - glass_saturate(inward / height);
  float falloff = (v != 0.0f ? 0.25f : 0.0f) + 0.75f * v;
  float band = falloff * glass_saturate((signed_distance + height) / width + 0.5f) *
               glass_saturate(inward / width + 0.5f);
  float direction = nx * dir_x + ny * dir_y;
  float divisor = glass_maxf(1.0f - spread, 0.000001f);
  float a = band * glass_saturate((direction - spread) / divisor);
  float b = band * glass_saturate((-direction - spread) / divisor);
  return a / glass_maxf(1.0f + amount * (1.0f - a), 0.000001f) +
         b / glass_maxf(1.0f + amount * (1.0f - b), 0.000001f);
}

static void shade_point(const Resolved *r, float d, float nx, float ny, float sx,
                        float sy, float coverage, unsigned char out[4]) {
  const GlassMaterial *m = r->material;
  const GlassBackdrop *backdrop = r->backdrop;
  out[0] = out[1] = out[2] = out[3] = 0;
  if (!m->enabled || coverage <= 0.002f) return;

  float depth = -d;
  float inside = depth >= 0.0f ? 1.0f : 0.0f;
  float rim = glass_saturate(1.0f - depth / r->rim_band);
  float rim2 = rim * rim;
  float line = glass_saturate(1.0f - depth / glass_maxf(1.15f * r->scale, 0.7f));

  /* Pass 1: face. Four frost levels, each at its own distance along the
   * normal, mixed with the material's weights. */
  float red = 0.0f, green = 0.0f, blue = 0.0f;
  {
    float sample[3];
    for (int level = 0; level < GLASS_BLUR_LEVELS; level++) {
      float weight = r->blur_weight[level];
      if (weight <= 0.0f) continue;
      weight /= r->blur_weight_sum;
      const unsigned char *layer = NULL;
      if (backdrop->frost && backdrop->frost->ready)
        layer = backdrop->frost->pixels[level];
      if (!layer) layer = backdrop->pixels;
      if (!layer) layer = backdrop->sharp;
      /* The body lens: the face is sampled further out along the normal, most
       * at the boundary and not at all in the middle, so the picture inside the
       * stroke is enlarged rather than just blurred. */
      /* The same eased profile the AIR shader uses: t = saturate(depth /
       * height), shift = amount * (1 - sqrt(t * (2 - t))). The former linear
       * ramp pulled the face straight outward and read as a smear at the edge
       * instead of the lens-like shoulder of the reference. */
      float body_t = glass_saturate(glass_maxf(depth, 0.0f) / r->body_height);
      float body_profile = 1.0f - sqrtf(body_t * (2.0f - body_t));
      float body_shift = r->body_amount * body_profile;
      float distance = r->blur_dist[level] * (0.6f + 0.4f * rim) + body_shift;
      sample_layer(backdrop, layer, sx + nx * distance, sy + ny * distance, sample);
      red += sample[0] * weight;
      green += sample[1] * weight;
      blue += sample[2] * weight;
    }
  }

  /* Pass 2: lens. The same profile the foreground shader uses, with the inner
   * pair inside the shape and the outer pair beyond its edge. */
  /* Both recipes express lens strength as a percentage of the resolved bevel;
   * only the bevel geometry differs between text and surfaces. */
  float lens_unit = inside > 0.5f ? m->inner_refraction_amount : m->outer_refraction_amount;
  float refraction_amount = lens_unit * r->rim_band * 0.01f;
  float refraction_height =
      inside > 0.5f ? r->inv_inner_height : r->inv_outer_height;
  float window = glass_maxf(m->refraction_threshold1 - m->refraction_threshold0,
                            0.0001f);
  /* t = saturate((distance_from_edge - offset) / height), the recovered
   * profile; the thresholds narrow the part of it that reaches full strength. */
  float lens_t = glass_saturate(
      (glass_maxf(depth, 0.0f) - r->refraction_offset_px) * refraction_height);
  lens_t = glass_saturate((lens_t - m->refraction_threshold0) / window);
  float lens_profile = 1.0f - sqrtf(lens_t * (2.0f - lens_t));
  float lens = refraction_amount * lens_profile;
  if (inside <= 0.5f) lens = -lens;
  float lens_x = sx + nx * lens;
  float lens_y = sy + ny * lens;

  const unsigned char *sharp = backdrop->sharp;
  if (!sharp && backdrop->frost && backdrop->frost->ready)
    sharp = backdrop->frost->pixels[0];
  if (!sharp) sharp = backdrop->pixels;

  if (sharp) {
    float crisp[3];
    sample_layer(backdrop, sharp, lens_x, lens_y, crisp);
    float angle = m->aberration_angle * GLASS_PI / 180.0f;
    float ax = nx * cosf(angle) - ny * sinf(angle);
    float ay = nx * sinf(angle) + ny * cosf(angle);
    float aberration = 0.0f;
    if (m->aberration_amount != 0.0f) {
      float ab_t = glass_saturate((depth - m->aberration_offset) * r->inv_aberration_height);
      aberration = m->aberration_amount *
                   (1.0f - sqrtf(ab_t * (2.0f - ab_t))) * r->scale;
    }
    if (aberration != 0.0f) {
      float shifted[3];
      sample_layer(backdrop, sharp, lens_x + ax * aberration,
                   lens_y + ay * aberration, shifted);
      crisp[0] = shifted[0];
      sample_layer(backdrop, sharp, lens_x - ax * aberration,
                   lens_y - ay * aberration, shifted);
      crisp[2] = shifted[2];
    }
    /* The recovered lens profile already falls off with distance. Applying a
     * second squared rim falloff hid most of the computed refraction. */
    float clarity = glass_saturate(m->edge_clarity) * lens_profile;
    red = glass_mixf(red, crisp[0], clarity);
    green = glass_mixf(green, crisp[1], clarity);
    blue = glass_mixf(blue, crisp[2], clarity);

    /* Edge bleed: light pulled from just outside the rim. */
    if (m->edge_bleed > 0.0f) {
      float bleed[3];
      sample_layer(backdrop, sharp, sx + nx * m->edge_bleed_height * r->scale,
                   sy + ny * m->edge_bleed_height * r->scale, bleed);
      glass_apply_color_matrix(m->bleed_cm, bleed);
      float amount = glass_saturate(m->edge_bleed) * rim2;
      red = glass_mixf(red, bleed[0], amount);
      green = glass_mixf(green, bleed[1], amount);
      blue = glass_mixf(blue, bleed[2], amount);
    }
  }

  /* Pass 3: grade the face. */
  float transformed[3] = {red, green, blue};
  glass_apply_color_matrix(m->face_cm, transformed);
  red = transformed[0];
  green = transformed[1];
  blue = transformed[2];
  float luminance = 0.2126f * red + 0.7152f * green + 0.0722f * blue;
  red = luminance + (red - luminance) * m->saturation;
  green = luminance + (green - luminance) * m->saturation;
  blue = luminance + (blue - luminance) * m->saturation;
  red = (red - 0.5f) * m->contrast + 0.5f;
  green = (green - 0.5f) * m->contrast + 0.5f;
  blue = (blue - 0.5f) * m->contrast + 0.5f;
  float tone = glass_saturate(m->holding_tone);
  if (tone > 0.0f) {
    red *= 1.0f - tone * 0.55f;
    green *= 1.0f - tone * 0.55f;
    blue *= 1.0f - tone * 0.5f;
  }
  red += m->brightness;
  green += m->brightness;
  blue += m->brightness;
  red = glass_mixf(red, 1.0f, m->white);
  green = glass_mixf(green, 1.0f, m->white);
  blue = glass_mixf(blue, 1.0f, m->white);
  float tint_r = (float)((m->tint >> 16) & 0xFF) / 255.0f;
  float tint_g = (float)((m->tint >> 8) & 0xFF) / 255.0f;
  float tint_b = (float)(m->tint & 0xFF) / 255.0f;
  red = glass_mixf(red, tint_r, m->tint_opacity);
  green = glass_mixf(green, tint_g, m->tint_opacity);
  blue = glass_mixf(blue, tint_b, m->tint_opacity);
  red = glass_mixf(red, 1.0f, m->fill_opacity);
  green = glass_mixf(green, 1.0f, m->fill_opacity);
  blue = glass_mixf(blue, 1.0f, m->fill_opacity);

  /* Pass 4: the edge ramp, exactly as the foreground shader applies it. */
  float edge_t =
      glass_saturate((d - r->edge_start) / (r->edge_end - r->edge_start));
  float edge_opacity =
      glass_mixf(m->edge_opacity_start, m->edge_opacity_end, edge_t);
  float keep = 1.0f - edge_opacity;

  /* Pass 5: rim light. Key and fill are two directions; `spread` widens the
   * key lobe, `shimmer` sweeps it along the rim over time. */
  float lit = glass_saturate(nx * r->key_x + ny * r->key_y);
  float lit_fill = glass_saturate(nx * r->fill_x + ny * r->fill_y);
  float sweep = 1.0f;
  if (m->shimmer > 0.0f) {
    float phase = atan2f(ny, nx) - r->shimmer_phase;
    sweep = glass_saturate(0.5f + 0.5f * cosf(phase));
    sweep = glass_mixf(1.0f, sweep, m->shimmer);
  }
  float key_factor = glass_key_sdf_factor(d, 1.0f, nx, ny, r->key_x, r->key_y,
                                           m->key_height * r->scale,
                                           glass_saturate(m->key_spread),
                                           m->key_curve_amount,
                                           m->key_offset * r->scale);
  float key_light = glass_saturate(m->key_highlight) * key_factor * sweep;
  float fill_band = glass_saturate(1.0f - depth / glass_maxf(m->fill_height * r->scale,
                                                             0.8f));
  float fill_light =
      glass_saturate(m->fill_highlight) * fill_band * (0.35f + 0.65f * lit_fill);
  float edge_light = glass_saturate(m->edge_light) * rim2 * (0.45f + 0.55f * lit);

  float light = glass_saturate(key_light + fill_light + edge_light);
  red = glass_mixf(red, 1.0f, light * 0.94f);
  green = glass_mixf(green, 1.0f, light * 0.96f);
  blue = glass_mixf(blue, 1.0f, light);

  /* Pass 6: shadows. The ring shadow hugs the rim on the side away from the
   * key light; the inner shadow darkens the band under the top edge. */
  float shadow_side = glass_saturate(-ny + 0.35f);
  if (m->ring_shadow > 0.0f) {
    float offset = r->ring_offset_px + m->ring_shadow_offset_x * nx * r->scale;
    float band = glass_saturate(
        1.0f - fabsf(depth + offset) /
                   glass_maxf(m->ring_shadow_width * r->scale, 0.5f));
    band *= glass_saturate(1.0f - glass_maxf(depth, 0.0f) /
                                     glass_maxf((m->ring_shadow_width +
                                                 m->ring_shadow_height) *
                                                    r->scale,
                                                0.5f));
    float dark = glass_saturate(m->ring_shadow) * band * shadow_side *
                 glass_saturate(1.0f - m->key_highlight * 0.4f);
    red *= 1.0f - dark;
    green *= 1.0f - dark;
    blue *= 1.0f - dark;
  }
  if (m->shadow_opacity > 0.0f) {
    float band = glass_saturate(
        1.0f - glass_maxf(depth + r->shadow_offset_px + m->shadow_offset_x * nx,
                          0.0f) /
                   glass_maxf(m->shadow_height * r->scale, 0.5f));
    float dark = glass_saturate(m->shadow_opacity) * band * shadow_side;
    red *= 1.0f - dark;
    green *= 1.0f - dark;
    blue *= 1.0f - dark;
  }
  if (m->dark_specular > 0.0f) {
    float dark = glass_saturate(m->dark_specular) * line * (1.0f - lit);
    red *= 1.0f - dark;
    green *= 1.0f - dark;
    blue *= 1.0f - dark;
  }

  /* Pass 7: alpha. The face fades where the edge ramp rises (the recovered
   * `1 - edge_opacity` multiplier); the rim keeps its own opacity so the line
   * stays visible on a bright backdrop. */
  float face = glass_saturate(m->face_opacity) * keep;
  float rim_alpha = edge_opacity * 0.55f + glass_saturate(m->edge_light) * line * 0.45f;
  float alpha = glass_saturate(face + rim_alpha) * coverage * r->opacity;
  if (alpha <= 0.0001f) return;

  /* Premultiplied: colour is clamped to the alpha it carries. */
  float r_out = glass_saturate(red) * alpha;
  float g_out = glass_saturate(green) * alpha;
  float b_out = glass_saturate(blue) * alpha;
  out[0] = (unsigned char)(b_out * 255.0f + 0.5f);
  out[1] = (unsigned char)(g_out * 255.0f + 0.5f);
  out[2] = (unsigned char)(r_out * 255.0f + 0.5f);
  out[3] = (unsigned char)(alpha * 255.0f + 0.5f);
}

/* ------------------------------------------------------------- render -- */

typedef struct {
  Resolved resolved;
  const GlassShape *shape;
  int width, height;
  float origin_x, origin_y;
  float opacity;
  float x, y, w, h, radius;
  int rounded;
  unsigned char *out;
} RenderJob;

static void render_row(void *data, int row) {
  RenderJob *job = (RenderJob *)data;
  for (int x = 0; x < job->width; x++) {
    float d, nx, ny, coverage, sx, sy;
    if (job->rounded) {
      float px = (float)x + 0.5f, py = (float)row + 0.5f;
      float cx = job->w * 0.5f, cy = job->h * 0.5f;
      float radius = job->radius;
      if (radius > job->w * 0.5f) radius = job->w * 0.5f;
      if (radius > job->h * 0.5f) radius = job->h * 0.5f;
      float qx = fabsf(px - cx) - (job->w * 0.5f - radius);
      float qy = fabsf(py - cy) - (job->h * 0.5f - radius);
      float mx = qx > 0.0f ? qx : 0.0f;
      float my = qy > 0.0f ? qy : 0.0f;
      float length = sqrtf(mx * mx + my * my);
      d = length + fminf(fmaxf(qx, qy), 0.0f) - radius;
      if (length > 0.0001f) {
        nx = (px < cx ? -1.0f : 1.0f) * mx / length;
        ny = (py < cy ? -1.0f : 1.0f) * my / length;
      } else if (qx > qy) {
        nx = px < cx ? -1.0f : 1.0f;
        ny = 0.0f;
      } else {
        nx = 0.0f;
        ny = py < cy ? -1.0f : 1.0f;
      }
      coverage = glass_saturate(0.5f - d);
      sx = job->x + px;
      sy = job->y + py;
    } else {
      coverage = (float)job->shape->coverage[(size_t)row * job->width + x] / 255.0f;
      if (coverage <= 0.0f) continue;
      d = job->shape->sdf[(size_t)row * job->width + x];
      float gx = x > 0 ? job->shape->sdf[(size_t)row * job->width + x - 1] : d;
      float gx2 =
          x + 1 < job->width ? job->shape->sdf[(size_t)row * job->width + x + 1] : d;
      float gy = row > 0 ? job->shape->sdf[(size_t)(row - 1) * job->width + x] : d;
      float gy2 = row + 1 < job->height
                      ? job->shape->sdf[(size_t)(row + 1) * job->width + x]
                      : d;
      nx = gx2 - gx;
      ny = gy2 - gy;
      float length = sqrtf(nx * nx + ny * ny);
      if (length > 0.0001f) {
        nx /= length;
        ny /= length;
      } else {
        nx = 0.0f;
        ny = -1.0f;
      }
      sx = job->origin_x + ((float)x + 0.5f) * job->shape->mask_scale;
      sy = job->origin_y + ((float)row + 0.5f) * job->shape->mask_scale;
    }
    if (coverage <= 0.0f) continue;
    shade_point(&job->resolved, d, nx, ny, sx, sy, coverage,
                job->out + ((size_t)row * job->width + x) * 4);
  }
}

static const unsigned char *finest_sharp(const GlassBackdrop *backdrop) {
  if (backdrop->sharp) return backdrop->sharp;
  if (backdrop->frost && backdrop->frost->ready) return backdrop->frost->pixels[0];
  return backdrop->pixels;
}

static int render_job(const GlassMaterial *material, const GlassBackdrop *backdrop,
                      const GlassAdapter *adapter, RenderJob *job,
                      GlassImage *image) {
  if (!material || !backdrop || !image || !material->enabled) return 0;
  if (!finest_sharp(backdrop)) return 0;
  if (job->width < 1 || job->height < 1 || job->width > 4096 ||
      job->height > 4096)
    return 0;
  memset(image, 0, sizeof *image);
  float scale = glass_material_scale((float)backdrop->surface_height);
  float thickness = 0.0f, cap_height = 0.0f;
  if (job->shape) {
    thickness = job->shape->thickness;
    cap_height = job->shape->height_px;
  } else {
    thickness = glass_maxf(glass_maxf(job->w, job->h) * 0.10f, 1.0f);
    cap_height = glass_maxf(job->h, 1.0f);
  }
  /* A resolved copy carries the size-dependent lengths; the caller's material
   * keeps the authored values. */
  const GlassMaterial *sized = material;
  GlassMaterial resolved_copy;
  if (!material->resolved) {
    if (material->recipe == GLASS_RECIPE_TEXT)
      glass_material_for_text(&resolved_copy, material, thickness, cap_height);
    else
      glass_material_for_surface(&resolved_copy, material, job->w, job->h,
                                 GLASS_STATE_IDLE);
    sized = &resolved_copy;
  }
  resolve(&job->resolved, sized, backdrop, scale, thickness, cap_height);
  job->resolved.opacity = glass_saturate(job->opacity);

  unsigned char *pixels =
      (unsigned char *)glass_alloc(adapter, (size_t)job->width * job->height * 4);
  if (!pixels) return 0;
  memset(pixels, 0, (size_t)job->width * job->height * 4);
  job->out = pixels;
  glass_rows(adapter, job->height, render_row, job);
  image->owner = adapter;
  image->pixels = pixels;
  image->width = job->width;
  image->height = job->height;
  return 1;
}

int glass_render_shape(const GlassMaterial *material, const GlassBackdrop *backdrop,
                       const GlassAdapter *adapter, const GlassShape *shape,
                       float origin_x, float origin_y, float opacity,
                       GlassImage *image) {
  if (!shape) return 0;
  RenderJob job;
  memset(&job, 0, sizeof job);
  job.shape = shape;
  job.width = shape->width;
  job.height = shape->height;
  job.origin_x = origin_x;
  job.origin_y = origin_y;
  job.opacity = opacity;
  return render_job(material, backdrop, adapter, &job, image);
}

int glass_render_round_rect(const GlassMaterial *material,
                            const GlassBackdrop *backdrop,
                            const GlassAdapter *adapter, float x, float y,
                            float width, float height, float radius, float opacity,
                            GlassImage *image) {
  if (width < 1.0f || height < 1.0f) return 0;
  RenderJob job;
  memset(&job, 0, sizeof job);
  job.rounded = 1;
  job.width = (int)ceilf(width);
  job.height = (int)ceilf(height);
  job.x = x;
  job.y = y;
  job.w = width;
  job.h = height;
  job.radius = radius;
  job.opacity = opacity;
  return render_job(material, backdrop, adapter, &job, image);
}

/* ------------------------------------------------------------- renderer -- */

typedef struct {
  int used;
  int kind; /* 0 = shape, 1 = round rect */
  unsigned long long shape_key;
  unsigned long long material_hash;
  unsigned version;
  int width, height;
  float x, y, w, h, radius;
  float opacity;
  unsigned long long stamp;
  GlassImage image;
} GlassCacheEntry;

struct GlassRenderer {
  const GlassAdapter *adapter;
  GlassBackdrop backdrop;
  int has_backdrop;
  unsigned version;
  unsigned long long stamp;
  GlassCacheEntry entries[GLASS_CACHE_SLOTS];
};

GlassRenderer *glass_renderer_create(const GlassAdapter *adapter) {
  GlassRenderer *renderer = (GlassRenderer *)glass_alloc(adapter, sizeof *renderer);
  if (!renderer) return NULL;
  memset(renderer, 0, sizeof *renderer);
  renderer->adapter = adapter;
  return renderer;
}

void glass_renderer_destroy(GlassRenderer *renderer) {
  if (!renderer) return;
  for (int i = 0; i < GLASS_CACHE_SLOTS; i++)
    glass_release(renderer->adapter, renderer->entries[i].image.pixels);
  glass_release(renderer->adapter, renderer);
}

void glass_renderer_set_backdrop(GlassRenderer *renderer,
                                 const GlassBackdrop *backdrop, unsigned version) {
  if (!renderer || !backdrop) return;
  renderer->backdrop = *backdrop;
  renderer->has_backdrop = 1;
  renderer->version = version;
}

static int same_float(float a, float b) { return fabsf(a - b) < 0.01f; }

static GlassCacheEntry *renderer_lookup(GlassRenderer *renderer, int kind,
                                        unsigned long long shape_key,
                                        unsigned long long material_hash, int width,
                                        int height, float x, float y, float w,
                                        float h, float radius, float opacity) {
  for (int i = 0; i < GLASS_CACHE_SLOTS; i++) {
    GlassCacheEntry *entry = &renderer->entries[i];
    if (!entry->used || entry->kind != kind) continue;
    if (entry->shape_key == shape_key && entry->material_hash == material_hash &&
        entry->version == renderer->version && entry->width == width &&
        entry->height == height && same_float(entry->x, x) &&
        same_float(entry->y, y) && same_float(entry->w, w) &&
        same_float(entry->h, h) && same_float(entry->radius, radius) &&
        same_float(entry->opacity, opacity))
      return entry;
  }
  return NULL;
}

static GlassCacheEntry *renderer_slot(GlassRenderer *renderer) {
  GlassCacheEntry *oldest = &renderer->entries[0];
  for (int i = 0; i < GLASS_CACHE_SLOTS; i++) {
    GlassCacheEntry *entry = &renderer->entries[i];
    if (!entry->used) return entry;
    if (entry->stamp < oldest->stamp) oldest = entry;
  }
  return oldest;
}

static const GlassImage *renderer_store(GlassRenderer *renderer,
                                        GlassCacheEntry *slot, int kind,
                                        unsigned long long shape_key,
                                        unsigned long long material_hash,
                                        float x, float y, float w, float h,
                                        float radius, float opacity,
                                        GlassImage *rendered) {
  glass_release(renderer->adapter, slot->image.pixels);
  slot->image = *rendered;
  slot->used = 1;
  slot->kind = kind;
  slot->shape_key = shape_key;
  slot->material_hash = material_hash;
  slot->version = renderer->version;
  slot->width = rendered->width;
  slot->height = rendered->height;
  slot->x = x;
  slot->y = y;
  slot->w = w;
  slot->h = h;
  slot->radius = radius;
  slot->opacity = opacity;
  slot->stamp = ++renderer->stamp;
  rendered->pixels = NULL;
  return &slot->image;
}

const GlassImage *glass_renderer_shape(GlassRenderer *renderer,
                                       const GlassMaterial *material,
                                       const GlassShape *shape, float origin_x,
                                       float origin_y, unsigned long long shape_key) {
  if (!renderer || !renderer->has_backdrop || !material || !shape) return NULL;
  unsigned long long material_hash = glass_material_hash(material);
  GlassCacheEntry *hit =
      renderer_lookup(renderer, 0, shape_key, material_hash, shape->width,
                      shape->height, origin_x, origin_y, 0.0f, 0.0f, 0.0f, 1.0f);
  if (hit) {
    hit->stamp = ++renderer->stamp;
    return &hit->image;
  }
  GlassImage rendered;
  if (!glass_render_shape(material, &renderer->backdrop, renderer->adapter, shape,
                          origin_x, origin_y, 1.0f, &rendered))
    return NULL;
  hit = renderer_slot(renderer);
  return renderer_store(renderer, hit, 0, shape_key, material_hash, origin_x,
                        origin_y, 0.0f, 0.0f, 0.0f, 1.0f, &rendered);
}

const GlassImage *glass_renderer_round_rect(GlassRenderer *renderer,
                                            const GlassMaterial *material, float x,
                                            float y, float width, float height,
                                            float radius, float opacity,
                                            unsigned long long shape_key) {
  if (!renderer || !renderer->has_backdrop || !material) return NULL;
  unsigned long long material_hash = glass_material_hash(material);
  int pixel_w = (int)ceilf(width);
  int pixel_h = (int)ceilf(height);
  GlassCacheEntry *hit = renderer_lookup(renderer, 1, shape_key, material_hash,
                                         pixel_w, pixel_h, x, y, width, height,
                                         radius, opacity);
  if (hit) {
    hit->stamp = ++renderer->stamp;
    return &hit->image;
  }
  GlassImage rendered;
  if (!glass_render_round_rect(material, &renderer->backdrop, renderer->adapter, x,
                               y, width, height, radius, opacity, &rendered))
    return NULL;
  hit = renderer_slot(renderer);
  return renderer_store(renderer, hit, 1, shape_key, material_hash, x, y, width,
                        height, radius, opacity, &rendered);
}
