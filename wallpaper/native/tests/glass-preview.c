/* Offscreen preview for the clock material.
 *
 * It compiles overlay.c directly (so the preview uses the same glyph
 * rasteriser and the same draw path the product does), paints one clock frame
 * over a still picture and writes a PNG with GDI+. No window is created and
 * nothing appears on the desktop.
 *
 *   glass-preview <photo.jpg> <out.png> [width height] [style] [seconds]
 */
#include "../overlay.c"

static unsigned char *load_picture(const wchar_t *path, int width, int height,
                                   GpBitmap **holder) {
  GpBitmap *source = NULL;
  if (GdipCreateBitmapFromFile(path, &source) != Ok || !source) return NULL;
  unsigned char *pixels =
      (unsigned char *)calloc((size_t)width * height * 4, 1);
  GpBitmap *target = NULL;
  if (!pixels ||
      GdipCreateBitmapFromScan0(width, height, width * 4, PixelFormat32bppARGB,
                                pixels, &target) != Ok ||
      !target) {
    free(pixels);
    GdipDisposeImage((GpImage *)source);
    return NULL;
  }
  GpGraphics *g = NULL;
  if (GdipGetImageGraphicsContext(target, &g) == Ok && g) {
    GdipSetInterpolationMode(g, InterpolationModeHighQualityBicubic);
    GdipSetPixelOffsetMode(g, PixelOffsetModeHalf);
    GdipDrawImageRect(g, (GpImage *)source, 0, 0, (REAL)width, (REAL)height);
    GdipDeleteGraphics(g);
  }
  GdipDisposeImage((GpImage *)source);
  *holder = target;
  return pixels;
}

static int save_png(const wchar_t *path, const unsigned char *bgra, int width,
                    int height) {
  GpBitmap *bitmap = NULL;
  if (GdipCreateBitmapFromScan0(width, height, width * 4,
                                PixelFormat32bppPARGB, (BYTE *)bgra,
                                &bitmap) != Ok ||
      !bitmap)
    return 0;
  CLSID png;
  if (CLSIDFromString(L"{557CF406-1A04-11D3-9A73-0000F81EF32E}", &png) != S_OK) {
    GdipDisposeImage((GpImage *)bitmap);
    return 0;
  }
  int ok = GdipSaveImageToFile((GpImage *)bitmap, path, &png, NULL) == Ok;
  GdipDisposeImage((GpImage *)bitmap);
  return ok;
}

