# ADR-3147: A model's material takes a height map, drawn with parallax occlusion mapping and self-shadowing

Status: accepted

## Context

Designer writes `<name>_height.png` by default, Sampler writes one from a photo, and the Enchanted Forest brief wants
bark, rock and forest floor to read with depth up close. The engine dropped every height map: a surface's relief reached
the screen only through its normal map, which bends the light but moves nothing, so a grazing view of bark reads as a
printed photograph of bark.

What was there to build on:

- `material.set_textures` and the gltf node's `materialTextures` key (ADR-3110): the door every lane's maps already come
  through, one undo step, saved, copied by Save As.
- glTF has no height slot. The draft Khronos displacement extension is written by nothing we use, so reading it buys
  nothing yet.
- WebGPU on Metal has no tessellation stage. Displacing vertices helps only meshes that are already dense, and every
  pass that draws them (prepass, shadow views, velocity, the path tracer) would have to displace identically.
- The lit shader is shared by entities, the procedural scatter and SDF surfaces; specialised variants (ADR-1815) compile
  out what a frame does not use.

Options weighed (the plan, `131-height-maps/01-plan.md`): parallax occlusion mapping; vertex displacement of dense
meshes; displacement baked into the mesh offline; reading height from glTF. Parallax is the one that gives every UV'd
mesh depth at grooves-and-pebbles scale with no new triangles and no new dependency. Baking into the mesh is already
possible in the art lane (Blender's Displace modifier before export) and is the right tool for outlines, which parallax
cannot change; the skills now say so.

## Decision

- **The key.** `materialTextures.<material>.height: {"asset": file}` and `heightDepth` (metres from the map's white to
  its black; default 0.02, 0 to 0.5). Metres rather than a unitless scale: the shader derives the surface's metres per
  UV per pixel from the screen derivatives of position and UV, so the depth means the same whatever the tiling
  (`uvScale` included). The map is decoded linear (`Material::heightTexture`, `Material::heightDepth`). A terrain's
  ground and rock refuse both keys in plain words (their triplanar march is milestone 2). `material.set_textures` takes
  `maps.height` and `heightDepth`, answers with the depth, lists them in `scene.get_node` and `material.list`, and warns
  when the material is cut out or see-through. The scene schema types the gltf node's `materialTextures` (every slot,
  `uvScale`, `normalConvention`, `height`, `heightDepth`; an unknown key in a set is refused, as the reader does).
- **The shader** (`pbr_shade.wgsl`, `parallaxMarch` and `parallaxShadow`):
  - the view ray is walked down into the relief in up to `object.height.y` steps (a quarter of them looking straight
    down the normal), and the last step above and first below are intersected as two straight lines;
  - every map of the material (colour, ORM, normal, emissive, occlusion) is read at the hit, with the unshifted UV's
    gradients, so mip selection follows the surface rather than the march's steps;
  - the slide is limited at grazing views (the ray is taken no flatter than nv = 0.25), and the effect fades out as its
    depth falls under a pixel (`smoothstep(0.33, 1, depth / pixel footprint)`), where it is invisible and would cost;
  - self-shadowing: from the hit, a climb toward each of the first two directional lights in `object.height.z` steps;
    relief above the climb blocks in proportion to how far above, less along the climb (soft edges);
    `ShadeContext::heightShadow` carries the two amounts to the directional light loop, which is unchanged where they
    are zero.
- **Gates.** Texture-mask bit 32, set by the renderer only when `rendering::heightMarched` holds: the map is on the GPU,
  the depth is above 0, the material is opaque and lit, and the tier's step count is above 0. In the shader also the
  Full material tier and the non-stylised path. All uniform per draw, so the derivatives stay in uniform control flow,
  and a draw without the bit reads its maps exactly as before. A new lit feature, `LIT_HEIGHT` (bit 9), so a frame with
  no height-mapped draw compiles the march out of its specialised variant.
- **The ladder** (`QualitySettings::parallaxSteps`, `parallaxShadowSteps`): Preview 0/0 (drawn flat with the normal map,
  as Preview already skips the contact march), Realtime 12/6, High 24/12, Offline 48/24; at most 64/32. Arms
  `noparallax` and `noparallaxshadow` for A/B measurement. The live ladder's material tiers turn it off with the rest of
  the Full tier's work.
