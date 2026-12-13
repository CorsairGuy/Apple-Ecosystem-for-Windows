/* The clock material on the GPU, over the frame that was just presented.
 *
 * The digits used to be shaded on the CPU: the decoder's picture was reduced
 * and copied out of the GPU, then every glyph was re-rendered into a bitmap
 * for the layered window. That cost a full picture crossing the bus several
 * times per second and put the shading behind the compositor's device lock,
 * which is what made the saver hitch.
 *
 * This module keeps the material where the picture already is. It receives the
 * swap chain buffer that holds the current saver frame, copies that buffer on
 * the GPU into a mip chain, and draws the glyphs with a pixel shader that
 * samples those mips as the backdrop. The same frame that is on screen is the
 * backdrop of the digits, in the same present, and no picture crosses the bus.
 *
 * The GPU and CPU paths share `GlassMaterial`, but their frost and chromatic
 * sampling are different and pixel equivalence has not been established.
 *
 * The mask is the alpha coverage and the signed distance of one glyph, the
 * same buffers the CPU path measures its stroke from. Nothing here knows about
 * the clock, the surface or GStreamer.
 */
#ifndef APPLE_ECOSYSTEM_GLASS_GPU_H
#define APPLE_ECOSYSTEM_GLASS_GPU_H

#if defined(_WIN32)

#include <windows.h>

#include <d3d11.h>

#include "glass.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct GlassGpu GlassGpu;

/* One glyph to shade. `key` identifies the buffers: the mask texture is
 * rebuilt only when the key changes, so a cached glyph costs one draw. */
typedef struct {
  const void *key;
  const unsigned char *coverage; /* width * height, 0..255 */
  const float *distance;         /* width * height, signed px, negative inside */
  int width, height;
  /* Where the mask's top-left sits in surface pixels. */
  float origin_x, origin_y;
  /* Surface pixels per mask pixel, 1 for a mask drawn at screen size. */
  float scale;
  float opacity; /* 0..1 */
  /* Measured stroke thickness and cap height, in surface pixels. */
  float thickness, cap_height;
  /* The authored text recipe; the size-dependent copy is made here. */
  const GlassMaterial *material;
} GlassGpuLayer;

GlassGpu *glass_gpu_create(ID3D11Device *device, ID3D11DeviceContext *context);
void glass_gpu_destroy(GlassGpu *gpu);
/* 1 once the shaders compiled and the pipeline exists. A 0 means the caller
 * should keep its own path: nothing is drawn and no state is touched. */
int glass_gpu_ready(const GlassGpu *gpu);
const char *glass_gpu_error(const GlassGpu *gpu);
/* Pictures drawn, for the log. */
unsigned long long glass_gpu_draws(const GlassGpu *gpu);
/* Glyph masks uploaded since the start, for the log. */
unsigned long long glass_gpu_uploads(const GlassGpu *gpu);
/* Microseconds the last draw spent on the GPU submission, for the log. */
unsigned long long glass_gpu_last_micros(const GlassGpu *gpu);
/* True when the last successful draw sampled the supplied frame directly. */
int glass_gpu_last_direct(const GlassGpu *gpu);

/* Shades `count` glyphs over `target`, using the picture already in `target`
 * as the backdrop of the material. `clip` limits the draw to the clock line in
 * surface pixels. Returns 1 when something was drawn. The caller keeps the
 * device lock: this module only issues GPU work. */
int glass_gpu_draw(GlassGpu *gpu, ID3D11Texture2D *target, int width, int height,
                   float clip_x, float clip_y, float clip_w, float clip_h,
                   const GlassGpuLayer *layers, int count, double time);

/* `source` is the unmodified frame and `source_view` is an optional borrowed
 * shader-readable view of that same subresource. The caller retains both
 * until this call returns. If the view and active materials permit, it is
 * sampled directly; otherwise one shared GPU backdrop is prepared. */
int glass_gpu_draw_frame(GlassGpu *gpu, ID3D11Texture2D *target,
                        ID3D11Resource *source, unsigned source_subresource,
                        ID3D11ShaderResourceView *source_view,
                        int width, int height, float clip_x, float clip_y,
                        float clip_w, float clip_h, const GlassGpuLayer *layers,
                        int count, double time);

#ifdef __cplusplus
}
#endif

#endif /* _WIN32 */

#endif /* APPLE_ECOSYSTEM_GLASS_GPU_H */
