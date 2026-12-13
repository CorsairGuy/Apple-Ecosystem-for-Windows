/* GDI+ composites cached plates drawn by rust-glass. The video process keeps
 * control of geometry, hit testing and the live backdrop behind each plate. */
#ifndef APPLE_RUST_GLASS_LAYER_H
#define APPLE_RUST_GLASS_LAYER_H

#include <wchar.h>

typedef const unsigned char *(__cdecl *AppleGlassPlate)(unsigned);

static BOOL CALLBACK apple_glass_load(PINIT_ONCE once, PVOID unused, PVOID *value) {
  (void)once;
  (void)unused;
  wchar_t path[MAX_PATH];
  DWORD custom = GetEnvironmentVariableW(L"APPLE_GLASS_LAYER", path, MAX_PATH);
  if (custom && custom < MAX_PATH) {
    HMODULE module = LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
                                               LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (module) {
      *value = (PVOID)GetProcAddress(module, "apple_glass_plate");
      if (*value) return TRUE;
      FreeLibrary(module);
    }
  }
  DWORD n = GetModuleFileNameW(NULL, path, MAX_PATH);
  if (!n || n >= MAX_PATH) return TRUE;
  wchar_t *base = wcsrchr(path, L'\\');
  if (!base) return TRUE;
  HMODULE dll = NULL;
  const wchar_t *names[] = {L"rust_glass_layer.dll", L"airplay\\rust_glass_layer.dll"};
  for (int i = 0; i < 2 && !dll; ++i) {
    size_t dir = (size_t)(base - path) + 1;
    if (dir + wcslen(names[i]) >= MAX_PATH) continue;
    wcscpy(path + dir, names[i]);
    dll = LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
                                      LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
  }
  if (dll) *value = (PVOID)GetProcAddress(dll, "apple_glass_plate");
  return TRUE;
}

static int apple_glass_paint(GpGraphics *g, float x, float y, float w, float h,
                             unsigned style, float opacity) {
  static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
  PVOID value = NULL;
  InitOnceExecuteOnce(&once, apple_glass_load, NULL, &value);
  if (!value) return 0;
  AppleGlassPlate plate = (AppleGlassPlate)value;
  const unsigned char *pixels = plate(style);
  if (!pixels) return 0;
  GpBitmap *bitmap = NULL;
  if (GdipCreateBitmapFromScan0(240, 80, 240 * 4, PixelFormat32bppPARGB,
                               (BYTE *)pixels, &bitmap) != Ok || !bitmap)
    return 0;
  GpImageAttributes *attributes = NULL;
  if (GdipCreateImageAttributes(&attributes) != Ok) {
    GdipDisposeImage((GpImage *)bitmap);
    return 0;
  }
  ColorMatrix matrix = {{{1,0,0,0,0},{0,1,0,0,0},{0,0,1,0,0},
                         {0,0,0,opacity,0},{0,0,0,0,1}}};
  GdipSetImageAttributesColorMatrix(attributes, ColorAdjustTypeDefault, TRUE,
                                   &matrix, NULL, ColorMatrixFlagsDefault);
  GdipDrawImageRectRect(g, (GpImage *)bitmap, x, y, w, h, 0, 0, 240, 80,
                       UnitPixel, attributes, NULL, NULL);
  GdipDisposeImageAttributes(attributes);
  GdipDisposeImage((GpImage *)bitmap);
  return 1;
}

#endif
