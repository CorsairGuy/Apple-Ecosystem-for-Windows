# Liquid Glass: iOS vs macOS

Both caches report OS Version 27.2 (`ipsw dyld info`). Both contain QuartzCore,
RenderBox and DesignLibrary. Only the differences are listed here; shared
addresses and formulas are in `GLASS-BINARY-RESEARCH.md`.

## 1. `GlassBackgroundFilter::render`

| | iOS | macOS |
|---|---|---|
| mangled | not recorded in this pass | `__ZNK2CA3OGL21GlassBackgroundFilter6renderEPKNS_6Render6FilterEPKNS0_5LayerERNS0_7ContextEfPPNS0_7SurfaceEPfS8_PKNS_11ColorMatrixE` |
| address | 0x184373834 | 0x18debc054 |
| status | CONFIRMED-ADDRESS | CONFIRMED-ADDRESS |

The macOS signature takes `CA::Render::Filter const*`, `CA::OGL::Layer const*`,
`CA::OGL::Context&`, a float, two `float*` out buffers and
`CA::ColorMatrix const*`. The prologue (`pacibsp` + 10 `stp` + `sub sp,#0x4f0`)
is identical to the iOS function, which strongly suggests the same routine
compiled for two ABIs (INFERENCE). Do not assume the parameter semantics match
— that mapping is PARTIAL.

The iOS mangled name was not read in this pass; only the address and body were.
Confirm it with `ipsw dyld a2s` before quoting the iOS signature.

## 2. DesignLibrary and filter keys

macOS also has a DesignLibrary. `inputInnerRefractionAmount` appears in it
(0x195fb538b) and in QuartzCore (0x18e114990, 0x18e11f9d4); `inputBlurRadius`
also appears in both. This is CONFIRMED by string search.

Whether the macOS atom IDs equal the iOS ones is UNKNOWN. Do not reuse the iOS
atom table for macOS.

## 3. UIKit bridge

macOS UIKitCore contains `filters.glassBackground.inputInnerRefractionAmount`
and `filters.glassBackground.inputBlurRadius`. CONFIRMED by string search; it
does not establish values.

## 4. Clock and text

- iOS has CoverSheetKit `CSProminentTimeView` (`_wantsGlassMaterial`,
  `setUsesGlassMaterial:`, `_attemptTimeMaterialUpdate`) and PosterKit glass
  styles. PARTIAL (previous pass).
- macOS has no CoverSheetKit clock in the same form; its glass text goes through
  DesignLibrary recipes. Which macOS recipe applies to which surface is UNKNOWN.
- tvOS-named `TVPortraitClockTextSpec` is not evidence for either platform's
  clock.

## 5. HDR / EDR

The iOS AIR exposes `inputMaxHeadroom`, `inputSDRHoldingToneEnabled`,
`inputSDRHoldingToneWhite`, `inputFaceColorMatrixMaxLuma`,
`inputFaceColorMatrixMaxLumaSDR`, `inputKeyFillHighlightSpreadSDR`. Whether
macOS uses the same path and values is UNKNOWN; the macOS metallib was not
decoded.

## 6. Accessibility and device branches

`ParametersContext.flags`, `Environment.features`, `subvariant` and the
reduced-transparency/motion branches are present in iOS DesignLibrary. The
macOS equivalents were not traced. UNKNOWN for macOS.

## 7. What Windows can reproduce safely

Only the confirmed formulas listed in `GLASS-IMPLEMENTATION-GAP.md` §4. Active
recipe, post-modifier values, composition order, EDR and the macOS ABI must not
be claimed.
