/* Explicit iOS TextSpec calculations recovered from DesignLibrary 27.2.
 * These functions do not select a recipe or configure the renderer. */
#ifndef GLASS_IOS_METRICS_H
#define GLASS_IOS_METRICS_H

typedef struct { double slope, intercept; } GlassIosLinearMap;
typedef struct { GlassIosLinearMap weight, height; } GlassIosDimensionsMap;
typedef struct {
  GlassIosDimensionsMap amount, height;
} GlassIosTextRefraction;
typedef struct { double height, amount; } GlassIosResolvedRefraction;

/* Ordinary subvariant branch of DesignLibrary 0x18c263234. The caller must
 * resolve the text height curve and any weight override before this call. */
GlassIosResolvedRefraction glass_ios_resolve_text_refraction_normal(
    const GlassIosTextRefraction *spec, double weight, double height);

/* Tagged-distance operation in DesignLibrary 0x18c0fae64; 0/1/2 denote
 * the observed binary tags. No V2 ordering correction is performed here. */
float glass_ios_resolve_blur_distance(unsigned tag, float value,
                                      int has_minimum, double minimum,
                                      int has_largest, double largest);

typedef struct { unsigned tag; float value; } GlassIosBlurDistance;
/* Indexed resolver, including the V2 fixed-neighbour adjustment observed in
 * 0x18c0f7bd4. Index must be in [0, 3]. */
float glass_ios_resolve_blur_distance_at(const GlassIosBlurDistance input[4],
                                        unsigned index, int v2,
                                        int has_minimum, double minimum,
                                        int has_largest, double largest);

typedef struct {
  float radius;
  float distances[4];
  float opacities[4];
  float opacity;
} GlassIosBlurParameters;

/* Constructs the populated Parameters.Blur value emitted by 0x18c105c0c.
 * This does not model its optional/default-elision branch. */
GlassIosBlurParameters glass_ios_resolve_text_blur(
    float radius, const GlassIosBlurDistance distances[4],
    const float opacities[4], int v2, int has_minimum, double minimum,
    int has_largest, double largest);

/* QuartzCore 0x184374890-0x1843748a4 converts four input opacities to
 * the base and three successive differences consumed by AIR blur ramps. */
void glass_ios_quartz_blur_alphas(const float opacities[4], float alphas[4]);

typedef struct { float shift, radius, lod; } GlassIosBackgroundBlur;
/* AIR background fragment 0x299-0x378. The three adjacent distance spans
 * must be nonzero; the caller must supply resolved QuartzCore uniforms. */
GlassIosBackgroundBlur glass_ios_background_blur(
    float signed_distance, float inner_amount, float inner_inverse_height,
    float blur_radius, const float alpha[4], const float distances[4]);

/* SwiftUI 27.2 underdamped Spring.value(target:initialVelocity:time:).
 * Supports duration > 0 and 0 < bounce < 1 only. Returns 1 on success;
 * critical/overdamped and invalid inputs return 0 and do not write result.
 * This is a displacement from zero; add the initial value at the caller. */
int glass_ios_spring_value_underdamped(double duration, double bounce,
                                      double target, double initial_velocity,
                                      double time, double *result);

#endif
