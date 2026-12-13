/* The clock material on the GPU.
 *
 * This shader shares material controls with `glass.c::shade_point` but is not
 * pixel-identical: its chromatic samples and frost implementation differ.
 * The CPU builds four box-blurred copies, while the GPU reads four levels of a
 * mip chain of the current frame;
 * the mip chain is what makes the digits follow the picture without a copy
 * back and without the render waiting on anything.
 *
 * `resolve` mirrors `glass.c::resolve`: the authored recipe is first made
 * size-dependent by `glass_material_for_text`, then the lengths are resolved
 * for the glyph's measured stroke and the surface height.
 */
#if defined(_WIN32)

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include "glass_gpu.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GLASS_GPU_MASK_SLOTS 8
#define GLASS_GPU_TARGET_SLOTS 4
#define GLASS_GPU_PI 3.14159265358979323846f
/* Same flag as D3DCOMPILE_OPTIMIZATION_LEVEL3; not every d3dcompiler.h in a
 * cross toolchain has it. */
#define GLASS_GPU_COMPILE_FAST (1u << 15)

typedef struct {
  float surface[4];     /* width, height, 1/width, 1/height */
  float rect[4];        /* quad x, y, width, height */
  float clip[4];        /* clock line x, y, width, height */
  float mask_origin[4]; /* origin x, origin y, 1/scale, scale */
  float mask_size[4];   /* mask width, height, 1/width, 1/height */
  float face[4];        /* face_opacity, fill_opacity, tint_opacity, white */
  float grade[4];       /* saturation, contrast, brightness, holding_tone */
  float tint[4];        /* r, g, b */
  float blur_weight[4];
  float blur_dist[4];   /* surface px */
  float blur_lod[4];    /* mip level */
  float veil[4];        /* veil, lift, weight sum */
  float edge[4];        /* start, end, opacity start, opacity end */
  float edge_b[4];      /* clarity, light, bleed, bleed height px */
  float lens_a[4];      /* inner amount, outer amount, offset px, rim band px */
  float lens_b[4];      /* inv inner height, inv outer height, threshold0, window */
  float lens_c[4];      /* aberration amount, inv height, offset px, angle rad */
  float key_l[4];       /* key x, key y, key highlight, key height px */
  float key_m[4];       /* exponent, fill x, fill y, fill highlight */
  float key_n[4];       /* fill height px, line width px, opacity, shimmer phase */
  float shadow_a[4];    /* ring shadow, ring width, ring height, ring offset px */
  float shadow_b[4];    /* shadow opacity, shadow height, shadow offset px, dark specular */
  float shadow_c[4];    /* ring offset x, shimmer, scale, shadow offset x */
  float scene[4];       /* scene region x, y, 1/width, 1/height */
  float body[4];        /* body lens amount px, body height px */
  float face_cm[3][4];  /* affine RGB rows */
  float bleed_cm[3][4];
  float key_curve[4];   /* amount, offset, spread, unused */
} Uniforms;

typedef struct {
  const void *key;
  int width, height;
  ID3D11Texture2D *texture;
  ID3D11ShaderResourceView *view;
  unsigned long long used;
} MaskSlot;

typedef struct {
  ID3D11Texture2D *texture;
  ID3D11RenderTargetView *view;
  unsigned long long used;
} TargetSlot;

struct GlassGpu {
  ID3D11Device *device;
  ID3D11DeviceContext *context;
  ID3D11VertexShader *vertex;
  ID3D11PixelShader *pixel;
  ID3D11Buffer *constants;
  ID3D11SamplerState *sampler;
  ID3D11BlendState *blend;
  ID3D11Texture2D *scene;
  ID3D11ShaderResourceView *scene_view;
  int scene_width, scene_height;
  /* Where the region in `scene` starts on the surface. Only the digits'
   * neighbourhood is copied, not the whole frame. */
  int scene_x, scene_y;
  MaskSlot masks[GLASS_GPU_MASK_SLOTS];
  TargetSlot targets[GLASS_GPU_TARGET_SLOTS];
  unsigned long long clock;
  unsigned long long draws;
  unsigned long long uploads;
  unsigned long long last_micros;
  int last_direct;
  int ready;
  char error[256];
};

/* -------------------------------------------------------------- shaders -- */

