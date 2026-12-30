# ADR-3377: A facet turned away from the light has no contact shadow of its own

Status: accepted. Changes the contact march of ADR-034 for meshes whose normals are not their triangles' normals.

## Context

Boulders in a cave had dark, saw-toothed edges between their lit and their shaded side. They came and went as the camera
moved, and were worse in a final render than in the preview.

The boulders are coarse meshes with smooth normals. Near the edge of the lit side a triangle can be turned away from the
light while its smooth normal still catches it. The shader lights that triangle. The contact march then starts on it, goes
towards the light, which is into the boulder, and finds the boulder in the depth buffer at once. So whole triangles go dark
next to lit ones: teeth in the shape of the mesh. Emulated for one light of that shot, such triangles lost 51% of the light
at 12 steps and 66% at the final render's 24. Triangles that face the light lost under 1%.

The march had a second false find. Far flat ground under a low sun was covered in dark dots, in the pattern of the march's
jitter. The depth buffer holds one depth for a whole pixel. On ground seen at a shallow angle the depth half a pixel away
differs by more than the quarter step that makes a find, so the ground found itself.

## Decision

The march's result counts as far as the triangle itself faces the light (`contactFacing`): not at all where it is turned
away, and in full once its cosine to the light is half of its smooth normal's. The triangle's normal comes from the screen
derivatives of the position. A marched surface has no triangles and is as before.

The measure is relative on purpose. A fade on the triangle's angle alone also cleared the teeth, but it took a quarter of
the true contact shadows with it, and most from flat ground under a low light, which is where they are needed. Against the
smooth normal, 98% of them stay.

A found point counts only if it stands above the triangle's plane, by the same quarter step. The point is put where the
found pixel's centre is, not where the ray is: that is where its depth was taken. This clears the dots. It does not replace
the first rule. Alone it left dark splinters on the boulders, whose other triangles do stand above the plane of a turned one.

Renders and stills only. The live view keeps the march it had, teeth and dots included. Both rules sit in the lit pass, and
there they cost more than a live frame has for them: at High and 1080p, 0.6 ms on open sand and 1.0 ms in the cave at
Realtime, against a limit of 0.2 ms. Other forms of the same test cost more, up to 1.6 ms, and even a test that never
rejected anything did. So `kForRender` in `shaders/shadows.wgsl` is a constant, false as written, and the live shader compiles
without any of it. `gpu::ShaderLibrary::forRenders` hands out the shaders with it true, and `RenderJob` and the two still
renderers draw with those.

## Consequences

- At the edge of a boulder a render or a still can differ from the live view.
- Renders no longer share the lit pass's compiled pipelines with the live view. The first render of a scene on a machine
  compiles its own, and the pipeline cache keeps them after that.
- Compiling them held a window for 14 s at a cold render start. A render job stepped by a window, and the Director's
  stills, first ask for all of a renderer's pipelines without waiting for any (`rendering::RendererPrime`): a throwaway
  renderer is set up with every creation started on Dawn's workers, and what lands is kept for the device's life. It
  waits in steps, so the window goes on; nothing points into the throwaway, so a cancelled job just goes. Nothing is
  asked for during a show. A quit while they compile still waits for them, up to 20 s, as the device is released; the
  window is taken off the screen first. The longest step of a cold start is then 0.3 s, and a second render in the session starts in
  0.5 s. A runtime value in place of the constant would share the live view's pipelines and was not taken: it costs the
  live frame.

## Not done

- A triangle turned away from a light that also casts a shadow map is still dark by the map, as it should be.
- The march still misses what the depth buffer does not show.

## Tests

`tests/rendering/test_shadow_bias_gpu.cpp`, `[adr3377]`, at 12 and 24 steps with a render's shaders. All have the light ahead
of the camera, where the march goes away from the eye; with it behind there is nothing false to find.

- Coarse balls with smooth normals under a directional and a point light are as bright with the march as without.
- So are the triangles of a lumpy stone that are turned away from the light. This one fails without the first rule.
- Empty flat ground seen from low down has no pixel darkened. This one fails without the second.
- Thin posts keep the shadow at their foot, under low and high lights.
- The live view's picture is the same to the byte with both rules spoiled.
