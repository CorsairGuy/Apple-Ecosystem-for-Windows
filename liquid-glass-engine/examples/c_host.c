#include <stdio.h>
#include <stdlib.h>

/* Minimal declarations matching glass-platform-windows C ABI */
typedef struct GlassEngine GlassEngine;
typedef struct GlassScene GlassScene;
typedef unsigned long long GlassId;
typedef unsigned long long GlassContainerId;

typedef struct { int x, y, w, h; } RectI; /* unused */

typedef struct { float x, y, w, h; } RectC;
typedef struct { float r, g, b, a; } Color;

typedef struct {
    unsigned int width;
    unsigned int height;
    float scale;
} GlassEngineDesc;

typedef struct {
    RectC frame;
    int preset;
    int interactive;
    unsigned long long container;
    int z;
} GlassDesc;

typedef struct {
    unsigned int width;
    unsigned int height;
    float scale;
    int content_changed;
    float frame_time_ms;
    void *content;
    void *target;
} FrameDesc;

GlassEngine *glass_engine_create(const GlassEngineDesc *desc);
void glass_engine_destroy(GlassEngine *e);
GlassScene *glass_scene_create(GlassEngine *e);
void glass_scene_destroy(GlassScene *s);
unsigned long long glass_scene_add_container(GlassScene *s, float spacing, int z);
unsigned long long glass_scene_add_glass(GlassScene *s, const GlassDesc *d);
void glass_scene_set_frame(GlassScene *s, unsigned long long id, RectC frame);
int glass_scene_update(GlassScene *s, double dt);
int glass_render(GlassEngine *e, GlassScene *s, const FrameDesc *f);
size_t glass_last_error(char *buf, size_t cap);

int main(void) {
    GlassEngineDesc desc = { 640, 480, 1.0f };
    GlassEngine *eng = glass_engine_create(&desc);
    if (!eng) {
        char buf[256]; glass_last_error(buf, sizeof(buf));
        fprintf(stderr, "engine create failed: %s\n", buf);
        return 1;
    }
    GlassScene *scn = glass_scene_create(eng);
    if (!scn) { fprintf(stderr, "scene create failed\n"); return 1; }

    GlassDesc g1 = { .frame = {10,10,100,60}, .preset = 0, .interactive = 1, .container = 0, .z = 0 };
    GlassDesc g2 = { .frame = {130,10,100,60}, .preset = 1, .interactive = 0, .container = 0, .z = 1 };
    GlassDesc g3 = { .frame = {250,10,100,60}, .preset = 2, .interactive = 0, .container = 0, .z = 2 };
    GlassId a = glass_scene_add_glass(scn, &g1);
    GlassId b = glass_scene_add_glass(scn, &g2);
    GlassId c = glass_scene_add_glass(scn, &g3);
    printf("added glasses: %llu %llu %llu\n", a, b, c);

    FrameDesc f = { 640, 480, 1.0f, 1, 0.0f, NULL, NULL };
    int r = glass_render(eng, scn, &f);
    printf("render result: %d\n", r);

    /* idle: should return 0 (not animating) once springs settle (~50 frames) */
    int animating = 1;
    for (int i = 0; i < 60 && animating; i++) {
        animating = glass_scene_update(scn, 1.0/60.0);
    }
    printf("animating after idle updates: %d\n", animating);

    glass_scene_destroy(scn);
    glass_engine_destroy(eng);
    printf("OK\n");
    return (animating == 0) ? 0 : 2;
}
