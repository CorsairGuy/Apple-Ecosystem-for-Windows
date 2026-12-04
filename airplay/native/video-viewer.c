/* Private MRV1 video IPC consumer. No AirPlay, pairing or network implementation. */
#include <gst/gst.h>
#include <gst/app/gstappsrc.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include "overlay.h"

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
static guint64 push_over_10;
static gint64 lead_min_us=G_MAXINT64, lead_max_us=G_MININT64;
static guint64 late_frames, late_over_20;
static gint64 previous_input_us, excess_max_us;
static guint64 previous_input_pts, excess_over_20, excess_over_50;
static DWORD current_pid;
static HWND mirror_window, overlay_window;
/* Aggregate brightness only: never store screen pixels or frame data. */
static GstPadProbeReturn brightness_probe(GstPad *pad, GstPadProbeInfo *info, gpointer data) {
    (void)pad; (void)data;
    static gint64 last = 0;
    gint64 now = g_get_monotonic_time();
    if (now - last < 5 * G_USEC_PER_SEC) return GST_PAD_PROBE_OK;
    GstBuffer *buffer = GST_PAD_PROBE_INFO_BUFFER(info);
    GstMapInfo map;
    if (!buffer || !gst_buffer_map(buffer, &map, GST_MAP_READ)) return GST_PAD_PROBE_OK;
    guint64 total = 0, count = 0, bright = 0;
    for (gsize i = 0; i + 2 < map.size; i += 3072) {
        unsigned value = ((unsigned)map.data[i] + map.data[i+1] + map.data[i+2]) / 3;
        total += value; count++; if (value > 16) bright++;
    }
    fprintf(stderr, "decoded brightness_mean=%u bright_percent=%u samples=%llu\n",
            count ? (unsigned)(total/count) : 0, count ? (unsigned)(100*bright/count) : 0,
            (unsigned long long)count);
    gst_buffer_unmap(buffer, &map); last = now;
    return GST_PAD_PROBE_OK;
}
static BOOL CALLBACK foreground_window(HWND hwnd, LPARAM unused) {
    DWORD owner=0; (void)unused;
    GetWindowThreadProcessId(hwnd,&owner);
    if (owner!=current_pid || !IsWindowVisible(hwnd) || GetWindow(hwnd,GW_OWNER)) return TRUE;
    SetWindowPos(hwnd,HWND_TOPMOST,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_SHOWWINDOW);
    ShowWindow(hwnd,SW_SHOWMAXIMIZED);
    mirror_window=hwnd;
    HWND foreground=GetForegroundWindow();
    DWORD current=GetCurrentThreadId();
    DWORD target=GetWindowThreadProcessId(hwnd,NULL);
    DWORD front=foreground?GetWindowThreadProcessId(foreground,NULL):0;
    BOOL linked_target=(target!=current) && AttachThreadInput(current,target,TRUE);
    BOOL linked_front=(front && front!=current && front!=target) && AttachThreadInput(current,front,TRUE);
    BringWindowToTop(hwnd);
    BOOL requested=SetForegroundWindow(hwnd);
    if(linked_front)AttachThreadInput(current,front,FALSE);
    if(linked_target)AttachThreadInput(current,target,FALSE);
    if(GetForegroundWindow()==hwnd) { fprintf(stderr,"window foreground acquired\n");return FALSE; }
    fprintf(stderr,"window foreground pending requested=%d error=%lu\n",requested,(unsigned long)GetLastError());
    return TRUE;
}
static DWORD WINAPI activate_window(LPVOID unused) {
    (void)unused;
    for (int i=0;i<50;i++) {
        if (!EnumWindows(foreground_window,0)) break;
        Sleep(100);
    }
    /* The overlay is created by this thread so its timer messages are
     * dispatched here for the life of the video window. */
    if (mirror_window && !overlay_window) {
        RECT client; GetClientRect(mirror_window,&client);
        POINT origin={0,0}; ClientToScreen(mirror_window,&origin);
        overlay_window=overlay_create(mirror_window,origin.x,origin.y,
            client.right-client.left,client.bottom-client.top,OVERLAY_MIRROR);
        if (overlay_window) overlay_show(overlay_window,1);
    }
    while (overlay_window) {
        MSG message;
        while (PeekMessageW(&message,NULL,0,0,PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        Sleep(20);
    }
    return 0;
}
static void element_added(GstBin *bin, GstBin *sub, GstElement *element, gpointer data) {
    (void)bin;(void)sub;(void)data;
    GstElementFactory *factory=gst_element_get_factory(element);
    if(factory) fprintf(stderr,"pipeline element=%s\n",gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory)));
}

