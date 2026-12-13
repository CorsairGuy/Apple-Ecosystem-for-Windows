/* Checks the recovered iOS calculations against hand-computed values.
 *
 * Each case names the binary address it mirrors so a failure points at the
 * evidence. These tests do not prove the helpers are the active recipe; they
 * prove the transcription of the recovered branch.
 *
 * Build (Git Bash on Windows):
 *   gcc -O2 -o /tmp/glass-ios-test \
 *       glass/tests/glass-ios-test.c glass/src/glass_ios_metrics.c -lm
 */
#include <math.h>
#include <stdio.h>

#include "glass_ios_metrics.h"

static int failures;

static void check(int condition, const char *label) {
  if (condition) {
    printf("PASS %s\n", label);
  } else {
    printf("FAIL %s\n", label);
    failures++;
  }
}

static int near(double a, double b) { return fabs(a - b) < 1e-4; }

/* 0x18c263234: max over the height maps, min over the amount maps. */
static void test_refraction(void) {
  GlassIosTextRefraction spec = {
      .amount = {{-20.0, 0.0}, {0.0, -50.0}},
      .height = {{0.0, 6.0}, {0.0, 6.0}},
  };
  /* weight=0.5, height=1.0: height=max(6,6)=6; amount=min(-10,-50)=-50. */
  GlassIosResolvedRefraction r =
      glass_ios_resolve_text_refraction_normal(&spec, 0.5, 1.0);
  check(near(r.height, 6.0), "0x18c263234 height is max of the two maps");
  check(near(r.amount, -50.0), "0x18c263234 amount is min of the two maps");

  /* weight=3.0: amount map = -60, so min(-60,-50) = -60. */
  GlassIosResolvedRefraction r2 =
      glass_ios_resolve_text_refraction_normal(&spec, 3.0, 1.0);
  check(near(r2.amount, -60.0), "0x18c263234 amount follows the weight slope");
}

/* 0x18c0fae64: the three tagged distance formulas. */
static void test_blur_distance(void) {
  check(near(glass_ios_resolve_blur_distance(0, 4.0f, 1, 48.0, 0, 0.0), 4.0),
        "0x18c0fae64 tag 0 returns the value");
  check(near(glass_ios_resolve_blur_distance(1, 2.0f, 1, 10.0, 0, 0.0), -20.0),
        "0x18c0fae64 tag 1 is -value*minimumDistance");
  check(near(glass_ios_resolve_blur_distance(1, 2.0f, 0, 0.0, 0, 0.0), -96.0),
        "0x18c0fae64 tag 1 falls back to 48.0");
  check(near(glass_ios_resolve_blur_distance(2, 3.0f, 1, 10.0, 1, 20.0), 60.0),
        "0x18c0fae64 tag 2 is value*largestArea");
  check(near(glass_ios_resolve_blur_distance(2, 3.0f, 1, 10.0, 0, 0.0), 30.0),
        "0x18c0fae64 tag 2 falls back to minimumDistance");
}

/* 0x18c0f7bd4: first-match neighbour scan, not a global min/max. */
static void test_blur_distance_v2(void) {
  /* index 1 (tag 1, value -0.1, minimum 10) resolves to 1.0; the later tag-0
   * 0.5 is smaller, so it wins. */
  const GlassIosBlurDistance later[4] = {
      {0, 5.0f}, {1, -0.1f}, {0, 0.5f}, {0, 9.0f},
  };
  check(near(glass_ios_resolve_blur_distance_at(later, 1, 1, 1, 10.0, 0, 0.0),
             0.5),
        "0x18c0f7bd4 later smaller fixed entry wins");
  check(near(glass_ios_resolve_blur_distance_at(later, 1, 0, 1, 10.0, 0, 0.0),
             1.0),
        "0x18c0f7bd4 V2 off returns the tagged value");

  /* index 1 (tag 1, value 1.0, minimum 10) resolves to -10; no later tag-0 is
   * smaller, so the first earlier tag-0 larger than -10 (7.0) wins. */
  const GlassIosBlurDistance earlier[4] = {
      {0, 7.0f}, {1, 1.0f}, {0, 0.5f}, {0, 0.2f},
  };
  check(near(glass_ios_resolve_blur_distance_at(earlier, 1, 1, 1, 10.0, 0, 0.0),
             7.0),
        "0x18c0f7bd4 earlier larger fixed entry wins");
}

