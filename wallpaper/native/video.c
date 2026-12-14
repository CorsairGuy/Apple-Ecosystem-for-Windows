/* One decoded picture, two surfaces.
 *
 * The compositor used to end in a `d3d11videosink` per window: one pipeline for
 * the wallpaper and a second one for the saver, each with its own decoder and
 * its own swap chain. Two decoders meant two different frames, and a swap chain
 * attached to a hidden window has nothing presented when the window is shown,
 * so the saver could appear before its first picture. Buffers arriving at a
 * sink are no proof either: they say a decoder produced a frame, not that the
 * desktop has it.
 *
 * This layer keeps one decoded stream. The compositor's output is converted to
 * one BGRA texture per frame and copied on the GPU into two swap chains:
 *
 *   - the desktop chain, bound to the wallpaper window for its whole life;
 *   - the saver chain, a DXGI composition swap chain bound to a
 *     DirectComposition visual of the saver window.
 *
 * The saver window is created once and stays hidden; its chain receives every
 * frame anyway, because a composition swap chain is presented to the
 * compositor, not to a visible window. Showing the window therefore reveals a
 * picture that is already there, and both surfaces show the same decoded frame
 * at any moment. Nothing is reparented, no focus is requested and no second
 * decoder exists to fall out of step.
 *
 * Slow motion still steps whole frames on the paused pipeline: the step event
 * reaches the appsink, which copies the picture into both chains exactly as it
 * does during playback.
 */
#define _WIN32_WINNT 0x0A00
#define WINVER 0x0A00
#define _CRT_SECURE_NO_WARNINGS
#include "video.h"

#include <gst/gst.h>
#include <gst/app/gstappsink.h>
#include <gst/d3d11/gstd3d11.h>
#include <gst/video/videooverlay.h>

#include <d3d11.h>
#include <dxgi1_2.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The SDK headers declare these interfaces, but the GUIDs are normally
 * available only through __uuidof in C++; the values are fixed by the API. */
static const GUID kIidDxgiDevice = {
    0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0xa4, 0xc8, 0x4c}};
static const GUID kIidDxgiFactory2 = {
    0x50c83a1c, 0xe072, 0x4c48, {0x87, 0xb0, 0x36, 0x30, 0xfa, 0x36, 0xa6, 0xd0}};
static const GUID kIidD3D11Texture2D = {
    0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};
static const GUID kIidCompositionDevice = {
    0xc37ea93a, 0xe7aa, 0x450d, {0xb1, 0x6f, 0x97, 0x46, 0xcb, 0x04, 0x07, 0xf3}};
static const GUID kIidCompositionDesktopDevice = {
    0x5f4633fe, 0x1e08, 0x4cb8, {0x8c, 0x75, 0xce, 0x24, 0x33, 0x3f, 0x56, 0x02}};

/* The MinGW dcomp.h is written for C++ and does not compile in C, so the
 * interfaces this file needs are declared here. Only the vtable layout
 * matters:
 *
 *   - the fourth slot is Commit for every DirectComposition device;
 *   - IDCompositionDevice has CreateTargetForHwnd at slot 6 and CreateVisual
 *     at slot 7;
 *   - IDCompositionDesktopDevice has CreateVisual at slot 6 and
 *     CreateTargetForHwnd at slot 24, because its other factories come first;
 *   - a visual has SetContent at slot 15, after twelve Set* methods.
 *
 * A Win32 desktop process must use the desktop device, so both layouts are
 * named instead of assuming the base one. Calling CreateTargetForHwnd through
 * the wrong index crashes rather than returning an error.
 */
typedef struct CompDevice CompDevice;
typedef struct CompTarget CompTarget;
typedef struct CompVisual CompVisual;

typedef struct {
  HRESULT(STDMETHODCALLTYPE *QueryInterface)(CompVisual *, const GUID *, void **);
  ULONG(STDMETHODCALLTYPE *AddRef)(CompVisual *);
  ULONG(STDMETHODCALLTYPE *Release)(CompVisual *);
  /* SetOffsetX/Y, SetTransform, SetTransformParent, SetEffect,
   * SetBitmapInterpolationMode, SetBorderMode, SetClip. */
  void *before_content[12];
  HRESULT(STDMETHODCALLTYPE *SetContent)(CompVisual *, IUnknown *);
} CompVisualVtbl;

struct CompVisual {
  const CompVisualVtbl *lpVtbl;
};

typedef struct {
  HRESULT(STDMETHODCALLTYPE *QueryInterface)(CompTarget *, const GUID *, void **);
  ULONG(STDMETHODCALLTYPE *AddRef)(CompTarget *);
  ULONG(STDMETHODCALLTYPE *Release)(CompTarget *);
  HRESULT(STDMETHODCALLTYPE *SetRoot)(CompTarget *, CompVisual *);
} CompTargetVtbl;

struct CompTarget {
  const CompTargetVtbl *lpVtbl;
};

typedef struct {
  HRESULT(STDMETHODCALLTYPE *QueryInterface)(void *, const GUID *, void **);
  ULONG(STDMETHODCALLTYPE *AddRef)(void *);
  ULONG(STDMETHODCALLTYPE *Release)(void *);
  HRESULT(STDMETHODCALLTYPE *Commit)(void *);
  /* The remaining device methods are reached by index, see the slots below. */
  void *after_commit[23];
} CompDeviceVtbl;

struct CompDevice {
  const CompDeviceVtbl *lpVtbl;
};

HRESULT WINAPI DCompositionCreateDevice(IDXGIDevice *device, const GUID *iid,
                                       void **composition);
HRESULT WINAPI DCompositionCreateDevice2(IUnknown *rendering_device,
                                        const GUID *iid, void **composition);

#define COMP_DESKTOP_VISUAL_SLOT 6
#define COMP_DESKTOP_TARGET_SLOT 24
#define COMP_BASE_VISUAL_SLOT 7
#define COMP_BASE_TARGET_SLOT 6

static HRESULT comp_create_visual(CompDevice *device, int slot,
                                  CompVisual **out) {
  typedef HRESULT(STDMETHODCALLTYPE *Fn)(void *, CompVisual **);
  Fn fn = (Fn)((void **)device->lpVtbl)[slot];
  return fn(device, out);
}

static HRESULT comp_create_target(CompDevice *device, int slot, HWND hwnd,
                                  CompTarget **out) {
  typedef HRESULT(STDMETHODCALLTYPE *Fn)(void *, HWND, BOOL, CompTarget **);
  Fn fn = (Fn)((void **)device->lpVtbl)[slot];
  return fn(device, hwnd, TRUE, out);
}

typedef struct {
  GstElement *source; /* uridecodebin */
  GstElement *queue;
  GstPad *mixpad;   /* requested sink_0/sink_1 pad on the compositor */
  GstPad *probe_pad; /* queue src pad: frames and EOS of this slot */
  gulong probe_id;
  GMutex lock;
  double last_frame_ms;
  double duration_ms;
  /* Frames per second of the decoded stream, taken from the demuxer caps and
   * checked against the PTS gaps. The saver's slow motion steps whole frames,
   * so a 240 fps clip must step eight times more often than a 30 fps one;
   * a fixed rate would make the ease run at the wrong speed. */
  double fps;
  double min_gap_ms;
  unsigned long long frames;
  int eos;
  int generation;
  int slot;
  struct Video *owner;
} Slot;

struct Video {
  GstElement *pipeline;
  GstElement *mix;
  GstElement *convert;
  GstElement *sink;
  HWND desktop;
  HWND saver;
  /* Output size: the monitor the surface covers. Both swap chains use it, so
   * one decoded frame fits both without a shader. */
  int width;
  int height;
  Slot slots[VIDEO_SLOTS];
  int active;
  int loop;

