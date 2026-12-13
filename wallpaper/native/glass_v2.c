/* Liquid Glass V2 on D3D11: a direct port of the reference WebGL2 shader.
 *
 * The HLSL below is `FS_GLASS_V2` from apple-liquid-glass-webgl 2.6.0, moved to
 * HLSL statement for statement: same functions, same constants, same order of
 * operations, same uniforms, same default material. It is not a look-alike and
 * it is not tuned; where the two languages spell something differently the
 * comment says which line it came from.
 *
 * Language-level differences only:
 *
 *   - `pow(x, 2.0)`, whose GLSL base may be negative and is then undefined,
 *     is written `x * x`, which is the same value for that exponent.
 *   - the `mix(a, b, lessThanEqual(c, t))` select in the sRGB helpers becomes
 *     `lerp(b, a, step(c, t))`, HLSL's spelling of the same per-component
 *     choice.
 *   - `textureLod` is `SampleLevel`; the fwidth/dFdx derivatives are `fwidth`,
 *     `ddx` and `ddy`.
 *
 * One pipeline difference, not an optical one: the reference samples a
 * backdrop pyramid stored as linear radiance in SRGB8_ALPHA8 and converts each
 * fetch back to display values. The texture here is the compositor's display
 * output copied as-is, so that round trip has nothing to do; every other part
 * of the sampling path is the reference's.
 *
 * `uOutputLinear` is 0 for this target: the swap-chain buffer is display
 * referred, which is the reference's own drawing-buffer case.
 */
#if defined(_WIN32)

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include "glass_v2.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GLASS_V2_PI 3.14159265358979323846f
/* Same flag as D3DCOMPILE_OPTIMIZATION_LEVEL3; not every d3dcompiler.h in a
 * cross toolchain has it. */
#define GLASS_V2_COMPILE_FAST (1u << 15)
#define GLASS_V2_PROBE 64

/* Matches the constant buffer in the shader, field for field. */
typedef struct {
  float res[2];
  float dpr;
  float mips;
  float backdropBlur;
  float refraction;
  float edgeReach;
  float edgeWidth;
  float dispersion;
  float body;
  float absorption;
  float rim;
  float reflection;
  float highlight;
  float echo;
  float hairline;
  float hairWidth;
  int shapeCount;
  int outputLinear;
  float debugLens;                      /* the pad slot: shift-field readback */
  float shapeA[GLASS_V2_MAX_SHAPES][4]; /* centre.xy, half.xy */
  float shapeB[GLASS_V2_MAX_SHAPES][4]; /* kind, radius, tint, tintLight */
  float shapeC[GLASS_V2_MAX_SHAPES][4]; /* frost, opacity, pressure, unused */
  float shapeD[GLASS_V2_MAX_SHAPES][4]; /* pressAxes.xy, lightDir.xy */
  float glyphRect[4];          /* x, y from the bottom, width, height, pixels */
  float glyphCells[4][4];      /* x0, x1 of a rolling character cell */
  float glyphAnim[4];          /* progress, one field height, cell count */
  float glyphOptics[4];        /* x: the body refraction multiplier */
} V2Uniforms;

struct GlassV2 {
  ID3D11Device *device;
  ID3D11DeviceContext *context;
  ID3D11VertexShader *vertex;
  ID3D11PixelShader *pixel;
  ID3D11Buffer *constants;
  ID3D11SamplerState *sampler;
  ID3D11SamplerState *glyph_sampler;
  ID3D11ShaderResourceView *glyph_view;
  float glyph_rect[4]; /* CSS pixels, y down */
  float glyph_cells[4][4]; /* x0, x1, y0, y1 in CSS pixels */
  float glyph_progress;
  int glyph_cell_count;
  ID3D11BlendState *blend;
  ID3D11Texture2D *scene;
  ID3D11ShaderResourceView *scene_view;
  int scene_width, scene_height;
  float scene_levels;
  float dpr;
  /* The reference's 64x64 luminance probe and its 280 ms light easing. */
  float probe[GLASS_V2_PROBE * GLASS_V2_PROBE];
  int have_probe;
  /* The probe's GPU path: one small mip level of the scene read back through a
   * staging texture, the way the reference reads its probe canvas back. */
  ID3D11Texture2D *probe_stage;
  int probe_stage_width, probe_stage_height;
  ID3D11Query *probe_query;
  int probe_pending;
  double probe_time;
  float light[GLASS_V2_MAX_SHAPES][2];
  int light_valid[GLASS_V2_MAX_SHAPES];
  double light_time;
  unsigned long long draws;
  unsigned long long copies;
  unsigned long long mips;
  unsigned long long last_micros;
  unsigned long long gpu_micros;
  ID3D11Query *time_disjoint;
  ID3D11Query *time_begin;
  ID3D11Query *time_end;
  int time_pending;
  int lens_debug;
  /* The glyph body's refraction multiplier, from GLASS_V2_GLYPH_REFRACTION.
   * A tuning switch: 1 is the shipped strength, 0 turns the body lens off. */
  float glyph_refraction;
  int ready;
  char error[256];
};

/* -------------------------------------------------------------- shaders -- */

