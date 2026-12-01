/*
 * photo-viewer: fullscreen window for AirPlay photos.
 *
 * The receiver decodes nothing itself: it writes the JPEG/PNG it accepted to
 * a temp file and sends the path over stdin. This process owns the window,
 * the WIC decode and the aspect-fit drawing.
 *
 *   stdin : show <path> | clear | quit
 *   check : photo-viewer --check <path>   decode only, print "PHOTO <w> <h>"
 */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0601
#include <windows.h>
#include <shellapi.h>
#include <wincodec.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <io.h>

#define WM_PHOTO_SHOW (WM_APP + 1)
#define WM_PHOTO_CLEAR (WM_APP + 2)

static IWICImagingFactory *factory;
static HWND window;
static HBITMAP bitmap;
static int bitmap_width;
static int bitmap_height;

static void release_bitmap(void) {
  if (bitmap) {
    DeleteObject(bitmap);
    bitmap = NULL;
  }
  bitmap_width = 0;
  bitmap_height = 0;
}

/* WIC decode into a top-down 32-bit DIB, so drawing is a plain StretchBlt. */
static HBITMAP decode(const wchar_t *path, int *width, int *height) {
  if (!factory)
    return NULL;
  IWICBitmapDecoder *decoder = NULL;
  IWICBitmapFrameDecode *frame = NULL;
  IWICFormatConverter *converter = NULL;
  HBITMAP result = NULL;
  HRESULT hr = factory->lpVtbl->CreateDecoderFromFilename(
      factory, path, NULL, GENERIC_READ, WICDecodeMetadataCacheOnLoad,
      &decoder);
  if (FAILED(hr))
    goto done;
  hr = decoder->lpVtbl->GetFrame(decoder, 0, &frame);
  if (FAILED(hr))
    goto done;
  hr = factory->lpVtbl->CreateFormatConverter(factory, &converter);
  if (FAILED(hr))
    goto done;
  hr = converter->lpVtbl->Initialize(
      converter, (IWICBitmapSource *)frame, &GUID_WICPixelFormat32bppPBGRA,
      WICBitmapDitherTypeNone, NULL, 0.0, WICBitmapPaletteTypeCustom);
  if (FAILED(hr))
    goto done;

  UINT w = 0;
  UINT h = 0;
  hr = converter->lpVtbl->GetSize(converter, &w, &h);
  if (FAILED(hr) || w == 0 || h == 0 || w > 16384 || h > 16384)
    goto done;

  BITMAPINFO info;
  memset(&info, 0, sizeof info);
  info.bmiHeader.biSize = sizeof info.bmiHeader;
  info.bmiHeader.biWidth = (LONG)w;
  info.bmiHeader.biHeight = -(LONG)h;
  info.bmiHeader.biPlanes = 1;
  info.bmiHeader.biBitCount = 32;
  info.bmiHeader.biCompression = BI_RGB;
  void *bits = NULL;
  HDC screen = GetDC(NULL);
  result = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &bits, NULL, 0);
  ReleaseDC(NULL, screen);
  if (!result || !bits) {
    result = NULL;
    goto done;
  }
  hr = converter->lpVtbl->CopyPixels(converter, NULL, w * 4, w * h * 4,
                                     (BYTE *)bits);
  if (FAILED(hr)) {
    DeleteObject(result);
    result = NULL;
    goto done;
  }
  *width = (int)w;
  *height = (int)h;

done:
  if (converter)
    converter->lpVtbl->Release(converter);
  if (frame)
    frame->lpVtbl->Release(frame);
  if (decoder)
    decoder->lpVtbl->Release(decoder);
  return result;
}

static void draw(HDC dc, RECT client) {
  HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
  FillRect(dc, &client, black);
  if (!bitmap || bitmap_width <= 0 || bitmap_height <= 0)
    return;
  int width = client.right - client.left;
  int height = client.bottom - client.top;
  if (width <= 0 || height <= 0)
    return;
  double scale_x = (double)width / bitmap_width;
  double scale_y = (double)height / bitmap_height;
  double scale = scale_x < scale_y ? scale_x : scale_y;
  int draw_width = (int)(bitmap_width * scale);
  int draw_height = (int)(bitmap_height * scale);
  int left = (width - draw_width) / 2;
  int top = (height - draw_height) / 2;
  SetStretchBltMode(dc, HALFTONE);
  SetBrushOrgEx(dc, 0, 0, NULL);
  HDC memory = CreateCompatibleDC(dc);
  HGDIOBJ old = SelectObject(memory, bitmap);
  StretchBlt(dc, left, top, draw_width, draw_height, memory, 0, 0,
             bitmap_width, bitmap_height, SRCCOPY);
  SelectObject(memory, old);
  DeleteDC(memory);
}

