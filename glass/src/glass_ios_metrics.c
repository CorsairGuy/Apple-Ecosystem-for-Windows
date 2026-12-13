#include "glass_ios_metrics.h"
#include <math.h>

static double eval(GlassIosLinearMap map, double x) {
  return x * map.slope + map.intercept;
}

GlassIosResolvedRefraction glass_ios_resolve_text_refraction_normal(
    const GlassIosTextRefraction *spec, double weight, double height) {
  double h_weight = eval(spec->height.weight, weight);
  double h_height = eval(spec->height.height, height);
  double a_weight = eval(spec->amount.weight, weight);
  double a_height = eval(spec->amount.height, height);
  GlassIosResolvedRefraction result = {
      h_weight <= h_height ? h_height : h_weight,
      a_height < a_weight ? a_height : a_weight};
  return result;
}

float glass_ios_resolve_blur_distance(unsigned tag, float value,
                                      int has_minimum, double minimum,
                                      int has_largest, double largest) {
  if (tag == 0) return value;
  if (tag == 1) return -value * (float)(has_minimum ? minimum : 48.0);
  return value * (float)(has_largest ? largest : has_minimum ? minimum : 48.0);
}

float glass_ios_resolve_blur_distance_at(const GlassIosBlurDistance input[4],
                                        unsigned index, int v2,
                                        int has_minimum, double minimum,
                                        int has_largest, double largest) {
  float result = glass_ios_resolve_blur_distance(
      input[index].tag, input[index].value, has_minimum, minimum,
      has_largest, largest);
  if (!v2 || input[index].tag == 0) return result;
  for (unsigned i = index + 1; i < 4; ++i)
    if (input[i].tag == 0 && input[i].value < result) return input[i].value;
  for (unsigned i = 0; i < index; ++i)
    if (input[i].tag == 0 && input[i].value > result) return input[i].value;
  return result;
}

GlassIosBlurParameters glass_ios_resolve_text_blur(
    float radius, const GlassIosBlurDistance distances[4],
    const float opacities[4], int v2, int has_minimum, double minimum,
    int has_largest, double largest) {
  GlassIosBlurParameters out;
  out.radius = radius + radius;
  for (unsigned i = 0; i < 4; ++i) {
    out.distances[i] = glass_ios_resolve_blur_distance_at(
        distances, i, v2, has_minimum, minimum, has_largest, largest);
    out.opacities[i] = opacities[i];
  }
  out.opacity = 1.0f;
  return out;
}

void glass_ios_quartz_blur_alphas(const float opacities[4], float alphas[4]) {
  /* Use temporaries so the caller may pass the same array for input/output. */
  const float a = opacities[0], b = opacities[1];
  const float c = opacities[2], d = opacities[3];
  alphas[0] = a;
  alphas[1] = a - b;
  alphas[2] = b - c;
  alphas[3] = c - d;
}

static float saturate(float x) { return x < 0 ? 0 : x > 1 ? 1 : x; }

GlassIosBackgroundBlur glass_ios_background_blur(
    float d, float amount, float inverse_height, float blur_radius,
    const float alpha[4], const float distances[4]) {
  float t = saturate(-d * inverse_height);
  float shift = amount * (1.0f - saturate(sqrtf(t * (2.0f - t))));
  float shifted = d + shift;
  float sum = 0.0f;
  for (unsigned i = 0; i < 3; ++i) {
    float ramp = saturate((shifted - distances[i]) /
                          (distances[i + 1] - distances[i]));
    sum += alpha[i + 1] * ramp;
  }
  float radius = (alpha[0] - sum) * blur_radius;
  float lod_input = radius < 2.0f ? 1.0f + radius * 0.5f : radius;
  float lod = fmaxf(0.0f, log2f(lod_input));
  GlassIosBackgroundBlur out = {shift, radius, lod};
  return out;
}

int glass_ios_spring_value_underdamped(double duration, double bounce,
                                      double target, double initial_velocity,
                                      double time, double *result) {
  if (!result || !isfinite(duration) || !isfinite(bounce) ||
      !isfinite(target) || !isfinite(initial_velocity) || !isfinite(time) ||
      duration <= 0.0 || bounce <= 0.0 || bounce >= 1.0) return 0;
  if (time <= 0.0) { *result = 0.0; return 1; }
  const double tau = 6.283185307179586476925286766559;
  const double damping = 1.0 - bounce;
  const double omega = tau * sqrt(1.0 - damping * damping) / duration;
  const double decay = tau * damping / duration;
  const double wave = target * cos(omega * time) +
      ((decay * target - initial_velocity) / omega) * sin(omega * time);
  *result = target - wave * exp(-decay * time);
  return 1;
}