static const char *kShaderSource =
    "cbuffer Params : register(b0)\n"
    "{\n"
    "  float4 surface;\n"
    "  float4 rect;\n"
    "  float4 clipRect;\n"
    "  float4 maskOrigin;\n"
    "  float4 maskSize;\n"
    "  float4 face;\n"
    "  float4 grade;\n"
    "  float4 tintCol;\n"
    "  float4 blurWeight;\n"
    "  float4 blurDist;\n"
    "  float4 blurLod;\n"
    "  float4 veil;\n"
    "  float4 edge;\n"
    "  float4 edgeB;\n"
    "  float4 lensA;\n"
    "  float4 lensB;\n"
    "  float4 lensC;\n"
    "  float4 keyL;\n"
    "  float4 keyM;\n"
    "  float4 keyN;\n"
    "  float4 shadowA;\n"
    "  float4 shadowB;\n"
    "  float4 shadowC;\n"
    "  float4 sceneRect;\n"
    "  float4 bodyLens;\n"
    "  float4 faceCM0; float4 faceCM1; float4 faceCM2;\n"
    "  float4 bleedCM0; float4 bleedCM1; float4 bleedCM2;\n"
    "  float4 keyCurve;\n"
    "};\n"
    "Texture2D SceneTex : register(t0);\n"
    "Texture2D MaskTex : register(t1);\n"
    "SamplerState SceneSampler : register(s0);\n"
    "\n"
    "struct VsOut { float4 pos : SV_Position; float2 p : TEXCOORD0; };\n"
    "\n"
    "VsOut VSMain(uint id : SV_VertexID)\n"
    "{\n"
    "  float2 corner = float2(id & 1u, id >> 1u);\n"
    "  float2 p = rect.xy + corner * rect.zw;\n"
    "  VsOut o;\n"
    "  o.pos = float4(p.x * surface.z * 2.0 - 1.0,\n"
    "                 1.0 - p.y * surface.w * 2.0, 0.0, 1.0);\n"
    "  o.p = p;\n"
    "  return o;\n"
    "}\n"
    "\n"
    "float2 MaskAt(int2 i)\n"
    "{\n"
    "  int2 limit = int2(maskSize.xy) - 1;\n"
    "  return MaskTex.Load(int3(clamp(i, int2(0, 0), limit), 0)).rg;\n"
    "}\n"
    "\n"
    "/* One sample of the picture behind the glass, at a mip level that stands in\n"
    " * for one of the four frost levels, then the same veil and lift the CPU\n"
    " * backdrop applies. */\n"
    "/* `q` is a surface pixel position; the scene texture holds only the region\n"
    " * around the digits, so the position is remapped into it. */\n"
    "float3 BackPx(float2 q, float lod)\n"
    "{\n"
    "  float2 uv = (q - sceneRect.xy) * sceneRect.zw;\n"
    "  float3 c = SceneTex.SampleLevel(SceneSampler, uv, lod).rgb;\n"
    "  return saturate(c * veil.x + veil.y);\n"
    "}\n"
    "float KeySdfFactor(float d, float width, float2 n)\n"
    "{\n"
    "  float h = keyL.w;\n"
    "  if (h <= 0.0) return 0.0;\n"
    "  width = max(width, 0.0001);\n"
    "  float sd = d + keyCurve.y;\n"
    "  float inward = -sd;\n"
    "  if (sd >= 0.5 * width || inward >= h + 0.5 * width) return 0.0;\n"
    "  float v = 1.0 - saturate(inward / h);\n"
    "  float falloff = (v != 0.0 ? 0.25 : 0.0) + 0.75 * v;\n"
    "  float band = falloff * saturate((sd + h) / width + 0.5) *\n"
    "               saturate(inward / width + 0.5);\n"
    "  float direction = dot(n, keyL.xy);\n"
    "  float denom = max(1.0 - keyCurve.z, 0.000001);\n"
    "  float a = band * saturate(( direction - keyCurve.z) / denom);\n"
    "  float b = band * saturate((-direction - keyCurve.z) / denom);\n"
    "  return a / max(1.0 + keyCurve.x * (1.0 - a), 0.000001) +\n"
    "         b / max(1.0 + keyCurve.x * (1.0 - b), 0.000001);\n"
    "}\n"
    "\n"
    "float4 PSMain(VsOut vertex) : SV_Target\n"
    "{\n"
    "  float2 p = vertex.p;\n"
    "  if (p.x < clipRect.x || p.y < clipRect.y || p.x >= clipRect.x + clipRect.z ||\n"
    "      p.y >= clipRect.y + clipRect.w)\n"
    "    discard;\n"
    "  float2 mp = (p - maskOrigin.xy) * maskOrigin.z;\n"
    "  int2 ip = int2(floor(mp));\n"
    "  if (ip.x < 0 || ip.y < 0 || ip.x >= (int)maskSize.x ||\n"
    "      ip.y >= (int)maskSize.y)\n"
    "    discard;\n"
    "  float2 m = MaskTex.Load(int3(ip, 0)).rg;\n"
    "  float coverage = m.y;\n"
    "  float d = m.x * maskOrigin.w;\n"
    "  float dwidth = max(fwidth(d), 0.0001);\n"
    "  if (coverage <= 0.002) discard;\n"
    "  float2 delta = float2(MaskAt(ip + int2(1, 0)).x - MaskAt(ip + int2(-1, 0)).x,\n"
    "                        MaskAt(ip + int2(0, 1)).x - MaskAt(ip + int2(0, -1)).x);\n"
    "  float len = length(delta);\n"
    "  float2 n = len > 0.0001 ? delta / len : float2(0.0, -1.0);\n"
    "\n"
    "  float depth = -d;\n"
    "  float inside = depth >= 0.0 ? 1.0 : 0.0;\n"
    "  float rim = saturate(1.0 - depth / lensA.w);\n"
    "  float rim2 = rim * rim;\n"
    "  float rimLine = saturate(1.0 - depth / keyN.y);\n"
    "\n"
    "  /* Pass 1: the face, four frost levels along the normal. */\n"
    "  float3 body = float3(0.0, 0.0, 0.0);\n"
    "  float weightSum = max(veil.z, 0.0001);\n"
    "  [unroll] for (int level = 0; level < 4; level++) {\n"
    "    float weight = blurWeight[level];\n"
    "    if (weight <= 0.0) continue;\n"
    "    /* AIR uses the same eased refraction profile for the backdrop shift:\n"
    "     * shift = amount * (1 - sqrt(t * (2 - t))).  Keep the GPU path\n"
    "     * consistent with the recovered shader instead of the former linear\n"
    "     * approximation. */\n"
    "    float bodyT = saturate((max(depth, 0.0) - bodyLens.z) * bodyLens.y);\n"
    "    float bodyProfile = 1.0 - sqrt(bodyT * (2.0 - bodyT));\n"
    "    float bodyShift = bodyLens.x * bodyProfile;\n"
    "    float distance = blurDist[level] * (0.6 + 0.4 * rim) + bodyShift;\n"
    "    body += (weight / weightSum) * BackPx(p + n * distance, blurLod[level]);\n"
    "  }\n"
    "\n"
    "  /* Pass 2: the lens, then the sharp picture mixed in over the rim band. */\n"
    "  float amount = lerp(lensA.y, lensA.x, inside);\n"
    "  float invHeight = lerp(lensB.y, lensB.x, inside);\n"
    "  float t = saturate((max(depth, 0.0) - lensA.z) * invHeight);\n"
    "  t = saturate((t - lensB.z) / lensB.w);\n"
    "  float lensProfile = 1.0 - sqrt(t * (2.0 - t));\n"
    "  float lens = amount * lensProfile;\n"
    "  if (inside < 0.5) lens = -lens;\n"
    "  float2 lensPx = p + n * lens;\n"
    "  float3 crisp = BackPx(lensPx, 0.0);\n"
    "  if (abs(lensC.x) > 0.0) {\n"
    "    float abT = saturate((depth - lensC.z) * lensC.y);\n"
    "    float aberr = lensC.x * (1.0 - sqrt(abT * (2.0 - abT))) * shadowC.z;\n"
    "    float ca = cos(lensC.w);\n"
    "    float sa = sin(lensC.w);\n"
    "    float2 axis = float2(n.x * ca - n.y * sa, n.x * sa + n.y * ca);\n"
    "    /* QuartzCore's foreground AIR accumulates seven samples: three\n"
    "     * on one side and four on the other, with triangular RGB weights.\n"
    "     * SceneTex is an opaque video backdrop; the source's alpha handling\n"
    "     * must be restored separately when transparent inputs are supported. */\n"
    "    float3 spectrum = 0.0;\n"
    "    [unroll] for (int i = 0; i < 3; ++i) {\n"
    "      float w = 1.0 - float(i) / 3.0;\n"
    "      float3 s = BackPx(lensPx + axis * aberr * w, 0.0);\n"
    "      spectrum.r += s.r * w; spectrum.g += s.g * (1.0 - w);\n"
    "    }\n"
    "    [unroll] for (int i = 0; i < 4; ++i) {\n"
    "      float w = float(i) / 3.0;\n"
    "      float3 s = BackPx(lensPx - axis * aberr * w, 0.0);\n"
    "      spectrum.g += s.g * (1.0 - w); spectrum.b += s.b * w;\n"
    "    }\n"
    "    crisp = spectrum * float3(0.5, 1.0 / 3.0, 0.5);\n"
    "  }\n"
    "  float clarity = saturate(edgeB.x) * lensProfile;\n"
    "  body = lerp(body, crisp, clarity);\n"
    "  if (edgeB.z > 0.0) {\n"
    "    float3 bleed = BackPx(p + n * edgeB.w * shadowC.z, 0.0);\n"
    "    bleed = float3(dot(bleedCM0, float4(bleed, 1.0)),\n"
    "                   dot(bleedCM1, float4(bleed, 1.0)),\n"
    "                   dot(bleedCM2, float4(bleed, 1.0)));\n"
    "    body = lerp(body, bleed, saturate(edgeB.z) * rim2);\n"
    "  }\n"
    "\n"
    "  /* Pass 3: grade the face. */\n"
    "  body = float3(dot(faceCM0, float4(body, 1.0)),\n"
    "                dot(faceCM1, float4(body, 1.0)),\n"
    "                dot(faceCM2, float4(body, 1.0)));\n"
    "  float luma = dot(body, float3(0.2126, 0.7152, 0.0722));\n"
    "  body = luma + (body - luma) * grade.x;\n"
    "  body = (body - 0.5) * grade.y + 0.5;\n"
    "  float tone = saturate(grade.w);\n"
    "  if (tone > 0.0)\n"
    "    body *= float3(1.0 - tone * 0.55, 1.0 - tone * 0.55, 1.0 - tone * 0.5);\n"
    "  body += grade.z.xxx;\n"
    "  body = lerp(body, float3(1.0, 1.0, 1.0), face.w);\n"
    "  body = lerp(body, tintCol.rgb, face.z);\n"
    "  body = lerp(body, float3(1.0, 1.0, 1.0), face.y);\n"
    "\n"
    "  /* Pass 4: the edge ramp. */\n"
    "  float edgeT = saturate((d - edge.x) / (edge.y - edge.x));\n"
    "  float edgeOpacity = lerp(edge.z, edge.w, edgeT);\n"
    "  float keep = 1.0 - edgeOpacity;\n"
    "\n"
    "  /* Pass 5: the key and fill highlights. */\n"
    "  float lit = saturate(dot(n, keyL.xy));\n"
    /* keyM.yz is the fill direction; keyM.w is its intensity. */
    "  float litFill = saturate(dot(n, keyM.yz));\n"
    "  float sweep = 1.0;\n"
    "  if (shadowC.y > 0.0) {\n"
    "    float phase = atan2(n.y, n.x) - keyN.w;\n"
    "    sweep = saturate(0.5 + 0.5 * cos(phase));\n"
    "    sweep = lerp(1.0, sweep, shadowC.y);\n"
    "  }\n"
    "  float keyLight = saturate(keyL.z) * KeySdfFactor(d, dwidth, n) * sweep;\n"
    "  float fillBand = saturate(1.0 - depth / keyN.x);\n"
    "  float fillLight = saturate(keyM.w) * fillBand * (0.35 + 0.65 * litFill);\n"
    /* Most of the thin line is neutral so the whole outline reads as glass
     * edge; the light direction only decides where it is brightest. */
    "  float edgeLight = saturate(edgeB.y) * rim2 * (0.72 + 0.28 * lit);\n"
    "  float light = saturate(keyLight + fillLight + edgeLight);\n"
    "  body = lerp(body, float3(1.0, 1.0, 1.0),\n"
    "              float3(light * 0.94, light * 0.96, light));\n"
    "\n"
    "  /* Pass 6: the shadows. */\n"
    "  float shadowSide = saturate(-n.y + 0.35);\n"
    "  if (shadowA.x > 0.0) {\n"
    "    float offset = shadowA.w + shadowC.x * n.x * shadowC.z;\n"
    "    float band = saturate(1.0 - abs(depth + offset) / shadowA.y);\n"
    "    band *= saturate(1.0 - max(depth, 0.0) / (shadowA.y + shadowA.z));\n"
    "    float dark = saturate(shadowA.x) * band * shadowSide *\n"
    "                 saturate(1.0 - keyL.z * 0.4);\n"
    "    body *= 1.0 - dark;\n"
    "  }\n"
    "  if (shadowB.x > 0.0) {\n"
    "    float band = saturate(1.0 - max(depth + shadowB.z + shadowC.w * n.x, 0.0) /\n"
    "                                    shadowB.y);\n"
    "    body *= 1.0 - saturate(shadowB.x) * band * shadowSide;\n"
    "  }\n"
    "  if (shadowB.w > 0.0)\n"
    "    body *= 1.0 - saturate(shadowB.w) * rimLine * (1.0 - lit);\n"
    "\n"
    "  /* Pass 7: alpha, exactly as the CPU path computes it. */\n"
    "  float faceAlpha = saturate(face.x) * keep;\n"
    "  float rimAlpha = edgeOpacity * 0.55 + saturate(edgeB.y) * rimLine * 0.45;\n"
    "  float alpha = saturate(faceAlpha + rimAlpha) * coverage * keyN.z;\n"
    "  if (alpha <= 0.0001) discard;\n"
    "  return float4(saturate(body) * alpha, alpha);\n"
    "}\n";