static const char *kShaderSource =
    "cbuffer Params : register(b0)\n"
    "{\n"
    "  float2 uRes;\n"
    "  float uDpr;\n"
    "  float uMips;\n"
    "  float uBackdropBlur;\n"
    "  float uRefraction;\n"
    "  float uEdgeReach;\n"
    "  float uEdgeWidth;\n"
    "  float uDispersion;\n"
    "  float uBody;\n"
    "  float uAbsorption;\n"
    "  float uRim;\n"
    "  float uReflection;\n"
    "  float uHighlight;\n"
    "  float uEcho;\n"
    "  float uHairline;\n"
    "  float uHairWidth;\n"
    "  int uShapeCount;\n"
    "  int uOutputLinear;\n"
    "  float uDebugLens; /* the pad slot: a test draws the shift field here */\n"
    "  float4 uShapeA[16];\n"
    "  float4 uShapeB[16];\n"
    "  float4 uShapeC[16];\n"
    "  float4 uShapeD[16];\n"
    "  float4 uGlyphRect;\n"
    "  float4 uGlyphCells[4];\n"
    "  float4 uGlyphAnim; /* progress, one field height, cell count */\n"
    "  float4 uGlyphOptics; /* x: the body refraction multiplier */\n"
    "};\n"
    "Texture2D SceneTex : register(t0);\n"
    "SamplerState SceneSampler : register(s0);\n"
    "/* The clock's glyphs: red is the text, green the text it replaced. */\n"
    "Texture2D GlyphTex : register(t1);\n"
    "SamplerState GlyphSampler : register(s1);\n"
    "\n"
    "struct VsOut { float4 pos : SV_Position; float2 pixel : TEXCOORD0; };\n"
    "\n"
    "/* The full-screen quad. `pixel` is in the reference's fragment space:\n"
    " * device pixels with y up from the bottom of the drawing buffer, at the\n"
    " * pixel centre. */\n"
    "VsOut VSMain(uint id : SV_VertexID)\n"
    "{\n"
    "  float2 corner = float2(id & 1u, id >> 1u);\n"
    "  VsOut o;\n"
    "  o.pos = float4(corner.x * 2.0 - 1.0, 1.0 - corner.y * 2.0, 0.0, 1.0);\n"
    "  o.pixel = float2(corner.x * uRes.x, (1.0 - corner.y) * uRes.y);\n"
    "  return o;\n"
    "}\n"
    "\n"
    "static const float FROST_PREBLUR_SCALE = 0.05;\n"
    "static const float PRESS_SQUASH = 0.85;\n"
    "static const float CAPTURE_REACH_SCALE = 1.24;\n"
    "/* The glyph body's lens: how far the backdrop is pulled into a stroke at\n"
    " * the full thickness, as a fraction of the material's refraction. */\n"
    "static const float GLYPH_BODY_SCALE = 0.28;\n"
    "\n"
    "float3 linearToSrgb(float3 c)\n"
    "{\n"
    "  c = max(c, 0.0);\n"
    "  float3 high = 1.055 * pow(c, 1.0 / 2.4) - 0.055;\n"
    "  float3 low = 12.92 * c;\n"
    "  return lerp(high, low, step(c, 0.0031308));\n"
    "}\n"
    "\n"
    "float3 srgbToLinear(float3 c)\n"
    "{\n"
    "  float3 low = c / 12.92;\n"
    "  float3 high = pow((c + 0.055) / 1.055, 2.4);\n"
    "  return lerp(high, low, step(c, 0.04045));\n"
    "}\n"
    "\n"
    "float sdRoundBox(float2 p, float2 b, float r)\n"
    "{\n"
    "  float2 q = abs(p) - b + r;\n"
    "  return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - r;\n"
    "}\n"
    "\n"
    "float softMax(float a, float b, float k)\n"
    "{\n"
    "  return 0.5 * (a + b + sqrt((a - b) * (a - b) + k * k)) - k * 0.5;\n"
    "}\n"
    "\n"
    "float sdRoundBoxSoft(float2 p, float2 b, float r, float k)\n"
    "{\n"
    "  float2 q = abs(p) - b + r;\n"
    "  return min(softMax(q.x, q.y, k), 0.0) + length(max(q, 0.0)) - r;\n"
    "}\n"
    "\n"
    "float smoothUnion(float d1, float d2, float k)\n"
    "{\n"
    "  float h = clamp(0.5 + 0.5 * (d2 - d1) / k, 0.0, 1.0);\n"
    "  return lerp(d2, d1, h) - k * h * (1.0 - h);\n"
    "}\n"
    "\n"
    "float2 glyphSample(float2 uv)\n"
    "{\n"
    "  if (any(uv < 0.0) || any(uv > 1.0)) return float2(4096.0, 4096.0);\n"
    "  return GlyphTex.SampleLevel(GlyphSampler, uv, 0.0).rg;\n"
    "}\n"
    "\n"
    "/* The reference's glyph field, with the roll between two texts: inside a\n"
    " * changed character's cell the old text has moved up and the new text has\n"
    " * come up from below by `progress` of one field height. */\n"
    "float glyphField(float2 pixel)\n"
    "{\n"
    "  float2 uv = (pixel - uGlyphRect.xy) / uGlyphRect.zw;\n"
    "  float2 sampled = glyphSample(uv);\n"
    "  float progress = clamp(uGlyphAnim.x, 0.0, 1.0);\n"
    "  int cells = (int)uGlyphAnim.z;\n"
    "  if (cells > 0 && progress < 1.0) {\n"
    "    for (int i = 0; i < 4; i++) {\n"
    "      if (i >= cells) break;\n"
    "      if (pixel.x < uGlyphCells[i].x || pixel.x > uGlyphCells[i].y) continue;\n"
    "      if (pixel.y < uGlyphCells[i].z || pixel.y > uGlyphCells[i].w) return 4096.0;\n"
    "      float slide = uGlyphAnim.y;\n"
    "      // A field sampled at p - d shows its content d higher on screen.\n"
    "      float2 oldUv = (pixel - float2(0.0, progress * slide) - uGlyphRect.xy) / uGlyphRect.zw;\n"
    "      float2 newUv = (pixel + float2(0.0, (1.0 - progress) * slide) - uGlyphRect.xy) / uGlyphRect.zw;\n"
    "      return min(glyphSample(oldUv).g, glyphSample(newUv).r);\n"
    "    }\n"
    "  }\n"
    "  return sampled.r;\n"
    "}\n"
    "\n"
    "float shapeSdf(int index, float2 pixel)\n"
    "{\n"
    "  float2 p = pixel - uShapeA[index].xy;\n"
    "  float2 halfSize = uShapeA[index].zw;\n"
    "  int kind = (int)uShapeB[index].x;\n"
    "  float radius = min(uShapeB[index].y, min(halfSize.x, halfSize.y));\n"
    "  if (kind == 4) return glyphField(pixel);\n"
    "  if (kind == 0) return sdRoundBox(p, halfSize, radius);\n"
    "  if (kind == 1) return sdRoundBox(p, halfSize, min(halfSize.x, halfSize.y));\n"
    "  return length(p) - min(halfSize.x, halfSize.y);\n"
    "}\n"
    "\n"
    "/* The silhouette field with a rounded interior ridge, for normals. */\n"
    "float shapeField(int index, float2 pixel)\n"
    "{\n"
    "  float2 p = pixel - uShapeA[index].xy;\n"
    "  float2 halfSize = uShapeA[index].zw;\n"
    "  int kind = (int)uShapeB[index].x;\n"
    "  float minHalf = min(halfSize.x, halfSize.y);\n"
    "  float k = clamp(minHalf * 0.08, 1.5, 12.0);\n"
    "  if (kind == 4) return glyphField(pixel);\n"
    "  if (kind == 0) return sdRoundBoxSoft(p, halfSize, min(uShapeB[index].y, minHalf), k);\n"
    "  if (kind == 1) return sdRoundBoxSoft(p, halfSize, minHalf, k);\n"
    "  return length(p) - minHalf;\n"
    "}\n"
    "\n"
    "float2 opticalNormal(int index, float2 pixel, float2 sdfNormal)\n"
    "{\n"
    "  float2 p = pixel - uShapeA[index].xy;\n"
    "  float2 halfSize = max(uShapeA[index].zw, float2(1.0, 1.0));\n"
    "  int kind = (int)uShapeB[index].x;\n"
    "\n"
    "  // A glyph has no axis-aligned body: the distance field is its normal.\n"
    "  if (kind == 4) return normalize(sdfNormal + float2(0.0001, 0.0001));\n"
    "  if (kind == 0) {\n"
    "    // The sixth-order superellipse is the optical field, while roundness only\n"
    "    // controls the silhouette. This separation is part of the V2 model.\n"
    "    float2 q = p / halfSize;\n"
    "    float2 g = float2(sign(q.x) * pow(abs(q.x), 5.0) / halfSize.x,\n"
    "                      sign(q.y) * pow(abs(q.y), 5.0) / halfSize.y);\n"
    "    return normalize(g + sdfNormal * 0.0001);\n"
    "  }\n"
    "  if (kind == 1) {\n"
    "    float2 closest;\n"
    "    if (halfSize.x >= halfSize.y) {\n"
    "      float segment = max(halfSize.x - halfSize.y, 0.0);\n"
    "      closest = float2(clamp(p.x, -segment, segment), 0.0);\n"
    "    } else {\n"
    "      float segment = max(halfSize.y - halfSize.x, 0.0);\n"
    "      closest = float2(0.0, clamp(p.y, -segment, segment));\n"
    "    }\n"
    "    return normalize(p - closest + sdfNormal * 0.0001);\n"
    "  }\n"
    "  return normalize(p + sdfNormal * 0.0001);\n"
    "}\n"
    "\n"
    "/* One fetch of the backdrop pyramid. The texture holds display values, so\n"
    " * the reference's linearToSrgb wrapper is not needed here; its clamp and mip\n"
    " * range are kept. The copy is stored top row first, so v is flipped. */\n"
    "float3 backdropLod(float2 uv, float lod)\n"
    "{\n"
    "  float2 c = clamp(uv, 0.001, 0.999);\n"
    "  float3 rgb = SceneTex.SampleLevel(SceneSampler, float2(c.x, 1.0 - c.y),\n"
    "                                    clamp(lod, 0.0, max(uMips - 1.0, 0.0))).rgb;\n"
    "  return rgb;\n"
    "}\n"
    "\n"
    "/* The mip level an implicit texture() lookup selects for a refracted\n"
    " * coordinate. */\n"
    "float footprintLod(float2 uv)\n"
    "{\n"
    "  float2 dx = ddx(uv) * uRes;\n"
    "  float2 dy = ddy(uv) * uRes;\n"
    "  return 0.5 * log2(max(max(dot(dx, dx), dot(dy, dy)), 1e-8));\n"
    "}\n"
    "\n"
    "float3 softBackdrop(float2 uv, float radius)\n"
    "{\n"
    "  float lod = log2(max(radius * 0.9, 1.0));\n"
    "  float spread = max(radius * 0.42, 0.35);\n"
    "  float2 r = float2(spread, spread) / uRes;\n"
    "  float2 center = clamp(uv, 0.001, 0.999);\n"
    "  float3 c = backdropLod(center, lod) * 0.44;\n"
    "  c += backdropLod(center + float2(r.x, 0.0), lod) * 0.14;\n"
    "  c += backdropLod(center - float2(r.x, 0.0), lod) * 0.14;\n"
    "  c += backdropLod(center + float2(0.0, r.y), lod) * 0.14;\n"
    "  c += backdropLod(center - float2(0.0, r.y), lod) * 0.14;\n"
    "  return c;\n"
    "}\n"
    "\n"
    "/* The backdrop blurred before refraction: a frosted layer that the liquid\n"
    " * glass then bends. Radius is in device pixels; zero is the sharp backdrop. */\n"
    "float3 preBlurredBackdrop(float2 uv, float radius, float footprint)\n"
    "{\n"
    "  if (radius <= 0.0) return backdropLod(uv, footprint);\n"
    "  float lod = max(log2(max(radius * 0.9, 1e-3)), footprint);\n"
    "  float spread = radius * 0.42;\n"
    "  float2 r = float2(spread, spread) / uRes;\n"
    "  float2 center = clamp(uv, 0.001, 0.999);\n"
    "  float3 c = backdropLod(center, lod) * 0.44;\n"
    "  c += backdropLod(center + float2(r.x, 0.0), lod) * 0.14;\n"
    "  c += backdropLod(center - float2(r.x, 0.0), lod) * 0.14;\n"
    "  c += backdropLod(center + float2(0.0, r.y), lod) * 0.14;\n"
    "  c += backdropLod(center - float2(0.0, r.y), lod) * 0.14;\n"
    "  return c;\n"
    "}\n"
    "\n"
    "float luminance(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }\n"
    "\n"
    "float3 interfaceColor(float2 pixel, float2 normal, float preBlur)\n"
    "{\n"
    "  float radius = max(2.0, preBlur);\n"
    "  float3 outsideColor = softBackdrop((pixel + normal * 1.8) / uRes, radius);\n"
    "  float3 insideColor = softBackdrop((pixel - normal * 1.8) / uRes, radius);\n"
    "  float outsideValue = max(outsideColor.r, max(outsideColor.g, outsideColor.b));\n"
    "  float insideValue = max(insideColor.r, max(insideColor.g, insideColor.b));\n"
    "  float outsideLight = max(luminance(outsideColor), outsideValue * 0.72);\n"
    "  float insideLight = max(luminance(insideColor), insideValue * 0.72);\n"
    "  float interfaceLight = outsideLight * 0.68 + insideLight * 0.32;\n"
    "  float darkLine = smoothstep(0.40, 0.61, interfaceLight);\n"
    "  return lerp(float3(0.92, 0.93, 0.96), float3(0.014, 0.013, 0.018), darkLine);\n"
    "}\n"
    "\n"
    "float4 PSMain(VsOut vertex) : SV_Target\n"
    "{\n"
    "  float2 pixel = vertex.pixel;\n"
    "  int chosen = -1;\n"
    "  float chosenD = 1e6;\n"
    "  int nearest = 0;\n"
    "  float nearestD = 1e6;\n"
    "  for (int i = 0; i < 16; i++) {\n"
    "    if (i >= uShapeCount) break;\n"
    "    float d = shapeSdf(i, pixel);\n"
    "    if (d < nearestD) { nearest = i; nearestD = d; }\n"
    "    if (d <= 2.1) { chosen = i; chosenD = d; }\n"
    "  }\n"
    "\n"
    "  // The geometric ALU runs for every lane, on the nearest surface as a\n"
    "  // continuous extension for outside fragments, so the screen-space\n"
    "  // derivatives stay in uniform control flow; only the fetches are skipped.\n"
    "  bool covered = chosen >= 0;\n"
    "  if (!covered) { chosen = nearest; chosenD = nearestD; }\n"
    "  float edgeAA = max(fwidth(nearestD), 0.72);\n"
    "\n"
    "  float2 center = uShapeA[chosen].xy;\n"
    "  float2 halfSize = uShapeA[chosen].zw;\n"
    "  float minHalf = min(halfSize.x, halfSize.y);\n"
    "  float e = 1.35;\n"
    "  float dx = shapeField(chosen, pixel + float2(e, 0.0)) - shapeField(chosen, pixel - float2(e, 0.0));\n"
    "  float dy = shapeField(chosen, pixel + float2(0.0, e)) - shapeField(chosen, pixel - float2(0.0, e));\n"
    "  float2 normal = normalize(float2(dx, dy) + float2(0.0001, 0.0001));\n"
    "  float depth = clamp(-chosenD / max(12.0, minHalf * 0.62), 0.0, 1.0);\n"
    "  /* A glyph is a bevel, not a lens. The glass of a letter sits only on its\n"
    "   * rim: the shift is at its full value on the edge, holds it through the\n"
    "   * outer part of a narrow rim, and is zero over the rest of the stroke. It\n"
    "   * never grows from the middle of a digit, because the stroke has no lens\n"
    "   * pull and the rim is measured from the edge, not from the box centre.\n"
    "   * Cards keep the box lens: a 14 px floor and their own reach. */\n"
    "  bool glyph = (int)uShapeB[chosen].x == 4;\n"
    "  float rimWidth = clamp(minHalf * 0.11, 3.0, 12.0);\n"
    "  float refractionSupport = glyph ? rimWidth : max(14.0, minHalf * 0.50);\n"
    "  float edgeCurve = pow(1.0 - smoothstep(0.0, refractionSupport, -chosenD), 2.2);\n"
    "  float2 local = (pixel - center) / max(halfSize, float2(1.0, 1.0));\n"
    "\n"
    "  float edgeDepth = max(-chosenD, 0.0);\n"
    "  float causticSupport = max(8.0, minHalf * uEdgeWidth);\n"
    "  float captureX = clamp(edgeDepth / causticSupport, 0.0, 1.0);\n"
    "  float causticT = 1.0 - smoothstep(0.0, causticSupport, edgeDepth);\n"
    "  float causticShade = causticT * causticT * (3.0 - 2.0 * causticT);\n"
    "  float captureProfile = pow(1.0 - captureX, 1.64);\n"
    "  float refractionX = clamp(edgeDepth / refractionSupport, 0.0, 1.0);\n"
    "  float refractionProfile = glyph\n"
    "      ? 1.0 - smoothstep(0.35, 1.0, refractionX)\n"
    "      : pow(1.0 - refractionX, 2.2);\n"
    "  float opticalNormalMix = smoothstep(0.12, 0.55, captureX);\n"
    "  float2 bendNormal = normalize(lerp(normal, opticalNormal(chosen, pixel, normal), opticalNormalMix));\n"
    "  float2 inward = -bendNormal;\n"
    "  float captureDistance = glyph\n"
    "      ? 0.0\n"
    "      : uEdgeReach * minHalf * 2.0 * CAPTURE_REACH_SCALE * captureProfile;\n"
    "  float shallowRefraction = uRefraction * refractionProfile * (glyph ? 0.048 : 0.32);\n"
    "  float2 lensShift = inward * (shallowRefraction + captureDistance);\n"
    "  if (glyph) {\n"
    "    /* A stroke is a slab with its own thickness map: zero at its walls and\n"
    "     * deepest on its ridge. Bending is strongest halfway up that map and\n"
    "     * fades to nothing at both its ends, so the walls stay put and the ridge\n"
    "     * keeps its own focus: the backdrop under a digit reads enlarged, as\n"
    "     * through a lens, and no seam can fold along the middle of a stroke. */\n"
    "    float halfStroke = max(minHalf * 0.48, 4.0);\n"
    "    float bodyRise = max(halfStroke * 0.45, 2.0);\n"
    "    float bodyProfile = smoothstep(0.0, bodyRise, edgeDepth) *\n"
    "                        (1.0 - smoothstep(halfStroke * 0.72, halfStroke,\n"
    "                                          edgeDepth));\n"
    "    lensShift += inward * (uRefraction * GLYPH_BODY_SCALE * uGlyphOptics.x\n"
    "                           * bodyProfile);\n"
    "  } else {\n"
    "    lensShift += -local * (uRefraction * 0.035) * smoothstep(0.16, 0.92, depth);\n"
    "  }\n"
    "  float pressure = clamp(uShapeC[chosen].z, 0.0, 1.0);\n"
    "  float pressDepth = clamp(edgeDepth / max(minHalf, 1.0), 0.0, 1.0);\n"
    "  lensShift *= 1.0 - pressure * 0.35;\n"
    "  float2 pressAxes = clamp(uShapeD[chosen].xy, 0.0, 1.0);\n"
    "  lensShift += normal * pressAxes * (PRESS_SQUASH * minHalf * pressure\n"
    "                                     * pressDepth * (1.0 - pressDepth));\n"
    "  float2 chromaShift = bendNormal * uDispersion * (0.32 + edgeCurve * 0.95);\n"
    "  float2 uvR = (pixel + lensShift * (1.0 + uDispersion * 0.009) + chromaShift) / uRes;\n"
    "  float2 uvG = (pixel + lensShift) / uRes;\n"
    "  float2 uvB = (pixel + lensShift * (1.0 - uDispersion * 0.011) - chromaShift) / uRes;\n"
    "  float causticBlur = min(0.7 + 1.13 * uDpr, 0.7 + captureDistance * 0.026);\n"
    "  float frostRadius = clamp(uShapeC[chosen].x, 0.0, 1.0) * minHalf * 2.0 * FROST_PREBLUR_SCALE;\n"
    "  float preBlur = sqrt(frostRadius * frostRadius + uBackdropBlur * uBackdropBlur);\n"
    "  float lodR = footprintLod(uvR);\n"
    "  float lodG = footprintLod(uvG);\n"
    "  float lodB = footprintLod(uvB);\n"
    "  float2 echoUv = (pixel - normal * 11.0) / uRes;\n"
    "  float echoLod = footprintLod(echoUv);\n"
    "\n"
    "  if (!covered) {\n"
    "    return float4(0.0, 0.0, 0.0, 0.0);\n"
    "  }\n"
    "  /* The test's shift field: red the shift in px over 48, green the refraction\n"
    "   * profile, blue the depth from the edge in px over 16. Never set in the\n"
    "   * product; GLASS_V2_LENS_DEBUG is a measurement switch. */\n"
    "  if (uDebugLens > 0.5) {\n"
    "    return float4(clamp(length(lensShift) / 48.0, 0.0, 1.0),\n"
    "                  clamp(refractionProfile, 0.0, 1.0),\n"
    "                  clamp(edgeDepth / 16.0, 0.0, 1.0), 1.0);\n"
    "  }\n"
    "\n"
    "  float3 sr = preBlurredBackdrop(uvR, preBlur, lodR);\n"
    "  float3 sg = preBlurredBackdrop(uvG, preBlur, lodG);\n"
    "  float3 sb = preBlurredBackdrop(uvB, preBlur, lodB);\n"
    "  float causticMix = causticShade * 0.18;\n"
    "  if (causticMix > 0.001 && causticBlur > preBlur) {\n"
    "    sr = lerp(sr, softBackdrop(uvR, causticBlur), causticMix);\n"
    "    sg = lerp(sg, softBackdrop(uvG, causticBlur), causticMix);\n"
    "    sb = lerp(sb, softBackdrop(uvB, causticBlur), causticMix);\n"
    "  }\n"
    "  float3 transmitted = float3(sr.r, sg.g, sb.b);\n"
    "\n"
    "  float transmittedLum = luminance(transmitted);\n"
    "  float3 bodyTarget = lerp(float3(0.030, 0.031, 0.038), float3(0.94, 0.95, 0.97),\n"
    "                           smoothstep(0.58, 0.82, transmittedLum));\n"
    "  transmitted = lerp(transmitted, bodyTarget,\n"
    "                     clamp(uBody * (0.034 + edgeCurve * 0.012), 0.0, 0.11));\n"
    "  float transmittedLum2 = luminance(transmitted);\n"
    "  transmitted = lerp(float3(transmittedLum2, transmittedLum2, transmittedLum2),\n"
    "                     transmitted, 1.0 - uBody * 0.045);\n"
    "\n"
    "  float opticalPath = 0.26 + sqrt(depth) * 0.74;\n"
    "  transmitted *= exp(-float3(0.018, 0.011, 0.004) * opticalPath * 2.4 * uAbsorption);\n"
    "  float3 tintTarget = lerp(float3(0.055, 0.057, 0.066), float3(0.975, 0.970, 0.955),\n"
    "                           clamp(uShapeB[chosen].w, 0.0, 1.0));\n"
    "  float tintOpacity = smoothstep(0.0, 1.5, uShapeB[chosen].z) * 0.78;\n"
    "  transmitted = lerp(transmitted, tintTarget, tintOpacity * (0.88 + depth * 0.12));\n"
    "\n"
    "  float mask = 1.0 - smoothstep(0.0, 1.35, chosenD);\n"
    "  float thinT = (chosenD + 0.65) / 1.4;\n"
    "  float thinRim = exp(-(thinT * thinT));\n"
    "  float innerT = (chosenD + 6.2) / 3.8;\n"
    "  float innerRim = exp(-(innerT * innerT));\n"
    "  float fresnel = pow(clamp(edgeCurve, 0.0, 1.0), 0.72);\n"
    "  float2 lightDir = normalize(uShapeD[chosen].zw + float2(0.0001, 0.0001));\n"
    "  float key = pow(max(dot(normal, lightDir), 0.0), 7.0) * fresnel;\n"
    "  float opposite = pow(max(dot(normal, -lightDir), 0.0), 5.0) * innerRim;\n"
    "  float3 color = transmitted;\n"
    "  float rimMix = clamp((thinRim * 0.42 + innerRim * 0.18 + fresnel * 0.10)\n"
    "                       * uRim * uReflection, 0.0, 0.72);\n"
    "  if (rimMix > 0.0005) {\n"
    "    float3 reflected = softBackdrop((pixel + normal * (8.0 + uRefraction * 0.17)) / uRes,\n"
    "                                    max(5.2, preBlur));\n"
    "    float3 adaptiveRim = reflected * 1.45 + float3(0.06, 0.035, 0.08);\n"
    "    adaptiveRim = lerp(adaptiveRim, float3(0.96, 0.97, 1.0), 0.24);\n"
    "    adaptiveRim = lerp(adaptiveRim, float3(0.035, 0.025, 0.045),\n"
    "                       smoothstep(0.78, 0.98, luminance(reflected)) * 0.48);\n"
    "    color = lerp(color, adaptiveRim, rimMix);\n"
    "  }\n"
    "  color += float3(1.0, 0.82, 0.92) * key * 0.30 * uRim * uHighlight;\n"
    "  color *= 1.0 - opposite * 0.12 * uRim;\n"
    "  float echoT = (chosenD + 11.0) / 5.5;\n"
    "  float echoMix = exp(-(echoT * echoT)) * 0.075 * uRim * uEcho;\n"
    "  if (echoMix > 0.0005) {\n"
    "    float3 echoColor = preBlurredBackdrop(echoUv, preBlur, echoLod);\n"
    "    color = lerp(color, echoColor * 1.12, echoMix);\n"
    "  }\n"
    "\n"
    "  float lineWidth = lerp(0.34, 1.08, clamp(uHairWidth, 0.0, 1.0));\n"
    "  float strokeDistance = abs(chosenD + 0.10) - lineWidth * 0.5;\n"
    "  float hairline = 1.0 - smoothstep(-edgeAA * 0.72, edgeAA * 0.72, strokeDistance);\n"
    "  float hairAlpha = clamp(hairline * uHairline * (0.22 + uRim * 0.20), 0.0, 1.0);\n"
    "  float3 hairColor = float3(0.0, 0.0, 0.0);\n"
    "  if (hairAlpha > 0.0) {\n"
    "    hairColor = interfaceColor(pixel, normal, preBlur);\n"
    "    float hairHighlight = clamp(key * uHighlight * 2.5 * (0.65 + uRim * 0.60), 0.0, 0.96);\n"
    "    hairColor = lerp(hairColor, float3(0.985, 0.99, 1.0), hairHighlight);\n"
    "  }\n"
    "\n"
    "  float alpha = hairAlpha + mask * (1.0 - hairAlpha);\n"
    "  color = clamp(color, 0.0, 1.0);\n"
    "  if (uOutputLinear == 1) {\n"
    "    color = srgbToLinear(color);\n"
    "    hairColor = srgbToLinear(hairColor);\n"
    "  }\n"
    "  float3 premultiplied = hairColor * hairAlpha + color * mask * (1.0 - hairAlpha);\n"
    "  float surfaceOpacity = clamp(uShapeC[chosen].y, 0.0, 1.0);\n"
    "  return float4(premultiplied * surfaceOpacity, alpha * surfaceOpacity);\n"
    "}\n";

