# ADR-3165: A normal map's frame does not switch with distance

Status: accepted

## Context

A walk-on render of a stone bridge (1920x1080, 60 fps, a low dawn sun) showed the parapet's stone "moving" as the camera
passed, and between frames 863 and 864 a band of it visibly jumped. Calmer normal and roughness maps, removing the height
maps, sun and contact shadows on or off, and higher roughness changed nothing.

What was measured, rendering frames 860 to 868 of a copy of the project:

- **Deterministic.** Two passes of the same range are byte-identical, and seek and play agree; nothing changes between
  frames but the camera.
- **Not the texture pipeline.** Offline renders never use the compressed textures (ADR-3124 keeps them to the viewport);
  the jump is unchanged at 1x anisotropy, with the maps read at mip 0 only, and with every post pass, the volume, water,
  transparency, AO, contact shadows, PCSS and the sun's shadow map off, and with the wind off.
- **Not the geometry.** Depth, object id and UV are continuous across the band; the parapet mesh has no overlapping or
  coplanar faces.
- **The normal map alone.** With a grey base colour and the bridge's own normal map the band is there; with its base
  colour and a flat normal map it is not. The shaded normal, and the tangent of the frame it is decoded in, both change
  across one line, and the line moves the opposite way to the surface: it is not in the asset.

The cause: `cotangentFrame` (shaders/pbr_shade.wgsl) builds the normal map's frame from screen derivatives and falls back
to a frame built from the position gradient alone when the UVs have no gradient (a procedural mesh's constant UV). The
test for "no gradient" was `max(|t|^2, |b|^2) < 1e-12`, and that quantity is (metres per pixel x UV per pixel)^2: it falls
with the square of the pixel's footprint. The stone, at 2048 texels for about a quarter of a UV per metre, crossed it at
about two metres from a 1080p camera. Every pixel nearer than that read the normal map in the fallback frame, whose
tangent is the screen's x and has nothing to do with the map's, so its tilt pointed elsewhere; under a sun 7 degrees up a
few degrees of tilt is most of the light. The line sat at a constant distance from the camera and swept the stone as it
moved, which is the slide, and the band that changed between 863 and 864 is where it crossed.

The same frame's `inverseSqrt(scale + 1e-12)` shortened the frame, and the bumps with it, by distance on the same pixels.

## Decision

- **Degenerate is judged against the gradients, not a constant.** The fallback is taken only when the UV gradient is
  under the UVs' own float precision (`|duv|^2 <= (1e-6 max(|u|, |v|, 1))^2`: a constant UV, whose interpolation leaves
  only rounding) or the frame is vanishing next to the gradients it was built from (`scale <= 1e-8 |duv|^2 |dp|^2`: UVs
  collapsed to a line). Both sides scale alike with the footprint, so the choice no longer depends on distance or output
  size.
- **No epsilon in the normalisation:** `inverseSqrt(scale)`, which the guard keeps positive.
- Nothing else changes: the frame is still the per-pixel cotangent frame, so a procedural mesh with a constant UV still
  gets the position-gradient frame.

### Not done

- **The mesh's own tangents.** The bridge's glTF carries MikkTSpace tangents, which a baker's normal map is encoded in; the
  per-triangle derivative frame differs from them by 0.3 degrees median, 4.3 at the 90th percentile and 8.4 at the 99th on
  its parapet. Small next to this defect, and reading them would grow every mesh vertex and every vertex path. A
  follow-up if a baked map shows faceting at a triangle edge.

## Proof

- `tests/rendering/test_tangent_frame_gpu.cpp` (`[tangent-frame]`): a long floor whose U runs along the view, a normal map
  tilted along U and a low light along the view, walked up 4 cm and down 3 cm a frame for six frames:
  - the two tilts (towards and away from the light) light differently on every floor row, at least 1.6 to 1 (1.84
    measured), so no row is read in the fallback frame (before the fix: 1.0 on the near rows);
  - no edge across the floor in any frame: largest step between neighbouring rows under 0.03 (0.0002 measured; 0.136
    before);
  - consecutive frames agree: largest change of one row under 0.03 (0.0002 measured; 0.135 before);
  - the same frame from two fresh renderers is byte-identical.
- The bridge frames 860 to 868: the motion-compensated residual in the noted region, 99th percentile, between 863 and
  864 fell from 14.7 to 3.5 levels, and the band and the dashed line before it are gone; the frame changes only on the
  near parapet stones.