typedef HRESULT(WINAPI *GlassD3DCompile)(const void *source, size_t size,
                                         const char *name,
                                         const void *macros,
                                         void *include, const char *entry,
                                         const char *target, unsigned flags1,
                                         unsigned flags2, ID3DBlob **blob,
                                         ID3DBlob **errors);

static void compile_note(GlassGpu *gpu, const char *stage, ID3DBlob *errors) {
  if (!gpu) return;
  size_t used = strlen(gpu->error);
  if (errors) {
    const char *text = (const char *)errors->lpVtbl->GetBufferPointer(errors);
    snprintf(gpu->error + used, sizeof gpu->error - used, "%s: %.180s", stage,
             text ? text : "");
  } else {
    snprintf(gpu->error + used, sizeof gpu->error - used, "%s", stage);
  }
}

static int compile_shader(GlassGpu *gpu, GlassD3DCompile compile,
                          const char *entry, const char *profile,
                          void **shader_out) {
  ID3DBlob *code = NULL;
  ID3DBlob *errors = NULL;
  HRESULT hr = compile(kShaderSource, strlen(kShaderSource), "glass-gpu", NULL,
                       NULL, entry, profile, GLASS_GPU_COMPILE_FAST, 0, &code,
                       &errors);
  if (FAILED(hr) || !code) {
    compile_note(gpu, profile, errors);
    if (errors) errors->lpVtbl->Release(errors);
    return 0;
  }
  if (errors) errors->lpVtbl->Release(errors);
  if (!strcmp(entry, "VSMain"))
    hr = gpu->device->lpVtbl->CreateVertexShader(gpu->device,
                                                 code->lpVtbl->GetBufferPointer(code),
                                                 code->lpVtbl->GetBufferSize(code),
                                                 NULL,
                                                 (ID3D11VertexShader **)shader_out);
  else
    hr = gpu->device->lpVtbl->CreatePixelShader(gpu->device,
                                                code->lpVtbl->GetBufferPointer(code),
                                                code->lpVtbl->GetBufferSize(code),
                                                NULL,
                                                (ID3D11PixelShader **)shader_out);
  code->lpVtbl->Release(code);
  if (FAILED(hr)) {
    compile_note(gpu, "creating the shader object", NULL);
    return 0;
  }
  return 1;
}