int main(int argc, char **argv) {
  if (argc < 3) {
    fprintf(stderr, "usage: glass-preview <photo> <out.png> [w h] [style] [factor]\n");
    return 2;
  }
  int width = argc > 4 ? atoi(argv[3]) : 1920;
  int height = argc > 4 ? atoi(argv[4]) : 1080;
  int style = argc > 5 ? atoi(argv[5]) : 0;
  float factor = argc > 6 ? (float)atof(argv[6]) : 1.0f;
  if (width < 320 || height < 240) return 2;
  ensure_gdiplus();
  if (!gdiplus_ready) return 3;

  wchar_t photo[MAX_PATH], output[MAX_PATH];
  MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, photo, MAX_PATH);
  MultiByteToWideChar(CP_UTF8, 0, argv[2], -1, output, MAX_PATH);

  /* The decoder publishes a reduced copy: 960 px wide is what the real frame
   * looks like to the material. */
  int frame_w = 960, frame_h = frame_w * height / width;
  GpBitmap *picture = NULL;
  unsigned char *frame = load_picture(photo, frame_w, frame_h, &picture);
  if (!frame) {
    fprintf(stderr, "cannot read the picture\n");
    return 3;
  }

  Overlay overlay;
  memset(&overlay, 0, sizeof overlay);
  Overlay *o = &overlay;
  o->w = width;
  o->h = height;
  o->context = OVERLAY_SAVER;
  o->visible = 1;
  o->started = 1;
  o->frame_pixels = frame;
  o->frame_w = frame_w;
  o->frame_h = frame_h;
  o->frame_serial = 1;
  settings_defaults(&o->settings);
  o->settings.clock =
      GetEnvironmentVariableW(L"GLASS_PREVIEW_NO_CLOCK", NULL, 0) > 0 ? 0 : 1;
  o->settings.date = 0;
  o->settings.music = 0;
  o->settings.opacity = 255;
  o->settings.glass_clock = o->settings.glass_clock;
  if (style == 1) glass_material_init(&o->settings.glass_clock, GLASS_STYLE_CLEAR);
  if (style == 2) glass_material_init(&o->settings.glass_clock, GLASS_STYLE_LEGACY);
  if (style == 3) glass_material_init(&o->settings.glass_clock, GLASS_STYLE_AOD);
  o->settings.glass_clock.face_opacity *= factor;
  /* Parameter sweep for tuning runs, applied after the preset and the factor:
   * GLASS_PREVIEW_SET="edge_start=-0.34,edge_clarity=1,inner_refraction_amount=9" */
  {
    wchar_t wide[1024];
    if (GetEnvironmentVariableW(L"GLASS_PREVIEW_SET", wide, 1024) > 0) {
      char text[1024];
      WideCharToMultiByte(CP_UTF8, 0, wide, -1, text, sizeof text, NULL, NULL);
      char *cursor = text;
      while (cursor && *cursor) {
        char *comma = strchr(cursor, ',');
        if (comma) *comma = '\0';
        char *equals = strchr(cursor, '=');
        if (equals) {
          *equals = '\0';
          if (!glass_material_set(&o->settings.glass_clock, cursor, equals + 1))
            fprintf(stderr, "unknown glass parameter %s\n", cursor);
        }
        cursor = comma ? comma + 1 : NULL;
      }
    }
  }
  /* The clock text itself comes from the system clock, like the product; a
   * fixed time for a comparison frame is set with PREVIEW_TIME=10:09. */
  copy_wide(o->current, 64, L"10:09");
  copy_wide(o->previous, 64, L"10:09");
  o->changed_at = 0;
  InitializeSRWLock(&o->frame_lock);
  o->glass_clock_renderer = glass_renderer_create(glass_adapter_win32());
  o->glass_ui_renderer = glass_renderer_create(glass_adapter_win32());
  o->glass_panel_renderer = glass_renderer_create(glass_adapter_win32());

  BITMAPINFO info;
  memset(&info, 0, sizeof info);
  info.bmiHeader.biSize = sizeof info.bmiHeader;
  info.bmiHeader.biWidth = width;
  info.bmiHeader.biHeight = -height;
  info.bmiHeader.biPlanes = 1;
  info.bmiHeader.biBitCount = 32;
  info.bmiHeader.biCompression = BI_RGB;
  void *bits = NULL;
  o->dc = CreateCompatibleDC(NULL);
  o->dib = CreateDIBSection(o->dc, &info, DIB_RGB_COLORS, &bits, NULL, 0);
  o->bits = bits;
  if (!o->dc || !o->dib || !bits) return 3;
  SelectObject(o->dc, o->dib);

  GpGraphics *g = NULL;
  if (GdipCreateFromHDC(o->dc, &g) != Ok || !g) return 3;
  GdipSetSmoothingMode(g, SmoothingModeAntiAlias);
  GdipSetTextRenderingHint(g, TextRenderingHintAntiAliasGridFit);
  GdipSetInterpolationMode(g, InterpolationModeHighQualityBicubic);
  GdipSetPixelOffsetMode(g, PixelOffsetModeHalf);
  GdipGraphicsClear(g, 0x00000000);

  GlassBackdrop clock_glass;
  memset(&clock_glass, 0, sizeof clock_glass);
  if (glass_frost_prepare(&o->glass_text_frost, glass_adapter_win32(), frame,
                          frame_w, frame_h, width,
                          o->settings.glass_clock.blur_radius, 1)) {
    clock_glass.pixels = o->glass_text_frost.pixels[1];
    clock_glass.sharp = frame;
    clock_glass.frost = &o->glass_text_frost;
    clock_glass.width = frame_w;
    clock_glass.height = frame_h;
    clock_glass.surface_width = width;
    clock_glass.surface_height = height;
    clock_glass.veil = 1.0f;
    glass_clock_backdrop = &clock_glass;
    glass_renderer_set_backdrop(o->glass_clock_renderer, &clock_glass, 1);
  }
  /* In the product the picture is a separate window below the layered one;
   * here it is painted first so the transparent glyphs show what they sample. */
  GdipDrawImageRect(g, (GpImage *)picture, 0, 0, (REAL)width, (REAL)height);
  draw_clock(o, g, GetTickCount64());
  GdipDeleteGraphics(g);
  GdiFlush();
  glass_clock_backdrop = NULL;

  /* The surface is premultiplied; composite what the layered window would show
   * on an opaque white sheet, so the picture reads like the desktop. */
  unsigned char *flat =
      (unsigned char *)calloc((size_t)width * height * 4, 1);
  if (!flat) return 3;
  const unsigned char *src = (const unsigned char *)bits;
  for (size_t i = 0; i < (size_t)width * height; i++) {
    float a = src[i * 4 + 3] / 255.0f;
    for (int c = 0; c < 3; c++)
      flat[i * 4 + c] = (unsigned char)(src[i * 4 + c] + 255.0f * (1.0f - a) + 0.5f);
    flat[i * 4 + 3] = 255;
  }
  int ok = save_png(output, flat, width, height);
  printf("%s %dx%d frame=%dx%d style=%d\n", ok ? "wrote" : "failed", width,
         height, frame_w, frame_h, style);
  free(flat);
  free(frame);
  GdipDisposeImage((GpImage *)picture);
  glass_frost_free(&o->glass_text_frost);
  glass_renderer_destroy(o->glass_clock_renderer);
  glass_renderer_destroy(o->glass_ui_renderer);
  glass_renderer_destroy(o->glass_panel_renderer);
  return ok ? 0 : 4;
}