typedef HRESULT(WINAPI *GlassV2Compile)(const void *source, size_t size,
                                        const char *name, const void *macros,
                                        void *include, const char *entry,
                                        const char *target, unsigned flags1,
                                        unsigned flags2, ID3DBlob **blob,
                                        ID3DBlob **errors);

static void compile_note(GlassV2 *glass, const char *stage, ID3DBlob *errors) {
  if (!glass) return;
  size_t used = strlen(glass->error);
  if (errors) {
    const char *text = (const char *)errors->lpVtbl->GetBufferPointer(errors);
    snprintf(glass->error + used, sizeof glass->error - used, "%s: %.180s", stage,
             text ? text : "");
  } else {
    snprintf(glass->error + used, sizeof glass->error - used, "%s", stage);
  }
}

static int compile_shader(GlassV2 *glass, GlassV2Compile compile,
                          const char *entry, const char *profile,
                          void **shader_out) {
  ID3DBlob *code = NULL;
  ID3DBlob *errors = NULL;
  HRESULT hr = compile(kShaderSource, strlen(kShaderSource), "glass-v2", NULL,
                       NULL, entry, profile, GLASS_V2_COMPILE_FAST, 0, &code,
                       &errors);
  if (FAILED(hr) || !code) {
    if (errors) {
      const char *text = (const char *)errors->lpVtbl->GetBufferPointer(errors);
      if (text) fprintf(stderr, "%s", text);
    }
    compile_note(glass, profile, errors);
    if (errors) errors->lpVtbl->Release(errors);
    return 0;
  }
  if (errors) errors->lpVtbl->Release(errors);
  if (!strcmp(entry, "VSMain"))
    hr = glass->device->lpVtbl->CreateVertexShader(
        glass->device, code->lpVtbl->GetBufferPointer(code),
        code->lpVtbl->GetBufferSize(code), NULL,
        (ID3D11VertexShader **)shader_out);
  else
    hr = glass->device->lpVtbl->CreatePixelShader(
        glass->device, code->lpVtbl->GetBufferPointer(code),
        code->lpVtbl->GetBufferSize(code), NULL,
        (ID3D11PixelShader **)shader_out);
  code->lpVtbl->Release(code);
  if (FAILED(hr)) {
    compile_note(glass, "creating the shader object", NULL);
    return 0;
  }
  return 1;
}

