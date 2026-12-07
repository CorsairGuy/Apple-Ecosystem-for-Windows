#define _CRT_SECURE_NO_WARNINGS
#include "still.h"

#include <ole2.h>
#include <wincodec.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  char path[1000];
  HDC dc;
  HBITMAP bitmap;
  HGDIOBJ old;
  void *bits;
  int width;
  int height;
  int loaded;
} Picture;

struct Still {
  HWND window;
  int width;
  int height;
  IWICImagingFactory *factory;
  Picture base;
  Picture over;
  HDC back;
  HBITMAP back_bitmap;
  HGDIOBJ back_old;
  void *back_bits;
  int painted;
};

static void wide_path(const char *path, wchar_t *out, int cap) {
  MultiByteToWideChar(CP_UTF8, 0, path, -1, out, cap);
}

static int ensure_com(void) {
  static int state = 0; /* 0 unknown, 1 ready, 2 failed */
  if (state != 0) return state == 1;
  HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
  state = SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE ? 1 : 2;
  return state == 1;
}

static void picture_free(Picture *pic) {
  if (pic->dc && pic->old) SelectObject(pic->dc, pic->old);
  if (pic->bitmap) DeleteObject(pic->bitmap);
  if (pic->dc) DeleteDC(pic->dc);
  memset(pic, 0, sizeof *pic);
}

/* Decodes an image, crops it to the surface aspect (cover, not letterbox) and
 * keeps it as premultiplied BGRA in a DIB section ready for AlphaBlend. */
static int picture_load(Still *still, Picture *pic, const char *path,
                        char *error, int cap) {
  if (pic->loaded && !strcmp(pic->path, path)) return 1;
  picture_free(pic);
  snprintf(pic->path, sizeof pic->path, "%s", path);

  wchar_t wide[1024];
  wide_path(path, wide, 1024);
  IWICBitmapDecoder *decoder = NULL;
  IWICBitmapFrameDecode *frame = NULL;
  IWICBitmapClipper *clipper = NULL;
  IWICBitmapScaler *scaler = NULL;
  IWICFormatConverter *converter = NULL;
  int ok = 0;

  HRESULT hr = still->factory->lpVtbl->CreateDecoderFromFilename(
      still->factory, wide, NULL, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
      &decoder);
  if (SUCCEEDED(hr))
    hr = decoder->lpVtbl->GetFrame(decoder, 0, &frame);
  UINT sw = 0, sh = 0;
  if (SUCCEEDED(hr)) hr = frame->lpVtbl->GetSize(frame, &sw, &sh);
  if (FAILED(hr) || !sw || !sh) {
    if (error) snprintf(error, cap, "cannot decode %s", path);
    goto done;
  }

  /* Cover: crop the source to the screen aspect before scaling. */
  double target = (double)still->width / (double)still->height;
  double source = (double)sw / (double)sh;
  WICRect rect = {0, 0, (INT)sw, (INT)sh};
  if (source > target) {
    rect.Width = (INT)lround(sh * target);
    rect.X = ((INT)sw - rect.Width) / 2;
  } else if (source < target) {
    rect.Height = (INT)lround(sw / target);
    rect.Y = ((INT)sh - rect.Height) / 2;
  }
  hr = still->factory->lpVtbl->CreateBitmapClipper(still->factory, &clipper);
  if (SUCCEEDED(hr))
    hr = clipper->lpVtbl->Initialize(clipper, (IWICBitmapSource *)frame, &rect);
  if (SUCCEEDED(hr))
    hr = still->factory->lpVtbl->CreateBitmapScaler(still->factory, &scaler);
  if (SUCCEEDED(hr))
    hr = scaler->lpVtbl->Initialize(
        scaler, (IWICBitmapSource *)clipper, (UINT)still->width,
        (UINT)still->height, WICBitmapInterpolationModeFant);
  if (SUCCEEDED(hr))
    hr = still->factory->lpVtbl->CreateFormatConverter(still->factory,
                                                       &converter);
  if (SUCCEEDED(hr))
    hr = converter->lpVtbl->Initialize(
        converter, (IWICBitmapSource *)scaler, &GUID_WICPixelFormat32bppPBGRA,
        WICBitmapDitherTypeNone, NULL, 0.0, WICBitmapPaletteTypeCustom);
  if (FAILED(hr)) {
    if (error) snprintf(error, cap, "cannot convert %s", path);
    goto done;
  }

  BITMAPINFO bi;
  memset(&bi, 0, sizeof bi);
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = still->width;
  bi.bmiHeader.biHeight = -still->height;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  HDC screen = GetDC(NULL);
  pic->dc = CreateCompatibleDC(screen);
  pic->bitmap = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &pic->bits, NULL,
                                 0);
  ReleaseDC(NULL, screen);
  if (!pic->dc || !pic->bitmap || !pic->bits) {
    if (error) snprintf(error, cap, "no memory for %s", path);
    goto done;
  }
  pic->old = SelectObject(pic->dc, pic->bitmap);
  pic->width = still->width;
  pic->height = still->height;
  UINT stride = (UINT)still->width * 4;
  UINT size = stride * (UINT)still->height;
  hr = converter->lpVtbl->CopyPixels(converter, NULL, stride, size,
                                     (BYTE *)pic->bits);
  if (FAILED(hr)) {
    if (error) snprintf(error, cap, "cannot read pixels of %s", path);
    goto done;
  }
  pic->loaded = 1;
  ok = 1;

