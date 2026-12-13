/* Private MRV1 video IPC consumer. No AirPlay, pairing or network implementation. */
#include <gst/gst.h>
#include <gst/app/gstappsrc.h>
#include <gst/video/videooverlay.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include "overlay.h"
#include "presentation-client.h"

static uint32_t le32(const unsigned char *p) {
    return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);
}
static uint64_t le64(const unsigned char *p) { return le32(p)|((uint64_t)le32(p+4)<<32); }
static GstElement *pipeline, *source, *sink;
static unsigned current_codec;
static unsigned buffer_ms=80;
static guint64 first_pts, base_pts, frames;
static gboolean anchored;
static gint64 started_us;
static gint64 report_us, push_max_us;
/* Staged diagnostics: a buffer on the sink pad, a picture the sink says it
 * presented, and a window that is actually on screen are three different
 * events. The log keeps them apart instead of inferring the last from the
 * first. */
static gint64 first_buffer_us, first_present_us;
static gint first_present;
static gint64 geometry_at_us;
static guint64 push_over_10;
static gint64 lead_min_us=G_MAXINT64, lead_max_us=G_MININT64;
static guint64 late_frames, late_over_20;
static gint64 previous_input_us, excess_max_us;
static guint64 previous_input_pts, excess_over_20, excess_over_50;
static HWND mirror_window, mirror_host;
static HANDLE mirror_thread, mirror_ready;
static gint mirror_shown;
/* True once the host acknowledged PRESENTATION_BEGIN. A lost message leaves the
* shared surface hidden and the mirror black with no error anywhere, so it is
* retried from the window timer instead of being assumed. */
static gint presentation_started;
/* Posted by the decoder when the sink received its first picture: the window
 * is kept hidden until then, so the shared surface shows the frame it already
 * held instead of a black rectangle. */
#define MIRROR_FIRST_FRAME (WM_APP + 0x3A0)
/* --- Stage log -------------------------------------------------------------
 * "A buffer reached the sink" and "the user sees a picture" are separate
 * events, and a stream that decodes to black is a third case entirely. Each
 * stage below prints its own line with a stable `stage=` token so a session can
 * be read without guessing which one failed. */
static unsigned config_count;
static guint64 config_declared_w, config_declared_h;
static gint64 first_content_us, black_since_us;
static gint content_black_reported, content_recovered;
static unsigned nal_first_frames, nal_idr_seen;
static gint64 first_idr_us, first_nonidr_us;
static unsigned decoded_caps_logged;
static gchar *decoded_caps_text;

/* Bit reader for the parameter sets: the SPS is the only place the sender
 * states a frame size, so comparing it with what the decoder produces is the
 * difference between "the stream is wrong" and "our output is wrong". */
