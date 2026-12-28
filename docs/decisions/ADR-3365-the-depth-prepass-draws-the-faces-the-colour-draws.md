# ADR-3365: The depth prepass draws the faces the colour pass draws

- Status: Accepted (the owner's decision, 2026-12-28): the fix holds for every model in every scene, with no setting to
  keep the old picture; a scene it makes worse is repaired. It replaces the decision of 2026-11-27 in ADR-2177 ("keep the
  current behaviour").
- Tests: `tests/unit/test_face_culling.cpp` (`[face-culling]`), `tests/rendering/test_prepass_faces_gpu.cpp`
  (`[gpu][prepass-faces]`)

## Context

The depth prepass runs whenever ambient occlusion, refraction, glossy reflections or anything else reads the depth. It
drew both faces of every surface; the colour pass leaves out the back faces of a single-sided one. A back face nearest
the camera therefore wrote its depth, drew nothing, and hid everything behind it: a black hole. ADR-2177 found it on a
ring wound inside out. A crystal whose inner walls look inward lost its whole inside, and an art pass was made against a
picture the art tool showed and the engine could not.

The front face was also never flipped for a mirrored transform (glTF 2.0, 3.7.4: a negative determinant reverses the
winding). A mirrored single-sided mesh had its outside culled, and with the prepass was not seen at all.

## Decision

1. **One question, asked once.** `rendering::cullsBackFaces` (with `DrawItem::cullsBack` and the procedural renderer's
   `twoSided`) decides for the colour pass, the prepass and the depth lay-down of refractive surfaces. Each prepass
   pipeline has a twin that culls: entities, skinned meshes (both with and without the prepass normal), procedurals and
   their plain-mesh twin, the Draft city's batch, the refraction lay-downs. Meshed SDFs use the entities'.
2. **A mirrored draw binds the same triangles wound the other way** (`mirroredWinding`), so no pipeline needs a
   front-face variant and `front_facing` is right in every shader: a mirrored double-sided surface was lit from inside.
   The second index buffer is built the first time something is drawn mirrored. For a procedural the sign is that of the
   object, its source transform, its copies and a path run backwards, as `procedural.wgsl` already reckons its normals.
3. **Copies of which only some are mirrored** share one draw and so one winding: that object draws both faces, in both
   passes. The mirrored copies are then lit as if seen from behind; where that shows, author them as two objects.
4. **The shadow views keep drawing both faces.** A one-sided wall lit from its back stops the light, as it should; to
   cull there would open light leaks through every open mesh, and would move every shadow's edge.
5. **The path tracer** already let camera rays through a one-sided back face. It took a mirrored mesh's outside for its
   back; it now knows the mirror.

## Consequences

- A single-sided mesh wound inside out shows its far side from within, as a strict glTF viewer does, where it showed
  nothing. Only surfaces with a back face nearest the camera, and mirrored ones, change; a closed mesh wound outward does
  not. The changed examples are listed and shown before the merge.
- The slab fast path culled in both passes already. A mirrored slab object takes the general path.
- Seven more pipelines at start, two more when refraction is first used. A frame draws the same meshes; the prepass
  rasterises fewer triangles and changes pipeline where single- and double-sided surfaces alternate.
- A skinned mesh's holes (Dissolve, Growth) still show what is behind the character rather than its inside: its colour
  pipelines never drew back faces there. They were black before.
- A joint that is itself mirrored inside a rig is not told apart: the rig's entity transform decides.

## Alternatives considered

- **`FrontFace::CW` pipelines for mirrored draws.** Every lit, textured, compiled, reflective and refractive variant
  would double, for a case few scenes have.
- **Drawing mirrored objects two-sided.** Right in outline, but the outside would count as the back and be lit from inside.
- **Drawing both faces in the colour pass.** It removes the hole by painting the wall that the author made one-sided.