done:
  if (converter) converter->lpVtbl->Release(converter);
  if (scaler) scaler->lpVtbl->Release(scaler);
  if (clipper) clipper->lpVtbl->Release(clipper);
  if (frame) frame->lpVtbl->Release(frame);
  if (decoder) decoder->lpVtbl->Release(decoder);
  if (!ok) picture_free(pic);
  return ok;
}

Still *still_new(HWND window, int width, int height, char *error,
                       int cap) {
  if (error && cap > 0) error[0] = '\0';
  if (!ensure_com()) {
    if (error) snprintf(error, cap, "COM is not available");
    return NULL;
  }
  Still *still = calloc(1, sizeof *still);
  if (!still) return NULL;
  still->window = window;
  still->width = width > 0 ? width : 1;
  still->height = height > 0 ? height : 1;
  if (FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL,
                              CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory,
                              (void **)&still->factory))) {
    if (error) snprintf(error, cap, "cannot create the image factory");
    free(still);
    return NULL;
  }

  BITMAPINFO bi;
  memset(&bi, 0, sizeof bi);
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = still->width;
  bi.bmiHeader.biHeight = -still->height;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  HDC screen = GetDC(NULL);
  still->back = CreateCompatibleDC(screen);
  still->back_bitmap = CreateDIBSection(screen, &bi, DIB_RGB_COLORS,
                                        &still->back_bits, NULL, 0);
  ReleaseDC(NULL, screen);
  if (!still->back || !still->back_bitmap || !still->back_bits) {
    if (error) snprintf(error, cap, "no memory for the back buffer");
    still_free(still);
    return NULL;
  }
  still->back_old = SelectObject(still->back, still->back_bitmap);
  return still;
}

void still_free(Still *still) {
  if (!still) return;
  picture_free(&still->base);
  picture_free(&still->over);
  if (still->back && still->back_old) SelectObject(still->back, still->back_old);
  if (still->back_bitmap) DeleteObject(still->back_bitmap);
  if (still->back) DeleteDC(still->back);
  if (still->factory) still->factory->lpVtbl->Release(still->factory);
  free(still);
}

int still_set(Still *still, const char *base, const char *over,
                 char *error, int cap) {
  if (!still || !base) return 0;
  if (!picture_load(still, &still->base, base, error, cap)) return 0;
  if (over && *over) {
    if (!picture_load(still, &still->over, over, error, cap)) return 0;
  } else {
    picture_free(&still->over);
  }
  return 1;
}

int still_ready(const Still *still) {
  return still && still->base.loaded;
}

const char *still_base(const Still *still) {
  return still ? still->base.path : "";
}

void still_compose(Still *still, double weight) {
  if (!still || !still->base.loaded) return;
  if (weight < 0.0) weight = 0.0;
  if (weight > 1.0) weight = 1.0;
  BitBlt(still->back, 0, 0, still->width, still->height, still->base.dc, 0, 0,
         SRCCOPY);
  if (still->over.loaded && weight > 0.0) {
    BLENDFUNCTION blend;
    blend.BlendOp = AC_SRC_OVER;
    blend.BlendFlags = 0;
    blend.SourceConstantAlpha = (BYTE)lround(weight * 255.0);
    blend.AlphaFormat = AC_SRC_ALPHA;
    AlphaBlend(still->back, 0, 0, still->width, still->height, still->over.dc,
               0, 0, still->width, still->height, blend);
  }
}