/* ---------------------------------------------------------------- objects -- */

void glass_gpu_destroy(GlassGpu *gpu) {
  if (!gpu) return;
  for (int i = 0; i < GLASS_GPU_MASK_SLOTS; i++) {
    if (gpu->masks[i].view) gpu->masks[i].view->lpVtbl->Release(gpu->masks[i].view);
    if (gpu->masks[i].texture)
      gpu->masks[i].texture->lpVtbl->Release(gpu->masks[i].texture);
  }
  for (int i = 0; i < GLASS_GPU_TARGET_SLOTS; i++)
    if (gpu->targets[i].view) gpu->targets[i].view->lpVtbl->Release(gpu->targets[i].view);
  if (gpu->scene_view) gpu->scene_view->lpVtbl->Release(gpu->scene_view);
  if (gpu->scene) gpu->scene->lpVtbl->Release(gpu->scene);
  if (gpu->constants) gpu->constants->lpVtbl->Release(gpu->constants);
  if (gpu->sampler) gpu->sampler->lpVtbl->Release(gpu->sampler);
  if (gpu->blend) gpu->blend->lpVtbl->Release(gpu->blend);
  if (gpu->vertex) gpu->vertex->lpVtbl->Release(gpu->vertex);
  if (gpu->pixel) gpu->pixel->lpVtbl->Release(gpu->pixel);
  free(gpu);
}

int glass_gpu_ready(const GlassGpu *gpu) { return gpu && gpu->ready; }

const char *glass_gpu_error(const GlassGpu *gpu) {
  return gpu ? gpu->error : "no glass Gpu";
}

unsigned long long glass_gpu_draws(const GlassGpu *gpu) {
  return gpu ? gpu->draws : 0;
}

unsigned long long glass_gpu_uploads(const GlassGpu *gpu) {
  return gpu ? gpu->uploads : 0;
}

unsigned long long glass_gpu_last_micros(const GlassGpu *gpu) {
  return gpu ? gpu->last_micros : 0;
}

int glass_gpu_last_direct(const GlassGpu *gpu) {
  return gpu ? gpu->last_direct : 0;
}

GlassGpu *glass_gpu_create(ID3D11Device *device, ID3D11DeviceContext *context) {
  if (!device || !context) return NULL;
  GlassGpu *gpu = (GlassGpu *)calloc(1, sizeof *gpu);
  if (!gpu) return NULL;
  gpu->device = device;
  gpu->context = context;

  HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
  if (!compiler) {
    snprintf(gpu->error, sizeof gpu->error, "d3dcompiler_47.dll is unavailable");
    return gpu;
  }
  GlassD3DCompile compile =
      (GlassD3DCompile)(void *)GetProcAddress(compiler, "D3DCompile");
  if (!compile) {
    snprintf(gpu->error, sizeof gpu->error, "D3DCompile is missing");
    return gpu;
  }
  /* Shader model 5 first; a 10.0 device only takes 4.0. */
  if (!compile_shader(gpu, compile, "VSMain", "vs_5_0", (void **)&gpu->vertex) ||
      !compile_shader(gpu, compile, "PSMain", "ps_5_0", (void **)&gpu->pixel)) {
    gpu->error[0] = 0;
    if (!compile_shader(gpu, compile, "VSMain", "vs_4_0", (void **)&gpu->vertex) ||
        !compile_shader(gpu, compile, "PSMain", "ps_4_0", (void **)&gpu->pixel))
      return gpu;
  }

  D3D11_BUFFER_DESC buffer;
  memset(&buffer, 0, sizeof buffer);
  buffer.ByteWidth = sizeof(Uniforms);
  buffer.Usage = D3D11_USAGE_DEFAULT;
  buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  if (FAILED(device->lpVtbl->CreateBuffer(device, &buffer, NULL, &gpu->constants))) {
    snprintf(gpu->error, sizeof gpu->error, "the constant buffer was refused");
    return gpu;
  }

  D3D11_SAMPLER_DESC sampler;
  memset(&sampler, 0, sizeof sampler);
  sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  sampler.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampler.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampler.MaxLOD = D3D11_FLOAT32_MAX;
  if (FAILED(device->lpVtbl->CreateSamplerState(device, &sampler, &gpu->sampler))) {
    snprintf(gpu->error, sizeof gpu->error, "the sampler was refused");
    return gpu;
  }

  /* Premultiplied over: the shader returns colour already scaled by alpha. */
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
  if (FAILED(device->lpVtbl->CreateBlendState(device, &blend, &gpu->blend))) {
    snprintf(gpu->error, sizeof gpu->error, "the blend state was refused");
    return gpu;
  }
  gpu->ready = 1;
  return gpu;
}

/* The mip chain of the picture the frame was drawn from. Full chain: the
 * shader picks a level per frost level, so the top level has to exist. */
static int ensure_scene(GlassGpu *gpu, int width, int height) {
  if (gpu->scene && gpu->scene_view && gpu->scene_width == width &&
      gpu->scene_height == height)
    return 1;
  if (gpu->scene_view) {
    gpu->scene_view->lpVtbl->Release(gpu->scene_view);
    gpu->scene_view = NULL;
  }
  if (gpu->scene) {
    gpu->scene->lpVtbl->Release(gpu->scene);
    gpu->scene = NULL;
  }
  gpu->scene_width = gpu->scene_height = 0;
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
  if (FAILED(gpu->device->lpVtbl->CreateTexture2D(gpu->device, &desc, NULL,
                                                  &gpu->scene)) ||
      !gpu->scene) {
    snprintf(gpu->error, sizeof gpu->error, "the backdrop texture was refused");
    return 0;
  }
  D3D11_SHADER_RESOURCE_VIEW_DESC srv;
  memset(&srv, 0, sizeof srv);
  srv.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  srv.Texture2D.MipLevels = (UINT)-1;
  if (FAILED(gpu->device->lpVtbl->CreateShaderResourceView(
          gpu->device, (ID3D11Resource *)gpu->scene, &srv, &gpu->scene_view)) ||
      !gpu->scene_view) {
    snprintf(gpu->error, sizeof gpu->error, "the backdrop view was refused");
    return 0;
  }
  gpu->scene_width = width;
  gpu->scene_height = height;
  return 1;
}