/* -------------------------------------------------------------- material -- */

/* DEFAULT_MATERIAL_V2, value for value. */
void glass_v2_material_default(GlassV2Material *m) {
  if (!m) return;
  m->refraction = 84.0f;
  m->edgeReach = 0.14f;
  m->edgeWidth = 0.21f;
  m->dispersion = 2.0f;
  m->frost = 0.0f;
  m->backdropBlur = 0.0f;
  m->body = 0.72f;
  m->absorption = 0.58f;
  m->tint = 0.0f;
  m->rim = 0.24f;
  m->reflection = 0.31f;
  m->highlight = 0.34f;
  m->lightAngle = 136.0f;
  m->echo = 0.28f;
  m->hairline = 0.92f;
  m->hairWidth = 0.52f;
  m->roundness = 0.47f;
}

/* Name to field offset, so the table stays plain C. */
typedef struct {
  const char *name;
  size_t offset;
} V2Field;

#define V2_FIELD(field) {#field, offsetof(GlassV2Material, field)}

static const V2Field kFields[] = {
    V2_FIELD(refraction), V2_FIELD(edgeReach),   V2_FIELD(edgeWidth),
    V2_FIELD(dispersion), V2_FIELD(frost),       V2_FIELD(backdropBlur),
    V2_FIELD(body),       V2_FIELD(absorption),  V2_FIELD(tint),
    V2_FIELD(rim),        V2_FIELD(reflection),  V2_FIELD(highlight),
    V2_FIELD(lightAngle), V2_FIELD(echo),        V2_FIELD(hairline),
    V2_FIELD(hairWidth),  V2_FIELD(roundness),
};

int glass_v2_material_set(GlassV2Material *m, const char *name, float value) {
  if (!m || !name) return 0;
  for (size_t i = 0; i < sizeof kFields / sizeof kFields[0]; i++) {
    if (strcmp(kFields[i].name, name)) continue;
    *(float *)((char *)m + kFields[i].offset) = value;
    return 1;
  }
  return 0;
}

