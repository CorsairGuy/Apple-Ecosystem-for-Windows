/* Checks the glass library without a window, a GDI+ context or a decoder. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "glass.h"

static int failures;

static void check(int condition, const char *label) {
  if (condition) {
    printf("PASS %s\n", label);
  } else {
    printf("FAIL %s\n", label);
    failures++;
  }
}

static unsigned char *gradient(int width, int height) {
  unsigned char *pixels = (unsigned char *)malloc((size_t)width * height * 4);
  for (int y = 0; y < height; y++)
    for (int x = 0; x < width; x++) {
      unsigned char *pixel = pixels + ((size_t)y * width + x) * 4;
      pixel[0] = (unsigned char)(64 + x * 128 / (width - 1));
      pixel[1] = (unsigned char)(y * 255 / (height - 1));
      pixel[2] = (unsigned char)(32 + (x * 3 + y) * 90 / (width + height));
      pixel[3] = 255;
    }
  return pixels;
}

static int premultiplied(const GlassImage *image) {
  for (int y = 0; y < image->height; y++)
    for (int x = 0; x < image->width; x++) {
      const unsigned char *pixel =
          image->pixels + ((size_t)y * image->width + x) * 4;
      if (pixel[0] > pixel[3] + 1 || pixel[1] > pixel[3] + 1 ||
          pixel[2] > pixel[3] + 1)
        return 0;
    }
  return 1;
}

static unsigned long long difference(const GlassImage *a, const GlassImage *b) {
  if (a->width != b->width || a->height != b->height) return ~0ull;
  size_t bytes = (size_t)a->width * a->height * 4;
  unsigned long long sum = 0;
  for (size_t i = 0; i < bytes; i++) {
    int delta = (int)a->pixels[i] - (int)b->pixels[i];
    sum += (unsigned long long)(delta < 0 ? -delta : delta);
  }
  return sum;
}

static void fill_circle(unsigned char *coverage, int size) {
  for (int y = 0; y < size; y++)
    for (int x = 0; x < size; x++) {
      float dx = (float)x - (size - 1) * 0.5f;
      float dy = (float)y - (size - 1) * 0.5f;
      float distance = sqrtf(dx * dx + dy * dy);
      float edge = (float)(size / 2 - 2) - distance;
      float value = edge < 0.0f ? 0.0f : (edge > 1.0f ? 1.0f : edge);
      coverage[y * size + x] = (unsigned char)(value * 255.0f);
    }
}

/* An annulus with an 8 px wall: the measured stroke thickness has to match it. */
static void fill_ring(unsigned char *coverage, int size) {
  float outer = size * 0.5f - 2.0f;
  float inner = outer - 8.0f;
  for (int y = 0; y < size; y++)
    for (int x = 0; x < size; x++) {
      float dx = (float)x - (size - 1) * 0.5f;
      float dy = (float)y - (size - 1) * 0.5f;
      float distance = sqrtf(dx * dx + dy * dy);
      float wall = fminf(outer - distance, distance - inner);
      float value = wall < 0.0f ? 0.0f : (wall > 1.0f ? 1.0f : wall);
      coverage[y * size + x] = (unsigned char)(value * 255.0f);
    }
}

/* A neutral material: only the face pass, so a channel check is unambiguous. */
static void neutral(GlassMaterial *material, int recipe) {
  glass_material_init(material, GLASS_STYLE_FROSTED);
  material->recipe = recipe;
  material->face_opacity = 1.0f;
  material->fill_opacity = 0.0f;
  material->white = 0.0f;
  material->tint_opacity = 0.0f;
  material->saturation = 1.0f;
  material->contrast = 1.0f;
  material->brightness = 0.0f;
  material->holding_tone = 0.0f;
  material->edge_light = 0.0f;
  material->key_highlight = 0.0f;
  material->fill_highlight = 0.0f;
  material->ring_shadow = 0.0f;
  material->shadow_opacity = 0.0f;
  material->dark_specular = 0.0f;
  material->edge_clarity = 0.0f;
  material->edge_bleed = 0.0f;
  material->edge_opacity_start = 0.0f;
  material->edge_opacity_end = 0.0f;
  material->aberration_amount = 0.0f;
  material->inner_refraction_amount = 0.0f;
  material->outer_refraction_amount = 0.0f;
  material->blur_alpha[0] = 0.0f;
  material->blur_alpha[1] = 1.0f;
  material->blur_alpha[2] = 0.0f;
  material->blur_alpha[3] = 0.0f;
  material->blur_dist[0] = material->blur_dist[1] = 0.0f;
  material->blur_dist[2] = material->blur_dist[3] = 0.0f;
  material->height_curve = 0.0f;
  material->size_gain = 0.0f;
}