/* A flip-model swap chain hands out a different buffer every frame, so the
 * views are kept per buffer instead of being rebuilt per present. */
static ID3D11RenderTargetView *target_view(GlassGpu *gpu, ID3D11Texture2D *texture) {
  int free_slot = 0;
  for (int i = 0; i < GLASS_GPU_TARGET_SLOTS; i++) {
    if (gpu->targets[i].texture == texture) {
      gpu->targets[i].used = ++gpu->clock;
      return gpu->targets[i].view;
    }
    if (!gpu->targets[i].texture || gpu->targets[i].used < gpu->targets[free_slot].used)
      free_slot = i;
  }
  if (gpu->targets[free_slot].view)
    gpu->targets[free_slot].view->lpVtbl->Release(gpu->targets[free_slot].view);
  gpu->targets[free_slot].view = NULL;
  gpu->targets[free_slot].texture = texture;
  D3D11_RENDER_TARGET_VIEW_DESC desc;
  memset(&desc, 0, sizeof desc);
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
  if (FAILED(gpu->device->lpVtbl->CreateRenderTargetView(
          gpu->device, (ID3D11Resource *)texture, &desc,
          &gpu->targets[free_slot].view))) {
    gpu->targets[free_slot].texture = NULL;
    snprintf(gpu->error, sizeof gpu->error, "the render target view was refused");
    return NULL;
  }
  gpu->targets[free_slot].used = ++gpu->clock;
  return gpu->targets[free_slot].view;
}

/* Uploads the distance and coverage of one glyph. Distance in R, coverage in
 * G; both are read back by index, so the bytes are not filtered. */
static ID3D11ShaderResourceView *mask_view(GlassGpu *gpu,
                                           const GlassGpuLayer *layer) {
  MaskSlot *slot = NULL;
  for (int i = 0; i < GLASS_GPU_MASK_SLOTS; i++) {
    if (gpu->masks[i].texture && gpu->masks[i].key == layer->key &&
        gpu->masks[i].width == layer->width &&
        gpu->masks[i].height == layer->height) {
      gpu->masks[i].used = ++gpu->clock;
      return gpu->masks[i].view;
    }
  }
  int free_slot = 0;
  for (int i = 0; i < GLASS_GPU_MASK_SLOTS; i++) {
    if (!gpu->masks[i].texture) {
      free_slot = i;
      break;
    }
    if (gpu->masks[i].used < gpu->masks[free_slot].used) free_slot = i;
  }
  slot = &gpu->masks[free_slot];
  if (slot->view) slot->view->lpVtbl->Release(slot->view);
  if (slot->texture) slot->texture->lpVtbl->Release(slot->texture);
  slot->view = NULL;
  slot->texture = NULL;
  slot->key = NULL;

  size_t count = (size_t)layer->width * (size_t)layer->height;
  float *packed = (float *)malloc(count * 2 * sizeof(float));
  if (!packed) return NULL;
  for (size_t i = 0; i < count; i++) {
    packed[i * 2 + 0] = layer->distance ? layer->distance[i] : 1.0f;
    packed[i * 2 + 1] = layer->coverage ? (float)layer->coverage[i] / 255.0f : 0.0f;
  }
  D3D11_TEXTURE2D_DESC desc;
  memset(&desc, 0, sizeof desc);
  desc.Width = (UINT)layer->width;
  desc.Height = (UINT)layer->height;
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_R32G32_FLOAT;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA data;
  memset(&data, 0, sizeof data);
  data.pSysMem = packed;
  data.SysMemPitch = (UINT)(layer->width * 2 * sizeof(float));
  HRESULT hr = gpu->device->lpVtbl->CreateTexture2D(gpu->device, &desc, &data,
                                                    &slot->texture);
  free(packed);
  if (FAILED(hr) || !slot->texture) {
    slot->texture = NULL;
    snprintf(gpu->error, sizeof gpu->error, "the glyph mask texture was refused");
    return NULL;
  }
  if (FAILED(gpu->device->lpVtbl->CreateShaderResourceView(
          gpu->device, (ID3D11Resource *)slot->texture, NULL, &slot->view)) ||
      !slot->view) {
    slot->texture->lpVtbl->Release(slot->texture);
    slot->texture = NULL;
    snprintf(gpu->error, sizeof gpu->error, "the glyph mask view was refused");
    return NULL;
  }
  slot->key = layer->key;
  slot->width = layer->width;
  slot->height = layer->height;
  slot->used = ++gpu->clock;
  gpu->uploads++;
  return slot->view;
}

/* ------------------------------------------------------------------ math -- */

static float clampf(float value, float low, float high) {
  return value < low ? low : (value > high ? high : value);
}

static float maxf(float a, float b) { return a > b ? a : b; }

/* Mirrors `glass.c::resolve`, including the four frost levels: the CPU blurs
 * four copies of the frame with radii radius * (1 + spread), the GPU instead
 * reads the mip level whose footprint is that radius. */