typedef struct { const unsigned char *data; size_t size; size_t bit; } BitReader;
static int br_bit(BitReader *r, unsigned *value) {
    if (r->bit >= r->size * 8) return 0;
    *value = (r->data[r->bit >> 3] >> (7 - (r->bit & 7))) & 1u;
    r->bit++;
    return 1;
}
static int br_bits(BitReader *r, unsigned count, unsigned *value) {
    unsigned v = 0;
    for (unsigned i = 0; i < count; i++) {
        unsigned bit = 0;
        if (!br_bit(r, &bit)) return 0;
        v = (v << 1) | bit;
    }
    *value = v;
    return 1;
}
/* Unsigned Exp-Golomb. A run longer than 31 leading zeroes is not a size. */
static int br_ue(BitReader *r, unsigned *value) {
    unsigned zeroes = 0, bit = 0;
    while (br_bit(r, &bit) && !bit) {
        if (++zeroes > 31) return 0;
    }
    if (!bit) return 0;
    unsigned rest = 0;
    if (zeroes && !br_bits(r, zeroes, &rest)) return 0;
    *value = ((1u << zeroes) - 1u) + rest;
    return 1;
}
static int br_se(BitReader *r, int *value) {
    unsigned code = 0;
    if (!br_ue(r, &code)) return 0;
    *value = (code & 1u) ? (int)((code + 1u) / 2u) : -(int)(code / 2u);
    return 1;
}
static int br_scaling_list(BitReader *r, unsigned size) {
    int last = 8, next = 8;
    for (unsigned i = 0; i < size; i++) {
        unsigned delta = 0;
        if (!br_ue(r, &delta)) return 0;
        if (!delta) continue;
        int step = 0;
        if (!br_se(r, &step)) return 0;
        next = (last + step + 256) % 256;
        last = next ? next : last;
    }
    return 1;
}
/* Frame size declared by an H.264 SPS NAL (without its start code). */
static int sps_dimensions(const unsigned char *nal, size_t size, unsigned *width,
                          unsigned *height) {
    if (!nal || size < 4) return 0;
    /* Strip emulation-prevention bytes before reading bits. */
    unsigned char *rbsp = (unsigned char *)malloc(size);
    if (!rbsp) return 0;
    size_t out = 0;
    for (size_t i = 0; i < size; i++) {
        if (i >= 2 && nal[i] == 3 && nal[i - 1] == 0 && nal[i - 2] == 0) continue;
        rbsp[out++] = nal[i];
    }
    BitReader r = {rbsp + 1, out > 1 ? out - 1 : 0, 0};
    unsigned profile = 0, ignored = 0, chroma = 1, separate = 0;
    unsigned mbs_w = 0, mbs_h = 0, frame_mbs_only = 0, cropping = 0;
    int ok = br_bits(&r, 8, &profile) && br_bits(&r, 8, &ignored) &&
             br_bits(&r, 8, &ignored) && br_ue(&r, &ignored) /* sps id */;
    int high = profile == 100 || profile == 110 || profile == 122 ||
               profile == 244 || profile == 44 || profile == 83 ||
               profile == 86 || profile == 118 || profile == 128 ||
               profile == 138 || profile == 139 || profile == 134 ||
               profile == 135;
    if (ok && high) {
        ok = br_ue(&r, &chroma) && (chroma != 3 || br_bit(&r, &separate)) &&
             br_ue(&r, &ignored) && br_ue(&r, &ignored) && br_bit(&r, &ignored);
        unsigned scaling = 0;
        if (ok && br_bit(&r, &scaling) && scaling) {
            unsigned lists = chroma != 3 ? 8 : 12;
            for (unsigned i = 0; ok && i < lists; i++) {
                unsigned present = 0;
                ok = br_bit(&r, &present) && (!present || br_scaling_list(&r, i < 6 ? 16 : 64));
            }
        }
    }
    unsigned order = 0;
    ok = ok && br_ue(&r, &ignored) /* log2_max_frame_num_minus4 */ &&
         br_ue(&r, &order);
    if (ok && order == 0) ok = br_ue(&r, &ignored);
    else if (ok && order == 1) {
        unsigned count = 0;
        int offset = 0;
        ok = br_bit(&r, &ignored) && br_se(&r, &offset) && br_se(&r, &offset) &&
             br_ue(&r, &count);
        for (unsigned i = 0; ok && i < count && i < 256; i++)
            ok = br_se(&r, &offset);
    }
    ok = ok && br_ue(&r, &ignored) /* max_num_ref_frames */ &&
         br_bit(&r, &ignored) /* gaps_in_frame_num */ &&
         br_ue(&r, &mbs_w) && br_ue(&r, &mbs_h) && br_bit(&r, &frame_mbs_only);
    if (ok && !frame_mbs_only) ok = br_bit(&r, &ignored);
    ok = ok && br_bit(&r, &ignored) /* direct_8x8 */ && br_bit(&r, &cropping);
    unsigned crop[4] = {0, 0, 0, 0};
    if (ok && cropping)
        ok = br_ue(&r, &crop[0]) && br_ue(&r, &crop[1]) && br_ue(&r, &crop[2]) &&
             br_ue(&r, &crop[3]);
    free(rbsp);
    if (!ok) return 0;
    unsigned unit_x = 1, unit_y = 2 - frame_mbs_only;
    if (chroma != 0 && !separate) {
        unit_x = 2;
        unit_y = 2 * (2 - frame_mbs_only);
    }
    unsigned w = (mbs_w + 1) * 16;
    unsigned h = (2 - frame_mbs_only) * (mbs_h + 1) * 16;
    w -= unit_x * (crop[0] + crop[1]);
    h -= unit_y * (crop[2] + crop[3]);
    if (!w || !h) return 0;
    *width = w;
    *height = h;
    return 1;
}

/* Counts the NAL units of one Annex B access unit and remembers the sizes the
 * sender declares. A stream that starts with slices only never shows a picture
 * until an IDR arrives, which is exactly the kind of start that reads as a
 * black screen. */
static void scan_nals(const unsigned char *data, size_t size, int report) {
    unsigned slices = 0, idr = 0, sps = 0, pps = 0, sei = 0, aud = 0, other = 0;
    size_t i = 0;
    while (i + 3 < size) {
        size_t start = 0, header = 0;
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) { start = 3; header = 1; }
        else if (i + 4 < size && data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 &&
                 data[i + 3] == 1) { start = 4; header = 1; }
        if (!header) { i++; continue; }
        size_t nal = i + start;
        if (nal >= size) break;
        unsigned type = data[nal] & 0x1F;
        /* The unit runs to the next start code, or to the end of the buffer.
         * Stopping three bytes short would clip the last unit of a payload. */
        size_t end = nal + 1;
        while (end < size) {
            int next = data[end] == 0 && end + 2 < size && data[end + 1] == 0 &&
                       (data[end + 2] == 1 ||
                        (end + 3 < size && data[end + 2] == 0 && data[end + 3] == 1));
            if (next) break;
            end++;
        }
        if (type == 5) { idr++; slices++; }
        else if (type == 1) slices++;
        else if (type == 7) {
            sps++;
            unsigned w = 0, h = 0;
            if (sps_dimensions(data + nal, end - nal, &w, &h)) {
                if (w != config_declared_w || h != config_declared_h) {
                    fprintf(stderr, "stage=config declared=%ux%u (was %llux%llu)\n", w, h,
                            (unsigned long long)config_declared_w,
                            (unsigned long long)config_declared_h);
                    fflush(stderr);
                }
                config_declared_w = w;
                config_declared_h = h;
            }
        }
        else if (type == 8) pps++;
        else if (type == 6) sei++;
        else if (type == 9) aud++;
        else other++;
        i = end;
    }
    if (idr && !nal_idr_seen) {
        nal_idr_seen = 1;
        first_idr_us = g_get_monotonic_time();
        fprintf(stderr, "stage=nal first IDR after %llu frames\n",
                (unsigned long long)nal_first_frames);
    }
    if (!idr && slices && !nal_idr_seen && !first_nonidr_us) {
        first_nonidr_us = g_get_monotonic_time();
        fprintf(stderr, "stage=nal slices before any IDR (%u in this unit): "
                        "no picture is possible until one arrives\n", slices);
    }
    if (report)
        fprintf(stderr, "stage=nal slices=%u idr=%u sps=%u pps=%u sei=%u aud=%u other=%u\n",
                slices, idr, sps, pps, sei, aud, other);
    if (slices && nal_first_frames < 64) nal_first_frames++;
    if (!idr && !slices && !sps && !pps && !sei && !aud && !other) {
        static unsigned empty;
        if (empty++ < 3) fprintf(stderr, "stage=nal no NAL units in this payload\n");
    }
}

