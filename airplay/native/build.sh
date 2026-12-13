#!/usr/bin/env bash
# Builds the three native helpers the AirPlay adapter owns. They are separate
# processes on purpose: the receiver must not link GStreamer, and a crashed
# video/photo window must not take it down.
set -euo pipefail
cd "$(dirname "$0")"
out=../bin
mkdir -p "$out"

export PATH=/c/msys64/ucrt64/bin:$PATH
export PKG_CONFIG_PATH=${PKG_CONFIG_PATH:-C:/msys64/ucrt64/lib/pkgconfig}
cc=${CC:-gcc}

gst_cflags=$(pkg-config --cflags gstreamer-1.0 gstreamer-app-1.0 gstreamer-video-1.0 glib-2.0)
gst_libs=$(pkg-config --libs gstreamer-1.0 gstreamer-app-1.0 gstreamer-video-1.0 glib-2.0)

"$cc" -O2 -Wall -Wextra -I../../wallpaper/native -I../../glass/include -o "$out/dexp-gst-player.exe" \
  ../player/dexp-gst-player.c ../../wallpaper/native/overlay.c \
  ../../glass/src/glass.c ../../glass/src/glass_cpu.c ../../glass/src/glass_win32.c \
  ../../glass/src/glass_ios_metrics.c \
  $gst_cflags $gst_libs -lgdi32 -luser32 -ldwmapi -lole32 -lshell32 -lgdiplus

"$cc" -O2 -Wall -Wextra -I../../wallpaper/native -I../../glass/include -o "$out/video-viewer.exe" \
  video-viewer.c ../../wallpaper/native/overlay.c \
  ../../glass/src/glass.c ../../glass/src/glass_cpu.c ../../glass/src/glass_win32.c \
  ../../glass/src/glass_ios_metrics.c \
  $gst_cflags $gst_libs -luser32 -lgdi32 -lgdiplus

"$cc" -O2 -Wall -Wextra -o "$out/photo-viewer.exe" \
  photo-viewer.c \
  -lwindowscodecs -lole32 -lgdi32 -luser32 -lshell32 -luuid

echo "built: $out/dexp-gst-player.exe $out/video-viewer.exe $out/photo-viewer.exe"