  /* Presentation. Created from the same D3D11 device GStreamer decodes with,
   * so a frame is copied between textures instead of being decoded twice. */
  GstD3D11Device *gst_device;
  ID3D11Device *device;
  ID3D11DeviceContext *context;
  IDXGIFactory2 *factory;
  IDXGISwapChain1 *desktop_chain;
  IDXGISwapChain1 *saver_chain;
  /* A still pack's composed picture, uploaded per paint and presented on the
   * saver chain so the clock can be drawn over it. */
  ID3D11Texture2D *still_texture;
  int still_width, still_height;
  CompDevice *composition;
  CompTarget *saver_target;
  CompVisual *saver_visual;
  int desktop_composition;
  /* A step event with intermediate=TRUE leaves the sink waiting for the next
   * step; the sequence must be closed or no frame is ever delivered again. */
  int stepping;
  int saver_enabled;
  int saver_suspended;
  gint presented;
  gint saver_frames;
  /* Drawn into the saver's back buffer before it is presented: the clock face,
   * whose glass has to refract the frame it is shown on. */
  VideoSaverOverlay overlay;
  void *overlay_user;
  /* Built once, when the device first exists: `warmed` keeps it to one call per
   * device. */
  VideoSaverWarm saver_warm;
  void *saver_warm_user;
  int warmed;
  char present_error[256];

  char error[512];
};

static GstPadProbeReturn on_queue_pad(GstPad *pad, GstPadProbeInfo *info,
                                      gpointer user_data) {
  (void)pad;
  Slot *slot = user_data;
  if (info->type & GST_PAD_PROBE_TYPE_BUFFER) {
    GstBuffer *buffer = GST_PAD_PROBE_INFO_BUFFER(info);
    if (buffer && GST_BUFFER_PTS_IS_VALID(buffer)) {
      double pts = (double)GST_BUFFER_PTS(buffer) / GST_MSECOND;
      g_mutex_lock(&slot->lock);
      if (slot->last_frame_ms > 0.0 && pts > slot->last_frame_ms) {
        double gap = pts - slot->last_frame_ms;
        /* The shortest distance between two pictures is the frame duration;
         * longer gaps are cuts, dropped frames or the start of a segment. */
        if (gap > 0.05 && gap < 200.0 &&
            (slot->min_gap_ms <= 0.0 || gap < slot->min_gap_ms))
          slot->min_gap_ms = gap;
      }
      slot->last_frame_ms = pts;
      slot->frames++;
      g_mutex_unlock(&slot->lock);
    }
  } else if (info->type & GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM) {
    GstEvent *event = GST_PAD_PROBE_INFO_EVENT(info);
    if (event && GST_EVENT_TYPE(event) == GST_EVENT_EOS) {
      g_mutex_lock(&slot->lock);
      slot->eos = 1;
      g_mutex_unlock(&slot->lock);
    }
  }
  return GST_PAD_PROBE_OK;
}

static void capture_error(Video *v, GstMessage *message) {
  GError *error = NULL;
  gchar *debug = NULL;
  gst_message_parse_error(message, &error, &debug);
  if (error) {
    snprintf(v->error, sizeof v->error, "%s", error->message);
    if (debug && v->error[0]) {
      size_t used = strlen(v->error);
      snprintf(v->error + used, sizeof v->error - used, " (%s)", debug);
    }
  }
  g_clear_error(&error);
  g_free(debug);
}

/* Apple's CDN is served over TLS under Apple's own root, which no public
 * store carries. The host writes a CA file with that chain and points this
 * variable at it, so souphttpsrc verifies the clip instead of skipping the
 * check: strict TLS, no downgrade to plain HTTP, no proxy games. */
static void trust_apple_cdn(GstElement *bin, GstElement *source,
                            gpointer data) {
  (void)bin;
  (void)data;
  if (!source) return;
  GObjectClass *klass = G_OBJECT_GET_CLASS(source);
  if (!g_object_class_find_property(klass, "ssl-ca-file")) return;
  const char *ca = g_getenv("APPLE_GST_CA_FILE");
  if (ca && *ca) {
    /* The bundle carries Apple's chain plus the public roots, so the clip is
     * verified against a known anchor instead of a switched-off check. */
    g_object_set(source, "ssl-ca-file", ca, "ssl-use-system-ca-file", FALSE,
                 "ssl-strict", TRUE, NULL);
  } else {
    /* Without the bundle the source keeps GStreamer's strict default: a clip
     * that cannot be verified fails loudly instead of being accepted. */
    g_object_set(source, "ssl-strict", TRUE, NULL);
  }
}

static void on_pad_added(GstElement *source, GstPad *pad, gpointer data) {
  (void)source;
  Slot *slot = data;
  GstCaps *caps = gst_pad_get_current_caps(pad);
  const GstStructure *structure = caps ? gst_caps_get_structure(caps, 0) : NULL;
  const char *name = structure ? gst_structure_get_name(structure) : "";
  int video = g_str_has_prefix(name, "video/");
  if (video && structure) {
    gint num = 0, den = 1;
    if (gst_structure_get_fraction(structure, "framerate", &num, &den) &&
        num > 0 && den > 0) {
      g_mutex_lock(&slot->lock);
      slot->fps = (double)num / (double)den;
      g_mutex_unlock(&slot->lock);
    }
  }
  if (caps) gst_caps_unref(caps);
  if (!video) return;
  GstPad *sinkpad = gst_element_get_static_pad(slot->queue, "sink");
  if (sinkpad) {
    gst_pad_link(pad, sinkpad);
    gst_object_unref(sinkpad);
  }
}

/* DirectComposition objects live in a COM apartment. The streaming thread that
 * pulls samples owns them, so the apartment is entered there, once. */
static void ensure_com(void) {
  static GPrivate entered = G_PRIVATE_INIT(NULL);
  if (g_private_get(&entered)) return;
  HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  if (SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE) g_private_set(&entered, "1");
}

static void release_presenter(Video *v) {
  /* A new presenter is a new device: the face has to be built on it again. */
  v->warmed = 0;
  if (v->desktop_chain) {
    v->desktop_chain->lpVtbl->Release(v->desktop_chain);
    v->desktop_chain = NULL;
  }
  if (v->still_texture) {
    v->still_texture->lpVtbl->Release(v->still_texture);
    v->still_texture = NULL;
    v->still_width = v->still_height = 0;
  }
  if (v->saver_visual) {
    v->saver_visual->lpVtbl->Release(v->saver_visual);
    v->saver_visual = NULL;
  }
  if (v->saver_target) {
    v->saver_target->lpVtbl->Release(v->saver_target);
    v->saver_target = NULL;
  }
  if (v->saver_chain) {
    v->saver_chain->lpVtbl->Release(v->saver_chain);
    v->saver_chain = NULL;
  }
  if (v->composition) {
    v->composition->lpVtbl->Release(v->composition);
    v->composition = NULL;
  }
  if (v->factory) {
    v->factory->lpVtbl->Release(v->factory);
    v->factory = NULL;
  }
  if (v->gst_device) {
    gst_object_unref(v->gst_device);
    v->gst_device = NULL;
  }
  v->device = NULL;
  v->context = NULL;
}