const unsigned char *still_pixels(const Still *still, int *width, int *height) {
  if (!still || !still->base.loaded || !still->back_bits) return NULL;
  if (width) *width = still->width;
  if (height) *height = still->height;
  return (const unsigned char *)still->back_bits;
}

void still_render(Still *still, double weight) {
  if (!still || !still->base.loaded) return;
  still_compose(still, weight);
  if (!still->window) return;
  HDC dc = GetDC(still->window);
  if (dc) {
    BitBlt(dc, 0, 0, still->width, still->height, still->back, 0, 0, SRCCOPY);
    ReleaseDC(still->window, dc);
  }
  still->painted = 1;
}

int still_save_png(Still *still, const char *path, char *error, int cap) {
  if (error && cap > 0) error[0] = '\0';
  if (!still || !still->base.loaded) return 0;
  wchar_t wide[1024];
  wide_path(path, wide, 1024);
  IWICStream *stream = NULL;
  IWICBitmapEncoder *encoder = NULL;
  IWICBitmapFrameEncode *frame = NULL;
  IPropertyBag2 *props = NULL;
  int ok = 0;

  HRESULT hr = still->factory->lpVtbl->CreateStream(still->factory, &stream);
  if (SUCCEEDED(hr))
    hr = stream->lpVtbl->InitializeFromFilename(stream, wide, GENERIC_WRITE);
  if (SUCCEEDED(hr))
    hr = still->factory->lpVtbl->CreateEncoder(
        still->factory, &GUID_ContainerFormatPng, NULL, &encoder);
  if (SUCCEEDED(hr))
    hr = encoder->lpVtbl->Initialize(encoder, (IStream *)stream,
                                     WICBitmapEncoderNoCache);
  if (SUCCEEDED(hr))
    hr = encoder->lpVtbl->CreateNewFrame(encoder, &frame, &props);
  if (SUCCEEDED(hr)) hr = frame->lpVtbl->Initialize(frame, props);
  if (SUCCEEDED(hr))
    hr = frame->lpVtbl->SetSize(frame, (UINT)still->width, (UINT)still->height);

  WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
  if (SUCCEEDED(hr))
    hr = frame->lpVtbl->SetPixelFormat(frame, &format);
  if (SUCCEEDED(hr) && !IsEqualGUID(&format, &GUID_WICPixelFormat24bppBGR))
    hr = E_FAIL;

  int stride = (still->width * 3 + 3) & ~3;
  BYTE *pixels = NULL;
  if (SUCCEEDED(hr)) {
    pixels = malloc((size_t)stride * (size_t)still->height);
    if (!pixels)
      hr = E_OUTOFMEMORY;
    else {
      const BYTE *src = still->back_bits;
      for (int y = 0; y < still->height; y++) {
        const BYTE *in = src + (size_t)y * still->width * 4;
        BYTE *out = pixels + (size_t)y * stride;
        for (int x = 0; x < still->width; x++) {
          out[x * 3 + 0] = in[x * 4 + 0];
          out[x * 3 + 1] = in[x * 4 + 1];
          out[x * 3 + 2] = in[x * 4 + 2];
        }
      }
    }
  }
  if (SUCCEEDED(hr))
    hr = frame->lpVtbl->WritePixels(frame, (UINT)still->height, (UINT)stride,
                                   (UINT)stride * (UINT)still->height, pixels);
  if (SUCCEEDED(hr)) hr = frame->lpVtbl->Commit(frame);
  if (SUCCEEDED(hr)) hr = encoder->lpVtbl->Commit(encoder);
  if (SUCCEEDED(hr)) ok = 1;
  else if (error)
    snprintf(error, cap, "cannot write %s (0x%08lx)", path, (unsigned long)hr);

  free(pixels);
  if (props) props->lpVtbl->Release(props);
  if (frame) frame->lpVtbl->Release(frame);
  if (encoder) encoder->lpVtbl->Release(encoder);
  if (stream) stream->lpVtbl->Release(stream);
  return ok;
}