static LRESULT CALLBACK photo_proc(HWND hwnd, UINT message, WPARAM wparam,
                                   LPARAM lparam) {
  switch (message) {
  case WM_PHOTO_SHOW: {
    wchar_t *path = (wchar_t *)lparam;
    int width = 0;
    int height = 0;
    HBITMAP picture = path ? decode(path, &width, &height) : NULL;
    if (picture) {
      release_bitmap();
      bitmap = picture;
      bitmap_width = width;
      bitmap_height = height;
      ShowWindow(hwnd, SW_SHOW);
      SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
      printf("SHOWN %d %d\n", width, height);
      fflush(stdout);
    } else {
      printf("PHOTO decode failed\n");
      fflush(stdout);
    }
    InvalidateRect(hwnd, NULL, TRUE);
    free(path);
    return 0;
  }
  case WM_PHOTO_CLEAR:
    release_bitmap();
    ShowWindow(hwnd, SW_HIDE);
    InvalidateRect(hwnd, NULL, TRUE);
    return 0;
  case WM_PAINT: {
    PAINTSTRUCT paint;
    HDC dc = BeginPaint(hwnd, &paint);
    RECT client;
    GetClientRect(hwnd, &client);
    draw(dc, client);
    EndPaint(hwnd, &paint);
    return 0;
  }
  case WM_ERASEBKGND:
    return 1;
  case WM_KEYDOWN:
    if (wparam == VK_ESCAPE) {
      DestroyWindow(hwnd);
      return 0;
    }
    break;
  case WM_CLOSE:
    DestroyWindow(hwnd);
    return 0;
  case WM_DESTROY:
    PostQuitMessage(0);
    return 0;
  default:
    break;
  }
  return DefWindowProcW(hwnd, message, wparam, lparam);
}

/* The receiver writes commands; decode happens on the window thread. */
static DWORD WINAPI read_commands(LPVOID unused) {
  (void)unused;
  char line[2048];
  while (fgets(line, sizeof line, stdin)) {
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
      line[--len] = '\0';
    if (!strncmp(line, "show ", 5)) {
      const char *path = line + 5;
      int size = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
      if (size <= 0)
        continue;
      wchar_t *wide = malloc((size_t)size * sizeof(wchar_t));
      if (!wide)
        continue;
      MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, size);
      PostMessageW(window, WM_PHOTO_SHOW, 0, (LPARAM)wide);
    } else if (!strcmp(line, "clear")) {
      PostMessageW(window, WM_PHOTO_CLEAR, 0, 0);
    } else if (!strcmp(line, "quit")) {
      PostMessageW(window, WM_CLOSE, 0, 0);
      break;
    }
  }
  PostMessageW(window, WM_CLOSE, 0, 0);
  return 0;
}

static int check(const wchar_t *path) {
  int width = 0;
  int height = 0;
  HBITMAP picture = decode(path, &width, &height);
  if (!picture) {
    fprintf(stderr, "cannot decode %ls\n", path);
    return 2;
  }
  DeleteObject(picture);
  printf("PHOTO %d %d\n", width, height);
  fflush(stdout);
  return 0;
}

int main(int argc, char **argv) {
  (void)argv;
  int decode_only = 0;
  const wchar_t *check_path = NULL;
  wchar_t **wide_args = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (!wide_args)
    return 2;
  for (int i = 1; i < argc; i++) {
    if (!wcscmp(wide_args[i], L"--check")) {
      decode_only = 1;
      if (i + 1 < argc)
        check_path = wide_args[i + 1];
    }
  }

  if (FAILED(CoInitializeEx(NULL, COINIT_APARTMENTTHREADED))) {
    LocalFree(wide_args);
    return 3;
  }
  if (FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL,
                              CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory,
                              (void **)&factory))) {
    CoUninitialize();
    LocalFree(wide_args);
    fprintf(stderr, "WIC is unavailable\n");
    return 3;
  }
  if (decode_only) {
    int result = check_path ? check(check_path) : 2;
    factory->lpVtbl->Release(factory);
    CoUninitialize();
    LocalFree(wide_args);
    return result;
  }

  SetProcessDPIAware();
  HINSTANCE instance = GetModuleHandleW(NULL);
  WNDCLASSW class;
  memset(&class, 0, sizeof class);
  class.lpfnWndProc = photo_proc;
  class.hInstance = instance;
  class.hCursor = LoadCursor(NULL, IDC_ARROW);
  class.lpszClassName = L"PhotoViewerWindow";
  if (!RegisterClassW(&class)) {
    LocalFree(wide_args);
    return 3;
  }

  POINT cursor;
  GetCursorPos(&cursor);
  HMONITOR monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
  MONITORINFO info;
  info.cbSize = sizeof info;
  GetMonitorInfoW(monitor, &info);
  RECT area = info.rcMonitor;
  window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
                           class.lpszClassName, L"AirPlay photo",
                           WS_POPUP, area.left, area.top, area.right - area.left,
                           area.bottom - area.top, NULL, NULL, instance, NULL);
  if (!window) {
    LocalFree(wide_args);
    return 3;
  }
  LocalFree(wide_args);

  printf("READY\n");
  fflush(stdout);
  HANDLE reader = CreateThread(NULL, 0, read_commands, NULL, 0, NULL);
  if (reader)
    CloseHandle(reader);

  MSG message;
  while (GetMessageW(&message, NULL, 0, 0) > 0) {
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }
  release_bitmap();
  if (factory)
    factory->lpVtbl->Release(factory);
  CoUninitialize();
  return 0;
}