static int swap_chain_desc(DXGI_SWAP_CHAIN_DESC1 *desc, int width, int height) {
  memset(desc, 0, sizeof *desc);
  desc->Width = (UINT)width;
  desc->Height = (UINT)height;
  desc->Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc->SampleDesc.Count = 1;
  desc->BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  desc->BufferCount = 2;
  desc->Scaling = DXGI_SCALING_STRETCH;
  desc->SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
  desc->AlphaMode = DXGI_ALPHA_MODE_IGNORE;
  return 1;
}

static void presenter_failure(Video *v, const char *step, HRESULT hr) {
  snprintf(v->present_error, sizeof v->present_error,
           "%s failed (0x%08lx)", step, (unsigned long)hr);
  if (g_getenv("APPLE_VIDEO_TRACE"))
    fprintf(stderr, "presenter: %s (hr=0x%08lx)\n", step, (unsigned long)hr);
}

/* Builds both surfaces from the device the decoder is already using. The
 * desktop pair is an ordinary HWND swap chain so it can live inside the
 * wallpaper layer; the saver pair is a composition swap chain, which is
 * content for a visual and can therefore hold a frame while its window is
 * hidden. */
static int create_presenter(Video *v, GstD3D11Device *device, int width,
                            int height, int desktop_surface) {
  release_presenter(v);
  if (!device || width <= 0 || height <= 0) {
    snprintf(v->present_error, sizeof v->present_error,
             "no Direct3D11 device for the video output");
    return 0;
  }
  v->gst_device = gst_object_ref(device);
  v->device = gst_d3d11_device_get_device_handle(v->gst_device);
  v->context = gst_d3d11_device_get_device_context_handle(v->gst_device);
  IDXGIFactory1 *factory1 =
      gst_d3d11_device_get_dxgi_factory_handle(v->gst_device);
  if (!v->device || !v->context || !factory1) {
    presenter_failure(v, "reading the D3D11 device", E_FAIL);
    release_presenter(v);
    return 0;
  }
  HRESULT hr = factory1->lpVtbl->QueryInterface(factory1, &kIidDxgiFactory2,
                                                (void **)&v->factory);
  if (FAILED(hr) || !v->factory) {
    presenter_failure(v, "DXGI factory 2", hr);
    release_presenter(v);
    return 0;
  }

  DXGI_SWAP_CHAIN_DESC1 desc;
  swap_chain_desc(&desc, width, height);
  /* A still pack paints the wallpaper window itself with GDI, so only the
   * saver chain is built there; creating the desktop chain would put an empty
   * swap chain over the picture. */
  if (desktop_surface) {
    hr = v->factory->lpVtbl->CreateSwapChainForHwnd(
        v->factory, (IUnknown *)v->device, v->desktop, &desc, NULL, NULL,
        &v->desktop_chain);
    if (FAILED(hr) || !v->desktop_chain) {
      presenter_failure(v, "the desktop swap chain", hr);
      release_presenter(v);
      return 0;
    }
  }

  if (v->saver) {
    /* A Win32 desktop process needs IDCompositionDesktopDevice; asking for it
     * without a rendering device lets DirectComposition pick the adapter. The
     * older DXGI-device form stays as a fallback for systems without the
     * desktop device. */
    hr = DCompositionCreateDevice2(NULL, &kIidCompositionDesktopDevice,
                                   (void **)&v->composition);
    if (SUCCEEDED(hr) && v->composition) {
      v->desktop_composition = 1;
    } else {
      IDXGIDevice *dxgi_device = NULL;
      HRESULT query = v->device->lpVtbl->QueryInterface(
          v->device, &kIidDxgiDevice, (void **)&dxgi_device);
      if (SUCCEEDED(query) && dxgi_device) {
        hr = DCompositionCreateDevice(dxgi_device, &kIidCompositionDevice,
                                      (void **)&v->composition);
        dxgi_device->lpVtbl->Release(dxgi_device);
      } else {
        hr = query;
      }
      if (FAILED(hr) || !v->composition) {
        presenter_failure(v, "the composition device", hr);
      }
    }
    if (v->composition) {
      int visual_slot = v->desktop_composition ? COMP_DESKTOP_VISUAL_SLOT
                                               : COMP_BASE_VISUAL_SLOT;
      int target_slot = v->desktop_composition ? COMP_DESKTOP_TARGET_SLOT
                                               : COMP_BASE_TARGET_SLOT;
      hr = v->factory->lpVtbl->CreateSwapChainForComposition(
          v->factory, (IUnknown *)v->device, &desc, NULL, &v->saver_chain);
      if (FAILED(hr) || !v->saver_chain) {
        presenter_failure(v, "the saver swap chain", hr);
      } else {
        hr = comp_create_visual(v->composition, visual_slot, &v->saver_visual);
        if (FAILED(hr) || !v->saver_visual) {
          presenter_failure(v, "the saver visual", hr);
        } else {
          hr = comp_create_target(v->composition, target_slot, v->saver,
                                  &v->saver_target);
          if (FAILED(hr) || !v->saver_target) {
            presenter_failure(v, "the saver composition target", hr);
          } else {
            hr = v->saver_visual->lpVtbl->SetContent(
                v->saver_visual, v->saver_suspended ? NULL : (IUnknown *)v->saver_chain);
            if (SUCCEEDED(hr))
              hr = v->saver_target->lpVtbl->SetRoot(v->saver_target,
                                                    v->saver_visual);
            if (SUCCEEDED(hr))
              hr = v->composition->lpVtbl->Commit(v->composition);
            if (FAILED(hr))
              presenter_failure(v, "binding the saver visual", hr);
          }
        }
      }
    }
  }

  if (g_getenv("APPLE_VIDEO_TRACE"))
    fprintf(stderr, "presenter ready %dx%d desktop-chain=%p saver-chain=%p "
                    "error=%s | ",
            width, height, (void *)v->desktop_chain, (void *)v->saver_chain,
            v->present_error[0] ? v->present_error : "none");
  v->width = width;
  v->height = height;
  return 1;
}

static double monotonic_seconds(void) {
  LARGE_INTEGER frequency, now;
  QueryPerformanceFrequency(&frequency);
  QueryPerformanceCounter(&now);
  return frequency.QuadPart > 0
             ? (double)now.QuadPart / (double)frequency.QuadPart
             : 0.0;
}

/* Copies one decoded picture into a swap chain and presents it. The copy is a
 * GPU blit between two textures of the same size and format, so the frame the
 * desktop shows and the frame the saver shows are the same pixels. An overlay
 * draws into the back buffer between the copy and the present, which is what
 * puts it on this frame and lets it sample this frame. */
static int present_into(Video *v, IDXGISwapChain1 *chain, ID3D11Resource *source,
                        guint subresource, int wait, VideoSaverOverlay overlay,
                        void *overlay_user) {
  if (!chain) return 0;
  ID3D11Texture2D *back = NULL;
  HRESULT hr = chain->lpVtbl->GetBuffer(chain, 0, &kIidD3D11Texture2D,
                                        (void **)&back);
  if (FAILED(hr) || !back) return 0;
  v->context->lpVtbl->CopySubresourceRegion(v->context, (ID3D11Resource *)back,
                                            0, 0, 0, 0, source, subresource,
                                            NULL);
  ULONGLONG overlay_started = GetTickCount64();
  if (overlay)
    overlay(overlay_user, back, v->width, v->height, monotonic_seconds());
  back->lpVtbl->Release(back);
  if (g_getenv("APPLE_VIDEO_TRACE")) {
    ULONGLONG spent = GetTickCount64() - overlay_started;
    if (spent > 40)
      fprintf(stderr, "overlay %s took %llu ms\n",
              chain == v->saver_chain ? "saver" : "desktop",
              (unsigned long long)spent);
  }
  ULONGLONG started = GetTickCount64();
  hr = chain->lpVtbl->Present(chain, wait ? 1 : 0, 0);
  if (g_getenv("APPLE_VIDEO_TRACE")) {
    ULONGLONG spent = GetTickCount64() - started;
    if (spent > 40)
      fprintf(stderr, "present %s wait=%d took %llu ms hr=0x%08lx\n",
              chain == v->saver_chain ? "saver" : "desktop", wait,
              (unsigned long long)spent, (unsigned long)hr);
  }
  /* DXGI_STATUS_OCCLUDED is normal for a window that is not on screen. */
  return hr == S_OK || hr == DXGI_STATUS_OCCLUDED;
}