int glass_v2_material_get(const GlassV2Material *m, const char *name,
                          float *value) {
  if (!m || !name || !value) return 0;
  for (size_t i = 0; i < sizeof kFields / sizeof kFields[0]; i++) {
    if (strcmp(kFields[i].name, name)) continue;
    *value = *(const float *)((const char *)m + kFields[i].offset);
    return 1;
  }
  return 0;
}

void glass_v2_shape_init(GlassV2Shape *shape, float x, float y, float w,
                         float h) {
  if (!shape) return;
  memset(shape, 0, sizeof *shape);
  shape->x = x;
  shape->y = y;
  shape->w = w;
  shape->h = h;
  shape->kind = GLASS_V2_RECT;
  shape->radius = -1.0f;
  shape->tint = -1.0f;
  /* The reference's element default is the light tint tone; -1 asks for the
   * sampled `auto` tone instead. */
  shape->tintLight = 1.0f;
  shape->frost = -1.0f;
  shape->opacity = 1.0f;
  shape->pressure = 0.0f;
  shape->pressureAxes[0] = 1.0f;
  shape->pressureAxes[1] = 1.0f;
}

/* ---------------------------------------------------------------- objects -- */

void glass_v2_destroy(GlassV2 *glass) {
  if (!glass) return;
  if (glass->scene_view) glass->scene_view->lpVtbl->Release(glass->scene_view);
  if (glass->scene) glass->scene->lpVtbl->Release(glass->scene);
  if (glass->probe_stage) glass->probe_stage->lpVtbl->Release(glass->probe_stage);
  if (glass->probe_query) glass->probe_query->lpVtbl->Release(glass->probe_query);
  if (glass->constants) glass->constants->lpVtbl->Release(glass->constants);
  if (glass->sampler) glass->sampler->lpVtbl->Release(glass->sampler);
  if (glass->glyph_sampler)
    glass->glyph_sampler->lpVtbl->Release(glass->glyph_sampler);
  if (glass->blend) glass->blend->lpVtbl->Release(glass->blend);
  if (glass->vertex) glass->vertex->lpVtbl->Release(glass->vertex);
  if (glass->pixel) glass->pixel->lpVtbl->Release(glass->pixel);
  if (glass->time_end) glass->time_end->lpVtbl->Release(glass->time_end);
  if (glass->time_begin) glass->time_begin->lpVtbl->Release(glass->time_begin);
  if (glass->time_disjoint)
    glass->time_disjoint->lpVtbl->Release(glass->time_disjoint);
  free(glass);
}

int glass_v2_ready(const GlassV2 *glass) { return glass && glass->ready; }

const char *glass_v2_error(const GlassV2 *glass) {
  return glass ? glass->error : "no glass v2";
}

void glass_v2_set_dpr(GlassV2 *glass, float dpr) {
  if (glass && dpr > 0.0f) glass->dpr = dpr;
}

int glass_v2_light(const GlassV2 *glass, int index, float out[2]) {
  if (!glass || !out || index < 0 || index >= GLASS_V2_MAX_SHAPES) return 0;
  if (!glass->light_valid[index]) return 0;
  out[0] = glass->light[index][0];
  out[1] = glass->light[index][1];
  return 1;
}

unsigned long long glass_v2_draws(const GlassV2 *glass) {
  return glass ? glass->draws : 0;
}

unsigned long long glass_v2_copies(const GlassV2 *glass) {
  return glass ? glass->copies : 0;
}

unsigned long long glass_v2_mip_chains(const GlassV2 *glass) {
  return glass ? glass->mips : 0;
}

unsigned long long glass_v2_last_micros(const GlassV2 *glass) {
  return glass ? glass->last_micros : 0;
}

unsigned long long glass_v2_gpu_micros(const GlassV2 *glass) {
  return glass ? glass->gpu_micros : 0;
}

static void collect_timestamps(GlassV2 *glass) {
  if (!glass->time_pending) return;
  ID3D11DeviceContext *c = glass->context;
  D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint;
  memset(&disjoint, 0, sizeof disjoint);
  if (c->lpVtbl->GetData(c, (ID3D11Asynchronous *)glass->time_disjoint,
                         &disjoint, sizeof disjoint, 0) != S_OK)
    return;
  if (disjoint.Disjoint || disjoint.Frequency == 0) {
    glass->time_pending = 0;
    return;
  }
  UINT64 begin = 0, end = 0;
  if (c->lpVtbl->GetData(c, (ID3D11Asynchronous *)glass->time_begin, &begin,
                         sizeof begin, 0) != S_OK ||
      c->lpVtbl->GetData(c, (ID3D11Asynchronous *)glass->time_end, &end,
                         sizeof end, 0) != S_OK)
    return;
  glass->time_pending = 0;
  if (end <= begin) return;
  glass->gpu_micros = (unsigned long long)((double)(end - begin) * 1000000.0 /
                                           (double)disjoint.Frequency);
}

unsigned long long glass_v2_collect(GlassV2 *glass) {
  if (!glass) return 0;
  collect_timestamps(glass);
  return glass->gpu_micros;
}

GlassV2 *glass_v2_create(ID3D11Device *device, ID3D11DeviceContext *context) {
  if (!device || !context) return NULL;
  GlassV2 *glass = (GlassV2 *)calloc(1, sizeof *glass);
  if (!glass) return NULL;
  glass->device = device;
  glass->context = context;
  glass->dpr = 1.0f;
  /* A measurement switch for the tests: the shader then returns the shift
   * field instead of the composed picture. */
  glass->lens_debug = getenv("GLASS_V2_LENS_DEBUG") != NULL;
  glass->glyph_refraction = 1.0f;
  {
    const char *text = getenv("GLASS_V2_GLYPH_REFRACTION");
    if (text && *text) {
      char *end = NULL;
      float value = (float)strtod(text, &end);
      if (end && end != text && value >= 0.0f && value <= 8.0f)
        glass->glyph_refraction = value;
    }
  }

  HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
  if (!compiler) {
    snprintf(glass->error, sizeof glass->error,
             "d3dcompiler_47.dll is unavailable");
    return glass;
  }
  GlassV2Compile compile =
      (GlassV2Compile)(void *)GetProcAddress(compiler, "D3DCompile");
  if (!compile) {
    snprintf(glass->error, sizeof glass->error, "D3DCompile is missing");
    return glass;
  }
  /* Shader model 5 first; a 10.0 device only takes 4.0. */
  if (!compile_shader(glass, compile, "VSMain", "vs_5_0",
                      (void **)&glass->vertex) ||
      !compile_shader(glass, compile, "PSMain", "ps_5_0",
                      (void **)&glass->pixel)) {
    glass->error[0] = 0;
    if (!compile_shader(glass, compile, "VSMain", "vs_4_0",
                        (void **)&glass->vertex) ||
        !compile_shader(glass, compile, "PSMain", "ps_4_0",
                        (void **)&glass->pixel))
      return glass;
  }

  D3D11_BUFFER_DESC buffer;
  memset(&buffer, 0, sizeof buffer);
  buffer.ByteWidth = sizeof(V2Uniforms);
  buffer.Usage = D3D11_USAGE_DEFAULT;
  buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  if (FAILED(device->lpVtbl->CreateBuffer(device, &buffer, NULL,
                                          &glass->constants))) {
    snprintf(glass->error, sizeof glass->error,
             "the constant buffer was refused");
    return glass;
  }

  D3D11_SAMPLER_DESC sampler;
  memset(&sampler, 0, sizeof sampler);
  sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  sampler.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampler.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampler.MaxLOD = D3D11_FLOAT32_MAX;
  if (FAILED(device->lpVtbl->CreateSamplerState(device, &sampler,
                                                &glass->sampler))) {
    snprintf(glass->error, sizeof glass->error, "the sampler was refused");
    return glass;
  }

  /* The glyph field is float data. The body lens reads its gradient, and a
   * point sample quantises that gradient to whole pixels, which makes the
   * shift jitter from pixel to pixel, so the field is filtered instead: the
   * same field then gives a smooth normal and a smooth shift. */
  sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  if (FAILED(device->lpVtbl->CreateSamplerState(device, &sampler,
                                                &glass->glyph_sampler))) {
    snprintf(glass->error, sizeof glass->error,
             "the glyph sampler was refused");
    return glass;
  }

  /* The reference composites with gl.ONE / gl.ONE_MINUS_SRC_ALPHA and a
   * premultiplied result. */
  D3D11_BLEND_DESC blend;
  memset(&blend, 0, sizeof blend);
  blend.RenderTarget[0].BlendEnable = TRUE;
  blend.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
  blend.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
  blend.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
  blend.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
  blend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
  blend.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
  blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  if (FAILED(device->lpVtbl->CreateBlendState(device, &blend, &glass->blend))) {
    snprintf(glass->error, sizeof glass->error, "the blend state was refused");
    return glass;
  }

  D3D11_QUERY_DESC query;
  memset(&query, 0, sizeof query);
  query.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
  if (FAILED(device->lpVtbl->CreateQuery(device, &query,
                                         &glass->time_disjoint)))
    glass->time_disjoint = NULL;
  /* Signals that the probe's staging copy has run, so it can be mapped
   * without waiting. */
  query.Query = D3D11_QUERY_EVENT;
  if (FAILED(device->lpVtbl->CreateQuery(device, &query, &glass->probe_query)))
    glass->probe_query = NULL;
  query.Query = D3D11_QUERY_TIMESTAMP;
  if (glass->time_disjoint) {
    if (FAILED(device->lpVtbl->CreateQuery(device, &query,
                                           &glass->time_begin)) ||
        FAILED(device->lpVtbl->CreateQuery(device, &query, &glass->time_end))) {
      if (glass->time_begin) glass->time_begin->lpVtbl->Release(glass->time_begin);
      if (glass->time_end) glass->time_end->lpVtbl->Release(glass->time_end);
      glass->time_begin = glass->time_end = NULL;
      glass->time_disjoint->lpVtbl->Release(glass->time_disjoint);
      glass->time_disjoint = NULL;
    }
  }
  glass->ready = 1;
  return glass;
}

