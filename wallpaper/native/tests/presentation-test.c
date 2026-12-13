#include <windows.h>
#include <stdio.h>
#include <wchar.h>
#include "../overlay.h"

#define CHECK(expr) do { if (!(expr)) { \
  fprintf(stderr, "check failed at line %d: %s\n", __LINE__, #expr); return 1; \
} } while (0)

int main(void) {
  HINSTANCE instance = GetModuleHandleW(NULL);
  WNDCLASSW cls = {0};
  cls.hInstance = instance;
  cls.lpfnWndProc = DefWindowProcW;
  cls.lpszClassName = L"PresentationTestHost";
  CHECK(RegisterClassW(&cls));
  HWND host = CreateWindowW(cls.lpszClassName, L"test", WS_POPUP,
                            -30000, -30000, 20, 20, NULL, NULL, instance, NULL);
  CHECK(host);
  HWND child = CreateWindowW(L"STATIC", L"", WS_CHILD, 0, 0, 20, 20,
                             host, NULL, instance, NULL);
  HWND other = CreateWindowW(L"STATIC", L"", WS_CHILD, 0, 0, 20, 20,
                             host, NULL, instance, NULL);
  CHECK(child && other);
  CHECK(!presentation_message(host, PRESENTATION_BEGIN, host));
  CHECK(presentation_message(host, PRESENTATION_BEGIN, child));
  CHECK(presentation_active(host));
  CHECK(IsWindowVisible(host));
  CHECK(!presentation_message(host, PRESENTATION_BEGIN, other));
  CHECK(!presentation_message(host, PRESENTATION_END, other));
  CHECK(presentation_message(host, PRESENTATION_END, child));
  CHECK(!presentation_active(host));
  CHECK(!IsWindowVisible(host));
  presentation_saver_state(host, 1);
  CHECK(presentation_message(host, PRESENTATION_BEGIN, child));
  CHECK(presentation_message(host, PRESENTATION_END, child));
  CHECK(IsWindowVisible(host));
  presentation_saver_state(host, 0);
  CHECK(presentation_message(host, PRESENTATION_BEGIN, child));
  DestroyWindow(child);
  presentation_reap(host);
  CHECK(!presentation_active(host));
  CHECK(!IsWindowVisible(host));

  /* The music player is offered only while nothing else owns the surface. */
  wchar_t state[MAX_PATH] = {0};
  CHECK(GetTempPathW(MAX_PATH, state) > 0);
  CHECK(wcscat_s(state, MAX_PATH, L"apple-presentation-test.ini") == 0);
  FILE *file = NULL;
  CHECK(_wfopen_s(&file, state, L"wb") == 0 && file);
  fputs("title=Test Track\nartist=Someone\nplaying=1\nposition_ms=1000\n"
        "duration_ms=180000\n", file);
  fclose(file);
  CHECK(_wputenv_s(L"APPLE_NOW_PLAYING", state) == 0);
  HWND overlay = overlay_create(host, 0, 0, 200, 200, OVERLAY_SAVER);
  CHECK(overlay);
  CHECK(overlay_wants_music(overlay));
  HWND media = CreateWindowW(L"STATIC", L"", WS_CHILD, 0, 0, 20, 20, host,
                             NULL, instance, NULL);
  CHECK(media);
  CHECK(presentation_message(host, PRESENTATION_BEGIN, media));
  CHECK(!overlay_wants_music(overlay));
  CHECK(presentation_message(host, PRESENTATION_END, media));
  CHECK(overlay_wants_music(overlay));
  DestroyWindow(media);
  overlay_destroy(overlay);
  _wputenv_s(L"APPLE_NOW_PLAYING", L"");
  DeleteFileW(state);
  DestroyWindow(host);
  puts("presentation state transitions passed");
  return 0;
}