void video_set_saver_overlay(Video *v, VideoSaverOverlay draw, void *user) {
  if (!v) return;
  v->overlay = draw;
  v->overlay_user = user;
}

void video_set_saver_warm(Video *v, VideoSaverWarm warm, void *user) {
  if (!v) return;
  v->saver_warm = warm;
  v->saver_warm_user = user;
}

int video_d3d11_device(Video *v, ID3D11Device **device,
                       ID3D11DeviceContext **context) {
  if (!v || !v->device || !v->context) return 0;
  if (device) *device = v->device;
  if (context) *context = v->context;
  return 1;
}

static void present_sample(Video *v, GstSample *sample) {
  GstBuffer *buffer = gst_sample_get_buffer(sample);
  GstCaps *caps = gst_sample_get_caps(sample);
  int width = v->width;
  int height = v->height;
  if (caps) {
    GstVideoInfo info;
    if (gst_video_info_from_caps(&info, caps)) {
      if (GST_VIDEO_INFO_WIDTH(&info) > 0) width = GST_VIDEO_INFO_WIDTH(&info);
      if (GST_VIDEO_INFO_HEIGHT(&info) > 0) height = GST_VIDEO_INFO_HEIGHT(&info);
    }
  }
  GstMemory *memory = buffer ? gst_buffer_peek_memory(buffer, 0) : NULL;
  if (!memory || !gst_is_d3d11_memory(memory)) return;
  GstD3D11Memory *d3d_memory = (GstD3D11Memory *)memory;
  if (!v->desktop_chain || width != v->width || height != v->height) {
    ensure_com();
    if (!create_presenter(v, d3d_memory->device, width, height, 1)) return;
    /* The device exists from here on, and no picture of it has been presented
     * yet: the one place where the face can be built without a frame paying
     * for it. */
    if (v->saver_warm && !v->warmed) {
      v->warmed = 1;
      v->saver_warm(v->saver_warm_user, v->device, v->context, width, height);
    }
  }
  ID3D11Resource *texture =
      gst_d3d11_memory_get_resource_handle(d3d_memory);
  guint subresource = gst_d3d11_memory_get_subresource_index(d3d_memory);
  if (texture && v->context) {
    /* Only the surface that is on screen waits for the vertical blank. The
     * saver covers the whole monitor while it runs, so a present on the
     * wallpaper chain comes back occluded and waits for nothing; the saver
     * chain is the one the eye sees and the one that needs the sync. Waiting
     * on both would present each picture twice as slowly. */
    int saver_on = v->saver_enabled != 0;
    gst_d3d11_device_lock(v->gst_device);
    /* The wallpaper surface never carries an overlay: the clock face belongs
     * to the saver alone. */
    /* The saver covers the monitor, so the wallpaper surface is not on screen
     * and its picture cannot be seen. Presenting it anyway blocks: an occluded
     * composition chain waits about a quarter of a second for the composer to
     * take its buffer, which paces the whole clip at four frames a second
     * while the saver runs. */
    if (!saver_on)
      present_into(v, v->desktop_chain, texture, subresource, 1, NULL, NULL);
    /* One more gate for the face: the saver surface has to be on screen. Its
     * chain is fed while the window is hidden, so without this a face left
     * registered would keep painting a picture nobody is looking at.
     * A composition swap chain is presented to DirectComposition, not to a
     * window, so it keeps the current frame while the saver window is hidden.
     * The blank wait belongs to this chain whenever it is the visible one. */
    int saver_presented = present_into(
        v, v->saver_chain, texture, subresource, saver_on ? 1 : 0,
        v->saver_enabled ? v->overlay : NULL, v->overlay_user);
    gst_d3d11_device_unlock(v->gst_device);
    g_atomic_int_inc(&v->presented);
    if (saver_presented) g_atomic_int_inc(&v->saver_frames);
  }
}

void video_drop_desktop(Video *v) {
  if (!v) return;
  if (v->gst_device) gst_d3d11_device_lock(v->gst_device);
  /* The swap chain owns the window's client area while it exists, so a still
   * painted with GDI underneath it would never be seen. */
  if (v->desktop_chain) {
    v->desktop_chain->lpVtbl->Release(v->desktop_chain);
    v->desktop_chain = NULL;
  }
  if (v->gst_device) gst_d3d11_device_unlock(v->gst_device);
}

/* Presents one picture that did not come from a decoder: a still pack's
 * composed wallpaper. Only the saver chain is built and fed, because the
 * wallpaper window paints that same picture itself. Going through this chain
 * instead of GDI is what keeps the glass clock on a still pack's saver: the
 * overlay draws into the back buffer over the picture it refracts, exactly as
 * it does on a clip. */
int video_present_still(Video *v, const unsigned char *bgra, int width,
                        int height) {
  if (!v || !bgra || width < 1 || height < 1) return 0;
  if (!v->device || !v->saver_chain || v->width != width ||
      v->height != height) {
    /* No decoder has run, so the device has to come from GStreamer rather than
     * from a sample. */
    GstD3D11Device *device =
        v->gst_device ? gst_object_ref(v->gst_device) : NULL;
    if (!device) {
      device = gst_d3d11_device_new(0, D3D11_CREATE_DEVICE_BGRA_SUPPORT);
      if (!device) {
        snprintf(v->present_error, sizeof v->present_error,
                 "no Direct3D11 device for the still surface");
        return 0;
      }
    }
    ensure_com();
    int ok = create_presenter(v, device, width, height, 0);
    /* create_presenter holds its own reference. */
    gst_object_unref(device);
    if (!ok) return 0;
  }

  if (!v->still_texture || v->still_width != width ||
      v->still_height != height) {
    if (v->still_texture) {
      v->still_texture->lpVtbl->Release(v->still_texture);
      v->still_texture = NULL;
    }
    D3D11_TEXTURE2D_DESC desc;
    memset(&desc, 0, sizeof desc);
    desc.Width = (UINT)width;
    desc.Height = (UINT)height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    HRESULT create = v->device->lpVtbl->CreateTexture2D(v->device, &desc, NULL,
                                                        &v->still_texture);
    if (FAILED(create) || !v->still_texture) {
      snprintf(v->present_error, sizeof v->present_error,
               "the still texture was refused (0x%08lx)",
               (unsigned long)create);
      if (g_getenv("APPLE_VIDEO_TRACE"))
        fprintf(stderr, "still: texture refused (0x%08lx)\n",
                (unsigned long)create);
      return 0;
    }
    v->still_width = width;
    v->still_height = height;
  }

  v->context->lpVtbl->UpdateSubresource(v->context,
                                        (ID3D11Resource *)v->still_texture, 0,
                                        NULL, bgra, (UINT)width * 4, 0);

  if (v->gst_device) gst_d3d11_device_lock(v->gst_device);
  int presented = present_into(v, v->saver_chain,
                               (ID3D11Resource *)v->still_texture, 0, 0,
                               v->saver_enabled ? v->overlay : NULL,
                               v->overlay_user);
  if (v->gst_device) gst_d3d11_device_unlock(v->gst_device);
  if (presented) g_atomic_int_inc(&v->saver_frames);
  return presented;
}