/* The backdrop the shader refracts: the frame that is already in the target,
 * copied on the GPU, with a full mip chain. Nothing is read back. */
static int ensure_scene(GlassV2 *glass, int width, int height) {
  if (glass->scene && glass->scene_view && glass->scene_width == width &&
      glass->scene_height == height)
    return 1;
  if (glass->scene_view) {
    glass->scene_view->lpVtbl->Release(glass->scene_view);
    glass->scene_view = NULL;
  }
  if (glass->scene) {
    glass->scene->lpVtbl->Release(glass->scene);
    glass->scene = NULL;
  }
  glass->scene_width = glass->scene_height = 0;
  D3D11_TEXTURE2D_DESC desc;
  memset(&desc, 0, sizeof desc);
  desc.Width = (UINT)width;
  desc.Height = (UINT)height;
  desc.MipLevels = 0; /* full chain, filled by GenerateMips */
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  desc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
  if (FAILED(glass->device->lpVtbl->CreateTexture2D(glass->device, &desc, NULL,
                                                    &glass->scene)) ||
      !glass->scene) {
    snprintf(glass->error, sizeof glass->error,
             "the backdrop texture was refused");
    return 0;
  }
  D3D11_SHADER_RESOURCE_VIEW_DESC srv;
  memset(&srv, 0, sizeof srv);
  srv.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  srv.Texture2D.MipLevels = (UINT)-1;
  if (FAILED(glass->device->lpVtbl->CreateShaderResourceView(
          glass->device, (ID3D11Resource *)glass->scene, &srv,
          &glass->scene_view)) ||
      !glass->scene_view) {
    snprintf(glass->error, sizeof glass->error,
             "the backdrop view was refused");
    return 0;
  }
  glass->scene_width = width;
  glass->scene_height = height;
  int longer = width > height ? width : height;
  glass->scene_levels = floorf(log2f((float)(longer > 1 ? longer : 2))) + 1.0f;
  return 1;
}

/* ---------------------------------------------------------------- probe -- */

/* The reference's light probe is a 64x64 copy of the backdrop and
 * sampleLuminance() reads it with a nearest sample. Downsampling to the same
 * grid here reproduces that. The row pitch is explicit because a mapped
 * staging texture pads its rows. */
static void fill_probe(GlassV2 *glass, const unsigned char *bgra, int stride,
                       int width, int height) {
  for (int py = 0; py < GLASS_V2_PROBE; py++) {
    int y0 = py * height / GLASS_V2_PROBE;
    int y1 = (py + 1) * height / GLASS_V2_PROBE;
    if (y1 <= y0) y1 = y0 + 1;
    if (y1 > height) y1 = height;
    for (int px = 0; px < GLASS_V2_PROBE; px++) {
      int x0 = px * width / GLASS_V2_PROBE;
      int x1 = (px + 1) * width / GLASS_V2_PROBE;
      if (x1 <= x0) x1 = x0 + 1;
      if (x1 > width) x1 = width;
      unsigned long long r = 0, g = 0, b = 0, n = 0;
      for (int y = y0; y < y1; y++) {
        const unsigned char *row = bgra + (size_t)y * stride;
        for (int x = x0; x < x1; x++) {
          b += row[x * 4 + 0];
          g += row[x * 4 + 1];
          r += row[x * 4 + 2];
          n++;
        }
      }
      if (!n) n = 1;
      float rr = (float)r / (float)n / 255.0f;
      float gg = (float)g / (float)n / 255.0f;
      float bb = (float)b / (float)n / 255.0f;
      glass->probe[py * GLASS_V2_PROBE + px] =
          0.2126f * rr + 0.7152f * gg + 0.0722f * bb;
    }
  }
  glass->have_probe = 1;
}

void glass_v2_set_probe(GlassV2 *glass, const unsigned char *bgra, int width,
                        int height) {
  if (!glass) return;
  if (!bgra || width < 1 || height < 1) {
    glass->have_probe = 0;
    return;
  }
  fill_probe(glass, bgra, width * 4, width, height);
}

void glass_v2_set_glyph(GlassV2 *glass, ID3D11ShaderResourceView *field,
                        float x, float y, float w, float h, float progress,
                        const float cells[][4], int cell_count) {
  if (!glass) return;
  glass->glyph_view = field;
  glass->glyph_rect[0] = x;
  glass->glyph_rect[1] = y;
  glass->glyph_rect[2] = w;
  glass->glyph_rect[3] = h;
  glass->glyph_progress = progress < 0.0f ? 0.0f : (progress > 1.0f ? 1.0f : progress);
  if (cell_count < 0) cell_count = 0;
  if (cell_count > 4) cell_count = 4;
  glass->glyph_cell_count = field && cells ? cell_count : 0;
  for (int i = 0; i < glass->glyph_cell_count; i++) {
    for (int j = 0; j < 4; j++) glass->glyph_cells[i][j] = cells[i][j];
  }
}

/* The reference reads its 64x64 probe canvas back from the GPU and refreshes
 * it at most every 84 ms. The pyramid the shader already builds holds the same
 * backdrop at the same small sizes, so the same cadence copies one mip level
 * of it into a staging texture and maps that: one small readback instead of a
 * second render pass, and the probe is the frame being drawn rather than
 * whatever a caller last handed over. */