static void close_pipeline(void) {
    if(overlay_window) { PostMessageW(overlay_window,WM_CLOSE,0,0); overlay_window=NULL; }
    mirror_window=NULL;
    if (!pipeline) return;
    gst_element_set_state(pipeline,GST_STATE_NULL);
    if (source) gst_object_unref(source);
    if (sink) gst_object_unref(sink);
    gst_object_unref(pipeline);
    pipeline=source=sink=NULL; anchored=FALSE;previous_input_us=0;
}
static int open_pipeline(unsigned codec) {
    const char *parser=codec==1?"h264parse":"h265parse";
    const char *media=codec==1?"video/x-h264":"video/x-h265";
    const char *decoder=codec==1?"avdec_h264 ! videoconvert ! video/x-raw,format=RGB ! identity name=pixelprobe ! d3d11upload ! d3d11convert":"decodebin";
    gchar *description=g_strdup_printf(
        "appsrc name=frames is-live=true format=time do-timestamp=false block=true max-bytes=16777216 ! "
        "queue max-size-buffers=8 max-size-bytes=0 max-size-time=0 ! %s ! %s ! "
        "d3d11videosink name=screen sync=true async=false qos=false max-lateness=-1 "
        "fullscreen-toggle-mode=property+alt-enter fullscreen=true force-aspect-ratio=true",parser,decoder);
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
    g_signal_connect(pipeline,"deep-element-added",G_CALLBACK(element_added),NULL);
    GstCaps *caps=gst_caps_new_simple(media,"stream-format",G_TYPE_STRING,"byte-stream","alignment",G_TYPE_STRING,"au",NULL);
    gst_app_src_set_caps(GST_APP_SRC(source),caps);gst_caps_unref(caps);
    if (gst_element_set_state(pipeline,GST_STATE_PLAYING)==GST_STATE_CHANGE_FAILURE) { close_pipeline();return 0; }
    current_codec=codec;
    current_pid=GetCurrentProcessId();
    HANDLE thread=CreateThread(NULL,0,activate_window,NULL,0,NULL);
    if(thread)CloseHandle(thread);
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
    fprintf(stderr,"viewer frames=%llu rendered=%llu dropped=%llu elapsed_ms=%lld push_max_ms=%lld push_over_10=%llu queued_bytes=%llu lead_min_ms=%lld lead_max_ms=%lld late=%llu late_over_20=%llu delivery_excess_max_ms=%lld delivery_excess_20=%llu delivery_excess_50=%llu\n",
        (unsigned long long)frames,(unsigned long long)rendered,(unsigned long long)dropped,
        (long long)((g_get_monotonic_time()-started_us)/1000),
        (long long)(push_max_us/1000),(unsigned long long)push_over_10,(unsigned long long)queued_bytes,
        (long long)(lead_min_us==G_MAXINT64?0:lead_min_us/1000),
        (long long)(lead_max_us==G_MININT64?0:lead_max_us/1000),
        (unsigned long long)late_frames,(unsigned long long)late_over_20,
        (long long)(excess_max_us/1000),(unsigned long long)excess_over_20,(unsigned long long)excess_over_50);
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
        size_t got=fread(map.data,1,size,stdin);gst_buffer_unmap(buffer,&map);
        if (got!=size) { gst_buffer_unref(buffer);result=2;break; }
        if (kind==1) {
            if (!pipeline || codec!=current_codec) { close_pipeline();if(!open_pipeline(codec)){gst_buffer_unref(buffer);result=3;break;} }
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
            /* Preserve sender spacing; do not timestamp OS pipe chunks. */
            if (pts<first_pts || pts-first_pts>GST_CLOCK_TIME_NONE-base_pts-1) { gst_buffer_unref(buffer);result=2;break; }
            GST_BUFFER_PTS(buffer)=base_pts+(pts-first_pts);frames++;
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

