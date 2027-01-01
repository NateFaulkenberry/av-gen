# ADR-3461: lightning casts shadows and flashes the sky

Status: Accepted (built; cost and pictures not yet measured)

## Context

A Lightning strike lit the world with one unshadowed point light from the effect pool: it shone through walls, threw no
shadow, and left the sky and clouds dark behind the bolt.

## Decision

- **Shadows.** Each of the two strongest flashes of a frame gets one perspective shadow view, aimed straight down from the
  light, 150 degrees across, faded out toward its edge. The view depends on the flash alone, never on the camera, so its
  shadows do not swim. A six-face cube was rejected: six views do not fit beside the sun's cascades, which would drop to
  two at every strike. The two views are extra (`kFlashShadowViews`, after the scene's eight), and their atlas layers are
  made as soon as a scene has a lightning effect that casts, so nothing is made at a strike. The map is drawn in every
  lit frame of a strike, so live, scrub and offline agree and moving things cast where they are.
- **Sky flash.** The frame carries one flash colour and direction, on the strokes' own curve: added to the sky (built-in
  and pictures), to real clouds where their layer is laid over the picture (their history cannot smear it), to the fog
  colour far things fade to, to the ambient light on surfaces and to what water mirrors.
- **Both on by default**, for existing scenes too. Each Lightning effect has `castsShadows` ("Casts shadows") and
  `skyFlash` ("Sky flash", 0 = none). A scene without lightning gets no views and a zero flash.

## Consequences

- Beyond about 70 degrees from straight below a flash, and above it, its light is unshadowed as before.
- A sky painted by a project's own shader layer does not brighten; nor do particles' own unlit colour.
- The clouds' sun shade does not apply to a flash's light.
- The shadow uniform block holds ten views (848 bytes); the instance cull tests ten.
- Flash rate: a strike pulses once per stroke (first plus `restrikes`). The presets give at most three pulses in a
  second (Storm Strike: three within 0.34 s, every 2.7 s). A fast trigger or four restrikes can give more.