/* A paused pipeline delivers its still picture as a preroll sample, not as a
 * regular one. Both go through the same presentation, so the first frame is on
 * both surfaces while the pipeline is still paused. */
static GstFlowReturn on_preroll(GstAppSink *sink, gpointer data) {
  GstSample *sample = gst_app_sink_pull_preroll(sink);
  if (sample) {
    present_sample(data, sample);
    gst_sample_unref(sample);
  }
  return GST_FLOW_OK;
}

static GstFlowReturn on_sample(GstAppSink *sink, gpointer data) {
  GstSample *sample = gst_app_sink_pull_sample(sink);
  if (!sample) return GST_FLOW_EOS;
  present_sample(data, sample);
  gst_sample_unref(sample);
  return GST_FLOW_OK;
}

Video *video_new(HWND desktop, HWND saver, int width, int height, char *error,
                 int error_cap) {
  if (error && error_cap > 0) error[0] = '\0';
  Video *v = calloc(1, sizeof *v);
  if (!v) return NULL;
  v->desktop = desktop;
  v->saver = saver;
  v->width = width;
  v->height = height;
  for (int i = 0; i < VIDEO_SLOTS; i++) {
    g_mutex_init(&v->slots[i].lock);
    v->slots[i].slot = i;
    v->slots[i].owner = v;
  }

  v->mix = gst_element_factory_make("d3d11compositor", "mix");
  v->convert = gst_element_factory_make("d3d11convert", "convert");
  v->sink = gst_element_factory_make("appsink", "output");
  if (!v->mix || !v->convert || !v->sink) {
    if (v->mix) gst_object_unref(v->mix);
    if (v->convert) gst_object_unref(v->convert);
    if (v->sink) gst_object_unref(v->sink);
    for (int i = 0; i < VIDEO_SLOTS; i++) g_mutex_clear(&v->slots[i].lock);
    free(v);
    if (error) snprintf(error, error_cap,
                        "the Direct3D11 compositor is unavailable");
    return NULL;
  }
  /* The compositor letters whole pictures into the monitor rectangle; the
   * background must be black rather than a checker pattern. */
  g_object_set(v->mix, "background", 1, "ignore-inactive-pads", TRUE, NULL);

  /* One sample at a time, pulled by the caller: the sink's queue never holds
   * more than the frame being presented, so a decoder cannot run ahead to the
   * end of the clip. `sync` paces frames on the pipeline clock, which is what
   * keeps the clip at its own speed. Drop late pictures instead of rushing
   * through a backlog after compositing or the display missed a deadline. */
  g_object_set(v->sink, "sync", TRUE, "max-buffers", 2, "drop", FALSE,
               "emit-signals", TRUE, "enable-last-sample", FALSE,
               "max-lateness", (gint64)(50 * GST_MSECOND), NULL);
  GstCaps *output = gst_caps_new_simple(
      "video/x-raw", "format", G_TYPE_STRING, "BGRA", "width", G_TYPE_INT,
      width, "height", G_TYPE_INT, height, NULL);
  GstCapsFeatures *features =
      gst_caps_features_from_string("memory:D3D11Memory");
  gst_caps_set_features(output, 0, features);
  g_object_set(v->sink, "caps", output, NULL);
  gst_caps_unref(output);

  v->pipeline = gst_pipeline_new("pipeline");
  if (!v->pipeline) {
    gst_object_unref(v->mix);
    gst_object_unref(v->convert);
    gst_object_unref(v->sink);
    for (int i = 0; i < VIDEO_SLOTS; i++) g_mutex_clear(&v->slots[i].lock);
    free(v);
    if (error) snprintf(error, error_cap, "no pipeline");
    return NULL;
  }
  /* Frames are scheduled by their PTS against the pipeline clock, never by
   * how often the monitor presents: the clip speed must not follow the
   * refresh rate. */
  gst_pipeline_use_clock(GST_PIPELINE(v->pipeline), gst_system_clock_obtain());
  gst_bin_add_many(GST_BIN(v->pipeline), v->mix, v->convert, v->sink, NULL);
  if (!gst_element_link_many(v->mix, v->convert, v->sink, NULL)) {
    if (error) snprintf(error, error_cap, "cannot link the video output");
    gst_object_unref(v->pipeline);
    for (int i = 0; i < VIDEO_SLOTS; i++) g_mutex_clear(&v->slots[i].lock);
    free(v);
    return NULL;
  }
  g_signal_connect(v->sink, "new-sample", G_CALLBACK(on_sample), v);
  g_signal_connect(v->sink, "new-preroll", G_CALLBACK(on_preroll), v);
  return v;
}

void video_saver_suspend(Video *v, int suspend) {
  if (!v) return;
  suspend = suspend ? 1 : 0;
  if (v->saver_suspended == suspend) return;
  v->saver_suspended = suspend;
  if (!v->composition || !v->saver_visual) return;
  HRESULT hr = v->saver_visual->lpVtbl->SetContent(
      v->saver_visual,
      suspend ? NULL : (IUnknown *)v->saver_chain);
  if (SUCCEEDED(hr)) v->composition->lpVtbl->Commit(v->composition);
}

void video_saver_enabled(Video *v, int enabled) {
  /* The saver chain is fed whether or not the window is visible, so enabling
   * it only records the state for diagnostics; no decoder changes hands. */
  if (v) v->saver_enabled = enabled;
}

int video_saver_ready(const Video *v) {
  return v && g_atomic_int_get((gint *)&v->saver_frames) > 0;
}

int video_presented(const Video *v) {
  return v ? g_atomic_int_get((gint *)&v->presented) : 0;
}

/* --------------------------------------------------------- clip teardown --
 * Closing a clip used to run inside the caller's thread, and that thread was
 * the window's: the NULL transition of uridecodebin waits for its streaming
 * thread, and a source blocked in a network read never returns, so the window
 * stopped answering. A clip that opened but presented no frame (the Apple CDN
 * refusing the request, for one) left exactly that behind.
 *
 * The caller now only detaches the slot — it drops the probe, hides the pad and
 * moves the elements out — and a background thread does the GStreamer work.
 * No window ever waits for a teardown, however long it takes. The job holds its
 * own references, so it never touches Video or Slot and can outlive them.
 *
 * One thread per teardown, not one shared queue: the NULL transition of a source
 * stuck in a network read never returns, and a single close thread would then
 * hold every later close behind it. A stuck close now costs one throwaway
 * thread and nothing else. */
typedef struct Reap {
  GstElement *source;
  GstElement *queue;
  GstPad *mixpad;
  GstElement *mix;
} Reap;

static GMutex reap_lock;
static GCond reap_cond;
static int reap_pending; /* teardowns still running */
static int reap_abandoned; /* teardowns that could not start */