/* Aggregate brightness only: never store screen pixels or frame data. */
static GstPadProbeReturn brightness_probe(GstPad *pad, GstPadProbeInfo *info, gpointer data) {
    (void)data;
    static gint64 last = 0;
    gint64 now = g_get_monotonic_time();
    if (now - last < 300 * 1000) return GST_PAD_PROBE_OK;
    if (!decoded_caps_logged) {
        GstCaps *caps = gst_pad_get_current_caps(pad);
        if (caps) {
            decoded_caps_text = gst_caps_to_string(caps);
            gst_caps_unref(caps);
        }
        if (decoded_caps_text) {
            /* The caps text already carries width, height, format, framerate,
             * pixel-aspect-ratio and colorimetry. */
            fprintf(stderr, "stage=caps decoded %s (sender declared %llux%llu)\n",
                    decoded_caps_text,
                    (unsigned long long)config_declared_w,
                    (unsigned long long)config_declared_h);
            fflush(stderr);
            decoded_caps_logged = 1;
        }
    }
    GstBuffer *buffer = GST_PAD_PROBE_INFO_BUFFER(info);
    GstMapInfo map;
    if (!buffer || !gst_buffer_map(buffer, &map, GST_MAP_READ)) return GST_PAD_PROBE_OK;
    gsize step = map.size / 2000;
    if (step < 3) step = 3;
    guint64 total = 0, count = 0, bright = 0;
    for (gsize i = 0; i + 2 < map.size; i += step) {
        unsigned value = ((unsigned)map.data[i] + map.data[i+1] + map.data[i+2]) / 3;
        total += value; count++; if (value > 16) bright++;
    }
    gst_buffer_unmap(buffer, &map); last = now;
    unsigned mean = count ? (unsigned)(total/count) : 0;
    if (mean >= 8) {
        if (!first_content_us) {
            first_content_us = now;
            fprintf(stderr, "stage=content first non-black decoded frame after %lld ms "
                            "(mean=%u samples=%llu)\n",
                    (long long)((now - started_us) / 1000), mean,
                    (unsigned long long)count);
            fflush(stderr);
        } else if (content_black_reported && !content_recovered) {
            content_recovered = 1;
            fprintf(stderr, "stage=content picture returned after %lld ms of black frames\n",
                    (long long)((now - black_since_us) / 1000));
            fflush(stderr);
        }
    } else {
        if (!first_content_us && !black_since_us) black_since_us = now;
        if (!first_content_us && !content_black_reported && black_since_us &&
            now - black_since_us > 2000 * 1000) {
            content_black_reported = 1;
            fprintf(stderr, "stage=content stream is alive but every decoded frame is black "
                            "for %lld ms (mean=%u) — the failure is upstream of the sink\n",
                    (long long)((now - black_since_us) / 1000), mean);
            fflush(stderr);
        }
    }
    static gint64 last_report;
    if (!last_report || now - last_report >= 5 * G_USEC_PER_SEC) {
        last_report = now;
        fprintf(stderr, "decoded brightness_mean=%u bright_percent=%u samples=%llu\n",
                mean, count ? (unsigned)(100*bright/count) : 0,
                (unsigned long long)count);
        fflush(stderr);
    }
    return GST_PAD_PROBE_OK;
}
static gint first_frame_posted;
static GstPadProbeReturn first_frame_probe(GstPad *pad, GstPadProbeInfo *info, gpointer data) {
    (void)pad; (void)data;
    if (info->type & GST_PAD_PROBE_TYPE_BUFFER) {
        if (!first_buffer_us) {
            first_buffer_us = g_get_monotonic_time();
            fprintf(stderr, "sink received its first buffer\n");
        }
        if (!g_atomic_int_get(&first_frame_posted)) {
            g_atomic_int_set(&first_frame_posted, 1);
            if (mirror_window) PostMessageW(mirror_window, MIRROR_FIRST_FRAME, 0, 0);
        }
    }
    return GST_PAD_PROBE_OK;
}
/* The sink presents into this child. Several things can leave it black while
 * every earlier stage looks healthy: a window the sink never considered
 * visible, a size that no longer matches the parent, a parent that is hidden.
 * This line states each of them so a log can tell which one it was. */
