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

#include "overlay.h"
#include "glass_gpu.h"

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
  /* The saver is the background of the shared presentation window. Its
   * child video surfaces must be composed above this visual. */
  return fn(device, hwnd, FALSE, out);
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
  CompDevice *composition;
  CompTarget *saver_target;
  CompVisual *saver_visual;
  int desktop_composition;
      /* A step event with intermediate=TRUE leaves the sink waiting for the next
   * step; the sequence must be closed or no frame is ever delivered again. */
  int stepping;
  int saver_enabled;
  /* True while a media child owns the saver window and the host's own
   * composition visual has been detached from it. */
  int saver_suspended;
  gint presented;
  gint saver_frames;
  /* Samples that reached the appsink and produced no picture, by reason. A
   * silent early return here is invisible in the picture (the window keeps the
   * last frame) and in `state` (the pipeline reads PLAYING), which is what a
   * frozen saver looks like from the log. */
  gint drop_memory;    /* not Direct3D11 memory */
  gint drop_presenter; /* the swap chain could not be created */
  gint drop_texture;   /* the memory had no texture handle */
  char present_error[256];
  /* Glass backdrop for the clock: a reduced readback of the presented frame.
   * The GPU builds a mip chain of the frame first, so the map only ever moves
   * the small level; the clock reads the same picture, never a screen
   * capture. Only the smallest level is copied to CPU memory. */
  ID3D11Texture2D *glass_pyramid;
  ID3D11ShaderResourceView *glass_view;
  int glass_levels;
  int glass_mip_width, glass_mip_height;
  ID3D11Texture2D *glass_staging;
  int glass_width, glass_height;
  ULONGLONG glass_at;
  int glass_ms;
  unsigned char *glass_pixels;
  int glass_capacity;
  /* What the readback path last managed to do, for the log. */
  int glass_path; /* 0 = none, 1 = mip chain, 2 = full copy */
  /* The readback runs on its own thread. A map of a staging texture waits for
   * the GPU, and doing that inside the appsink callback blocks the streaming
   * thread: the pipeline then reads as PLAYING while its position and frame
   * counters stop, which is exactly a saver frozen on one picture. The callback
   * now only queues an ordered GPU copy and returns; the mip build, the small
   * copy and the map happen here. */
  HANDLE glass_thread;
  HANDLE glass_wake;
  CRITICAL_SECTION glass_lock;
  int glass_quit;
  int glass_pending;
  int glass_busy;
  unsigned long long glass_readbacks;
  unsigned long long glass_skipped;
  unsigned long long glass_map_stalls;



  /* The clock material on the GPU. It shades the digits into the saver frame
   * itself, so the material reads the picture it sits on instead of a copy of
   * it, and none of it runs on the streaming thread's waiting path. */
  GlassGpu *glass_gpu;
  int glass_gpu_failed;
  unsigned long long clock_draws;
  unsigned long long clock_glyphs;
  unsigned long long clock_micros;
  unsigned long long clock_direct_frames;

  /* Pacing, measured on the pictures that reach the surfaces. `gap_*` is the
   * distance between two presented frames: a hitch is a gap far above the
   * clip's own frame duration. `lock_wait_*` is how long the streaming thread
   * waited for the decoder's device lock, which is what a competing reader
   * shows up as. */
  gint64 last_present_us;
  double gap_sum_ms;
  double gap_max_ms;
  unsigned long long gap_count;
  unsigned long long gap_over;
  /* The same two numbers for the current 300-frame window. The cumulative
   * maximum keeps the first-frame stall of a session forever and hides what a
   * steady run looks like. */
  double gap_win_max_ms;
  unsigned long long gap_win_over;
  unsigned long long lock_wait_max_us;
  unsigned long long present_max_us;
  /* Per-interval split of the frame: the two surfaces are timed apart so
   * a stall can be attributed to one of them, and the counters are reset
   * every time the stats line is written. */
  unsigned long long win_frames;
  unsigned long long win_desktop_us;
  unsigned long long win_desktop_max_us;
  unsigned long long win_saver_us;
  unsigned long long win_saver_max_us;
  /* The window the stats line reports: the last 600 presented frames
   * (about five seconds), rotated by the streaming thread. */
  unsigned long long last_win_frames;
  unsigned long long last_win_desktop_us;
  unsigned long long last_win_desktop_max_us;
  unsigned long long last_win_saver_us;
  unsigned long long last_win_saver_max_us;
  double last_win_gap_max_ms;
  unsigned long long last_win_gap_over;
  /* Why the GPU material is not in use, when it is not. */
  char clock_error[160];

  /* Pacing. Pause, play and step change the state of a live d3d11 pipeline;
   * that change can wait on the streaming thread, which may itself be waiting
   * inside the compositor. Doing it on the caller's thread froze the window
   * that owns the saver surface (and its mirroring child with it), so the
   * requests are handed to a worker and the caller returns at once. */
  CRITICAL_SECTION pace_lock;
  CONDITION_VARIABLE pace_wake;
  CONDITION_VARIABLE pace_settle;
  HANDLE pace_thread;
  int pace_quit;
  int pace_busy;
  int pace_state; /* requested GstState, 0 = none */
  int pace_step;  /* frames requested */
  unsigned long long pace_done;

  char error[512];
};