static void reap_run(Reap *job) {
  /* Stop the slot before touching its links: a running queue whose src pad is
   * unlinked posts "not-linked" into the live pipeline and kills the stream.
   * Setting state first makes the teardown silent. This is also the call that
   * can wait for a stuck source, which is why it runs here and not on the
   * window's thread. */
  if (job->source) gst_element_set_locked_state(job->source, TRUE);
  if (job->queue) gst_element_set_locked_state(job->queue, TRUE);
  if (job->source) gst_element_set_state(job->source, GST_STATE_NULL);
  if (job->queue) gst_element_set_state(job->queue, GST_STATE_NULL);
  if (job->queue && job->mixpad) {
    GstPad *qsrc = gst_element_get_static_pad(job->queue, "src");
    if (qsrc) {
      gst_pad_unlink(qsrc, job->mixpad);
      gst_object_unref(qsrc);
    }
  }
  if (job->source && job->queue) {
    GstPad *qsink = gst_element_get_static_pad(job->queue, "sink");
    if (qsink) {
      GstPad *peer = gst_pad_get_peer(qsink);
      if (peer) {
        gst_pad_unlink(peer, qsink);
        gst_object_unref(peer);
      }
      gst_object_unref(qsink);
    }
  }
  if (job->mixpad) {
    if (job->mix) gst_element_release_request_pad(job->mix, job->mixpad);
    gst_object_unref(job->mixpad);
  }
  if (job->mix) gst_object_unref(job->mix);
  /* gst_bin_add sank the floating reference; gst_bin_remove drops it. An
   * extra unref here would be a double free. */
  if (job->source) {
    GstObject *parent = gst_object_get_parent(GST_OBJECT(job->source));
    if (parent) {
      gst_bin_remove(GST_BIN(parent), job->source);
      gst_object_unref(parent);
    }
    /* The reference taken when the job was queued: gst_bin_remove dropped the
     * bin's, and this one keeps the element alive if the bin went first. */
    gst_object_unref(job->source);
  }
  if (job->queue) {
    GstObject *parent = gst_object_get_parent(GST_OBJECT(job->queue));
    if (parent) {
      gst_bin_remove(GST_BIN(parent), job->queue);
      gst_object_unref(parent);
    }
    gst_object_unref(job->queue);
  }
  g_free(job);
}

/* Takes a job that never got a thread: our references go, the elements stay in
 * the pipeline. */
static void reap_drop(Reap *job) {
  if (job->mixpad) gst_object_unref(job->mixpad);
  if (job->mix) gst_object_unref(job->mix);
  if (job->source) gst_object_unref(job->source);
  if (job->queue) gst_object_unref(job->queue);
  g_free(job);
}

static gpointer reap_main(gpointer data) {
  Reap *job = (Reap *)data;
  gint64 started = g_get_monotonic_time();
  reap_run(job);
  gint64 spent_ms = (g_get_monotonic_time() - started) / 1000;
  g_mutex_lock(&reap_lock);
  reap_pending--;
  g_cond_broadcast(&reap_cond);
  g_mutex_unlock(&reap_lock);
  /* A close that takes seconds is the bug this thread exists for; say so
   * instead of hiding it. */
  if (spent_ms > 2000 && g_getenv("APPLE_VIDEO_TRACE"))
    fprintf(stderr, "video: a clip took %lld ms to close\n", (long long)spent_ms);
  return NULL;
}

/* Starts one teardown. The thread is never joined: a close that hangs must not
 * hold anything, so it is left to finish or to stay stuck on its own. */
static void reap_push(Reap *job) {
  g_mutex_lock(&reap_lock);
  reap_pending++;
  g_mutex_unlock(&reap_lock);
  GThread *thread = g_thread_try_new("clip close", reap_main, job, NULL);
  if (thread) {
    g_thread_unref(thread);
  } else {
    /* No thread: leave the elements where they are instead of running their
     * teardown on the window's thread. */
    reap_drop(job);
    g_mutex_lock(&reap_lock);
    reap_pending--;
    reap_abandoned++;
    g_cond_broadcast(&reap_cond);
    g_mutex_unlock(&reap_lock);
    if (g_getenv("APPLE_VIDEO_TRACE"))
      fprintf(stderr, "video: no thread for a clip close\n");
  }
}

/* Waits up to `timeout_ms` for the running teardowns: shutdown needs the
 * elements gone before the pipeline they belong to is released. A close that
 * is still stuck after that is left alone; the process is going away. */
static void reap_drain(int timeout_ms) {
  gint64 deadline = g_get_monotonic_time() + (gint64)timeout_ms * 1000;
  g_mutex_lock(&reap_lock);
  while (reap_pending > 0) {
    if (g_get_monotonic_time() >= deadline) break;
    g_cond_wait_until(&reap_cond, &reap_lock, deadline);
  }
  g_mutex_unlock(&reap_lock);
}

/* Detaches a slot and hands its elements to the close thread. The caller keeps
 * its own work to what cannot block: the probe stops reporting into this slot
 * and the pad is hidden so the outgoing picture does not stay on screen. */
static void release_slot(Slot *slot) {
  if (slot->probe_pad) {
    if (slot->probe_id) gst_pad_remove_probe(slot->probe_pad, slot->probe_id);
    gst_object_unref(slot->probe_pad);
    slot->probe_pad = NULL;
    slot->probe_id = 0;
  }
  if (slot->mixpad) g_object_set(slot->mixpad, "alpha", 0.0, NULL);
  Reap *job = NULL;
  if (slot->source || slot->queue || slot->mixpad) {
    job = g_new0(Reap, 1);
    /* A reference of our own for the elements: a teardown that outlives the
     * pipeline still has valid objects then. */
    job->source =
        slot->source ? GST_ELEMENT(gst_object_ref(slot->source)) : NULL;
    job->queue = slot->queue ? GST_ELEMENT(gst_object_ref(slot->queue)) : NULL;
    job->mixpad = slot->mixpad;
    if (slot->owner && slot->owner->mix)
      job->mix = GST_ELEMENT(gst_object_ref(slot->owner->mix));
  }
  slot->source = NULL;
  slot->queue = NULL;
  slot->mixpad = NULL;
  slot->probe_pad = NULL;
  slot->probe_id = 0;
  slot->duration_ms = 0.0;
  g_mutex_lock(&slot->lock);
  slot->last_frame_ms = 0.0;
  slot->min_gap_ms = 0.0;
  slot->frames = 0;
  slot->eos = 0;
  g_mutex_unlock(&slot->lock);
  if (job) reap_push(job);
}