- **Opaque only.** A cut-out's edges are decided in the depth prepass, which does not march; marching only the lit pass
  would cut different pixels from the ones the prepass kept.
- **Depth, shadows, velocity are the mesh's.** No pixel depth offset: writing depth from the fragment shader would turn
  off early depth rejection for those draws and make the prepass, the shadow views and the lit pass disagree. The
  velocity target keeps the geometry's motion (the surface does not move; only where its maps are read). The march
  reads only this frame's camera, geometry and textures, with no history and no frame-dependent noise: seek and play
  produce the same frame.
- **Path tracer.** `heightTexture` and `heightDepth` are `Degraded` in the coverage table, and a frame with a
  height-mapped material reports "height-mapped material": traced as the flat surface with its normal map.
- **Bindings.** Material group binding 12 is the height map (white when absent); `ObjectUniforms` gains `height`
  (656 bytes with the tree-sway rows, inside the 768-byte slot; the Draft city batch slot pads 7 rows), mirrored in `common.wgsl`.
- **Skills.** art-handoff (the file, the depth by surface, opaque only, outlines are the mesh's), art-apps (the slot in
  chains 4, 5 and 8), designer-, sampler- and painter-authoring, and the art role's text.

## Cost

Measured on this machine (Apple M2 Max, Dawn on Metal), 1920 x 1080, a height-mapped plane filling the frame at a
grazing view, one directional light, the scene pass from the frame timeline (median of 40 frames after 15 warm-up):

| Tier | Normal map only | With the height map | Difference |
|---|---|---|---|
| Realtime (12 steps, 6 shadow) | 9.45 ms | 11.14 ms | +1.7 ms (+1.4 without self-shadowing) |
| High (24, 12) | 9.93 ms | 13.91 ms | +4.0 ms |
| Offline (48, 24) | 9.80 ms | 11.20 ms | +1.4 ms |

The least of three medians, the arms interleaved (`[.perf][height-maps]` in `tests/rendering/test_set_textures_gpu.cpp`),
on a night the GPU queue and the CPUs were shared with other work: read the differences to about 1 ms. High above
Offline is not explained by the step counts (Offline marches twice as many) and was not chased; the march's own
early-outs (a hit in the first steps on most of the surface) make its cost depend more on the relief than on the
ladder. This is the worst case: every pixel of the frame marches at a grazing angle. A surface covering a fifth of the
frame costs about a fifth of it, and the distance fade removes it where its depth spans under a pixel (about 25 m away for 2 cm of relief at 1080p and a 50 degree lens).

## Consequences

- Bark, rock, cobbles and forest floor on a UV'd model read with depth up close, from one extra map and one number.
- Outlines do not change, and nothing else reads the relief: shadow maps, contact shadows, fog and ambient occlusion see
  the flat mesh. A deep `heightDepth` on a thin object shows its flat edge.
- Not done (milestone 2): the terrain's ground and rock (triplanar march, or a height blend between them); procedural
  mesh nodes and scatter instances (the gate is in the shared shader; the key is not on those nodes); pixel depth
  offset for hero close-ups; Painter's height export; 16-bit height maps; the path tracer reading height; the Draft
  view turning the march down (today the Draft view leaves it at the tier's count).

## Proof

- `tests/unit/test_material_set_textures.cpp` (CPU, `[height-maps]`): the key reaches the material linear with its depth
  and the 2 cm default, writes back as given; out-of-range, mistyped and terrain keys are refused in plain words; the
  tool sets the map and the depth, reports them, keeps the map when only the depth changes, offers `height` for a
  misspelt slot, and a terrain refuses it.
- `tests/unit/test_material_optics.cpp` (CPU, `[height-maps]`): `packHeight` packs zero for every reason to draw flat and
  the tier's counts otherwise, clamped; the ladder only rises Preview to Offline; the
  path tracer reports the material degraded.
- `tests/rendering/test_set_textures_gpu.cpp` (GPU, `[height-maps]`): a uniformly black height map sinks a red-green
  edge to where the geometry puts it (within 2 px of the projected point at the predicted depth) and changes nothing
  above the ground; depth 0, the Preview tier and the flat frame are hash-identical; a grazing sun darkens a ridged
  surface by its own relief; a cold second renderer draws the identical frame.