static void glass_textures_release(Video *v);
/* Pacing state changes are handled by the worker; these only queue them. */
static void pace_drain(Video *v);
static void glass_readback_stop(Video *v);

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
  if (v->desktop_chain) {
    v->desktop_chain->lpVtbl->Release(v->desktop_chain);
    v->desktop_chain = NULL;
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
  glass_textures_release(v);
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
  /* A flip-model chain with two buffers blocks in Present as soon as the
   * compositor still holds both: the wait is a vblank, and a vblank spent
   * waiting is a frame the saver cannot show on time. Three buffers let the
   * frame be queued instead of waited for. */
  desc->BufferCount = 3;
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
                            int height) {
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
  hr = v->factory->lpVtbl->CreateSwapChainForHwnd(
      v->factory, (IUnknown *)v->device, v->desktop, &desc, NULL, NULL,
      &v->desktop_chain);
  if (FAILED(hr) || !v->desktop_chain) {
    presenter_failure(v, "the desktop swap chain", hr);
    release_presenter(v);
    return 0;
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
                v->saver_visual, (IUnknown *)v->saver_chain);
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

/* Copies one decoded picture into a swap chain and presents it. The copy is a
 * GPU blit between two textures of the same size and format, so the frame the
 * desktop shows and the frame the saver shows are the same pixels. */
static int present_into(Video *v, IDXGISwapChain1 *chain, ID3D11Resource *source,
                        guint subresource, int wait) {
  if (!chain) return 0;
  ID3D11Texture2D *back = NULL;
  HRESULT hr = chain->lpVtbl->GetBuffer(chain, 0, &kIidD3D11Texture2D,
                                        (void **)&back);
  if (FAILED(hr) || !back) return 0;
  v->context->lpVtbl->CopySubresourceRegion(v->context, (ID3D11Resource *)back,
                                            0, 0, 0, 0, source, subresource,
                                            NULL);
  back->lpVtbl->Release(back);
  hr = chain->lpVtbl->Present(chain, wait ? 1 : 0, 0);
  /* DXGI_STATUS_OCCLUDED is normal for a window that is not on screen. */
  return hr == S_OK || hr == DXGI_STATUS_OCCLUDED;
}

static void glass_textures_release(Video *v) {
  if (v->glass_view) v->glass_view->lpVtbl->Release(v->glass_view);
  if (v->glass_pyramid) v->glass_pyramid->lpVtbl->Release(v->glass_pyramid);
  if (v->glass_staging) v->glass_staging->lpVtbl->Release(v->glass_staging);
  v->glass_view = NULL;
  v->glass_pyramid = NULL;
  v->glass_staging = NULL;
  v->glass_levels = 0;
  v->glass_mip_width = v->glass_mip_height = 0;
  v->glass_width = v->glass_height = 0;
}

/* Builds the mip chain and the small staging texture the clock reads. The GPU
 * downsamples; only the chosen level crosses the bus. Returns 0 when the
 * device refuses the chain, in which case a plain full copy is used. */
static int glass_textures_prepare(Video *v) {
  if (v->glass_pyramid && v->glass_staging && v->glass_width == v->width &&
      v->glass_height == v->height)
    return 1;
  glass_textures_release(v);
  int levels = 1;
  while ((v->width >> levels) >= 640 && levels < 5) levels++;
  int mip_w = v->width >> (levels - 1);
  int mip_h = v->height >> (levels - 1);
  D3D11_TEXTURE2D_DESC desc;
  memset(&desc, 0, sizeof desc);
  desc.Width = (UINT)v->width;
  desc.Height = (UINT)v->height;
  desc.MipLevels = (UINT)levels;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  desc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
  if (FAILED(v->device->lpVtbl->CreateTexture2D(v->device, &desc, NULL,
                                                &v->glass_pyramid)) ||
      !v->glass_pyramid)
    goto fallback;
  if (FAILED(v->device->lpVtbl->CreateShaderResourceView(
          v->device, (ID3D11Resource *)v->glass_pyramid, NULL, &v->glass_view)) ||
      !v->glass_view)
    goto fallback;
  D3D11_TEXTURE2D_DESC staging;
  memset(&staging, 0, sizeof staging);
  staging.Width = (UINT)mip_w;
  staging.Height = (UINT)mip_h;
  staging.MipLevels = 1;
  staging.ArraySize = 1;
  staging.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  staging.SampleDesc.Count = 1;
  staging.Usage = D3D11_USAGE_STAGING;
  staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  if (FAILED(v->device->lpVtbl->CreateTexture2D(v->device, &staging, NULL,
                                                &v->glass_staging)) ||
      !v->glass_staging)
    goto fallback;
  v->glass_levels = levels;
  v->glass_mip_width = mip_w;
  v->glass_mip_height = mip_h;
  v->glass_width = v->width;
  v->glass_height = v->height;
  v->glass_path = 1;
  return 1;

fallback:
  glass_textures_release(v);
  memset(&desc, 0, sizeof desc);
  desc.Width = (UINT)v->width;
  desc.Height = (UINT)v->height;
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_STAGING;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  if (FAILED(v->device->lpVtbl->CreateTexture2D(v->device, &desc, NULL,
                                                &v->glass_staging)) ||
      !v->glass_staging) {
    v->glass_staging = NULL;
    return 0;
  }
  v->glass_levels = 1;
  v->glass_mip_width = v->width;
  v->glass_mip_height = v->height;
  v->glass_width = v->width;
  v->glass_height = v->height;
  v->glass_path = 2;
  return 1;
}

/* Copies a reduced copy of the presented frame into the clock overlay.
 *
 * The digit material samples the saver picture, so it has to come from the
 * decoder, not from a capture of the screen. The readback used to map the full
 * frame every 500 ms: at 4K that is a 33 MB copy out of the GPU plus a 33 MB
 * map, which stalls the streaming thread and shows as a hitch in the picture.
 * The frame is now reduced by the GPU's mip chain first, so only about half a
 * megabyte is mapped, eight times a second, and only while the clock is on
 * screen. */
/* Runs on the readback worker, never on the streaming thread. */
static void glass_readback_run(Video *v) {
  if (!v->saver || !v->device || !v->context) return;
  int step = 1;
  gst_d3d11_device_lock(v->gst_device);
  /* A resolution change releases the textures while this worker may be
   * between requests; the pointers are read under the device lock, which the
   * releasing path also holds, so a null here means the chain is being rebuilt
   * and this read is simply skipped. */
  if (!v->glass_pyramid || !v->glass_staging || !v->glass_view ||
      v->glass_levels <= 0) {
    gst_d3d11_device_unlock(v->gst_device);
    return;
  }
  int levels = v->glass_levels;
  int out_w = v->glass_mip_width;
  int out_h = v->glass_mip_height;
  if (levels > 1) {
    v->context->lpVtbl->GenerateMips(v->context, v->glass_view);
    D3D11_BOX box;
    memset(&box, 0, sizeof box);
    box.right = (UINT)out_w;
    box.bottom = (UINT)out_h;
    box.back = 1;
    v->context->lpVtbl->CopySubresourceRegion(
        v->context, (ID3D11Resource *)v->glass_staging, 0, 0, 0, 0,
        (ID3D11Resource *)v->glass_pyramid, (UINT)(levels - 1), &box);
  } else {
    while (v->width / (step * 2) >= 480) step++;
    out_w = (v->width + step - 1) / step;
    out_h = (v->height + step - 1) / step;
  }

  D3D11_MAPPED_SUBRESOURCE mapped;
  memset(&mapped, 0, sizeof mapped);
  HRESULT mapped_hr = E_FAIL;
  int tries = 0;
  int stalled = 0;
  for (;;) {
    mapped_hr = v->context->lpVtbl->Map(v->context,
                                        (ID3D11Resource *)v->glass_staging, 0,
                                        D3D11_MAP_READ,
                                        D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
    if (SUCCEEDED(mapped_hr)) break;
    if (mapped_hr != DXGI_ERROR_WAS_STILL_DRAWING || ++tries > 200) {
      stalled = 1;
      break;
    }
    /* The GPU is still writing the copy. The wait happens with the device
     * lock released: holding it across a Sleep would hand the streaming
     * thread's own picture to this reader's timing, which is a hitch in the
     * video for every map attempt. */
    gst_d3d11_device_unlock(v->gst_device);
    Sleep(1);
    gst_d3d11_device_lock(v->gst_device);
    /* A resize can release the staging texture while the lock is open. */
    if (!v->glass_staging || !v->glass_pyramid ||
        v->glass_width != v->width || v->glass_height != v->height) {
      gst_d3d11_device_unlock(v->gst_device);
      v->glass_map_stalls++;
      return;
    }
  }
  if (stalled) {
    if (mapped_hr == DXGI_ERROR_WAS_STILL_DRAWING) v->glass_map_stalls++;
    gst_d3d11_device_unlock(v->gst_device);
    return;
  }
  if (!mapped.pData) {
    v->context->lpVtbl->Unmap(v->context, (ID3D11Resource *)v->glass_staging, 0);
    gst_d3d11_device_unlock(v->gst_device);
    return;
  }
  int copied = 0;
  int needed = out_w * out_h * 4;
  if (v->glass_capacity < needed) {
    unsigned char *grown = realloc(v->glass_pixels, (size_t)needed);
    if (grown) {
      v->glass_pixels = grown;
      v->glass_capacity = needed;
    }
  }
  if (v->glass_pixels) {
    const unsigned char *base = (const unsigned char *)mapped.pData;
    if (step == 1) {
      for (int y = 0; y < out_h; y++)
        memcpy(v->glass_pixels + (size_t)y * out_w * 4,
               base + (size_t)y * mapped.RowPitch, (size_t)out_w * 4);
    } else {
      for (int y = 0; y < out_h; y++) {
        const unsigned char *row = base + (size_t)(y * step) * mapped.RowPitch;
        unsigned char *out = v->glass_pixels + (size_t)y * out_w * 4;
        for (int x = 0; x < out_w; x++) {
          const unsigned char *pixel = row + (size_t)(x * step) * 4;
          out[x * 4 + 0] = pixel[0];
          out[x * 4 + 1] = pixel[1];
          out[x * 4 + 2] = pixel[2];
          out[x * 4 + 3] = 255;
        }
      }
    }
    /* A staged texture is opaque; the mip copy keeps the source alpha, which
     * is not meaningful for decoded video. */
    for (int i = 0; i < out_w * out_h; i++) v->glass_pixels[i * 4 + 3] = 255;
    v->context->lpVtbl->Unmap(v->context,
                              (ID3D11Resource *)v->glass_staging, 0);
    copied = 1;
  } else {
    v->context->lpVtbl->Unmap(v->context,
                              (ID3D11Resource *)v->glass_staging, 0);
  }
  gst_d3d11_device_unlock(v->gst_device);
  /* Handing the copy to the layered window allocates and takes the overlay's
   * lock; doing that under the device lock would make the video thread wait
   * for the overlay's repaint. */
  if (copied)
    overlay_publish_saver_frame(v->saver, v->glass_pixels, out_w, out_h,
                                out_w * 4);
  v->glass_readbacks++;
}

static DWORD WINAPI glass_readback_worker(void *parameter) {
  Video *v = (Video *)parameter;
  for (;;) {
    WaitForSingleObject(v->glass_wake, 200);
    EnterCriticalSection(&v->glass_lock);
    int quit = v->glass_quit;
    int run = !quit && v->glass_pending;
    if (run) {
      v->glass_pending = 0;
      v->glass_busy = 1;
    }
    LeaveCriticalSection(&v->glass_lock);
    if (quit) break;
    if (!run) continue;
    glass_readback_run(v);
    EnterCriticalSection(&v->glass_lock);
    v->glass_busy = 0;
    LeaveCriticalSection(&v->glass_lock);
  }
  return 0;
}

static int glass_readback_start(Video *v) {
  if (v->glass_thread) return 1;
  InitializeCriticalSection(&v->glass_lock);
  v->glass_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
  if (!v->glass_wake) return 0;
  v->glass_thread = CreateThread(NULL, 0, glass_readback_worker, v, 0, NULL);
  return v->glass_thread != NULL;
}

/* Called when the pipeline goes away and before the textures are released. */
static void glass_readback_stop(Video *v) {
  if (v->glass_thread) {
    EnterCriticalSection(&v->glass_lock);
    v->glass_quit = 1;
    LeaveCriticalSection(&v->glass_lock);
    if (v->glass_wake) SetEvent(v->glass_wake);
    WaitForSingleObject(v->glass_thread, 5000);
    CloseHandle(v->glass_thread);
    v->glass_thread = NULL;
    DeleteCriticalSection(&v->glass_lock);
  }
  if (v->glass_wake) {
    CloseHandle(v->glass_wake);
    v->glass_wake = NULL;
  }
  v->glass_quit = 0;
  v->glass_pending = 0;
  v->glass_busy = 0;
}

/* Queues the readback of the presented frame.
 *
 * Runs on the streaming thread inside the appsink callback with the device
 * lock held, so it does exactly one thing: an ordered GPU copy into our own
 * texture. No mip build, no map, no wait. The worker does the rest. */
static void publish_glass_frame(Video *v, ID3D11Resource *texture,
                                guint subresource) {
  if (!v->saver || !texture || !v->device || !v->context) return;
  ULONGLONG now = GetTickCount64();
  /* The material sits on this copy, so it has to be recent: a 120 ms cadence
   * lagged the picture behind visibly whenever the background moved fast. The
   * read itself is now off the streaming thread, so the price is a mip build
   * and a small map at this rate, not a stalled pipeline. */
  int interval = v->glass_ms > 0 ? v->glass_ms : 40;
  if (v->glass_at && now - v->glass_at < (ULONGLONG)interval) return;
  if (!overlay_saver_frame_wanted(v->saver)) return;
  if (v->width < 2 || v->height < 2) return;
  if (!glass_textures_prepare(v) || !glass_readback_start(v)) return;
  v->glass_at = now;
  if (v->glass_levels > 1) {
    v->context->lpVtbl->CopySubresourceRegion(
        v->context, (ID3D11Resource *)v->glass_pyramid, 0, 0, 0, 0, texture,
        subresource, NULL);
  } else {
    v->context->lpVtbl->CopySubresourceRegion(
        v->context, (ID3D11Resource *)v->glass_staging, 0, 0, 0, 0, texture,
        subresource, NULL);
  }
  EnterCriticalSection(&v->glass_lock);
  /* A run that is already under way may be reading the pixels that were just
   * overwritten; queue one more pass so the material ends up on the newest
   * copy. `skipped` counts those coalesced requests. */
  if (v->glass_busy || v->glass_pending) v->glass_skipped++;
  v->glass_pending = 1;
  SetEvent(v->glass_wake);
  LeaveCriticalSection(&v->glass_lock);
}

/* ---- the clock, on the GPU ---------------------------------------------- */

/* The digits of the clock are shaded into the saver's own back buffer, right
 * after the picture is copied into it. The material samples that picture, so
 * the body and the rim follow the video in the same present: no copy leaves
 * the GPU, and the frame that is about to be shown is the frame behind the
 * glass. */
typedef struct {
  Video *video;
  ID3D11Texture2D *target;
  ID3D11Resource *source;
  guint subresource;
  ID3D11ShaderResourceView *source_view; /* borrowed from the current sample */
  int drawn;
} ClockDraw;

static int clock_visit(void *context, const GlassGpuLayer *layers, int count,
                       const float clip[4]) {
  ClockDraw *job = (ClockDraw *)context;
  Video *v = job->video;
  int drawn = glass_gpu_draw_frame(v->glass_gpu, job->target, job->source,
                                   job->subresource, job->source_view,
                                   v->width, v->height, clip[0], clip[1],
                                   clip[2], clip[3], layers, count,
                                   (double)GetTickCount64() / 1000.0);
  if (drawn > 0) {
    job->drawn = drawn;
    v->clock_draws++;
    v->clock_glyphs += (unsigned long long)drawn;
    v->clock_micros = glass_gpu_last_micros(v->glass_gpu);
    if (glass_gpu_last_direct(v->glass_gpu)) v->clock_direct_frames++;
  }
  return drawn;
}

/* Creates the material once and tells the overlay whether to keep painting the
 * digits itself. A failure is final for this pipeline: the CPU path stays, and
 * the reason is in the log line. */
static int glass_gpu_available(Video *v) {
  if (v->glass_gpu) return glass_gpu_ready(v->glass_gpu);
  if (v->glass_gpu_failed || !v->device || !v->context || !v->saver) return 0;
  v->glass_gpu = glass_gpu_create(v->device, v->context);
  if (!glass_gpu_ready(v->glass_gpu)) {
    snprintf(v->clock_error, sizeof v->clock_error, "%s",
             v->glass_gpu ? glass_gpu_error(v->glass_gpu) : "no material object");
    v->glass_gpu_failed = 1;
    overlay_clock_gpu_active(v->saver, 0);
    return 0;
  }
  overlay_clock_gpu_active(v->saver, 1);
  return 1;
}

/* Copies the picture into the saver surface, shades the clock over it on the
 * GPU and presents once. */
static int present_saver(Video *v, ID3D11Resource *source, guint subresource,
                         ID3D11ShaderResourceView *view) {
  if (!v->saver_chain) return 0;
  ID3D11Texture2D *back = NULL;
  HRESULT hr = v->saver_chain->lpVtbl->GetBuffer(
      v->saver_chain, 0, &kIidD3D11Texture2D, (void **)&back);
  if (FAILED(hr) || !back) return 0;
  v->context->lpVtbl->CopySubresourceRegion(v->context, (ID3D11Resource *)back,
                                            0, 0, 0, 0, source, subresource,
                                            NULL);
  if (glass_gpu_available(v)) {
    ClockDraw job = {v, back, source, subresource, view, 0};
    overlay_clock_gpu(v->saver, clock_visit, &job);
  }
  back->lpVtbl->Release(back);
  hr = v->saver_chain->lpVtbl->Present(v->saver_chain, 0, 0);
  return hr == S_OK || hr == DXGI_STATUS_OCCLUDED;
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
  if (!memory || !gst_is_d3d11_memory(memory)) {
    g_atomic_int_inc(&v->drop_memory);
    return;
  }
  GstD3D11Memory *d3d_memory = (GstD3D11Memory *)memory;
  if (!v->desktop_chain || width != v->width || height != v->height) {
    ensure_com();
    if (!create_presenter(v, d3d_memory->device, width, height)) {
      g_atomic_int_inc(&v->drop_presenter);
      return;
    }
  }
  ID3D11Resource *texture =
      gst_d3d11_memory_get_resource_handle(d3d_memory);
  guint subresource = gst_d3d11_memory_get_subresource_index(d3d_memory);
  if (!texture || !v->context) {
    g_atomic_int_inc(&v->drop_texture);
    return;
  }
  if (texture && v->context) {
    /* View creation takes the memory's own lock. Get it before taking the
     * shared D3D device lock, as the compositor does, to avoid lock inversion. */
    ID3D11ShaderResourceView *source_view = NULL;
    if (v->saver_chain && gst_d3d11_memory_get_shader_resource_view_size(d3d_memory) > 0)
      source_view = gst_d3d11_memory_get_shader_resource_view(d3d_memory, 0);
    LARGE_INTEGER frequency, before, locked, after;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&before);
    gst_d3d11_device_lock(v->gst_device);
    QueryPerformanceCounter(&locked);
    /* While the saver covers the screen the desktop surface is not visible, so
     * it is still fed (the reveal then shows the same picture) but without a
     * vblank wait: that wait blocks this decoder's own sink thread, and two
     * surfaces waiting on the same refresh is how a frame lands a whole refresh
     * late now and then. With the saver away the desktop is the visible one and
     * keeps its waiter. */
    int saver_up = v->saver_enabled && !v->saver_suspended && v->saver_chain;
    LARGE_INTEGER stage_a, stage_b, stage_c;
    QueryPerformanceCounter(&stage_a);
    present_into(v, v->desktop_chain, texture, subresource, saver_up ? 0 : 1);
    QueryPerformanceCounter(&stage_b);
    /* A composition swap chain is presented to DirectComposition, not to a
     * window, so it keeps the current frame while the saver window is hidden.
     * The waiter is not used there: the desktop present already paced the
     * frame against the refresh, and a second vblank wait would halve it. The
     * clock is shaded into that surface before it is presented, so the digits
     * and the picture they sit on leave together. */
    int saver_presented =
        present_saver(v, (ID3D11Resource *)texture, subresource, source_view);
    QueryPerformanceCounter(&stage_c);
    if (frequency.QuadPart > 0) {
      unsigned long long desktop_us =
          (unsigned long long)((stage_b.QuadPart - stage_a.QuadPart) * 1000000 /
                               frequency.QuadPart);
      unsigned long long saver_us =
          (unsigned long long)((stage_c.QuadPart - stage_b.QuadPart) * 1000000 /
                               frequency.QuadPart);
      v->win_frames++;
      v->win_desktop_us += desktop_us;
      v->win_saver_us += saver_us;
      if (desktop_us > v->win_desktop_max_us) v->win_desktop_max_us = desktop_us;
      if (saver_us > v->win_saver_max_us) v->win_saver_max_us = saver_us;
      if (v->win_frames >= 300) {
        v->last_win_frames = v->win_frames;
        v->last_win_desktop_us = v->win_desktop_us / v->win_frames;
        v->last_win_desktop_max_us = v->win_desktop_max_us;
        v->last_win_saver_us = v->win_saver_us / v->win_frames;
        v->last_win_saver_max_us = v->win_saver_max_us;
        v->last_win_gap_max_ms = v->gap_win_max_ms;
        v->last_win_gap_over = v->gap_win_over;
        v->gap_win_max_ms = 0.0;
        v->gap_win_over = 0;
        v->win_frames = 0;
        v->win_desktop_us = 0;
        v->win_desktop_max_us = 0;
        v->win_saver_us = 0;
        v->win_saver_max_us = 0;
      }
    }
    if (saver_presented) publish_glass_frame(v, texture, subresource);
    gst_d3d11_device_unlock(v->gst_device);
    QueryPerformanceCounter(&after);
    if (frequency.QuadPart > 0) {
      unsigned long long wait =
          (unsigned long long)((locked.QuadPart - before.QuadPart) * 1000000 /
                               frequency.QuadPart);
      unsigned long long drawn =
          (unsigned long long)((after.QuadPart - locked.QuadPart) * 1000000 /
                               frequency.QuadPart);
      if (wait > v->lock_wait_max_us) v->lock_wait_max_us = wait;
      if (drawn > v->present_max_us) v->present_max_us = drawn;
      if (v->last_present_us > 0) {
        double gap = (double)(after.QuadPart - v->last_present_us) * 1000.0 /
                     (double)frequency.QuadPart;
        double nominal = 1000.0 / 60.0;
        double fps = video_slot_fps(v, v->active);
        if (fps > 1.0) nominal = 1000.0 / fps;
        v->gap_sum_ms += gap;
        v->gap_count++;
        if (gap > v->gap_max_ms) v->gap_max_ms = gap;
        if (gap > v->gap_win_max_ms) v->gap_win_max_ms = gap;
        if (gap > nominal * 1.8 && gap > 12.0) {
          v->gap_over++;
          v->gap_win_over++;
        }
      }
      v->last_present_us = after.QuadPart;
    }
    g_atomic_int_inc(&v->presented);
    if (saver_presented) g_atomic_int_inc(&v->saver_frames);
  }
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
   * keeps the clip at its own speed. */
  g_object_set(v->sink, "sync", TRUE, "max-buffers", 2, "drop", FALSE,
               "emit-signals", TRUE, "enable-last-sample", FALSE, NULL);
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

static void release_slot(Slot *slot) {
  if (slot->probe_pad) {
    if (slot->probe_id) gst_pad_remove_probe(slot->probe_pad, slot->probe_id);
    gst_object_unref(slot->probe_pad);
  }
  /* Stop the slot before touching its links: a running queue whose src pad
   * is unlinked posts "not-linked" into the live pipeline and kills the
   * stream. Setting state first makes the teardown silent. */
  if (slot->source) gst_element_set_state(slot->source, GST_STATE_NULL);
  if (slot->queue) gst_element_set_state(slot->queue, GST_STATE_NULL);
  if (slot->queue && slot->mixpad) {
    GstPad *qsrc = gst_element_get_static_pad(slot->queue, "src");
    if (qsrc) {
      gst_pad_unlink(qsrc, slot->mixpad);
      gst_object_unref(qsrc);
    }
  }
  if (slot->source && slot->queue) {
    GstPad *qsink = gst_element_get_static_pad(slot->queue, "sink");
    if (qsink) {
      GstPad *peer = gst_pad_get_peer(qsink);
      if (peer) {
        gst_pad_unlink(peer, qsink);
        gst_object_unref(peer);
      }
      gst_object_unref(qsink);
    }
  }
  if (slot->mixpad) {
    GstElement *mix = gst_pad_get_parent_element(slot->mixpad);
    if (mix) {
      gst_element_release_request_pad(mix, slot->mixpad);
      gst_object_unref(mix);
    }
  }
  if (slot->mixpad) gst_object_unref(slot->mixpad);
  /* gst_bin_add sank the floating reference; gst_bin_remove drops it. An
   * extra unref here would be a double free. */
  if (slot->source) {
    GstObject *parent = GST_OBJECT_PARENT(slot->source);
    if (parent)
      gst_bin_remove(GST_BIN(parent), slot->source);
    else
      gst_object_unref(slot->source);
  }
  if (slot->queue) {
    GstObject *parent = GST_OBJECT_PARENT(slot->queue);
    if (parent)
      gst_bin_remove(GST_BIN(parent), slot->queue);
    else
      gst_object_unref(slot->queue);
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
}

int video_open(Video *v, int slot, const char *path, int align,
               char *error, int error_cap) {
  if (error && error_cap > 0) error[0] = '\0';
  if (!v || !v->pipeline || slot < 0 || slot >= VIDEO_SLOTS || !path)
    return 0;
  pace_drain(v);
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

  s->mixpad = gst_element_request_pad_simple(v->mix, slot == 0 ? "sink_0"
                                                                 : "sink_1");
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
    GstClock *clock = gst_pipeline_get_clock(GST_PIPELINE(v->pipeline));
    if (clock) {
      GstClockTime now = gst_clock_get_time(clock);
      GstClockTime base = gst_element_get_base_time(v->pipeline);
      if (now != GST_CLOCK_TIME_NONE && base != GST_CLOCK_TIME_NONE &&
          now > base)
        gst_pad_set_offset(qsrc, (gint64)(now - base));
      gst_object_unref(clock);
    }
  }

  gst_element_sync_state_with_parent(s->queue);
  gst_element_sync_state_with_parent(s->source);
  s->generation++;
  return 1;
}

void video_close(Video *v, int slot) {
  if (!v || slot < 0 || slot >= VIDEO_SLOTS) return;
  pace_drain(v);
  release_slot(&v->slots[slot]);
}

void video_free(Video *v) {
  if (!v) return;
  /* The pace worker must not touch the pipeline after this. */
  if (v->pace_thread) {
    EnterCriticalSection(&v->pace_lock);
    v->pace_quit = 1;
    WakeConditionVariable(&v->pace_wake);
    LeaveCriticalSection(&v->pace_lock);
    WaitForSingleObject(v->pace_thread, 5000);
    CloseHandle(v->pace_thread);
    v->pace_thread = NULL;
    DeleteCriticalSection(&v->pace_lock);
  }
  /* Stop the whole graph before unlinking individual branches. Otherwise an
   * active source can be waiting on a blocked compositor while teardown
   * waits for the source, deadlocking the host thread at shutdown. This also
   * ends the streaming thread before the swap chains go away. */
  if (v->pipeline) gst_element_set_state(v->pipeline, GST_STATE_NULL);
  /* The readback worker maps the staging texture; it has to be gone before the
   * textures are released. Slots first, because that is what stops the
   * streaming thread that queues the copies. */
  for (int i = 0; i < VIDEO_SLOTS; i++) release_slot(&v->slots[i]);
  glass_readback_stop(v);
  if (v->glass_gpu) {
    glass_gpu_destroy(v->glass_gpu);
    v->glass_gpu = NULL;
  }
  if (v->saver) overlay_clock_gpu_active(v->saver, 0);
  release_presenter(v);
  free(v->glass_pixels);
  v->glass_pixels = NULL;
  v->glass_capacity = 0;
  if (v->pipeline) {
    gst_object_unref(v->pipeline);
  }
  for (int i = 0; i < VIDEO_SLOTS; i++) g_mutex_clear(&v->slots[i].lock);
  free(v);
}

/* Detaches or restores the host's own composition visual on the saver window.
 *
 * A DirectComposition visual is composited above the window's own content, so
 * while a mirroring child draws into that window its picture can be covered by
 * the wallpaper frame the host attached there. The host has nothing to show
 * behind a media surface anyway, so the visual is detached while one is up. */
void video_saver_suspend(Video *v, int suspend) {
  if (!v || !v->composition || !v->saver_visual) return;
  suspend = suspend ? 1 : 0;
  if (v->saver_suspended == suspend) return;
  v->saver_suspended = suspend;
  HRESULT hr = v->saver_visual->lpVtbl->SetContent(
      v->saver_visual,
      suspend ? NULL : (IUnknown *)v->saver_chain);
  if (SUCCEEDED(hr)) v->composition->lpVtbl->Commit(v->composition);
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
  /* A step of zero is the documented way to finish a step sequence: "A 0
   * amount immediately completes and can be used to cancel the current step
   * and resume normal non-stepping behaviour". A final step of one frame
   * instead presents one more picture and can leave the sink waiting for a
   * step that never comes, which reads as a saver frozen on that frame with
   * the pipeline in PLAYING. */
  gst_element_send_event(
      v->pipeline,
      gst_event_new_step(GST_FORMAT_BUFFERS, 0, 1.0, TRUE, FALSE));
}

/* Runs on the pace worker only. */
static void pace_apply(Video *v, int state, int step) {
  if (!v || !v->pipeline) return;
  if (step > 0) {
    if (GST_STATE(v->pipeline) != GST_STATE_PAUSED) {
      end_stepping(v);
      if (gst_element_set_state(v->pipeline, GST_STATE_PAUSED) ==
          GST_STATE_CHANGE_FAILURE)
        return;
      /* The step event needs the sink in PAUSED; without waiting the event is
       * simply dropped, which used to leave the saver frozen mid-ramp. */
      gst_element_get_state(v->pipeline, NULL, NULL, 120 * GST_MSECOND);
    }
    if (gst_element_send_event(
            v->pipeline,
            gst_event_new_step(GST_FORMAT_BUFFERS, (guint)step, 1.0, TRUE,
                               FALSE)))
      v->stepping = 1;
    return;
  }
  if (state == 0) return;
  end_stepping(v);
  gst_element_set_state(v->pipeline, (GstState)state);
}

static DWORD WINAPI pace_worker(void *parameter) {
  Video *v = (Video *)parameter;
  EnterCriticalSection(&v->pace_lock);
  for (;;) {
    while (!v->pace_quit && v->pace_state == 0 && v->pace_step <= 0)
      SleepConditionVariableCS(&v->pace_wake, &v->pace_lock, INFINITE);
    if (v->pace_quit) break;
    int state = v->pace_state;
    int step = v->pace_step;
    v->pace_state = 0;
    v->pace_step = 0;
    v->pace_busy = 1;
    LeaveCriticalSection(&v->pace_lock);
    /* A newer explicit play/pause request must not be discarded when a step
     * was queued before the worker woke up. Applying the stale step instead
     * leaves the graph waiting for another step after the host has switched
     * to continuous playback. */
    pace_apply(v, state, state ? 0 : step);
    EnterCriticalSection(&v->pace_lock);
    v->pace_busy = 0;
    v->pace_done++;
    WakeAllConditionVariable(&v->pace_settle);
  }
  LeaveCriticalSection(&v->pace_lock);
  return 0;
}

static int pace_start(Video *v) {
  if (v->pace_thread) return 1;
  InitializeCriticalSection(&v->pace_lock);
  InitializeConditionVariable(&v->pace_wake);
  InitializeConditionVariable(&v->pace_settle);
  v->pace_thread = CreateThread(NULL, 0, pace_worker, v, 0, NULL);
  return v->pace_thread != NULL;
}

/* Waits until the worker is idle. Used before a direct state change (open,
 * seek, close), never on a path the window thread takes every tick. */
static void pace_drain(Video *v) {
  if (!v || !v->pace_thread) return;
  EnterCriticalSection(&v->pace_lock);
  while (v->pace_busy || v->pace_state != 0 || v->pace_step > 0)
    SleepConditionVariableCS(&v->pace_settle, &v->pace_lock, INFINITE);
  LeaveCriticalSection(&v->pace_lock);
}

static void pace_request(Video *v, int state, int step) {
  if (!v || !v->pipeline || !pace_start(v)) return;
  EnterCriticalSection(&v->pace_lock);
  if (step > 0)
    v->pace_step += step;
  else {
    v->pace_state = state;
    v->pace_step = 0;
  }
  WakeConditionVariable(&v->pace_wake);
  LeaveCriticalSection(&v->pace_lock);
}

int video_play(Video *v) {
  if (!v || !v->pipeline) return 0;
  pace_request(v, GST_STATE_PLAYING, 0);
  return 1;
}

int video_pause(Video *v) {
  if (!v || !v->pipeline) return 0;
  pace_request(v, GST_STATE_PAUSED, 0);
  return 1;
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
  pace_request(v, 0, frames);
  return 1;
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
  pace_drain(v);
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
           "%dx%d glass=%d/%llu/%llu/%llu drop=%d/%d/%d clock=%llu/%llu/%llu "
           "clock_direct=%llu clock_error=%s sync=%llu/%.2f/%.2f/%llu lock_wait_us=%llu "
           "present_us=%llu win=%llu/%.2f/%llu/%.2f/%llu present_error=%s "
           "gwin=%.2f/%llu",
           active, probe, query_ok ? 1 : 0,
           position > 0 ? (double)position / GST_MSECOND : -1.0,
           duration_ok ? 1 : 0,
           duration > 0 ? (double)duration / GST_MSECOND : -1.0,
           v->pipeline ? (int)GST_STATE(v->pipeline) : -1, fps, frames,
           g_atomic_int_get(&v->presented),
           g_atomic_int_get(&v->saver_frames), v->width, v->height,
           v->glass_path, v->glass_readbacks, v->glass_skipped,
           v->glass_map_stalls, g_atomic_int_get(&v->drop_memory),
           g_atomic_int_get(&v->drop_presenter),
           g_atomic_int_get(&v->drop_texture), v->clock_draws, v->clock_glyphs,
           v->clock_micros, v->clock_direct_frames,
           v->clock_error[0] ? v->clock_error : "none",
           v->gap_count, v->gap_count ? v->gap_sum_ms / (double)v->gap_count : 0.0,
           v->gap_max_ms, v->gap_over, v->lock_wait_max_us, v->present_max_us,
           v->last_win_frames,
           v->last_win_desktop_us / 1000.0,
           v->last_win_desktop_max_us,
           v->last_win_saver_us / 1000.0,
           v->last_win_saver_max_us,
           v->present_error[0] ? v->present_error : "none",
           v->last_win_gap_max_ms, v->last_win_gap_over);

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