static void refresh_probe(GlassV2 *glass, int width, int height, double time) {
  /* Without the completion event there is no readback that does not stall, so
   * the probe stays unset and the shader uses the material's angle. */
  if (!glass->probe_query) return;
  ID3D11DeviceContext *c = glass->context;

  /* The copy issued on an earlier frame is picked up only once the GPU has run
   * it. A GetData that would have to wait is skipped and the probe keeps its
   * last value, so the readback never stalls the frame: this is the reference
   * reading its probe back off the main thread, moved into the same thread
   * without the wait. */
  if (glass->probe_pending) {
    if (c->lpVtbl->GetData(c, (ID3D11Asynchronous *)glass->probe_query, NULL,
                           0, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
      return;
    glass->probe_pending = 0;
    D3D11_MAPPED_SUBRESOURCE mapped;
    if (SUCCEEDED(c->lpVtbl->Map(c, (ID3D11Resource *)glass->probe_stage, 0,
                                 D3D11_MAP_READ, 0, &mapped))) {
      fill_probe(glass, (const unsigned char *)mapped.pData,
                 (int)mapped.RowPitch, glass->probe_stage_width,
                 glass->probe_stage_height);
      c->lpVtbl->Unmap(c, (ID3D11Resource *)glass->probe_stage, 0);
    }
  }

  if (glass->have_probe && time - glass->probe_time < 0.084) return;
  glass->probe_time = time;

  /* The largest level that still has 64 pixels on both sides: enough for the
   * 64x64 grid, and only a few kilobytes to map. */
  int level = 0;
  while ((width >> (level + 1)) >= GLASS_V2_PROBE &&
         (height >> (level + 1)) >= GLASS_V2_PROBE)
    level++;
  int level_width = width >> level;
  int level_height = height >> level;

  if (!glass->probe_stage || glass->probe_stage_width != level_width ||
      glass->probe_stage_height != level_height) {
    if (glass->probe_stage) {
      glass->probe_stage->lpVtbl->Release(glass->probe_stage);
      glass->probe_stage = NULL;
    }
    D3D11_TEXTURE2D_DESC desc;
    memset(&desc, 0, sizeof desc);
    desc.Width = (UINT)level_width;
    desc.Height = (UINT)level_height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(glass->device->lpVtbl->CreateTexture2D(
            glass->device, &desc, NULL, &glass->probe_stage)) ||
        !glass->probe_stage)
      return;
    glass->probe_stage_width = level_width;
    glass->probe_stage_height = level_height;
  }

  c->lpVtbl->CopySubresourceRegion(c, (ID3D11Resource *)glass->probe_stage,
                                   0, 0, 0, 0, (ID3D11Resource *)glass->scene,
                                   (UINT)level, NULL);
  /* The query is read on a later frame, by which time the present of this one
   * has submitted the copy; nothing here waits for the GPU. */
  c->lpVtbl->End(c, (ID3D11Asynchronous *)glass->probe_query);
  glass->probe_pending = 1;
}

/* sampleLuminance() from the reference: normalised coordinates, nearest probe
 * pixel, 0.5 when no probe has been supplied. */
static float probe_luminance(const GlassV2 *glass, float x, float y) {
  if (!glass->have_probe) return 0.5f;
  int px = (int)lroundf(x * (GLASS_V2_PROBE - 1));
  int py = (int)lroundf(y * (GLASS_V2_PROBE - 1));
  if (px < 0) px = 0;
  if (py < 0) py = 0;
  if (px >= GLASS_V2_PROBE) px = GLASS_V2_PROBE - 1;
  if (py >= GLASS_V2_PROBE) py = GLASS_V2_PROBE - 1;
  return glass->probe[py * GLASS_V2_PROBE + px];
}

/* lightDirection() from the reference: the luminance gradient under the
 * component, eased into the material's own angle so a high-contrast edge in
 * the backdrop cannot swing the key light around. */
static void light_direction(const GlassV2 *glass, const GlassV2Shape *shape,
                            float width, float height, float fallback_angle,
                            float out[2]) {
  static const float positions[3] = {-0.34f, 0.0f, 0.34f};
  float gradient_x = 0.0f, gradient_y = 0.0f;
  for (int sy = 0; sy < 3; sy++) {
    for (int sx = 0; sx < 3; sx++) {
      float x = (shape->x + shape->w * (0.5f + positions[sx])) /
                (width > 1.0f ? width : 1.0f);
      float y = (shape->y + shape->h * (0.5f + positions[sy])) /
                (height > 1.0f ? height : 1.0f);
      float light = probe_luminance(glass, x, y);
      gradient_x += positions[sx] * light;
      gradient_y += positions[sy] * light;
    }
  }
  float radians = fallback_angle * GLASS_V2_PI / 180.0f;
  float fallback_x = cosf(radians), fallback_y = sinf(radians);
  float contrast = sqrtf(gradient_x * gradient_x + gradient_y * gradient_y) / 3.0f;
  if (contrast < 0.008f) {
    out[0] = fallback_x;
    out[1] = fallback_y;
    return;
  }
  float length = sqrtf(gradient_x * gradient_x + gradient_y * gradient_y);
  if (length <= 0.0f) length = 1.0f;
  float auto_x = -gradient_x / length;
  float auto_y = gradient_y / length;
  float raw = (contrast - 0.015f) / 0.13f;
  if (raw < 0.0f) raw = 0.0f;
  if (raw > 1.0f) raw = 1.0f;
  float strength = raw * raw * (3.0f - 2.0f * raw) * 0.58f;
  float mixed_x = fallback_x * (1.0f - strength) + auto_x * strength;
  float mixed_y = fallback_y * (1.0f - strength) + auto_y * strength;
  float mixed_length = sqrtf(mixed_x * mixed_x + mixed_y * mixed_y);
  if (mixed_length <= 0.0f) mixed_length = 1.0f;
  out[0] = mixed_x / mixed_length;
  out[1] = mixed_y / mixed_length;
}

/* tintLightForElement() from the reference: a fixed 24 px neighbourhood around
 * the centre decides whether the tinted material is the light or dark one. */
static float tint_light(const GlassV2 *glass, const GlassV2Shape *shape,
                        float width, float height) {
  static const float positions[3] = {-24.0f, 0.0f, 24.0f};
  float center_x = shape->x + shape->w * 0.5f;
  float center_y = shape->y + shape->h * 0.5f;
  float luminance_sum = 0.0f;
  for (int sy = 0; sy < 3; sy++) {
    for (int sx = 0; sx < 3; sx++) {
      float x = (center_x + positions[sx]) / (width > 1.0f ? width : 1.0f);
      float y = (center_y + positions[sy]) / (height > 1.0f ? height : 1.0f);
      luminance_sum += probe_luminance(glass, x, y);
    }
  }
  float average = luminance_sum / 9.0f;
  float t = (average - 0.22f) / (0.50f - 0.22f);
  if (t < 0.0f) t = 0.0f;
  if (t > 1.0f) t = 1.0f;
  return t * t * (3.0f - 2.0f * t);
}

/* -------------------------------------------------------------- pipeline -- */

/* The device context is shared with the decoder and the compositor, so every
 * piece of state this draw touches is saved and put back. */
typedef struct {
  ID3D11RenderTargetView *rtv;
  ID3D11DepthStencilView *dsv;
  ID3D11VertexShader *vs;
  ID3D11PixelShader *ps;
  ID3D11InputLayout *layout;
  ID3D11Buffer *ps_constants;
  ID3D11Buffer *vs_constants;
  ID3D11SamplerState *sampler;
  ID3D11ShaderResourceView *srv0;
  ID3D11SamplerState *sampler1;
  ID3D11ShaderResourceView *srv1;
  ID3D11BlendState *blend;
  float blend_factor[4];
  UINT blend_mask;
  D3D11_VIEWPORT viewport;
  D3D11_PRIMITIVE_TOPOLOGY topology;
  UINT viewports;
} SavedState;

static void save_state(GlassV2 *glass, SavedState *state) {
  ID3D11DeviceContext *c = glass->context;
  memset(state, 0, sizeof *state);
  c->lpVtbl->OMGetRenderTargets(c, 1, &state->rtv, &state->dsv);
  c->lpVtbl->PSGetShader(c, &state->ps, NULL, NULL);
  c->lpVtbl->VSGetShader(c, &state->vs, NULL, NULL);
  c->lpVtbl->IAGetInputLayout(c, &state->layout);
  c->lpVtbl->PSGetConstantBuffers(c, 0, 1, &state->ps_constants);
  c->lpVtbl->VSGetConstantBuffers(c, 0, 1, &state->vs_constants);
  c->lpVtbl->PSGetSamplers(c, 0, 1, &state->sampler);
  c->lpVtbl->PSGetShaderResources(c, 0, 1, &state->srv0);
  c->lpVtbl->PSGetSamplers(c, 1, 1, &state->sampler1);
  c->lpVtbl->PSGetShaderResources(c, 1, 1, &state->srv1);
  c->lpVtbl->OMGetBlendState(c, &state->blend, state->blend_factor,
                             &state->blend_mask);
  state->viewports = 1;
  c->lpVtbl->RSGetViewports(c, &state->viewports, &state->viewport);
  c->lpVtbl->IAGetPrimitiveTopology(c, &state->topology);
}

static void restore_state(GlassV2 *glass, SavedState *state) {
  ID3D11DeviceContext *c = glass->context;
  ID3D11ShaderResourceView *none = NULL;
  c->lpVtbl->PSSetShaderResources(c, 0, 1, &none);
  c->lpVtbl->OMSetRenderTargets(c, 1, &state->rtv, state->dsv);
  c->lpVtbl->PSSetShader(c, state->ps, NULL, 0);
  c->lpVtbl->VSSetShader(c, state->vs, NULL, 0);
  c->lpVtbl->IASetInputLayout(c, state->layout);
  c->lpVtbl->PSSetConstantBuffers(c, 0, 1, &state->ps_constants);
  c->lpVtbl->VSSetConstantBuffers(c, 0, 1, &state->vs_constants);
  c->lpVtbl->PSSetSamplers(c, 0, 1, &state->sampler);
  c->lpVtbl->PSSetShaderResources(c, 0, 1, &state->srv0);
  c->lpVtbl->PSSetSamplers(c, 1, 1, &state->sampler1);
  c->lpVtbl->PSSetShaderResources(c, 1, 1, &state->srv1);
  c->lpVtbl->OMSetBlendState(c, state->blend, state->blend_factor,
                             state->blend_mask);
  if (state->viewports > 0) c->lpVtbl->RSSetViewports(c, 1, &state->viewport);
  c->lpVtbl->IASetPrimitiveTopology(c, state->topology);
  if (state->rtv) state->rtv->lpVtbl->Release(state->rtv);
  if (state->dsv) state->dsv->lpVtbl->Release(state->dsv);
  if (state->vs) state->vs->lpVtbl->Release(state->vs);
  if (state->ps) state->ps->lpVtbl->Release(state->ps);
  if (state->layout) state->layout->lpVtbl->Release(state->layout);
  if (state->ps_constants) state->ps_constants->lpVtbl->Release(state->ps_constants);
  if (state->vs_constants) state->vs_constants->lpVtbl->Release(state->vs_constants);
  if (state->sampler) state->sampler->lpVtbl->Release(state->sampler);
  if (state->srv0) state->srv0->lpVtbl->Release(state->srv0);
  if (state->sampler1) state->sampler1->lpVtbl->Release(state->sampler1);
  if (state->srv1) state->srv1->lpVtbl->Release(state->srv1);
  if (state->blend) state->blend->lpVtbl->Release(state->blend);
}

int glass_v2_draw(GlassV2 *glass, ID3D11Texture2D *target, int width,
                  int height, const GlassV2Material *material,
                  const GlassV2Shape *shapes, int count, double time) {
  if (!glass || !glass->ready || !glass->device || !glass->context || !target ||
      !material || !shapes || count <= 0 || width < 2 || height < 2)
    return 0;
  if (count > GLASS_V2_MAX_SHAPES) count = GLASS_V2_MAX_SHAPES;
  if (!ensure_scene(glass, width, height)) return 0;

  LARGE_INTEGER frequency, start, finish;
  QueryPerformanceFrequency(&frequency);
  QueryPerformanceCounter(&start);

  ID3D11DeviceContext *c = glass->context;
  SavedState saved;
  save_state(glass, &saved);

  collect_timestamps(glass);
  int measuring = 0;
  if (glass->time_disjoint && !glass->time_pending) {
    c->lpVtbl->Begin(c, (ID3D11Asynchronous *)glass->time_disjoint);
    c->lpVtbl->End(c, (ID3D11Asynchronous *)glass->time_begin);
    glass->time_pending = 1;
    measuring = 1;
  }

  /* A subresource copy, not CopyResource: the backdrop texture carries a full
   * mip chain and the target has one level, which CopyResource refuses. */
  D3D11_BOX frame_box;
  memset(&frame_box, 0, sizeof frame_box);
  frame_box.right = (UINT)width;
  frame_box.bottom = (UINT)height;
  frame_box.back = 1;
  c->lpVtbl->CopySubresourceRegion(c, (ID3D11Resource *)glass->scene, 0, 0, 0,
                                   0, (ID3D11Resource *)target, 0, &frame_box);
  glass->copies++;
  c->lpVtbl->GenerateMips(c, glass->scene_view);
  glass->mips++;
  /* The light directions below read the probe, so it is refreshed from this
   * frame's backdrop pyramid first. */
  refresh_probe(glass, width, height, time);

  V2Uniforms uniforms;
  memset(&uniforms, 0, sizeof uniforms);
  uniforms.res[0] = (float)width;
  uniforms.res[1] = (float)height;
  uniforms.dpr = glass->dpr;
  uniforms.mips = glass->scene_levels;
  uniforms.backdropBlur = material->backdropBlur * glass->dpr;
  uniforms.refraction = material->refraction * glass->dpr;
  uniforms.edgeReach = material->edgeReach;
  uniforms.edgeWidth = material->edgeWidth;
  uniforms.dispersion = material->dispersion;
  uniforms.body = material->body;
  uniforms.absorption = material->absorption;
  uniforms.rim = material->rim;
  uniforms.reflection = material->reflection;
  uniforms.highlight = material->highlight;
  uniforms.echo = material->echo;
  uniforms.hairline = material->hairline;
  uniforms.hairWidth = material->hairWidth;
  uniforms.shapeCount = count;
  uniforms.outputLinear = 0;
  uniforms.debugLens = glass->lens_debug ? 1.0f : 0.0f;
  uniforms.glyphOptics[0] = glass->glyph_refraction;

  /* The light easing: the reference blends towards the sampled direction with
   * 1 - exp(-elapsed / 280 ms). */
  float blend = 1.0f;
  if (glass->light_time > 0.0) {
    double elapsed = (time - glass->light_time) * 1000.0;
    if (elapsed < 0.0) elapsed = 0.0;
    if (elapsed < 100.0) blend = 1.0f - expf((float)(-elapsed / 280.0));
  }
  glass->light_time = time;

  float css_width = (float)width / glass->dpr;
  float css_height = (float)height / glass->dpr;
  for (int i = 0; i < count; i++) {
    const GlassV2Shape *shape = &shapes[i];
    float short_side = shape->w < shape->h ? shape->w : shape->h;
    if (short_side <= 0.0f) continue;
    float radius = shape->radius >= 0.0f
                       ? shape->radius
                       : short_side * 0.5f * material->roundness;
    float limit = short_side * 0.5f;
    if (radius > limit) radius = limit;
    uniforms.shapeA[i][0] = (shape->x + shape->w * 0.5f) * glass->dpr;
    uniforms.shapeA[i][1] =
        (float)height - (shape->y + shape->h * 0.5f) * glass->dpr;
    uniforms.shapeA[i][2] = shape->w * 0.5f * glass->dpr;
    /* The reference's glyph optics scale against the stroke, not the box. */
    uniforms.shapeA[i][3] = shape->kind == GLASS_V2_GLYPH
                                ? fmaxf(10.0f, shape->h * 0.11f) * glass->dpr
                                : shape->h * 0.5f * glass->dpr;
    uniforms.shapeB[i][0] = (float)shape->kind;
    uniforms.shapeB[i][1] = radius * glass->dpr;
    uniforms.shapeB[i][2] = shape->tint >= 0.0f ? shape->tint : material->tint;
    uniforms.shapeB[i][3] = shape->tintLight >= 0.0f
                               ? shape->tintLight
                               : tint_light(glass, shape, css_width, css_height);
    uniforms.shapeC[i][0] =
        shape->frost >= 0.0f ? shape->frost : material->frost;
    uniforms.shapeC[i][1] = shape->opacity;
    uniforms.shapeC[i][2] = shape->pressure;
    uniforms.shapeD[i][0] = shape->pressureAxes[0];
    uniforms.shapeD[i][1] = shape->pressureAxes[1];

    float target[2];
    if (shape->hasLight) {
      target[0] = shape->lightDir[0];
      target[1] = shape->lightDir[1];
    } else {
      light_direction(glass, shape, css_width, css_height, material->lightAngle,
                      target);
    }
    if (!glass->light_valid[i] || blend >= 1.0f) {
      glass->light[i][0] = target[0];
      glass->light[i][1] = target[1];
      glass->light_valid[i] = 1;
    } else {
      float mixed_x = glass->light[i][0] * (1.0f - blend) + target[0] * blend;
      float mixed_y = glass->light[i][1] * (1.0f - blend) + target[1] * blend;
      float length = sqrtf(mixed_x * mixed_x + mixed_y * mixed_y);
      if (length <= 0.0f) length = 1.0f;
      glass->light[i][0] = mixed_x / length;
      glass->light[i][1] = mixed_y / length;
    }
    uniforms.shapeD[i][2] = glass->light[i][0];
    uniforms.shapeD[i][3] = glass->light[i][1];
  }

  if (glass->glyph_view) {
    uniforms.glyphRect[0] = glass->glyph_rect[0] * glass->dpr;
    uniforms.glyphRect[1] = (float)height - (glass->glyph_rect[1] +
                                             glass->glyph_rect[3]) *
                                                glass->dpr;
    uniforms.glyphRect[2] = glass->glyph_rect[2] * glass->dpr;
    uniforms.glyphRect[3] = glass->glyph_rect[3] * glass->dpr;
    uniforms.glyphAnim[0] = glass->glyph_progress;
    uniforms.glyphAnim[1] = glass->glyph_rect[3] * glass->dpr;
    uniforms.glyphAnim[2] = (float)glass->glyph_cell_count;
    for (int i = 0; i < 4; i++) {
      uniforms.glyphCells[i][0] = glass->glyph_cells[i][0] * glass->dpr;
      uniforms.glyphCells[i][1] = glass->glyph_cells[i][1] * glass->dpr;
      /* y is measured from the bottom in fragment space. */
      uniforms.glyphCells[i][2] =
          (float)height - glass->glyph_cells[i][3] * glass->dpr;
      uniforms.glyphCells[i][3] =
          (float)height - glass->glyph_cells[i][2] * glass->dpr;
    }
  }

  D3D11_VIEWPORT viewport = {0.0f, 0.0f, (float)width, (float)height, 0.0f,
                             1.0f};
  ID3D11RenderTargetView *rtv = NULL;
  D3D11_RENDER_TARGET_VIEW_DESC rtv_desc;
  memset(&rtv_desc, 0, sizeof rtv_desc);
  rtv_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  rtv_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
  if (FAILED(glass->device->lpVtbl->CreateRenderTargetView(
          glass->device, (ID3D11Resource *)target, &rtv_desc, &rtv)) ||
      !rtv) {
    snprintf(glass->error, sizeof glass->error,
             "the render target view was refused");
    restore_state(glass, &saved);
    return 0;
  }
  c->lpVtbl->OMSetRenderTargets(c, 1, &rtv, NULL);
  c->lpVtbl->RSSetViewports(c, 1, &viewport);
  c->lpVtbl->IASetInputLayout(c, NULL);
  c->lpVtbl->IASetPrimitiveTopology(c, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  c->lpVtbl->VSSetShader(c, glass->vertex, NULL, 0);
  c->lpVtbl->PSSetShader(c, glass->pixel, NULL, 0);
  c->lpVtbl->PSSetSamplers(c, 0, 1, &glass->sampler);
  c->lpVtbl->PSSetConstantBuffers(c, 0, 1, &glass->constants);
  c->lpVtbl->VSSetConstantBuffers(c, 0, 1, &glass->constants);
  c->lpVtbl->UpdateSubresource(c, (ID3D11Resource *)glass->constants, 0, NULL,
                               &uniforms, 0, 0);
  c->lpVtbl->PSSetShaderResources(c, 0, 1, &glass->scene_view);
  if (glass->glyph_view && glass->glyph_sampler) {
    c->lpVtbl->PSSetShaderResources(c, 1, 1, &glass->glyph_view);
    c->lpVtbl->PSSetSamplers(c, 1, 1, &glass->glyph_sampler);
  }
  float factor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  c->lpVtbl->OMSetBlendState(c, glass->blend, factor, 0xFFFFFFFF);
  c->lpVtbl->Draw(c, 4, 0);

  rtv->lpVtbl->Release(rtv);
  if (measuring) {
    c->lpVtbl->End(c, (ID3D11Asynchronous *)glass->time_end);
    c->lpVtbl->End(c, (ID3D11Asynchronous *)glass->time_disjoint);
  }
  restore_state(glass, &saved);
  QueryPerformanceCounter(&finish);
  if (frequency.QuadPart > 0)
    glass->last_micros = (unsigned long long)((finish.QuadPart - start.QuadPart) *
                                              1000000 / frequency.QuadPart);
  glass->draws++;
  return count;
}

#endif /* _WIN32 */
