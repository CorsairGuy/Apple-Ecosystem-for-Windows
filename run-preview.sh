#!/usr/bin/env bash
# Build and run the Liquid Glass V2 preview window (test tool, not product UI).
#
#   ./run-preview.sh                          live 960x540 window (video backdrop)
#   ./run-preview.sh --capture out.png        one frame over live video, save, exit
#   ./run-preview.sh --still-bg bg.webp out.png   glass over one still, save, exit
#   ./run-preview.sh --clock bg.webp out.png      the saver's clock module over one still
#   ./run-preview.sh --set refraction=104     override a reference material value
#
# The engine is the reference WebGL2 model ported to D3D11 in
# wallpaper/native/glass_v2.c; the preview only adds a backdrop and text.
#
# Requires MSYS2 UCRT64 with gcc + GStreamer dev packages (see recipe).
set -euo pipefail
cd "$(dirname "$0")"
export PATH="/c/msys64/ucrt64/bin:/c/msys64/usr/bin:$PATH"

OUT="build/glass-preview.exe"
mkdir -p build

# A running copy locks the .exe against relinking, so stop it first.
pids=$(tasklist 2>/dev/null | grep -i glass-preview.exe | awk '{print $2}' || true)
for pid in $pids; do
  MSYS2_ARG_CONV_EXCL='*' /c/Windows/System32/taskkill.exe /F /PID "$pid" >/dev/null 2>&1 || true
done

CF=$(pkg-config --cflags gstreamer-1.0 gstreamer-app-1.0 gstreamer-video-1.0)
LF=$(pkg-config --libs gstreamer-1.0 gstreamer-app-1.0 gstreamer-video-1.0)

gcc -O2 -Wall -Wextra $CF \
  -I wallpaper/native \
  -o "$OUT" \
  wallpaper/native/tests/glass-preview.c \
  wallpaper/native/clock.c \
  wallpaper/native/glass_clock.c \
  wallpaper/native/glass_v2.c \
  -ld3d11 -ldxgi -ldxguid -lgdi32 -luser32 -lole32 -lwinmm -lwindowscodecs -lm $LF

echo "built $OUT"
exec "$OUT" "$@"