/* 0x18c105c0c: 2*radius, four distances, four opacities, opacity 1.0. */
static void test_text_blur(void) {
  const GlassIosBlurDistance distances[4] = {
      {0, 1.0f}, {0, 2.0f}, {0, 3.0f}, {0, 4.0f},
  };
  const float opacities[4] = {0.5f, 1.0f, 0.5f, 1.0f};
  GlassIosBlurParameters p = glass_ios_resolve_text_blur(
      3.0f, distances, opacities, 0, 1, 48.0, 0, 0.0);
  check(near(p.radius, 6.0), "0x18c105c0c radius is 2*recipe radius");
  check(near(p.distances[3], 4.0), "0x18c105c0c keeps the resolved distances");
  check(near(p.opacities[0], 0.5), "0x18c105c0c keeps the recipe opacities");
  check(near(p.opacity, 1.0), "0x18c105c0c overall opacity is 1.0");
}

/* 0x184374890: p0, p0-p1, p1-p2, p2-p3. */
static void test_quartz_alphas(void) {
  const float in[4] = {1.0f, 0.1f, 0.1f, 0.4f};
  float out[4];
  glass_ios_quartz_blur_alphas(in, out);
  check(near(out[0], 1.0), "0x184374890 alpha0 is p0");
  check(near(out[1], 0.9), "0x184374890 alpha1 is p0-p1");
  check(near(out[2], 0.0), "0x184374890 alpha2 is p1-p2");
  check(near(out[3], -0.3), "0x184374890 alpha3 is p2-p3");
}

/* AIR block 299-378 (GLASS-BINARY-RESEARCH.md §3.1). The distance spans must
 * be nonzero, as the helper's header says, so this set is not the QuartzCore
 * fallback (-450,-3,0,0). */
static void test_background_blur(void) {
  const float alpha[4] = {1.0f, 0.9f, 0.0f, -0.3f};
  const float dist[4] = {-450.0f, -3.0f, 1.0f, 4.0f};

  /* d=0, amount=0 -> shift=0; ramps 1, 0.75, 0; radius=(1-0.9)*30=3. */
  GlassIosBackgroundBlur b =
      glass_ios_background_blur(0.0f, 0.0f, 1.0f, 30.0f, alpha, dist);
  check(near(b.shift, 0.0), "AIR shift is 0 at d=0 with amount 0");
  check(near(b.radius, 3.0), "AIR radius subtracts the three ramps");
  check(near(b.lod, log2(3.0)), "AIR lod is log2(radius) for radius >= 2");

  /* d=0, amount=4 -> shift=4; all ramps 1; radius=(1-0.6)*30=12. */
  GlassIosBackgroundBlur b2 =
      glass_ios_background_blur(0.0f, 4.0f, 1.0f, 30.0f, alpha, dist);
  check(near(b2.shift, 4.0), "AIR shift equals amount at t=0");
  check(near(b2.radius, 12.0), "AIR radius follows the changed ramps");
  check(near(b2.lod, log2(12.0)), "AIR lod follows the shifted radius");
}

/* 0x1884d5688 / 0x188bdfba4: underdamped spring. */
static void test_spring(void) {
  double value = -1.0;
  check(glass_ios_spring_value_underdamped(0.5, 0.3, 1.0, 0.0, 0.0, &value) &&
            near(value, 0.0),
        "spring starts at zero displacement");
  check(glass_ios_spring_value_underdamped(0.5, 0.3, 1.0, 0.0, 100.0,
                                           &value) &&
            near(value, 1.0),
        "spring settles at the target");
  /* At t=0.375s the underdamped curve passes the target. A cubic ease with the
   * same duration cannot exceed 1.0. */
  double overshoot = 0.0;
  glass_ios_spring_value_underdamped(0.5, 0.3, 1.0, 0.0, 0.375, &overshoot);
  check(overshoot > 1.0, "spring overshoots past the target");
  check(!glass_ios_spring_value_underdamped(0.5, 0.0, 1.0, 0.0, 0.1, &value),
        "spring rejects bounce 0 (critical branch not modelled)");
}

int main(void) {
  test_refraction();
  test_blur_distance();
  test_blur_distance_v2();
  test_text_blur();
  test_quartz_alphas();
  test_background_blur();
  test_spring();
  if (failures) {
    printf("%d failure(s)\n", failures);
    return 1;
  }
  printf("all iOS metric checks passed\n");
  return 0;
}
