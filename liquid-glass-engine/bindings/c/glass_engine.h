#ifndef GLASS_ENGINE_H
#define GLASS_ENGINE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct GlassEngine GlassEngine;
typedef struct GlassScene  GlassScene;

typedef unsigned long long GlassId;
typedef unsigned long long GlassContainerId;

typedef struct { float x, y, w, h; } RectC;
typedef struct { float r, g, b, a; } Color;

typedef struct {
    unsigned int width;
    unsigned int height;
    float        scale;
} GlassEngineDesc;

typedef struct {
    RectC frame;
    int   preset;        /* 0 regular 1 clear 2 tinted 3 identity 4 clear_bar */
    int   interactive;
    unsigned long long container;  /* 0 = none */
    int   z;
} GlassDesc;

typedef struct {
    unsigned int width;
    unsigned int height;
    float        scale;
    int          content_changed;
    float        frame_time_ms;
    void        *content;
    void        *target;
} FrameDesc;

typedef struct {
    int   theme;             /* 0 auto 1 light 2 dark */
    float transparency;
    int   reduce_transparency;
    int   increase_contrast;
    int   reduce_motion;
    float light_angle_deg;
    int   performance;       /* 0 quality 1 balanced 2 low */
    unsigned int max_blur_px;
    int   idle_render;
    int   glass_on_glass;
    int   adapt_to_content;
} EngineConfigC;

typedef struct {
    int has_preset;
    int preset;
    int has_z;
    int z;
    int has_interactive;
    int interactive;
    int has_text_hint;
    int text_hint;
    int has_shape;
    int shape_kind;          /* 0 rounded 1 circular 2 capsule 3 glyph */
    float shape_radius;
    float shape_smoothing;
    unsigned long long shape_glyph_id;
} ElementConfigPatchC;

typedef struct {
    int reduce_transparency;
    int increase_contrast;
    int reduce_motion;
    int color_scheme;        /* 0 light 1 dark */
    float transparency;
} AccessibilitySnapshotC;

/* lifecycle */
GlassEngine *glass_engine_create(const GlassEngineDesc *desc);
void        glass_engine_destroy(GlassEngine *e);

/* config */
int glass_engine_set_config(GlassEngine *e, const EngineConfigC *cfg);
int glass_engine_set_accessibility(GlassEngine *e, const AccessibilitySnapshotC *snap);
int glass_engine_recommended_performance(GlassEngine *e);
int glass_engine_auto_quality(GlassEngine *e, float frame_time_ms);

/* scene */
GlassScene *glass_scene_create(GlassEngine *e);
void       glass_scene_destroy(GlassScene *s);
GlassContainerId glass_scene_add_container(GlassScene *s, float spacing, int z);
GlassId         glass_scene_add_glass(GlassScene *s, const GlassDesc *d);
void            glass_scene_set_frame(GlassScene *s, GlassId id, RectC frame);
void            glass_scene_remove(GlassScene *s, GlassId id);
int             glass_scene_update(GlassScene *s, double dt);
int             glass_scene_set_config(GlassScene *s, GlassId id, const ElementConfigPatchC *patch);

/* render */
int glass_render(GlassEngine *e, GlassScene *s, const FrameDesc *f);
int glass_render_layers(GlassEngine *e, GlassScene *s, const FrameDesc *f, int z_from, int z_to);

/* errors */
size_t glass_last_error(char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* GLASS_ENGINE_H */