static void resolve(const GlassGpuLayer *layer, const GlassMaterial *material,
                    float surface_height, double time, Uniforms *u) {
  float scale = glass_material_scale(surface_height);
  float thickness = maxf(layer->thickness, 1.0f);
  float cap_height = maxf(layer->cap_height, 1.0f);

  GlassMaterial sized;
  const GlassMaterial *m = material;
  if (material && !material->resolved) {
    float layer_scale = layer->scale > 0.0001f ? layer->scale : 1.0f;
    if (material->recipe == GLASS_RECIPE_SURFACE)
      glass_material_for_surface(&sized, material,
                                 (float)layer->width * layer_scale,
                                 (float)layer->height * layer_scale,
                                 GLASS_STATE_IDLE);
    else
      glass_material_for_text(&sized, material, thickness, cap_height);
    m = &sized;
  }
  if (!m) return;

  /* Mirrors glass.c: a surface bevel is a fraction of the control's height,
   * a text bevel a fraction of the stroke. */
  float edge_unit = m->recipe == GLASS_RECIPE_SURFACE ? cap_height : thickness;
  float edge_start = m->edge_start * edge_unit;
  float edge_end = m->edge_end * edge_unit;
  /* Keep the same ramp direction as the CPU material and its presets. */
  if (fabsf(edge_end - edge_start) < 0.05f)
    edge_end = edge_start + (edge_end < edge_start ? -0.05f : 0.05f);
  float rim_band = maxf(-edge_start, 0.6f);
  float radius_gain = clampf(m->blur_radius / 24.0f, 0.25f, 3.0f);

  float angle = (m->key_angle + m->shimmer * 18.0f * sinf((float)time * 1.7f)) *
                GLASS_GPU_PI / 180.0f;
  float fill_angle = m->fill_angle * GLASS_GPU_PI / 180.0f;

  u->mask_origin[0] = layer->origin_x;
  u->mask_origin[1] = layer->origin_y;
  u->mask_origin[2] = layer->scale > 0.0001f ? 1.0f / layer->scale : 1.0f;
  u->mask_origin[3] = layer->scale > 0.0001f ? layer->scale : 1.0f;
  u->mask_size[0] = (float)layer->width;
  u->mask_size[1] = (float)layer->height;
  u->mask_size[2] = layer->width > 0 ? 1.0f / (float)layer->width : 0.0f;
  u->mask_size[3] = layer->height > 0 ? 1.0f / (float)layer->height : 0.0f;

  u->face[0] = m->face_opacity;
  u->face[1] = m->fill_opacity;
  u->face[2] = m->tint_opacity;
  u->face[3] = m->white;
  u->grade[0] = m->saturation;
  u->grade[1] = m->contrast;
  u->grade[2] = m->brightness;
  u->grade[3] = m->holding_tone;
  memcpy(u->face_cm, m->face_cm, sizeof u->face_cm);
  memcpy(u->bleed_cm, m->bleed_cm, sizeof u->bleed_cm);
  u->key_curve[0] = m->key_curve_amount;
  u->key_curve[1] = m->key_offset * scale;
  u->key_curve[2] = clampf(m->key_spread, 0.0f, 1.0f);
  u->tint[0] = (float)((m->tint >> 16) & 0xFF) / 255.0f;
  u->tint[1] = (float)((m->tint >> 8) & 0xFF) / 255.0f;
  u->tint[2] = (float)(m->tint & 0xFF) / 255.0f;
  u->tint[3] = 0.0f;

  float weight_sum = 0.0f;
  static const float spread[4] = {0.0f, 0.55f, 1.35f, 2.4f};
  for (int i = 0; i < 4; i++) {
    u->blur_weight[i] = maxf(m->blur_alpha[i], 0.0f);
    u->blur_dist[i] = m->blur_dist[i] * scale * radius_gain;
    float radius = m->blur_radius * (1.0f + spread[i]);
    if (radius < 1.0f) radius = 1.0f;
    if (radius > 96.0f) radius = 96.0f;
    /* A mip level of n has a footprint near 2^n pixels; 1.6 px per level
     * keeps the widest level inside the chain at 1080p. */
    float lod = log2f(maxf(radius / 1.6f, 1.0f));
    float levels = surface_height > 0.0f ? log2f(surface_height) : 11.0f;
    u->blur_lod[i] = clampf(lod, 0.0f, levels - 1.5f);
    weight_sum += u->blur_weight[i];
  }
  if (weight_sum <= 0.0001f) {
    u->blur_weight[1] = 1.0f;
    weight_sum = 1.0f;
  }
  u->veil[0] = 1.0f;
  u->veil[1] = 0.0f;
  u->veil[2] = weight_sum;
  u->veil[3] = 0.0f;

  u->edge[0] = edge_start;
  u->edge[1] = edge_end;
  u->edge[2] = m->edge_opacity_start;
  u->edge[3] = m->edge_opacity_end;
  u->edge_b[0] = m->edge_clarity;
  u->edge_b[1] = m->edge_light;
  u->edge_b[2] = m->edge_bleed;
  u->edge_b[3] = m->edge_bleed_height;
  /* Both text and surface lens strengths are percentages of their bevel width. */
  int surface = m->recipe == GLASS_RECIPE_SURFACE;
  u->lens_a[0] = m->inner_refraction_amount * rim_band * 0.01f;
  u->lens_a[1] = m->outer_refraction_amount * rim_band * 0.01f;
  u->lens_a[2] = m->refraction_offset * (surface ? rim_band : thickness);
  u->lens_a[3] = rim_band;
  u->body[0] = m->body_refraction * (surface ? cap_height : thickness);
  u->body[1] = maxf(surface ? 0.5f * cap_height : 0.5f * thickness, 1.0f);
  u->lens_b[0] = surface ? 1.0f / maxf(rim_band, 0.5f)
                         : 1.0f / maxf(m->inner_refraction_height * scale, 0.5f);
  u->lens_b[1] = 1.0f / maxf(m->outer_refraction_height * scale, 0.5f);
  u->lens_b[2] = m->refraction_threshold0;
  u->lens_b[3] = maxf(m->refraction_threshold1 - m->refraction_threshold0, 0.0001f);
  u->lens_c[0] = m->aberration_amount;
  u->lens_c[1] = 1.0f / maxf(m->aberration_height * scale, 0.5f);
  u->lens_c[2] = m->aberration_offset;
  u->lens_c[3] = m->aberration_angle * GLASS_GPU_PI / 180.0f;
  u->key_l[0] = sinf(angle);
  u->key_l[1] = -cosf(angle);
  u->key_l[2] = m->key_highlight;
  u->key_l[3] = maxf(m->key_height * scale, 0.0f);
  u->key_m[0] = 1.0f + 2.2f * clampf(m->key_spread, 0.0f, 1.0f);
  u->key_m[1] = sinf(fill_angle);
  u->key_m[2] = -cosf(fill_angle);
  u->key_m[3] = m->fill_highlight;
  u->key_n[0] = maxf(m->fill_height * scale, 0.8f);
  u->key_n[1] = maxf(1.15f * scale, 0.7f);
  u->key_n[2] = clampf(layer->opacity, 0.0f, 1.0f);
  u->key_n[3] = (float)time * 2.3f;
  u->shadow_a[0] = m->ring_shadow;
  u->shadow_a[1] = maxf(m->ring_shadow_width * scale, 0.5f);
  u->shadow_a[2] = maxf(m->ring_shadow_height * scale, 0.5f);
  u->shadow_a[3] = m->ring_shadow_offset_y * scale;
  u->shadow_b[0] = m->shadow_opacity;
  u->shadow_b[1] = maxf(m->shadow_height * scale, 0.5f);
  u->shadow_b[2] = m->shadow_offset_y * scale;
  u->shadow_b[3] = m->dark_specular;
  u->shadow_c[0] = m->ring_shadow_offset_x;
  u->shadow_c[1] = m->shimmer;
  u->shadow_c[2] = scale;
  u->shadow_c[3] = m->shadow_offset_x;
}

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
  ID3D11ShaderResourceView *srv1;
  ID3D11BlendState *blend;
  float blend_factor[4];
  UINT blend_mask;
  D3D11_VIEWPORT viewport;
  D3D11_PRIMITIVE_TOPOLOGY topology;
  UINT viewports;
} SavedState;

