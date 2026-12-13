#ifndef APPLE_CLOCK_ENGINE_H
#define APPLE_CLOCK_ENGINE_H

#include <d3d11.h>

typedef struct ClockEngine ClockEngine;

ClockEngine *clock_engine_create(void);
int clock_engine_draw(ClockEngine *engine, ID3D11Texture2D *target, int width,
                      int height, double time);
void clock_engine_warm(ClockEngine *engine, int width, int height);
void clock_engine_destroy(ClockEngine *engine);

#endif