static void log_surface(const char *stage) {
    if (!mirror_window || !IsWindow(mirror_window)) {
        fprintf(stderr, "surface %s window=gone\n", stage);
        return;
    }
    HWND parent = GetParent(mirror_window);
    RECT wr, cr, pr;
    GetWindowRect(mirror_window, &wr);
    GetClientRect(mirror_window, &cr);
    if (parent && IsWindow(parent)) GetClientRect(parent, &pr); else memset(&pr, 0, sizeof pr);
    fprintf(stderr,
            "surface %s child=%p parent=%p visible=%d parent_visible=%d parent_iconic=%d "
            "rect=%ld,%ld,%ld,%ld client=%ldx%ld parent_client=%ldx%ld style=0x%08lx exstyle=0x%08lx\n",
            stage, (void *)mirror_window, (void *)parent,
            IsWindowVisible(mirror_window) ? 1 : 0,
            parent && IsWindowVisible(parent) ? 1 : 0,
            parent && IsIconic(parent) ? 1 : 0,
            (long)wr.left, (long)wr.top, (long)wr.right, (long)wr.bottom,
            (long)cr.right, (long)cr.bottom, (long)pr.right, (long)pr.bottom,
            (unsigned long)GetWindowLongW(mirror_window, GWL_STYLE),
            (unsigned long)GetWindowLongW(mirror_window, GWL_EXSTYLE));
    fflush(stderr);
}

/* Keeps the child the size of the parent's client area. The parent belongs to
 * the saver host, so its resize never reaches this thread as a message. */
static void sync_surface_size(void) {
    if (!mirror_window || !IsWindow(mirror_window)) return;
    HWND parent = GetParent(mirror_window);
    if (!parent || !IsWindow(parent)) return;
    RECT pr;
    if (!GetClientRect(parent, &pr)) return;
    RECT cr;
    GetClientRect(mirror_window, &cr);
    if (pr.right == cr.right && pr.bottom == cr.bottom) return;
    SetWindowPos(mirror_window, NULL, 0, 0, pr.right, pr.bottom,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOMOVE);
    fprintf(stderr, "surface resized to %ldx%ld\n", (long)pr.right, (long)pr.bottom);
    if (sink && GST_IS_VIDEO_OVERLAY(sink))
        gst_video_overlay_expose(GST_VIDEO_OVERLAY(sink));
}

static LRESULT CALLBACK mirror_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    /* This child belongs to a different process than the saver host. Set its
     * own client cursor instead of inheriting the saver or a stale wait cursor. */
    if (message == WM_SETCURSOR && LOWORD(lparam) == HTCLIENT) {
        SetCursor(LoadCursorW(NULL, MAKEINTRESOURCEW(32512)));
        return TRUE;
    }
    if (message == WM_ERASEBKGND) {
        /* The sink owns every pixel; erasing here flashes black between
         * presents. */
        return 1;
    }
    if (message == WM_SIZE) {
        if (sink && GST_IS_VIDEO_OVERLAY(sink) && wparam != SIZE_MINIMIZED)
            gst_video_overlay_expose(GST_VIDEO_OVERLAY(sink));
        return 0;
    }
    if (message == WM_TIMER) {
        sync_surface_size();
        if (mirror_host && !g_atomic_int_get(&presentation_started)) {
            if (presentation_send(mirror_host, PRESENTATION_BEGIN, hwnd, 300)) {
                g_atomic_int_set(&presentation_started, 1);
                fprintf(stderr, "stage=surface host acknowledged presentation begin\n");
                fflush(stderr);
            }
        }
        if (g_get_monotonic_time() - geometry_at_us >= 5 * G_USEC_PER_SEC) {
            geometry_at_us = g_get_monotonic_time();
            log_surface("watch");
        }
        return 0;
    }
    if (message == MIRROR_FIRST_FRAME) {
        if (!g_atomic_int_get(&mirror_shown)) {
            g_atomic_int_set(&mirror_shown, 1);
            ShowWindow(hwnd, SW_SHOW);
            if (sink && GST_IS_VIDEO_OVERLAY(sink))
                gst_video_overlay_expose(GST_VIDEO_OVERLAY(sink));
        }
        return 0;
    }
    if (message == WM_SHOWWINDOW) {
        log_surface(wparam ? "shown" : "hidden");
        return 0;
    }
    if (message == WM_KEYDOWN && wparam == VK_ESCAPE) { DestroyWindow(hwnd); return 0; }
    if (message == WM_CLOSE) { DestroyWindow(hwnd); return 0; }
    if (message == WM_DESTROY) {
        if (mirror_host) presentation_send(mirror_host, PRESENTATION_END, hwnd, 1000);
        mirror_host = NULL;
        mirror_window = NULL;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}
