# ADR-3330: Shader layers read scene depth

Status: accepted

## Context

A shader layer could read the picture and not where anything in it is, so a glow could not go behind an object, a ring could not run along the ground and mist could not thicken with distance. The
engine has a linear depth target, but it is resolved only when something asks for a depth prepass. Using it would mean forcing a prepass, which changes other passes that look at whether one ran.

## Decision

A header key, `"DEPTH": true`. Only then does the generated module declare the depth texture, a camera uniform and the functions `sceneDistance`, `scenePosition`, `sceneRay`, `sceneIsSky`,
`sceneProject` and `sceneHidden`, after every other binding. The module of any other layer is the same text as before, so its picture is too.

The layer reads the scene's own depth buffer. The scene pass always stores it, it is always sampleable and never multisampled, it has the picture's size at every quality level and supersampling factor,
and nothing writes it between the scene and the late layers. Signed-distance, traced and environment passes and bands cut for the GPU guard all store into it. No prepass is added.

Distance comes from the projection's own mapping (ADR-1870) and position from the camera's basis (ADR-1807), not from an inverse matrix, so neither adds an error far from the origin. What remains there is the rasteriser's own depth error: 7 km out, positions of things within 20 m were up to 4 cm off.

- Edges: the nearest texel, never filtered. An averaged depth is a distance nothing is at, and draws a halo.
- Sky: depth 1, `sceneIsSky`, a distance of 1e7. A portal's crossing writes depth 0 because the other world is the whole picture; that is sky too.
- Hidden points: `sceneHidden` compares with the farthest of the four pixels round the point, because on a surface seen edge-on one pixel can span metres and a point on it would flicker. Its least
  margin is 0.2% of the distance, with a soft edge as wide again, and does not depend on the resolution. Something thinner than two pixels does not hide a point.
- Background layers draw before geometry. The tools refuse one with the key. A file opened that way draws, sees sky everywhere and logs why.
- Order: post layers run before the temporal effects, late ones after, and depth of field and motion blur after both, as before.

`shader.check` probes such a layer against a stand-in depth picture, so the reads count in every limit, and times it once more without to report what they cost. The preview reads the open scene's depth.

## Consequences

What writes no depth is not seen: blended surfaces, water, most particles, ribbons, clouds and fog. The agent's text says so. Water is the one likely to be missed, because rings then follow the bed; an
answer for the water's surface is a possible follow-up. Distortion moves the picture and not the depth.

The names are reserved only in a layer with the key. A body that uses one without the key is refused with the line and the fix.
