/* Still wallpaper surface: two WIC-decoded pictures blended in one GDI
 * buffer and painted into the surface window. Used for time-of-day packs,
 * where the picture is always exactly the light of the current moment. */
#ifndef STILL_H
#define STILL_H

#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Still Still;

Still *still_new(HWND window, int width, int height, char *error,
                       int cap);
void still_free(Still *still);

/* Makes sure `base` and `over` are loaded (only changed files are decoded).
 * `over` may be NULL. Returns 0 on a decode error. */
int still_set(Still *still, const char *base, const char *over,
                 char *error, int cap);
/* Composites base with over at `weight` and paints the window. */
void still_render(Still *still, double weight);
/* Writes the last composite as a PNG, for inspecting a pack without a
 * desktop (the session can be locked, or the surface hidden). */
int still_save_png(Still *still, const char *path, char *error, int cap);
int still_ready(const Still *still);
const char *still_base(const Still *still);

#ifdef __cplusplus
}
#endif

#endif