static void save_state(GlassGpu *gpu, SavedState *state) {
  ID3D11DeviceContext *c = gpu->context;
  memset(state, 0, sizeof *state);
  c->lpVtbl->OMGetRenderTargets(c, 1, &state->rtv, &state->dsv);
  c->lpVtbl->PSGetShader(c, &state->ps, NULL, NULL);
  c->lpVtbl->VSGetShader(c, &state->vs, NULL, NULL);
  c->lpVtbl->IAGetInputLayout(c, &state->layout);
  c->lpVtbl->PSGetConstantBuffers(c, 0, 1, &state->ps_constants);
  c->lpVtbl->VSGetConstantBuffers(c, 0, 1, &state->vs_constants);
  c->lpVtbl->PSGetSamplers(c, 0, 1, &state->sampler);
  ID3D11ShaderResourceView *views[2] = {NULL, NULL};
  c->lpVtbl->PSGetShaderResources(c, 0, 1, &views[0]);
  c->lpVtbl->PSGetShaderResources(c, 1, 1, &views[1]);
  state->srv0 = views[0];
  state->srv1 = views[1];
  c->lpVtbl->OMGetBlendState(c, &state->blend, state->blend_factor,
                             &state->blend_mask);
  state->viewports = 1;
  c->lpVtbl->RSGetViewports(c, &state->viewports, &state->viewport);
  c->lpVtbl->IAGetPrimitiveTopology(c, &state->topology);
}

static void restore_state(GlassGpu *gpu, SavedState *state) {
  ID3D11DeviceContext *c = gpu->context;
  ID3D11ShaderResourceView *none[2] = {NULL, NULL};
  c->lpVtbl->PSSetShaderResources(c, 0, 2, none);
  c->lpVtbl->OMSetRenderTargets(c, 1, &state->rtv, state->dsv);
  c->lpVtbl->PSSetShader(c, state->ps, NULL, 0);
  c->lpVtbl->VSSetShader(c, state->vs, NULL, 0);
  c->lpVtbl->IASetInputLayout(c, state->layout);
  c->lpVtbl->PSSetConstantBuffers(c, 0, 1, &state->ps_constants);
  c->lpVtbl->VSSetConstantBuffers(c, 0, 1, &state->vs_constants);
  c->lpVtbl->PSSetSamplers(c, 0, 1, &state->sampler);
  ID3D11ShaderResourceView *views[2] = {state->srv0, state->srv1};
  c->lpVtbl->PSSetShaderResources(c, 0, 2, views);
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
  if (state->srv1) state->srv1->lpVtbl->Release(state->srv1);
  if (state->blend) state->blend->lpVtbl->Release(state->blend);
}

/* ------------------------------------------------------------------ draw -- */

/* A borrowed view is only safe if it identifies the unmodified, full-sized
 * BGRA source, on this device, with no overlap with the render target. */
