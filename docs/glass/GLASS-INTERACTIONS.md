# Liquid Glass: interaction states and animations

States: `idle`, `disabled`, `rollover`, `pressed`, `deeplyPressed`.
Transition kinds: `materialize`, `matchedGeometry`, `identity`.

Nothing in this file was re-read from a binary in this pass; every status below
is **PARTIAL** and comes from the earlier tracing listed in the hand-off.

## 1. State propagation (PARTIAL)

SwiftUI `Material._GlassVariant.interactionState` at 0x18b7aa160 converts its
state and calls the DesignLibrary setter 0x18c2045e8, which stores the state tag
at configuration offset 0x30. This proves propagation, not timing or per-state
values for a given recipe.

## 2. Surface-specific per-state values

The recovered numbers live in `GLASS-RECIPES.md` §3
(`ControlCenterRecipe.IdiomModifier`, `FocusBorderRecipe.Modifier`). They are
surface-specific: do not copy them into generic hover or press. For both, how
`disabled`/`deeplyPressed` reach the modifier and which output fields they write
is UNKNOWN.

## 3. Container transition (PARTIAL)

`GlassContainerTransitionPTSettings.defaultSettings` at 0x188a9c0b8 tries a
variant-specific override first; otherwise it builds
`SwiftUI.Spring(duration: 0.5, bounce: 0.3)` with `delayFactor = 0.4`,
`minDelay = 0.1`, `maxDelay = 0.2`. These are container fallback settings, not
proof that button hover/press uses the same timing.

## 4. Appearance (PARTIAL)

`GlassContainerAppearancePTSettings.defaultSettings` at 0x188a9c598 returns
`(0.2, 16, 16, 10)` — `scale`, `maxPointScale` (CGSize), `blurRadius`. This is
the container appearance effect.

## 5. Spring model (PARTIAL)

`SwiftUI.Spring.init(duration:bounce:)` at 0x1884d5688, for `0 < bounce < 1`:

```
z     = 1 - bounce
omega = 2*pi*sqrt(1 - z*z) / duration
decay = 2*pi*z / duration
```

`Spring.value(target:initialVelocity:time:)` at 0x188bdfba4 has oscillatory,
critical and overdamped branches. A cubic easing with the same duration is not
equivalent. Only the underdamped branch is implemented in
`glass/src/glass_ios_metrics.c`; the test pins it.

## 6. Transition kinds

- `materialize` constructor 0x188c3f7d0 initializes a default case; no duration
  or curve is encoded there. Geometry UNKNOWN.
- `matchedGeometry` carries an optional group identifier and max distance;
  evaluation UNKNOWN.
- `identity` has no parameters.
- `GlassContainerMorphTargetRendererEffect` conforms to SwiftUI renderer-effect
  and animation protocols; timing and geometry are UNKNOWN.

## 7. Not recovered

Generic control press/hover timings and curves; disabled/deeplyPressed values
for most recipes; the spring arguments bound to a specific transition;
materialize/matchedGeometry geometry; reduced-motion behaviour beyond branch
presence.

## 8. Windows status

`GLASS_STATE_*` exposes only idle/hover/pressed; the five-state model and the
recovered timings are not implemented. Details and consequences are in
`GLASS-IMPLEMENTATION-GAP.md` §2.5. Do not claim equivalence.
