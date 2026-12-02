/* Two-slot video surface: d3d11compositor blends both decoders on the GPU
 * into one d3d11videosink swap chain, so a dissolve is a per-frame mix and
 * never a second window with its own alpha. */
#define _CRT_SECURE_NO_WARNINGS
#include "video.h"

#include <gst/gst.h>
#include <gst/video/videooverlay.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
  GstElement *sink;
  Slot slots[VIDEO_SLOTS];
  int active;
  int loop;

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

Video *video_new(HWND window, char *error, int error_cap) {
  if (error && error_cap > 0) error[0] = '\0';
  Video *v = calloc(1, sizeof *v);
  if (!v) return NULL;
  for (int i = 0; i < VIDEO_SLOTS; i++) {
    g_mutex_init(&v->slots[i].lock);
    v->slots[i].slot = i;
    v->slots[i].owner = v;
  }

  v->mix = gst_element_factory_make("d3d11compositor", "mix");
  v->sink = gst_element_factory_make("d3d11videosink", "sink");
  if (!v->mix || !v->sink) {
    /* Software mix + D3D sink keeps the engine working without the d3d11
     * compositor plugin; the dissolve is identical, only the blending is on
     * the CPU. */
    if (v->mix) gst_object_unref(v->mix);
    if (v->sink) gst_object_unref(v->sink);
    v->mix = gst_element_factory_make("compositor", "mix");
    v->sink = gst_element_factory_make("d3dvideosink", "sink");
  }
  if (!v->mix || !v->sink) {
    if (v->mix) gst_object_unref(v->mix);
    if (v->sink) gst_object_unref(v->sink);
    for (int i = 0; i < VIDEO_SLOTS; i++) g_mutex_clear(&v->slots[i].lock);
    free(v);
    if (error) snprintf(error, error_cap, "no video sink available");
    return NULL;
  }
  /* Frames are scheduled by their PTS against the pipeline clock, never by
   * how often the monitor presents: the clip speed must not follow the
   * refresh rate. */
  g_object_set(v->sink, "force-aspect-ratio", TRUE, "sync", TRUE, NULL);

  v->pipeline = gst_pipeline_new("pipeline");
  if (!v->pipeline) {
    gst_object_unref(v->mix);
    gst_object_unref(v->sink);
    for (int i = 0; i < VIDEO_SLOTS; i++) g_mutex_clear(&v->slots[i].lock);
    free(v);
    if (error) snprintf(error, error_cap, "no pipeline");
    return NULL;
  }
  gst_pipeline_use_clock(GST_PIPELINE(v->pipeline), gst_system_clock_obtain());
  gst_bin_add_many(GST_BIN(v->pipeline), v->mix, v->sink, NULL);
  if (!gst_element_link(v->mix, v->sink)) {
    if (error) snprintf(error, error_cap, "cannot link the compositor");
    gst_object_unref(v->pipeline);
    for (int i = 0; i < VIDEO_SLOTS; i++) g_mutex_clear(&v->slots[i].lock);
    free(v);
    return NULL;
  }
  gst_video_overlay_set_window_handle(GST_VIDEO_OVERLAY(v->sink),
                                     (guintptr)window);
  return v;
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
    /* A long-path prefix (\?\) is not valid inside a file:// URI. */
    const char *clean = path;
    if (!strncmp(clean, "\\?\\", 4)) clean += 4;
    if (!GetFullPathNameA(clean, sizeof absolute, absolute, NULL))
      snprintf(absolute, sizeof absolute, "%s", clean);
    snprintf(uri, sizeof uri, "file:///%s", absolute);
    for (char *c = uri + 8; *c; c++)
      if (*c == '\\') *c = '/';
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
  g_object_set(s->mixpad, "alpha", 0.0, NULL);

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
  release_slot(&v->slots[slot]);
}

void video_free(Video *v) {
  if (!v) return;
  for (int i = 0; i < VIDEO_SLOTS; i++) release_slot(&v->slots[i]);
  if (v->pipeline) {
    gst_element_set_state(v->pipeline, GST_STATE_NULL);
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

int video_play(Video *v) {
  if (!v || !v->pipeline) return 0;
  return gst_element_set_state(v->pipeline, GST_STATE_PLAYING) !=
         GST_STATE_CHANGE_FAILURE;
}

int video_pause(Video *v) {
  if (!v || !v->pipeline) return 0;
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
  return gst_element_send_event(
             v->pipeline,
             gst_event_new_step(GST_FORMAT_BUFFERS, (guint)frames, 1.0, TRUE,
                                FALSE))
             ? 1
             : 0;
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
           "%.1f state=%d pad=%p fps=%.2f frames=%llu",
           active, probe, query_ok ? 1 : 0,
           position > 0 ? (double)position / GST_MSECOND : -1.0,
           duration_ok ? 1 : 0,
           duration > 0 ? (double)duration / GST_MSECOND : -1.0,
           v->pipeline ? (int)GST_STATE(v->pipeline) : -1,
           (void *)v->slots[active].probe_pad, fps, frames);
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
  if (!v || !v->sink) return;
  if (GST_IS_VIDEO_OVERLAY(v->sink))
    gst_video_overlay_expose(GST_VIDEO_OVERLAY(v->sink));
}
