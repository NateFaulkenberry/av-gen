---
id: rendering/shadows
title: Shadows
category: Rendering
summary: Cascades, the settings that change them, and what shadow stability actually fixed.
order: 54
tags: shadows, cascades, pcss, contact, bias, stability, popping
keywords: shadows are flickering; shadow popping; shadow bias; cascade; why is my shadow blocky; contact shadows
related: rendering/lights, performance/what-costs-what, troubleshooting/rendering
features: subsystem.rendering
---

# Shadows

## Cascades

A directional light's shadow is split into up to four **cascades**: near geometry gets a small,
detailed map and distant geometry a large, coarse one. The splits follow a practical scheme
weighted towards the camera, and each cascade fits the bounding sphere of its slice of the frustum
— a sphere rather than a box, so the fit does not change as the camera turns.

The number of cascades comes from the quality tier (3 for preview and realtime, 4 for high and
offline). A composition can ask for more in the `environment` block's `shadowCascades`, for a large view; a number
below the tier's changes nothing, so a composition cannot lower its own final render. The live quality ladder and a Draft
view can still use fewer. Each cascade costs about half a millisecond.

Leave `shadowCascades`, `shadowRange` and `shadowSplitLambda` unset unless something is wrong. A far cascade's texels are
several centimetres wide, so shadows of small things are softer and thinner there, and with too few cascades one can fade
in as the camera comes closer. `shadowSplitLambda` (0 to 1) moves detail between the near and the far cascades;
`shadowRange` sets how far shadows reach, and a longer reach makes all of them coarser.

## Stability

Two things used to make shadows crawl, and both are fixed. It is worth knowing what they were,
because the symptoms are the ones people usually reach for `shadowBias` to cure:

**Shadow texels used to swim as the camera moved.** The window a cascade covers is now snapped to
its own texel grid, anchored to a rotation-only basis at the world origin. Measured over 1 mm
camera steps, drift fell from 0.68 texels a frame to 0.04, and a receiver stayed on its texel in
229 frames out of 239 where before it had managed four.

**Cascades used to switch, not blend.** Two cascades are now mixed over the last 12% of each one's
depth extent, so the boundary is a gradient instead of a line that sweeps across the ground as you
walk. This costs about half a millisecond on a dense scene at the editor's canvas, and the cost
lands in the scene pass rather than the shadow pass. It is a shader constant, not a setting, and it
does not apply to spot shadows.

## Contact shadows

Separate from shadow maps and controlled separately. `contactShadow` is **on by default** on every
light, including the types that get no map at all. It is a short screen-space march that catches
the small occlusions a 2048-pixel cascade cannot resolve — the join where an object meets the
ground.

In a render or a still the march also leaves out two kinds of false shadow. On a coarse mesh with smooth normals it is not
used where a triangle is turned away from the light, which gave dark teeth along the edge of the lit side. And it ignores
whatever does not stand above the surface it starts from, which gave dots on far flat ground. The live view still has both,
because the tests cost too much there.

Contact shadows do not survive being computed at reduced resolution. They are exactly the signal
that does not, which is why the shadow mask covers the map term and leaves the contact march at
full resolution.

## The shadow mask

At the `preview` and `realtime` tiers the directional shadow term is computed in its own
half-resolution pass and sampled by the lit pass, rather than being computed per pixel. On a dense
scene at the editor's canvas this takes about a quarter off the scene pass. It covers at most three
leading directional lights. `high` and `offline` compute it at full resolution.

A far cascade also keeps the shadows of things that stand close to a surface: in the mask at `preview` and `realtime`, in a
pass of its own (`shadowclose`) at `offline`. `high` leaves this out, because it would cost that level more than a
millisecond, so shadows of small far things can be a little lighter there than in the final render.

`--disable shadowmask` turns it off, which is the A/B to run if you suspect it.

## What to change, and when

| Symptom | Reach for |
|---|---|
| Shadows detach from their objects | `shadowBias` **down**, or contact shadows on |
| Acne — stripes across a lit surface | `shadowBias` up, a little |
| Shadows too hard | `softness` up |
| Shadows too soft or muddy | `softness` down, or a higher tier |
| A shadow that fades in as the camera comes closer | more `shadowCascades`, or a higher tier |
| A shadow boundary sweeping across the ground | already fixed; if you still see it, check the cascade count |
| No shadow at all from a point or area light | expected — see [Lights](help://rendering/lights) |
| A wide scene of small objects casts almost nothing | a known limitation; see [Rendering troubles](help://troubleshooting/rendering) |