int video_open(Video *v, int slot, const char *path, int align,
               char *error, int error_cap) {
  if (error && error_cap > 0) error[0] = '\0';
  if (!v || !v->pipeline || slot < 0 || slot >= VIDEO_SLOTS || !path)
    return 0;
  Slot *s = &v->slots[slot];
  release_slot(s);

  s->source = gst_element_factory_make("uridecodebin", NULL);
  s->queue = gst_element_factory_make("queue", NULL);
  if (s->source)
    g_signal_connect(s->source, "source-setup",
                     G_CALLBACK(trust_apple_cdn), NULL);
  if (!s->source || !s->queue) {
    if (error) snprintf(error, error_cap, "cannot create the source");
    release_slot(s);
    return 0;
  }

  /* A file:// URI with forward slashes and a drive letter. A relative path
   * must be resolved first, otherwise GStreamer reads it as /assets/... A
   * catalog clip arrives as an http(s) URL and is played as it is: the source
   * streams it into memory instead of reading a file. */
  char uri[2100];
  if (!strncmp(path, "http://", 7) || !strncmp(path, "https://", 8)) {
    snprintf(uri, sizeof uri, "%s", path);
  } else {
    char absolute[2048];
    /* The verbatim long-path prefix is the four bytes `\`, `\`, `?`, `\`, and
     * it is not valid inside a file:// URI. It is matched byte by byte so a
     * mistake in a C string literal cannot silently leave it in the URI. */
    const char *clean = path;
    if ((unsigned char)clean[0] == 92 && (unsigned char)clean[1] == 92 &&
        (unsigned char)clean[2] == 63 && (unsigned char)clean[3] == 92)
      clean += 4;
    if (!GetFullPathNameA(clean, sizeof absolute, absolute, NULL))
      snprintf(absolute, sizeof absolute, "%s", clean);
    snprintf(uri, sizeof uri, "file:///%s", absolute);
    for (char *c = uri + 8; *c; c++)
      if (*c == '\\') *c = '/';
  }

  /* APPLE_VIDEO_TRACE=1 names the URI actually handed to the decoder; a
   * malformed file:// path is otherwise only visible as "Failed to start". */
  if (g_getenv("APPLE_VIDEO_TRACE")) {
    fprintf(stderr, "video_open slot=%d path=[%s] head=", slot, path);
    for (int i = 0; i < 6 && path[i]; i++)
      fprintf(stderr, "%02x ", (unsigned char)path[i]);
    fprintf(stderr, " uri=[%s]\n", uri);
  }

  GstCaps *video_caps = gst_caps_from_string("video/x-raw(ANY)");
  g_object_set(s->source, "uri", uri, "caps", video_caps, NULL);
  gst_caps_unref(video_caps);

  /* Any free pad, not a named one: the previous clip's pad may still be held
   * by the close thread for a moment, and a fixed name would then land on it. */
  s->mixpad = gst_element_request_pad_simple(v->mix, "sink_%u");
  if (!s->mixpad) {
    if (error) snprintf(error, error_cap, "cannot request a mixer pad");
    release_slot(s);
    return 0;
  }
  /* Each picture is fitted into the whole monitor with its aspect ratio kept,
   * so the output texture is exactly the size of both swap chains and a copy
   * needs no shader. */
  g_object_set(s->mixpad, "alpha", 0.0, "sizing-policy", 1, "xpos", 0, "ypos", 0,
               "width", v->width, "height", v->height, NULL);
  /* Keep the outgoing picture when it ends before the next download or
   * decoder is ready; otherwise the compositor can expose black. */
  if (g_object_class_find_property(G_OBJECT_GET_CLASS(s->mixpad), "repeat-after-eos"))
    g_object_set(s->mixpad, "repeat-after-eos", TRUE, NULL);

  gst_bin_add_many(GST_BIN(v->pipeline), s->source, s->queue, NULL);
  g_signal_connect(s->source, "pad-added", G_CALLBACK(on_pad_added), s);

  GstPad *qsink = gst_element_get_static_pad(s->queue, "sink");
  GstPad *qsrc = gst_element_get_static_pad(s->queue, "src");
  GstPadLinkReturn link = GST_PAD_LINK_REFUSED;
  if (qsink && qsrc) link = gst_pad_link(qsrc, s->mixpad);
  if (!qsink || !qsrc || link != GST_PAD_LINK_OK) {
    if (qsink) gst_object_unref(qsink);
    if (qsrc) gst_object_unref(qsrc);
    if (error)
      snprintf(error, error_cap, "cannot route the slot (%d)", (int)link);
    release_slot(s);
    return 0;
  }
  gst_object_unref(qsink);
  s->probe_pad = qsrc;
  s->probe_id = gst_pad_add_probe(
      qsrc, GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM,
      on_queue_pad, s, NULL);

  /* A pad added to a running compositor arrives with a timeline starting at
   * zero while the output already runs for minutes. Without an offset the
   * aggregator treats every early buffer as late, drops it, and the clip
   * races to its end in a second. Shift the new pad to the current running
   * time so it starts at its first frame and plays in real time. The offset
   * is only for a slot that joins a running pipeline; the first clip must
   * not get one or it waits for a clock that is already far ahead. */
  if (align) {
    GstState state = GST_STATE_NULL;
    gst_element_get_state(v->pipeline, &state, NULL, 0);
    /* While paused, the base time is still the previous PLAYING run's
     * anchor; using wall time there includes time spent on a still. */
    GstClockTime running = state == GST_STATE_PLAYING
        ? gst_element_get_current_running_time(v->pipeline)
        : gst_element_get_start_time(v->pipeline);
    if (GST_CLOCK_TIME_IS_VALID(running) && running > 0)
      gst_pad_set_offset(qsrc, (gint64)running);
  }

  gst_element_sync_state_with_parent(s->queue);
  gst_element_sync_state_with_parent(s->source);
  s->generation++;
  return 1;
}

void video_close(Video *v, int slot) {
  if (!v || slot < 0 || slot >= VIDEO_SLOTS) return;
  release_slot(&v->slots[slot]);
}

void video_free(Video *v) {
  if (!v) return;
  /* Stop the whole graph before unlinking individual branches. Otherwise an
   * active source can be waiting on a blocked compositor while teardown
   * waits for the source, deadlocking the host thread at shutdown. This also
   * ends the streaming thread before the swap chains go away. */
  if (v->pipeline) gst_element_set_state(v->pipeline, GST_STATE_NULL);
  for (int i = 0; i < VIDEO_SLOTS; i++) release_slot(&v->slots[i]);
  /* The teardowns run on their own thread; give them a moment to finish while
   * the pipeline they belong to is still there, but never longer than that. */
  reap_drain(3000);
  release_presenter(v);
  if (v->pipeline) {
    gst_object_unref(v->pipeline);
  }
  for (int i = 0; i < VIDEO_SLOTS; i++) g_mutex_clear(&v->slots[i].lock);
  free(v);
}

void video_set_alpha(Video *v, int slot, double alpha) {
  if (!v || slot < 0 || slot >= VIDEO_SLOTS) return;
  if (!v->slots[slot].mixpad) return;
  if (alpha < 0.0) alpha = 0.0;
  if (alpha > 1.0) alpha = 1.0;
  g_object_set(v->slots[slot].mixpad, "alpha", alpha, NULL);
}

void video_set_active(Video *v, int slot) {
  if (v && slot >= 0 && slot < VIDEO_SLOTS) v->active = slot;
}

int video_active(const Video *v) { return v ? v->active : 0; }

/* Leaves stepping mode. Each step of a slow-motion ramp is sent with
 * intermediate=TRUE so the sink knows more are coming; the closing step must
 * have it cleared, otherwise the sink keeps waiting for the next step and
 * never presents another frame, even though the pipeline reads as PLAYING. */
static void end_stepping(Video *v) {
  if (!v || !v->pipeline || !v->stepping) return;
  v->stepping = 0;
  gst_element_send_event(
      v->pipeline,
      gst_event_new_step(GST_FORMAT_BUFFERS, 1, 1.0, FALSE, FALSE));
}

int video_play(Video *v) {
  if (!v || !v->pipeline) return 0;
  end_stepping(v);
  return gst_element_set_state(v->pipeline, GST_STATE_PLAYING) !=
         GST_STATE_CHANGE_FAILURE;
}

int video_pause(Video *v) {
  if (!v || !v->pipeline) return 0;
  end_stepping(v);
  return gst_element_set_state(v->pipeline, GST_STATE_PAUSED) !=
         GST_STATE_CHANGE_FAILURE;
}

/* Playback speed is left at 1.0 on purpose. An instant-rate seek into this
 * pipeline (d3d11compositor over a network source) leaves it waiting inside
 * the seek and stops presenting frames: the window thread then looks hung, and
 * the decode clock jumps to a later keyframe, which reads as the clip running
 * fast. Slow motion is produced by stepping whole frames instead. */
int video_set_rate(Video *v, double rate) {
  if (!v || !v->pipeline) return 0;
  if (rate <= 0.0) return video_pause(v);
  return 1;
}

/* Presents exactly `frames` decoded frames, one after another, with the
 * pipeline paused. Unlike a duty-cycled pause this is real slow motion: every
 * step paints the next picture, so the cadence can be slowed to any speed and
 * stopped on the frame that is on screen. */