static int glass_source_usable(GlassGpu *gpu, ID3D11Texture2D *target,
                               ID3D11Resource *source, unsigned subresource,
                               ID3D11ShaderResourceView *view, int w, int h) {
  if (!source || !view || source == (ID3D11Resource *)target || subresource != 0)
    return 0;
  D3D11_RESOURCE_DIMENSION kind = D3D11_RESOURCE_DIMENSION_UNKNOWN;
  source->lpVtbl->GetType(source, &kind);
  if (kind != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return 0;
  D3D11_TEXTURE2D_DESC texture;
  ((ID3D11Texture2D *)source)->lpVtbl->GetDesc((ID3D11Texture2D *)source, &texture);
  if (texture.Width != (UINT)w || texture.Height != (UINT)h || texture.ArraySize != 1 ||
      texture.SampleDesc.Count != 1 || texture.Format != DXGI_FORMAT_B8G8R8A8_UNORM ||
      !(texture.BindFlags & D3D11_BIND_SHADER_RESOURCE)) return 0;
  D3D11_SHADER_RESOURCE_VIEW_DESC desc;
  view->lpVtbl->GetDesc(view, &desc);
  if (desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D ||
      desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM || desc.Texture2D.MostDetailedMip != 0)
    return 0;
  ID3D11Resource *view_resource = NULL;
  view->lpVtbl->GetResource(view, &view_resource);
  int matches = view_resource == source;
  if (view_resource) view_resource->lpVtbl->Release(view_resource);
  ID3D11Device *device = NULL;
  source->lpVtbl->GetDevice(source, &device);
  matches = matches && device == gpu->device;
  if (device) device->lpVtbl->Release(device);
  return matches;
}

int glass_gpu_draw_frame(GlassGpu *gpu, ID3D11Texture2D *target,
                         ID3D11Resource *source, unsigned source_subresource,
                         ID3D11ShaderResourceView *source_view,
                         int width, int height, float clip_x, float clip_y,
                         float clip_w, float clip_h, const GlassGpuLayer *layers,
                         int count, double time) {
  if (gpu) gpu->last_direct = 0;
  if (!gpu || !gpu->ready || !gpu->device || !gpu->context || !target ||
      !layers || count <= 0 || width < 2 || height < 2)
    return 0;
  if (clip_w < 1.0f || clip_h < 1.0f) return 0;

  /* The backdrop is needed where the shader will sample it: inside the layer
   * rectangles, displaced by the lens, the aberration and the bleed, plus the
   * frost distances. Copying the whole frame and building its mip chain on
   * every present cost milliseconds for pixels no digit ever reads. */
  float margin = 64.0f;
  int needs_mips = 0;
  float min_x = 1e9f, min_y = 1e9f, max_x = -1e9f, max_y = -1e9f;
  for (int i = 0; i < count; i++) {
    const GlassGpuLayer *layer = &layers[i];
    if (!layer->coverage || !layer->distance || layer->width < 1 ||
        layer->height < 1 || layer->opacity <= 0.0f)
      continue;
    if (layer->origin_x < min_x) min_x = layer->origin_x;
    if (layer->origin_y < min_y) min_y = layer->origin_y;
    float layer_scale = layer->scale > 0.0001f ? layer->scale : 1.0f;
    /* Configuration can displace the sample well beyond the old fixed 64 px
     * border. Include the resolved lens, aberration, bleed and blur footprint
     * so increasing refraction does not sample a clamped, truncated scene. */
    if (layer->material) {
      Uniforms span;
      memset(&span, 0, sizeof span);
      resolve(layer, layer->material, (float)height, time, &span);
      float lens = maxf(fabsf(span.lens_a[0]), fabsf(span.lens_a[1]));
      float aberration = fabsf(span.lens_c[0] * span.shadow_c[2]);
      float blur_distance = 0.0f, blur_footprint = 0.0f;
      for (int j = 0; j < 4; j++) {
        blur_distance = maxf(blur_distance, fabsf(span.blur_dist[j]));
        blur_footprint = maxf(blur_footprint, exp2f(span.blur_lod[j]) * 1.6f);
        if (span.blur_weight[j] > 0.0f && span.blur_lod[j] > 0.0001f)
          needs_mips = 1;
      }
      float bleed = fabsf(span.edge_b[3] * span.shadow_c[2]);
      float needed = maxf(lens + aberration,
                          maxf(bleed, fabsf(span.body[0]) + blur_distance + blur_footprint));
      margin = maxf(margin, needed + 4.0f);
    }
    if (layer->origin_x + (float)layer->width * layer_scale > max_x)
      max_x = layer->origin_x + (float)layer->width * layer_scale;
    if (layer->origin_y + (float)layer->height * layer_scale > max_y)
      max_y = layer->origin_y + (float)layer->height * layer_scale;
  }
  int source_usable = glass_source_usable(gpu, target, source, source_subresource,
                                           source_view, width, height);
  int use_direct = source_usable && !needs_mips;
  int region_x = 0, region_y = 0, region_w = width, region_h = height;
  if (max_x > min_x && max_y > min_y) {
    region_x = (int)floorf(min_x - margin);
    region_y = (int)floorf(min_y - margin);
    int region_right = (int)ceilf(max_x + margin);
    int region_bottom = (int)ceilf(max_y + margin);
    if (region_x < 0) region_x = 0;
    if (region_y < 0) region_y = 0;
    if (region_right > width) region_right = width;
    if (region_bottom > height) region_bottom = height;
    region_w = region_right - region_x;
    region_h = region_bottom - region_y;
  }
  if (region_w < 2 || region_h < 2) return 0;
  if (use_direct) {
    region_x = region_y = 0;
    region_w = width;
    region_h = height;
  } else if (!ensure_scene(gpu, region_w, region_h)) return 0;
  gpu->scene_x = region_x;
  gpu->scene_y = region_y;
  ID3D11RenderTargetView *rtv = target_view(gpu, target);
  if (!rtv) return 0;

  LARGE_INTEGER frequency, start, finish;
  QueryPerformanceFrequency(&frequency);
  QueryPerformanceCounter(&start);

  ID3D11DeviceContext *c = gpu->context;
  SavedState saved;
  save_state(gpu, &saved);

  /* The backdrop is the frame that is already in the target: one GPU copy of
   * the digit region, then the mip chain of that region. Nothing is read back
   * and no picture is decoded twice. */
  D3D11_BOX region_box;
  memset(&region_box, 0, sizeof region_box);
  region_box.left = (UINT)region_x;
  region_box.top = (UINT)region_y;
  region_box.right = (UINT)(region_x + region_w);
  region_box.bottom = (UINT)(region_y + region_h);
  region_box.front = 0;
  region_box.back = 1;
  if (!use_direct) {
    ID3D11Resource *backdrop = source_usable ? source : (ID3D11Resource *)target;
    unsigned subresource = source_usable ? source_subresource : 0;
    c->lpVtbl->CopySubresourceRegion(c, (ID3D11Resource *)gpu->scene, 0, 0, 0, 0,
                                     backdrop, subresource, &region_box);
    c->lpVtbl->GenerateMips(c, gpu->scene_view);
  }

  D3D11_VIEWPORT viewport = {0.0f, 0.0f, (float)width, (float)height, 0.0f, 1.0f};
  ID3D11RenderTargetView *views[1] = {rtv};
  c->lpVtbl->OMSetRenderTargets(c, 1, views, NULL);
  c->lpVtbl->RSSetViewports(c, 1, &viewport);
  c->lpVtbl->IASetInputLayout(c, NULL);
  c->lpVtbl->IASetPrimitiveTopology(c, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  c->lpVtbl->VSSetShader(c, gpu->vertex, NULL, 0);
  c->lpVtbl->PSSetShader(c, gpu->pixel, NULL, 0);
  c->lpVtbl->PSSetSamplers(c, 0, 1, &gpu->sampler);
  c->lpVtbl->PSSetConstantBuffers(c, 0, 1, &gpu->constants);
  c->lpVtbl->VSSetConstantBuffers(c, 0, 1, &gpu->constants);
  float factor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  c->lpVtbl->OMSetBlendState(c, gpu->blend, factor, 0xFFFFFFFF);

  int drawn = 0;
  for (int i = 0; i < count; i++) {
    const GlassGpuLayer *layer = &layers[i];
    if (!layer->coverage || !layer->distance || layer->width < 1 ||
        layer->height < 1 || layer->opacity <= 0.0f)
      continue;
    ID3D11ShaderResourceView *mask = mask_view(gpu, layer);
    if (!mask) continue;
    Uniforms uniforms;
    memset(&uniforms, 0, sizeof uniforms);
    uniforms.surface[0] = (float)width;
    uniforms.surface[1] = (float)height;
    uniforms.surface[2] = 1.0f / (float)width;
    uniforms.surface[3] = 1.0f / (float)height;
    uniforms.scene[0] = (float)region_x;
    uniforms.scene[1] = (float)region_y;
    uniforms.scene[2] = 1.0f / (float)region_w;
    uniforms.scene[3] = 1.0f / (float)region_h;
    /* One extra pixel each way: the shader's clip test, not the quad edge,
     * decides where a rolling digit stops. */
    uniforms.rect[0] = layer->origin_x - 1.0f;
    uniforms.rect[1] = layer->origin_y - 1.0f;
    float layer_scale = layer->scale > 0.0001f ? layer->scale : 1.0f;
    uniforms.rect[2] = (float)layer->width * layer_scale + 2.0f;
    uniforms.rect[3] = (float)layer->height * layer_scale + 2.0f;
    uniforms.clip[0] = clip_x;
    uniforms.clip[1] = clip_y;
    uniforms.clip[2] = clip_w;
    uniforms.clip[3] = clip_h;
    resolve(layer, layer->material, (float)height, time, &uniforms);
    c->lpVtbl->UpdateSubresource(c, (ID3D11Resource *)gpu->constants, 0, NULL,
                                 &uniforms, 0, 0);
    ID3D11ShaderResourceView *sources[2] = {use_direct ? source_view : gpu->scene_view,
                                            mask};
    c->lpVtbl->PSSetShaderResources(c, 0, 2, sources);
    c->lpVtbl->Draw(c, 4, 0);
    drawn++;
  }
  restore_state(gpu, &saved);
  QueryPerformanceCounter(&finish);
  if (frequency.QuadPart > 0)
    gpu->last_micros = (unsigned long long)((finish.QuadPart - start.QuadPart) *
                                            1000000 / frequency.QuadPart);
  if (drawn > 0) {
    gpu->draws++;
    gpu->last_direct = use_direct;
  }
  return drawn;
}

int glass_gpu_draw(GlassGpu *gpu, ID3D11Texture2D *target, int width, int height,
                   float clip_x, float clip_y, float clip_w, float clip_h,
                   const GlassGpuLayer *layers, int count, double time) {
  return glass_gpu_draw_frame(gpu, target, NULL, 0, NULL, width, height,
                              clip_x, clip_y, clip_w, clip_h, layers, count, time);
}

#endif /* _WIN32 */