static DWORD WINAPI run_mirror_window(LPVOID unused) {
    (void)unused;
    HINSTANCE instance = GetModuleHandleW(NULL);
    WNDCLASSW cls = {0};
    cls.lpfnWndProc = mirror_proc;
    cls.hInstance = instance;
    cls.lpszClassName = L"AirPlayMirrorLayer";
    cls.hCursor = LoadCursorW(NULL, MAKEINTRESOURCEW(32512));
    cls.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        SetEvent(mirror_ready); return 1;
    }
    HWND host = presentation_find_host();
    RECT rect;
    HWND child = NULL;
    if (host && GetClientRect(host, &rect) && rect.right > 0 && rect.bottom > 0) {
        child = CreateWindowExW(0, cls.lpszClassName, L"Mirror", WS_CHILD | WS_CLIPSIBLINGS,
            0, 0, rect.right, rect.bottom, host, NULL, instance, NULL);
        /* The shared surface goes up on the frame it already holds; this child
         * stays hidden until the decoder produces its first picture. */
        if (!child) { SetEvent(mirror_ready); return 1; }
        /* BEGIN is sent once the message loop is running, with a short timeout,
         * so a busy host cannot stall this thread. */
        mirror_host = host;
    } else {
        /* No wallpaper host: keep the previous standalone fullscreen window,
         * so a receiver without the shared surface still mirrors. */
        POINT cursor; GetCursorPos(&cursor);
        HMONITOR monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO info; memset(&info, 0, sizeof info); info.cbSize = sizeof info;
        if (!GetMonitorInfoW(monitor, &info)) { SetEvent(mirror_ready); return 1; }
        child = CreateWindowExW(WS_EX_TOOLWINDOW, cls.lpszClassName, L"Mirror",
            WS_POPUP, info.rcMonitor.left, info.rcMonitor.top,
            info.rcMonitor.right - info.rcMonitor.left,
            info.rcMonitor.bottom - info.rcMonitor.top,
            NULL, NULL, instance, NULL);
        if (!child) { SetEvent(mirror_ready); return 1; }
        SetWindowPos(child, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    }
    mirror_window = child;
    /* The sink attaches its swap chain while it is told about this window, and
     * a hidden window is a window it may refuse to present into. Showing it
     * before playback starts costs at most a black frame and removes that
     * whole class of failure. */
    SetTimer(child, 1, 1000, NULL);
    ShowWindow(child, SW_SHOW);
    g_atomic_int_set(&mirror_shown, 1);
    log_surface("created");
    /* The timer also retries a BEGIN the host did not answer in time: the
     * window thread must never wait on another process for seconds, and that is
     * the state the user reads as a frozen window. */
    if (host) {
        if (presentation_send(host, PRESENTATION_BEGIN, child, 400)) {
            g_atomic_int_set(&presentation_started, 1);
            fprintf(stderr, "stage=surface host acknowledged presentation begin\n");
        } else {
            fprintf(stderr, "stage=surface begin not acknowledged yet (retried)\n");
        }
        fflush(stderr);
    }
    SetEvent(mirror_ready);
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg); DispatchMessageW(&msg);
    }
    return 0;
}
/* d3d11videosink announces the frame it actually handed to the window. That
 * is the stage the earlier probes could not see: a buffer at the sink pad only
 * says a decoder produced a picture. */
static void on_present(GstElement *element, GstBuffer *buffer, gpointer data) {
    (void)element; (void)buffer; (void)data;
    if (g_atomic_int_get(&first_present)) return;
    g_atomic_int_set(&first_present, 1);
    first_present_us = g_get_monotonic_time();
    fprintf(stderr, "sink presented its first frame%s%lld ms%s\n",
            first_buffer_us ? " " : "",
            first_buffer_us ? (long long)((first_present_us - first_buffer_us) / 1000) : 0,
            first_buffer_us ? " after its first buffer" : "");
    if (mirror_window) PostMessageW(mirror_window, MIRROR_FIRST_FRAME, 0, 0);
}

static void element_added(GstBin *bin, GstBin *sub, GstElement *element, gpointer data) {
    (void)bin;(void)sub;(void)data;
    GstElementFactory *factory=gst_element_get_factory(element);
    if(factory) fprintf(stderr,"pipeline element=%s\n",gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory)));
}