int main(void) {
  const GlassAdapter *cpu = glass_adapter_cpu();
  GlassMaterial frosted, clear, legacy, aod;
  glass_material_init(&frosted, GLASS_STYLE_FROSTED);
  glass_material_init(&clear, GLASS_STYLE_CLEAR);
  glass_material_init(&legacy, GLASS_STYLE_LEGACY);
  glass_material_init(&aod, GLASS_STYLE_AOD);
  check(frosted.recipe == GLASS_RECIPE_TEXT && clear.recipe == GLASS_RECIPE_SURFACE,
        "presets pick the text and surface recipes");
  check(legacy.face_opacity > frosted.face_opacity,
        "legacy keeps a flatter, more opaque face");
  check(aod.face_opacity < frosted.face_opacity, "AOD dims the face");
  check(clear.inner_refraction_amount > frosted.inner_refraction_amount,
        "clear controls bend more than frosted text");
  check(clear.edge_clarity > frosted.edge_clarity, "clear shows more sharp edge");
  check(frosted.blur_dist[3] > frosted.blur_dist[0],
        "the four blur levels sit at four distances");
  check(frosted.edge_start < 0.0f && frosted.edge_end > frosted.edge_start,
        "the text edge ramp runs inward from the rim");

  check(glass_material_set(&clear, "blur_radius", "44") == 1 &&
            clear.blur_radius == 44.0f,
        "material_set updates a known key");
  check(glass_material_set(&clear, "face_opacity", "5") == 1 &&
            clear.face_opacity == 1.0f,
        "material_set clamps opacity");
  check(glass_material_set(&clear, "blur", "17") == 1 &&
            clear.blur_radius == 17.0f,
        "material_set keeps the old blur alias");
  check(glass_material_set(&clear, "tint", "336699") == 1 &&
            clear.tint == 0x336699u,
        "material_set parses a tint");
  check(glass_material_set(&clear, "nonsense", "1") == 0,
        "material_set rejects an unknown key");
  char text[32];
  check(glass_material_get(&clear, "blur_radius", text, sizeof text) == 1 &&
            !strcmp(text, "17.0000"),
        "material_get reads back a value");
  check(glass_material_get(&clear, "nonsense", text, sizeof text) == 0,
        "material_get rejects an unknown key");
  check(glass_material_set(&clear, "edge_opacity_end", "0.25") == 1 &&
            clear.edge_opacity_end == 0.25f,
        "the edge opacity end is writable");
  check(glass_material_set(&clear, "key_height", "3.5") == 1 &&
            clear.key_height == 3.5f,
        "the key highlight height is writable");
  check(glass_material_hash(&frosted) != glass_material_hash(&clear),
        "material hash separates the presets");
  /* The parser checks above changed the clear profile; start from the preset
   * again for the render checks. */
  glass_material_init(&clear, GLASS_STYLE_CLEAR);
  glass_material_init(&frosted, GLASS_STYLE_FROSTED);

  check(glass_material_scale(1080.0f) == 1.0f, "scale is 1 at 1080p");
  check(glass_material_scale(540.0f) == 0.6f, "scale is clamped at the bottom");
  check(glass_material_scale(2160.0f) == 2.0f, "scale follows a taller surface");

  const int width = 96, height = 64;
  unsigned char *backdrop_pixels = gradient(width, height);
  GlassFrost frost;
  memset(&frost, 0, sizeof frost);
  check(glass_frost_prepare(&frost, cpu, backdrop_pixels, width, height, 1920, 30.0f, 7),
        "frost_prepare builds four levels");
  check(frost.width == width && frost.height == height && frost.radius >= 1,
        "frost keeps the frame size and a positive radius");
  int levels_differ = 0;
  for (size_t i = 0; i < (size_t)width * height * 4; i += 4)
    if (frost.pixels[0][i] != frost.pixels[3][i]) levels_differ = 1;
  check(levels_differ, "the four frost levels are not the same picture");
  int changed = 0;
  for (size_t i = 0; i < (size_t)width * height * 4; i += 4)
    if (frost.pixels[1][i] != backdrop_pixels[i]) changed = 1;
  check(changed, "frost differs from the source");
  check(glass_frost_prepare(&frost, cpu, backdrop_pixels, width, height, 1920,
                            30.0f, 7) == 1,
        "an unchanged frost is reused");
  check(glass_frost_prepare(&frost, cpu, backdrop_pixels, width, height, 1920,
                            30.0f, 8) == 1,
        "a new frame rebuilds the frost");

  GlassBackdrop backdrop;
  memset(&backdrop, 0, sizeof backdrop);
  backdrop.pixels = frost.pixels[1];
  backdrop.sharp = backdrop_pixels;
  backdrop.frost = &frost;
  backdrop.width = width;
  backdrop.height = height;
  backdrop.surface_width = 1920;
  backdrop.surface_height = 1080;
  backdrop.veil = 1.0f;
  backdrop.lift = 0.0f;

  const int mask = 96;
  unsigned char *coverage = (unsigned char *)calloc((size_t)mask * mask, 1);
  fill_circle(coverage, mask);
  GlassShape *shape = glass_shape_create(cpu, coverage, mask, mask, 1.0f);
  check(shape != NULL, "shape builds a distance field");
  float thickness = 0.0f, cap = 0.0f;
  glass_shape_metrics(shape, &thickness, &cap);
  check(thickness > 40.0f && cap >= 88.0f,
        "a 92 px disc measures as a thick, tall shape");

  unsigned char *ring = (unsigned char *)calloc((size_t)mask * mask, 1);
  fill_ring(ring, mask);
  GlassShape *ring_shape = glass_shape_create(cpu, ring, mask, mask, 1.0f);
  float ring_thickness = 0.0f;
  glass_shape_metrics(ring_shape, &ring_thickness, NULL);
  check(ring_thickness > 5.0f && ring_thickness < 12.0f,
        "an 8 px ring measures close to its wall");

  GlassMaterial flat;
  neutral(&flat, GLASS_RECIPE_TEXT);
  GlassImage image;
  check(glass_render_shape(&flat, &backdrop, cpu, shape, 100.0f, 100.0f, 1.0f,
                           &image) == 1,
        "render_shape draws a shape");
  check(image.width == mask && image.height == mask, "the image keeps the mask size");
  check(premultiplied(&image), "the result is premultiplied BGRA");

  /* Red backdrop: only the red channel may survive. A swapped op would leave
   * blue dominant. */
  unsigned char red[4 * 64 * 64];
  for (int i = 0; i < 64 * 64; i++) {
    red[i * 4 + 0] = 0;
    red[i * 4 + 1] = 0;
    red[i * 4 + 2] = 255;
    red[i * 4 + 3] = 255;
  }
  GlassBackdrop red_backdrop = backdrop;
  red_backdrop.width = 64;
  red_backdrop.height = 64;
  red_backdrop.sharp = red;
  red_backdrop.pixels = red;
  red_backdrop.frost = NULL;
  const unsigned char *center =
      image.pixels + ((size_t)(mask / 2) * mask + mask / 2) * 4;
  /* The disc is drawn from the gradient; sample its middle for the alpha. */
  check(center[3] > 200, "the face is opaque when asked for full opacity");
  glass_image_free(&image);

  GlassImage red_image;
  check(glass_render_shape(&flat, &red_backdrop, cpu, shape, 0.0f, 0.0f, 1.0f,
                           &red_image) == 1,
        "render on a red backdrop");
  const unsigned char *red_center =
      red_image.pixels + ((size_t)(mask / 2) * mask + mask / 2) * 4;
  check(red_center[2] > 230 && red_center[0] < 20,
        "a red backdrop comes out red, not blue");
  glass_image_free(&red_image);

  /* Opacity is a real multiplier: zero leaves nothing. */
  GlassImage faint;
  check(glass_render_shape(&flat, &backdrop, cpu, shape, 0.0f, 0.0f, 0.0f, &faint) ==
            1,
        "render accepts a zero opacity");
  int empty = 1;
  for (size_t i = 3; i < (size_t)mask * mask * 4; i += 4)
    if (faint.pixels[i] != 0) empty = 0;
  check(empty, "a zero opacity draws nothing");
  glass_image_free(&faint);

  /* Every recovered edge parameter changes the pixels it names. */
  GlassMaterial edge = flat;
  GlassImage before, after;
  check(glass_render_shape(&edge, &backdrop, cpu, shape, 0.0f, 0.0f, 1.0f, &before) == 1,
        "render before the edge change");
  edge.edge_opacity_start = 0.1f;
  edge.edge_opacity_end = 0.8f;
  edge.edge_end = edge.edge_start * 0.25f;
  check(glass_render_shape(&edge, &backdrop, cpu, shape, 0.0f, 0.0f, 1.0f, &after) == 1,
        "render after the edge change");
  check(difference(&before, &after) > 0, "edge_end reaches the pixels");
  glass_image_free(&after);
  edge = flat;
  edge.edge_opacity_start = 0.5f;
  edge.edge_opacity_end = 0.9f;
  check(glass_render_shape(&edge, &backdrop, cpu, shape, 0.0f, 0.0f, 1.0f, &after) == 1,
        "render with an edge opacity ramp");
  check(difference(&before, &after) > 0,
        "edge_opacity_start and edge_opacity_end reach the pixels");
  glass_image_free(&after);
  glass_image_free(&before);

  /* Vary only the end of an ascending distance ramp. An earlier clamp
   * replaced both values with the same endpoint, making this setting inert. */
  edge = flat;
  edge.recipe = GLASS_RECIPE_TEXT;
  edge.edge_start = -0.20f;
  edge.edge_end = -0.05f;
  edge.edge_opacity_start = 0.0f;
  edge.edge_opacity_end = 1.0f;
  check(glass_render_shape(&edge, &backdrop, cpu, shape, 0.0f, 0.0f, 1.0f, &before) == 1,
        "render ascending edge ramp");
  edge.edge_end = -0.10f;
  check(glass_render_shape(&edge, &backdrop, cpu, shape, 0.0f, 0.0f, 1.0f, &after) == 1,
        "render narrower ascending edge ramp");
  check(difference(&before, &after) > 0, "edge endpoint changes ramp independently");
  glass_image_free(&after);
  glass_image_free(&before);

  GlassMaterial lens = flat;
  lens.recipe = GLASS_RECIPE_SURFACE;
  lens.inner_refraction_amount = 20.0f;
  lens.edge_clarity = 1.0f;
  lens.edge_start = -20.0f;
  lens.edge_end = -4.0f;
  lens.blur_radius = 40.0f;
  check(glass_render_shape(&lens, &backdrop, cpu, shape, 0.0f, 0.0f, 1.0f, &before) == 1,
        "render with a lens");
  lens.inner_refraction_amount = 0.0f;
  check(glass_render_shape(&lens, &backdrop, cpu, shape, 0.0f, 0.0f, 1.0f, &after) == 1,
        "render without a lens");
  check(difference(&before, &after) > 200, "refraction moves the backdrop");
  glass_image_free(&after);
  glass_image_free(&before);

  GlassMaterial key = flat;
  key.key_highlight = 1.0f;
  key.edge_light = 1.0f;
  check(glass_render_shape(&key, &backdrop, cpu, shape, 0.0f, 0.0f, 1.0f, &before) == 1,
        "render with the key highlight");
  key.key_highlight = 0.0f;
  key.edge_light = 0.0f;
  key.key_height = 40.0f;
  check(glass_render_shape(&key, &backdrop, cpu, shape, 0.0f, 0.0f, 1.0f, &after) == 1,
        "render without the key highlight");
  check(difference(&before, &after) > 100, "the key and edge light reach the pixels");
  glass_image_free(&after);
  glass_image_free(&before);

  GlassMaterial blur_a = flat;
  blur_a.blur_alpha[1] = 0.0f;
  blur_a.blur_alpha[3] = 1.0f;
  GlassMaterial blur_b = flat;
  blur_b.blur_alpha[1] = 1.0f;
  blur_b.blur_alpha[3] = 0.0f;
  GlassImage wide, tight;
  check(glass_render_shape(&blur_a, &backdrop, cpu, shape, 0.0f, 0.0f, 1.0f, &wide) == 1 &&
            glass_render_shape(&blur_b, &backdrop, cpu, shape, 0.0f, 0.0f, 1.0f,
                               &tight) == 1,
        "both blur mixes render");
  check(difference(&wide, &tight) > 0, "the four blur levels change the face");
  glass_image_free(&wide);
  glass_image_free(&tight);

  GlassMaterial sized_text, sized_surface;
  glass_material_for_text(&sized_text, &frosted, 12.0f, 300.0f);
  float thin_face = sized_text.face_opacity;
  glass_material_for_text(&sized_text, &frosted, 60.0f, 300.0f);
  check(thin_face > sized_text.face_opacity,
        "a thin stroke gets a stronger face than a thick one");
  check(sized_text.recipe == GLASS_RECIPE_TEXT, "the text recipe is stamped");
  glass_material_for_surface(&sized_surface, &clear, 120.0f, 40.0f, GLASS_STATE_IDLE);
  float idle_face = sized_surface.face_opacity;
  glass_material_for_surface(&sized_surface, &clear, 120.0f, 40.0f,
                             GLASS_STATE_PRESSED);
  check(sized_surface.face_opacity > idle_face,
        "a pressed control has a stronger face");
  check(sized_surface.recipe == GLASS_RECIPE_SURFACE,
        "the surface recipe is stamped");

  /* The renderer caches by shape, material and origin, so an animated glyph
   * re-renders only when it asks for a new position. */
  GlassRenderer *renderer = glass_renderer_create(cpu);
  glass_renderer_set_backdrop(renderer, &backdrop, 7);
  const GlassImage *first = glass_renderer_shape(renderer, &frosted, shape, 10.0f,
                                                 20.0f, 0x1234);
  const GlassImage *again = glass_renderer_shape(renderer, &frosted, shape, 10.0f,
                                                 20.0f, 0x1234);
  const GlassImage *moved = glass_renderer_shape(renderer, &frosted, shape, 10.0f,
                                                 26.0f, 0x1234);
  check(first && again && first == again, "an unchanged shape is a cache hit");
  check(moved && moved != first, "a moved shape samples the backdrop again");

  check(glass_render_round_rect(&clear, &backdrop, cpu, 10.0f, 10.0f, 120.0f, 44.0f,
                                22.0f, 1.0f, &image) == 1,
        "a rounded control renders");
  check(premultiplied(&image), "the control is premultiplied BGRA");
  const unsigned char *control_center =
      image.pixels + ((size_t)(image.height / 2) * image.width + image.width / 2) * 4;
  check(control_center[3] > 0 && control_center[3] < 255,
        "a clear control stays translucent");
  glass_image_free(&image);
  const GlassImage *control = glass_renderer_round_rect(renderer, &clear, 10.0f,
                                                        10.0f, 120.0f, 44.0f,
                                                        22.0f, 1.0f, 0x99);
  const GlassImage *control_again = glass_renderer_round_rect(
      renderer, &clear, 10.0f, 10.0f, 120.0f, 44.0f, 22.0f, 1.0f, 0x99);
  check(control && control == control_again, "an unchanged control is a cache hit");

  /* Interaction states and the spring between them. The deltas themselves are
   * authored, so these checks pin the direction of each state, not a value. */
  GlassMaterial idle_state, disabled_state, pressed_state, deep_state, focus_state;
  glass_material_for_surface(&idle_state, &clear, 120.0f, 44.0f, GLASS_STATE_IDLE);
  glass_material_for_surface(&disabled_state, &clear, 120.0f, 44.0f,
                             GLASS_STATE_DISABLED);
  glass_material_for_surface(&pressed_state, &clear, 120.0f, 44.0f,
                             GLASS_STATE_PRESSED);
  glass_material_for_surface(&deep_state, &clear, 120.0f, 44.0f,
                             GLASS_STATE_DEEPLY_PRESSED);
  glass_material_for_surface(&focus_state, &clear, 120.0f, 44.0f,
                             GLASS_STATE_FOCUS);
  check(disabled_state.face_opacity < idle_state.face_opacity &&
            disabled_state.saturation < idle_state.saturation,
        "disabled dims and desaturates the face");
  check(deep_state.face_opacity > pressed_state.face_opacity &&
            deep_state.key_highlight < pressed_state.key_highlight,
        "deeplyPressed presses harder than pressed");
  check(focus_state.ring_shadow > idle_state.ring_shadow,
        "focus strengthens the ring shadow");

  GlassInteractionTiming timing;
  glass_interaction_timing_init(&timing);
  check(timing.duration > 0.0f && timing.bounce > 0.0f &&
            timing.bounce < 1.0f,
        "the spring stays in the recovered 0..1 bounce range");
  check(glass_interaction_delay(&timing, 0.0f) == timing.min_delay,
        "nearly no travel takes the minimum delay");
  check(glass_interaction_delay(&timing, 1000.0f) == timing.max_delay,
        "a long travel is capped by max_delay");

  GlassStateTransition transition;
  glass_state_transition_begin(&transition, GLASS_STATE_IDLE,
                               GLASS_STATE_ROLLOVER, 10.0, 0.0f, &timing);
  check(glass_state_transition_progress(&transition, 10.0, &timing) == 0.0f,
        "a fresh transition starts at the from state");
  check(glass_state_transition_progress(&transition, 10.0 + timing.duration,
                                        &timing) == 1.0f,
        "the transition settles at 1 after its duration");
  GlassStateTransition travelling;
  glass_state_transition_begin(&travelling, GLASS_STATE_IDLE, GLASS_STATE_PRESSED,
                               20.0, 100.0f, &timing);
  check(glass_state_transition_progress(&travelling, 20.001, &timing) == 0.0f,
        "travel delays the transition in seconds");
  float middle = glass_state_transition_progress(&travelling, 20.0 + 0.2,
                                                 &timing);
  check(middle > 0.0f && middle <= 1.0f, "the spring blend stays in 0..1");
  GlassStateTransition same;
  glass_state_transition_begin(&same, GLASS_STATE_IDLE, GLASS_STATE_IDLE, 0.0,
                               0.0f, &timing);
  check(glass_state_transition_progress(&same, 0.0, &timing) == 1.0f,
        "an unchanged state settles immediately");

  GlassMaterial blended;
  glass_material_blend(&blended, &idle_state, &disabled_state, 0.5f);
  check(blended.face_opacity > disabled_state.face_opacity &&
            blended.face_opacity < idle_state.face_opacity,
        "the blend sits between the two states");
  check(blended.recipe == idle_state.recipe && blended.enabled &&
            blended.tint == idle_state.tint,
        "the blend keeps the recipe, the enable flag and the tint");

  glass_renderer_destroy(renderer);
  glass_shape_free(shape);
  glass_shape_free(ring_shape);
  glass_frost_free(&frost);
  free(coverage);
  free(ring);
  free(backdrop_pixels);

  printf("%s: %d failure(s)\n", failures ? "FAILED" : "PASSED", failures);
  return failures ? 1 : 0;
}
