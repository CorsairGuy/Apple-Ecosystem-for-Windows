# Liquid Glass: tests and minimal reproductions

Each confirmed stage has a check that fails if the transcription drifts. The
tests do not prove the iOS runtime uses that branch; they pin the recovered
code.

## 1. Recovered iOS metrics

File: `glass/tests/glass-ios-test.c`
Sources: `glass/src/glass_ios_metrics.c`, `glass/include/glass_ios_metrics.h`

Build and run (Git Bash on Windows):

```
export PATH="/c/msys64/ucrt64/bin:$PATH"
gcc -O2 -I glass/include -o /tmp/glass-ios-test.exe \
    glass/tests/glass-ios-test.c glass/src/glass_ios_metrics.c -lm
/tmp/glass-ios-test.exe
```

Last run: 29 checks, all pass.

| stage | binary address | check |
|---|---|---|
| refraction map max/min | 0x18c263234 | height is max, amount is min; weight slope |
| tagged blur distance | 0x18c0fae64 | tags 0/1/2 and 48.0 fallbacks |
| V2 neighbour scan | 0x18c0f7bd4 | later-smaller and earlier-larger first match |
| text blur packing | 0x18c105c0c | 2*radius, distances/opacities kept, opacity 1 |
| Quartz alpha differences | 0x184374890 | p0, p0-p1, p1-p2, p2-p3 |
| background blur | AIR block 299-378 | shift/radius/LOD for two distance sets |
| underdamped spring | 0x1884d5688, 0x188bdfba4 | start, settle, overshoot, bounce-0 reject |

## 2. GPU material (existing)

`wallpaper/native/tests/glass-gpu-test.c` drives `glass_gpu_draw` offscreen over
four synthetic backgrounds (`glass-gpu-*.bmp`). It exercises the same shader the
saver uses; it does not compare against iOS.

## 3. CPU material

`glass/tests/glass-test.c` covers the four presets, refraction moving the
backdrop, premultiplied output, the renderer cache, the eight interaction
states, the spring transition (bounds, delay in seconds, settlement) and the
material blend. `glass.c` now calls `glass_ios_spring_value_underdamped`, so
the metrics source has to be linked:

```
export PATH="/c/msys64/ucrt64/bin:$PATH"
gcc -O2 -DGLASS_TEST_MAIN=1 -I glass/include -o /tmp/glass-test.exe \
    glass/tests/glass-test.c glass/src/glass.c glass/src/glass_cpu.c \
    glass/src/glass_ios_metrics.c -lm
/tmp/glass-test.exe
```

Last run: 77 checks, all pass.

## 4. Not covered by this test set

- No GPU-shader comparison against the AIR blur, because the shader uses a
  different blur model (`GLASS-IMPLEMENTATION-GAP.md` §2.1).
- No EDR/SDR holding tone.
- No recovered disabled/deeplyPressed values: the states exist and are tested
  for direction, but their deltas are authored.
- No GPU timestamp query: `glass-gpu-test` prints CPU submission cost, not the
  GPU execution time of the pass.
- No pixel comparison against an iOS capture; that needs a device.

The next reproductions to add are listed in `GLASS-IMPLEMENTATION-GAP.md` §4.