static void close_pipeline(void) {
    if (pipeline) gst_element_set_state(pipeline,GST_STATE_NULL);
    if (mirror_window) PostMessageW(mirror_window, WM_CLOSE, 0, 0);
    if (mirror_thread) { WaitForSingleObject(mirror_thread, INFINITE); CloseHandle(mirror_thread); mirror_thread=NULL; }
    if (mirror_ready) { CloseHandle(mirror_ready); mirror_ready=NULL; }
    if (!pipeline) return;
    if (source) gst_object_unref(source);
    if (sink) gst_object_unref(sink);
    gst_object_unref(pipeline);
    pipeline=source=sink=NULL; anchored=FALSE;previous_input_us=0;
}
static int open_pipeline(unsigned codec) {
    const char *parser=codec==1?"h264parse":"h265parse";
    const char *media=codec==1?"video/x-h264":"video/x-h265";
    /* Both codecs get the same explicit chain, so the caps and brightness
     * probes exist whichever one the sender picked. `decodebin` hid the whole
     * HEVC path behind an autoplugger with nothing to measure. */
    const char *decoder=codec==1
        ?"avdec_h264 ! videoconvert ! video/x-raw,format=RGB ! identity name=pixelprobe ! d3d11upload ! d3d11convert"
        :"avdec_h265 ! videoconvert ! video/x-raw,format=RGB ! identity name=pixelprobe ! d3d11upload ! d3d11convert";
    /* emit-present defaults to false in d3d11videosink, so an earlier build
     * could never tell a presented frame from a buffered one. */
    gchar *description=g_strdup_printf(
        "appsrc name=frames is-live=true format=time do-timestamp=false block=true max-bytes=16777216 ! "
        "queue max-size-buffers=8 max-size-bytes=0 max-size-time=0 ! %s ! %s ! "
        "d3d11videosink name=screen sync=true async=false qos=false max-lateness=-1 "
        "fullscreen=false force-aspect-ratio=true emit-present=true",parser,decoder);
    GError *error=NULL;
    pipeline=gst_parse_launch(description,&error);g_free(description);
    if (error) { fprintf(stderr,"pipeline: %s\n",error->message);g_error_free(error);close_pipeline();return 0; }
    source=gst_bin_get_by_name(GST_BIN(pipeline),"frames");
    sink=gst_bin_get_by_name(GST_BIN(pipeline),"screen");
    GstElement *probe=gst_bin_get_by_name(GST_BIN(pipeline),"pixelprobe");
    if (probe) {
        GstPad *pad=gst_element_get_static_pad(probe,"src");
        if (pad) { gst_pad_add_probe(pad,GST_PAD_PROBE_TYPE_BUFFER,brightness_probe,NULL,NULL); gst_object_unref(pad); }
        gst_object_unref(probe);
    }
    if (!source || !sink) { close_pipeline();return 0; }
    fprintf(stderr, "pipeline elements: appsrc -> %s -> %s -> d3d11videosink\n", parser,
            codec==1?"avdec_h264":"avdec_h265");
    if (g_signal_lookup("present", G_OBJECT_TYPE(sink)))
        g_signal_connect(sink, "present", G_CALLBACK(on_present), NULL);
    else
        fprintf(stderr, "sink has no present signal; only buffers can be reported\n");
    g_signal_connect(pipeline,"deep-element-added",G_CALLBACK(element_added),NULL);
    GstCaps *caps=gst_caps_new_simple(media,"stream-format",G_TYPE_STRING,"byte-stream","alignment",G_TYPE_STRING,"au",NULL);
    gst_app_src_set_caps(GST_APP_SRC(source),caps);gst_caps_unref(caps);
    mirror_ready=CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!mirror_ready) { close_pipeline(); return 0; }
    mirror_thread=CreateThread(NULL, 0, run_mirror_window, NULL, 0, NULL);
    if (!mirror_thread) { close_pipeline(); return 0; }
    WaitForSingleObject(mirror_ready, INFINITE);
    if (!mirror_window) { fprintf(stderr, "shared presentation surface is busy or unavailable\n"); close_pipeline(); return 0; }
    /* The sink is told about the window, and the window is already visible. */
    gst_video_overlay_set_window_handle(GST_VIDEO_OVERLAY(sink), (guintptr)mirror_window);
    log_surface("handle-set");
    g_atomic_int_set(&first_frame_posted, 0);
    g_atomic_int_set(&first_present, 0);
    first_buffer_us = first_present_us = 0;
    GstPad *sinkpad=gst_element_get_static_pad(sink,"sink");
    if (sinkpad) { gst_pad_add_probe(sinkpad,GST_PAD_PROBE_TYPE_BUFFER,first_frame_probe,NULL,NULL); gst_object_unref(sinkpad); }
    GstStateChangeReturn changed=gst_element_set_state(pipeline,GST_STATE_PLAYING);
    fprintf(stderr, "pipeline state=playing result=%d\n", (int)changed);
    if (changed==GST_STATE_CHANGE_FAILURE) { close_pipeline();return 0; }
    /* A sink that was given a hidden window can keep its swap chain
     * unconfigured; ask it to redraw now that the window is on screen. */
    if (mirror_window && GST_IS_VIDEO_OVERLAY(sink))
        gst_video_overlay_expose(GST_VIDEO_OVERLAY(sink));
    current_codec=codec;
    return 1;
}
static void report(void) {
    GstStructure *stats=NULL;guint64 rendered=0,dropped=0;
    guint64 queued_bytes=0;
    if(source) g_object_get(source,"current-level-bytes",&queued_bytes,NULL);
    g_object_get(sink,"stats",&stats,NULL);
    if (stats) {
        gst_structure_get_uint64(stats,"rendered",&rendered);
        gst_structure_get_uint64(stats,"dropped",&dropped);
        gst_structure_free(stats);
    }
    fprintf(stderr,"viewer frames=%llu rendered=%llu dropped=%llu elapsed_ms=%lld push_max_ms=%lld push_over_10=%llu queued_bytes=%llu lead_min_ms=%lld lead_max_ms=%lld late=%llu late_over_20=%llu delivery_excess_max_ms=%lld delivery_excess_20=%llu delivery_excess_50=%llu present=%d\n",
        (unsigned long long)frames,(unsigned long long)rendered,(unsigned long long)dropped,
        (long long)((g_get_monotonic_time()-started_us)/1000),
        (long long)(push_max_us/1000),(unsigned long long)push_over_10,(unsigned long long)queued_bytes,
        (long long)(lead_min_us==G_MAXINT64?0:lead_min_us/1000),
        (long long)(lead_max_us==G_MININT64?0:lead_max_us/1000),
        (unsigned long long)late_frames,(unsigned long long)late_over_20,
        (long long)(excess_max_us/1000),(unsigned long long)excess_over_20,(unsigned long long)excess_over_50,
        g_atomic_int_get(&first_present));
    /* One line that says how far the picture can be proven to have got: the
     * sink counted renders, the window and its parent are visible, and the
     * decoded frames were not black. None of that is a screenshot, which is why
     * the wording stops where the evidence stops. */
    {
        static int visible_reported;
        int window_visible = mirror_window && IsWindow(mirror_window) &&
                             IsWindowVisible(mirror_window);
        HWND parent = mirror_window ? GetParent(mirror_window) : NULL;
        int parent_visible = parent && IsWindow(parent) && IsWindowVisible(parent);
        if (!visible_reported && rendered > 0 && window_visible && parent_visible &&
            first_content_us) {
            visible_reported = 1;
            fprintf(stderr, "stage=visible sink rendered %llu frames into a visible "
                            "window inside a visible surface; decoded picture was "
                            "not black (not a screen capture)\n",
                    (unsigned long long)rendered);
            fflush(stderr);
        }
    }
    push_max_us=0;push_over_10=0;report_us=g_get_monotonic_time();
    lead_min_us=G_MAXINT64;lead_max_us=G_MININT64;late_frames=0;late_over_20=0;
    excess_max_us=0;excess_over_20=0;excess_over_50=0;
    fflush(stderr);
}
static int parse_options(int *argc,char **argv) {
    for (int i=1;i<*argc;) {
        if (strcmp(argv[i],"--buffer-ms")!=0) { i++;continue; }
        if (i+1>=*argc) { fprintf(stderr,"--buffer-ms needs a value (0..2000)\n");return 0; }
        char *end=NULL;errno=0;
        unsigned long value=strtoul(argv[i+1],&end,10);
        if(errno || end==argv[i+1] || *end || value>2000 || argv[i+1][0]=='-') {
            fprintf(stderr,"--buffer-ms must be an integer from 0 to 2000\n");return 0;
        }
        buffer_ms=(unsigned)value;
        memmove(&argv[i],&argv[i+2],(size_t)(*argc-i-1)*sizeof(*argv));
        *argc-=2;
    }
    return 1;
}
int main(int argc,char **argv) {
    /* The parent intentionally starts without a console. Keep decoder and
     * presentation diagnostics in the application's existing log directory. */
    const char *local = getenv("LOCALAPPDATA");
    if (local) {
        char path[MAX_PATH];
        if (snprintf(path, sizeof(path), "%s\\AppleEcosystem\\logs\\mirror-viewer.log", local) < (int)sizeof(path)) {
            FILE *log = freopen(path, "a", stderr);
            if (log) { setvbuf(stderr, NULL, _IOLBF, 0); fprintf(stderr, "\n--- viewer pid=%lu ---\n", (unsigned long)GetCurrentProcessId()); }
        }
    }
    if(!parse_options(&argc,argv))return 2;
    _setmode(_fileno(stdin),_O_BINARY);gst_init(&argc,&argv);started_us=g_get_monotonic_time();report_us=started_us;
    unsigned char header[20];int result=0;
    while (fread(header,1,sizeof header,stdin)==sizeof header) {
        unsigned kind=header[4],codec=header[5];uint32_t size=le32(header+8);uint64_t pts=le64(header+12);
        if (memcmp(header,"MRV1",4)||header[6]||header[7]||size>32u*1024u*1024u || (kind!=1&&kind!=2)) { result=2;break; }
        if (kind==1 && codec!=1 && codec!=2) { result=2;break; }
        GstBuffer *buffer=gst_buffer_new_allocate(NULL,size,NULL);GstMapInfo map;
        if (!buffer || !gst_buffer_map(buffer,&map,GST_MAP_WRITE)) { if(buffer)gst_buffer_unref(buffer);result=2;break; }
        size_t got=fread(map.data,1,size,stdin);
        /* The NAL scan needs the payload, so it runs before the buffer is
         * handed over. Config packets always, frames only at the start: that is
         * where a missing IDR or a malformed unit shows up, and it keeps a
         * 1080p session free of per-frame scanning. */
        if (got==size && (kind==1 || nal_first_frames < 64))
            scan_nals(map.data, got, kind==1);
        /* The parameter sets are protocol data, not a secret: keeping the first
         * bytes of every config packet lets a session be read back offline,
         * which is how "the sender really declared 500x1080" can be checked
         * instead of guessed from the decoder's caps. */
        static char config_hex[3 * 40 + 4];
        config_hex[0] = 0;
        if (got == size && kind == 1) {
            size_t shown = got < 40 ? got : 40;
            for (size_t i = 0; i < shown; i++)
                snprintf(config_hex + i * 3, 4, "%02X ", ((const unsigned char *)map.data)[i]);
            if (got > shown) snprintf(config_hex + shown * 3, 4, "..");
        }
        gst_buffer_unmap(buffer,&map);
        if (got!=size) { gst_buffer_unref(buffer);result=2;break; }
        if (kind==1) {
            config_count++;
            gint64 now_us=g_get_monotonic_time();
            unsigned repeat = pipeline && codec==current_codec;
            fprintf(stderr,"stage=config #%u codec=%u size=%u config=%s%s\n",
                    config_count,codec,size,config_hex,
                    repeat?" (same codec, applied to the running decoder)":" (opens the decoder)");
            fflush(stderr);
            if (!pipeline || codec!=current_codec) { close_pipeline();if(!open_pipeline(codec)){gst_buffer_unref(buffer);result=3;break;} }
            else {
                /* A second SPS/PPS of the same codec is a reconfiguration — a
                 * resolution or scale change, or another display mode. The
                 * parser and decoder take the parameter sets in band, but the
                 * state that assumed a fixed frame size has to start over, or
                 * the first frames after the change are timed and judged as if
                 * nothing happened. */
                anchored=FALSE;
                decoded_caps_logged=0;
                if (decoded_caps_text) { g_free(decoded_caps_text); decoded_caps_text=NULL; }
                first_content_us=0; black_since_us=0;
                content_black_reported=0; content_recovered=0;
                first_buffer_us=0;
                fprintf(stderr,"stage=config reconfigured, pts anchor and size check reset\n");
            }
            (void)now_us;
            GST_BUFFER_FLAG_SET(buffer,GST_BUFFER_FLAG_HEADER);
            GST_BUFFER_PTS(buffer)=GST_CLOCK_TIME_NONE;
        } else {
            if (!pipeline) { gst_buffer_unref(buffer);result=2;break; }
            gint64 input_us=g_get_monotonic_time();
            if(previous_input_us && pts>=previous_input_pts) {
                guint64 pts_delta_us=(pts-previous_input_pts)/1000;
                if(pts_delta_us<G_MAXINT64) {
                    gint64 excess=(input_us-previous_input_us)-(gint64)pts_delta_us;
                    if(excess>excess_max_us)excess_max_us=excess;
                    if(excess>20000)excess_over_20++;
                    if(excess>50000)excess_over_50++;
                }
            }
            previous_input_us=input_us;previous_input_pts=pts;
            if (!anchored) {
                GstClock *clock=gst_element_get_clock(pipeline);
                if (!clock) { gst_buffer_unref(buffer);result=3;break; }
                GstClockTime now=gst_clock_get_time(clock),base=gst_element_get_base_time(pipeline);
                gst_object_unref(clock);first_pts=pts;base_pts=(now>=base?now-base:0)+(GstClockTime)buffer_ms*GST_MSECOND;anchored=TRUE;
            }
            /* Preserve sender spacing; do not timestamp OS pipe chunks.
             *
             * The sender can restart its bitstream (the macOS sender has a
             * dedicated restart command), and the first presentation time after
             * that is unrelated to the one before it. Ending the session on a
             * backwards step made a legitimate restart look like a corrupt
             * stream; the time is rebased instead. A small backwards step is
             * kept as it is: a picture timed slightly in the past is rendered
             * at once, which is what a live stream wants. */
            gint64 delta_us=(gint64)(pts/1000)-(gint64)(first_pts/1000);
            /* A sender restart shows up as a backwards step of the whole time
             * base, not as a frame or two of jitter (30 ms at 30 fps). The
             * threshold sits well above jitter and well below a restart, so
             * neither case is mistaken for the other. */
            if (delta_us < -300000 || delta_us > 20000000) {
                GstClock *clock=gst_element_get_clock(pipeline);
                if (!clock) { gst_buffer_unref(buffer);result=3;break; }
                GstClockTime now=gst_clock_get_time(clock),base=gst_element_get_base_time(pipeline);
                gst_object_unref(clock);
                fprintf(stderr,"stage=pts sender time jumped %lld ms, rebasing\n",
                        (long long)(delta_us/1000));
                fflush(stderr);
                first_pts=pts;
                base_pts=(now>=base?now-base:0)+(GstClockTime)buffer_ms*GST_MSECOND;
                delta_us=0;
            } else if (delta_us < 0) {
                static int reported;
                if (!reported++) {
                    fprintf(stderr,"stage=pts non-monotonic by %lld ms (kept; "
                                   "not treated as a restart)\n",
                            (long long)(-delta_us/1000));
                    fflush(stderr);
                }
            }
            GST_BUFFER_PTS(buffer)=base_pts+(GstClockTime)delta_us*1000;frames++;
            GstClock *clock=gst_element_get_clock(pipeline);
            if(clock) {
                GstClockTime now=gst_clock_get_time(clock),base=gst_element_get_base_time(pipeline);
                if(now>=base) {
                    gint64 lead_us=((gint64)GST_BUFFER_PTS(buffer)-(gint64)(now-base))/1000;
                    if(lead_us<lead_min_us)lead_min_us=lead_us;
                    if(lead_us>lead_max_us)lead_max_us=lead_us;
                    if(lead_us<0)late_frames++;
                    if(lead_us< -20000)late_over_20++;
                }
                gst_object_unref(clock);
            }
        }
        gint64 push_start=g_get_monotonic_time();
        GstFlowReturn pushed=gst_app_src_push_buffer(GST_APP_SRC(source),buffer);
        gint64 push_us=g_get_monotonic_time()-push_start;
        if(push_us>push_max_us)push_max_us=push_us;
        if(push_us>10000)push_over_10++;
        if (pushed!=GST_FLOW_OK) {result=3;break;}
        GstBus *bus=gst_element_get_bus(pipeline);GstMessage *error=gst_bus_pop_filtered(bus,GST_MESSAGE_ERROR);
        gst_object_unref(bus);
        if(error){GError *err=NULL;gchar *debug=NULL;gst_message_parse_error(error,&err,&debug);fprintf(stderr,"viewer: %s\n",err->message);g_error_free(err);g_free(debug);gst_message_unref(error);result=3;break;}
        if (kind==2 && g_get_monotonic_time()-report_us>=5*G_USEC_PER_SEC) report();
    }
    if(pipeline) report();
    close_pipeline();
    return result;
}