int video_step(Video *v, int frames) {
  if (!v || !v->pipeline) return 0;
  if (frames <= 0) frames = 1;
  if (GST_STATE(v->pipeline) != GST_STATE_PAUSED) {
    if (gst_element_set_state(v->pipeline, GST_STATE_PAUSED) ==
        GST_STATE_CHANGE_FAILURE)
      return 0;
    if (GST_STATE(v->pipeline) != GST_STATE_PAUSED) return 0;
  }
  if (gst_element_send_event(
          v->pipeline,
          gst_event_new_step(GST_FORMAT_BUFFERS, (guint)frames, 1.0, TRUE,
                             FALSE))) {
    v->stepping = 1;
    return 1;
  }
  return 0;
}

double video_slot_frame_ms(const Video *v, int slot) {
  if (!v || slot < 0 || slot >= VIDEO_SLOTS) return 0.0;
  g_mutex_lock((GMutex *)&v->slots[slot].lock);
  double frame = v->slots[slot].last_frame_ms;
  g_mutex_unlock((GMutex *)&v->slots[slot].lock);
  return frame;
}

double video_slot_duration_ms(const Video *v, int slot) {
  if (!v || slot < 0 || slot >= VIDEO_SLOTS) return 0.0;
  Slot *s = (Slot *)&v->slots[slot];
  if (s->duration_ms > 0.0) return s->duration_ms;
  if (!s->probe_pad) return 0.0;
  gint64 duration = 0;
  if (!gst_pad_query_duration(s->probe_pad, GST_FORMAT_TIME, &duration) ||
      duration <= 0)
    return 0.0;
  s->duration_ms = (double)duration / GST_MSECOND;
  return s->duration_ms;
}

double video_frame_ms(const Video *v) {
  if (!v) return 0.0;
  double frame = video_slot_frame_ms(v, v->active);
  if (frame > 0.0) return frame;
  /* A source can deliver buffers whose PTS the probe never sees, which left the
   * engine believing the clip stood at zero for its whole run. The pipeline
   * position is the clock the sink presents on, so fall back to it. */
  gint64 position = 0;
  if (v->pipeline &&
      gst_element_query_position(v->pipeline, GST_FORMAT_TIME, &position) &&
      position > 0)
    return (double)position / GST_MSECOND;
  return frame;
}

double video_duration_ms(const Video *v) {
  return video_slot_duration_ms(v, v ? v->active : 0);
}

int video_seek_ms(Video *v, double ms) {
  if (!v || !v->pipeline) return 0;
  return gst_element_seek_simple(
             v->pipeline, GST_FORMAT_TIME,
             GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE,
             (gint64)(ms * GST_MSECOND))
             ? 1
             : 0;
}

void video_clear_eos(Video *v) {
  if (!v) return;
  for (int i = 0; i < VIDEO_SLOTS; i++) {
    g_mutex_lock(&v->slots[i].lock);
    v->slots[i].eos = 0;
    g_mutex_unlock(&v->slots[i].lock);
  }
}

int video_take_eos(Video *v, int slot) {
  if (!v || slot < 0 || slot >= VIDEO_SLOTS) return 0;
  Slot *s = &v->slots[slot];
  g_mutex_lock(&s->lock);
  int eos = s->eos;
  s->eos = 0;
  g_mutex_unlock(&s->lock);
  return eos;
}

int video_pump(Video *v) {
  if (!v || !v->pipeline) return 0;
  GstBus *bus = gst_element_get_bus(v->pipeline);
  if (!bus) return 0;
  for (;;) {
    GstMessage *message = gst_bus_pop_filtered(
        bus, GST_MESSAGE_ERROR | GST_MESSAGE_EOS | GST_MESSAGE_WARNING);
    if (!message) break;
    switch (GST_MESSAGE_TYPE(message)) {
      case GST_MESSAGE_ERROR:
        capture_error(v, message);
        break;
      case GST_MESSAGE_EOS:
        if (v->loop) {
          /* The active file loops; the inactive slot is empty in that mode. */
          video_seek_ms(v, 0.0);
          g_mutex_lock(&v->slots[v->active].lock);
          v->slots[v->active].eos = 0;
          g_mutex_unlock(&v->slots[v->active].lock);
        }
        break;
      default:
        break;
    }
    gst_message_unref(message);
  }
  gst_object_unref(bus);
  int eos = 0;
  if (!v->loop) eos = video_take_eos(v, v->active);
  return eos;
}

/* Declared frame rate of a decoded stream, with the PTS spacing as the
 * fallback when the container does not name one. */
double video_slot_fps(const Video *v, int slot) {
  if (!v || slot < 0 || slot >= VIDEO_SLOTS) return 0.0;
  Slot *s = (Slot *)&v->slots[slot];
  g_mutex_lock(&s->lock);
  double fps = s->fps;
  double gap = s->min_gap_ms;
  g_mutex_unlock(&s->lock);
  if (fps > 0.0) return fps;
  if (gap > 0.0) return 1000.0 / gap;
  return 0.0;
}

/* Pictures this slot has produced since it was opened. */
unsigned long long video_slot_presented(const Video *v, int slot) {
  if (!v || slot < 0 || slot >= VIDEO_SLOTS) return 0;
  Slot *s = (Slot *)&v->slots[slot];
  g_mutex_lock(&s->lock);
  unsigned long long frames = s->frames;
  g_mutex_unlock(&s->lock);
  return frames;
}

void video_stats(const Video *v, char *out, int cap) {
  if (!out || cap <= 0) return;
  out[0] = '\0';
  if (!v) return;
  int active = v->active;
  double probe = video_slot_frame_ms(v, active);
  gint64 position = -1;
  gboolean query_ok =
      v->pipeline &&
      gst_element_query_position(v->pipeline, GST_FORMAT_TIME, &position);
  gint64 duration = -1;
  gboolean duration_ok =
      v->pipeline &&
      gst_element_query_duration(v->pipeline, GST_FORMAT_TIME, &duration);
  double fps = video_slot_fps(v, active);
  unsigned long long frames = video_slot_presented(v, active);
  snprintf(out, cap,
           "active=%d probe=%.1f query=%d pos=%.1f duration_ok=%d duration="
           "%.1f state=%d fps=%.2f frames=%llu presented=%d saver=%d surface="
           "%dx%d present_error=%s",
           active, probe, query_ok ? 1 : 0,
           position > 0 ? (double)position / GST_MSECOND : -1.0,
           duration_ok ? 1 : 0,
           duration > 0 ? (double)duration / GST_MSECOND : -1.0,
           v->pipeline ? (int)GST_STATE(v->pipeline) : -1, fps, frames,
           g_atomic_int_get(&v->presented),
           g_atomic_int_get(&v->saver_frames), v->width, v->height,
           v->present_error[0] ? v->present_error : "none");
}

const char *video_error(Video *v) { return v ? v->error : ""; }

/* 0 NULL, 1 READY, 2 PAUSED, 3 PLAYING; negative when there is no pipeline.
 * A clip that opened but never presented a frame is stuck in PAUSED, and the
 * state is what tells that apart from a decode that produced nothing. */
int video_state(const Video *v) {
  if (!v || !v->pipeline) return -1;
  return (int)GST_STATE(v->pipeline);
}

void video_set_loop(Video *v, int loop) {
  if (v) v->loop = loop;
}

void video_redraw(Video *v) {
  /* A swap chain keeps its last presented frame; DWM composes it again when
   * the window is restacked or uncovered, so there is nothing to repaint. */
  (void)v;
}
