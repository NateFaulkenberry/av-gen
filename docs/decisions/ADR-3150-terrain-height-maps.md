# ADR-3150: A terrain's ground and rock take height maps: rock meets ground by height, and the ground is marched from above

Status: accepted

## Context

ADR-3147 gave a model's material a height map and left the terrain for this milestone. A terrain's ground is a
generated material program (ADR-3120): two tileable sets, `ground` and `rock`, read triplanar with hex anti-tiling, rock
crossfaded in by slope alone. For a forest floor that crossfade is the weakness: moss dissolves into rock evenly, and on
flat ground rock cannot appear at all. The program may make at most 4 texture reads and the ground already uses them;
one read is up to 3 planes x 3 hex reads.

The plan (`131-height-maps/02-terrain-plan.md`) weighed four options: a height blend of rock into ground; triplanar
parallax (every march step a full triplanar, hex-tiled read of both sets, ~18 samples); parallax on the projection from
above only; vertex displacement (terrain vertices are 0.5 to 2 m apart, far coarser than the relief).

## Decision

- **Keys.** On a terrain's `materialTextures` sets: `height` (`{"asset": file}`) and `heightDepth` (metres, default
  0.02, at most 0.5) on `ground` and `rock`; on `rock` also `cover` (0..1, default 0) and `blendSoftness` (0.01..1,
  default 0.15). A set's height map needs its `baseColor` (refused in plain words otherwise). Height maps do not count
  against the 4-map budget. `material.set_textures` takes and reports them, `scene.get_node` lists them, and
  `document.schema` now types a terrain's `materialTextures` (closed, as the reader is).
- **The height rides in the colour map's alpha.** `MaterialTexture::alphaPath`: at the program-texture table the height
  map's grey is written into the colour image's alpha, at the larger of the two sizes (each resampled bilinearly,
  wrapping), so a fine height map under a small colour map keeps its detail; the key carries the alpha's path, so the same colour map with another height is another image. The colour read the program already makes
  returns the height: the blend costs no texture read.
- **The blend.** The generated ground's rock mask becomes `heightBlend(groundHeight, rockHeight, cover + (1 - cover) x
  smoothstep(slope), blendSoftness)` (ADR-036's operator): where the mask is partial, rock shows where it stands above the
  ground. A set without a height map is flat at mid-grey. It is the material, so it is drawn at every tier, Preview and
  Draft included. With no height map and `cover` 0 the generated program is op for op the one before this.
- **The relief and its march.** The program carries a `MaterialRelief` (the colour ops whose alpha is height, both
  depths, the slope range, cover and softness), packed into three new header rows of `MaterialProgramGpu` (160 bytes,
  was 112). Before the program runs, `materialReliefMarch` (material.wgsl) walks the view ray into the blended relief
  using only the projection from above, read exactly as the colour op reads it (tile, hex anti-tiling, the footprint's
  mip), and the program then reads all its maps at the point the ray met (`ctx.worldPosition` shifted in the surface's
  plane). Faded in from where the depth spans 2 pixels to 6 (tighter than a model's third of a pixel: a terrain reaches
  the horizon and its centimetres read as relief only near the camera; 3 cm is full within about 6 m at 1080p and gone by
  about 17 m, 8 cm within 15 m and by 46 m), with fewer steps as it fades, and as the ground steepens (the top projection's triplanar weight
  from 0.9 down to 0.6: gone by about 45 degrees, where the side projections and the mesh carry the shape). The slide is
  limited at grazing views as ADR-3147's is. Self-shadowing toward the first two directional lights is the same climb
  (`materialReliefShadow`) into `ShadeContext::heightShadow`.
- **Gates.** Texture-mask bit 64, set by the renderer on a draw whose program has a relief that `reliefMarched` allows
  (a depth above 0, programs on, the tier's steps above 0); the ObjectUniforms `height` lane carries the deepest depth and
  the step counts (`packRelief`), so `LIT_HEIGHT` compiles it in only for a frame that has one. In the shader also the
  Full material tier, the non-stylised path and `MAT_PROGRAM_TEXTURES`. The march's reads name their mip, so it needs no
  uniform control flow.
- **Ladder** (`QualitySettings::reliefSteps`, `reliefShadowSteps`; a terrain step reads two layers, each up to three
  hex reads, so it has its own): Preview and Realtime 0/0 (the blend only), High 12/4, Offline 24/12. Arms `norelief`
  and `noreliefshadow`. Realtime was planned to march (8, then 6, then 4 steps); every version measured over the 1.5 ms
  live budget (see Cost), so the live view draws the height blend, which is most of the look on a forest floor, and the
  relief is drawn where a frame can afford it: the High reference picture and final renders.
- **Draft view.** A new Draft feature, `heightMaps` ("Height maps"), default Reduced: a model's march at most 8 steps,
  a terrain's at most 4, no self-shadowing on either (so it acts at High and Offline; Realtime does not march a
  terrain). Full in Full, so a Full frame is unchanged.
- **Stride guard.** A unit test lays out every struct in every shader that holds an `ObjectUniforms` member (today the
  Draft city's `BatchObjectSlot`) and requires exactly `SceneRenderer::kObjectStride`, and any shader's own
  `ObjectUniforms` to be the C++ size. ADR-3147 had to fix the batch slot's padding by hand.
- **Seek = play.** The blend and the march read this frame's camera, geometry and textures only; nothing is carried
  between frames and nothing depends on the frame number.

## Cost

Measured on this machine (Apple M2 Max, Dawn on Metal), 1920 x 1080, a 200 m flat forest floor (generated 2048 maps:
ground colour + normal + height, rock colour + normal + height, cover 0.25, anti-tiling 0.6), one sun, the scene pass from
the frame timeline, the least of three medians of 40 frames, the arms interleaved (`[.perf][terrain-relief]` in
`tests/rendering/test_set_textures_gpu.cpp`). Two views: **walk** (eye 1.7 m, looking ahead: the ground is the lower 60
percent of the frame, most of it beyond the fade) and **fill** (looking down 2.5 m ahead: every pixel near enough to
march, the worst case).

| | walk | fill |
|---|---|---|
| Realtime, no height maps | 11.82 ms | 17.60 ms |
| Realtime, height blend (what Realtime draws) | 12.52 (+0.7) | 18.77 (+1.2) |
| Realtime + a 4-step march (rejected) | 13.70 (+1.9) | 22.84 (+5.2) |
| High, no height maps | 13.05 | 17.80 |
| High, marched 12, no shadow | 14.19 (+1.1) | 21.95 (+4.2) |
| High, marched 12 + 4 to the sun | 17.25 (+4.2) | 27.39 (+9.6) |
| Offline, no height maps | 12.35 | 18.17 |
| Offline, marched 24 + 12 to the sun | 26.09 (+13.7) | 39.62 (+21.5) |

The blend's cost is the interpreter's four more ops (two swizzles, the height blend, the cover's remap): ADR-050 measured
an interpreted op at about 0.26 ms over a frame-filling surface. The march's cost is its reads: each step reads both
sets with hex anti-tiling, up to six samples. Self-shadowing is the dearest part (High's 4 steps toward the sun cost
more than its 12 view steps), which is why High marches so few. The machine was shared with other agents' builds and
suites while this ran; read the differences to about 0.5 ms.

## Consequences

- A forest floor shows stones through the moss where the stones' map is high, with crisp or soft edges, and its lumps
  and stones read with depth up close; rock comes onto a slope as rock does, its tops first.
- Cliffs (side projections) are not marched; their shape is the mesh's. Shadow maps, contact shadows, fog and ambient
  occlusion see the flat terrain, as on models.
- Not done: triplanar parallax, pixel depth offset, procedural and scatter nodes, Painter's height export, 16-bit height
  maps, the path tracer reading height (program textures are already unsupported there).

## Proof

- `tests/unit/test_material_set_textures.cpp` (`[height-maps]`): a terrain's height maps ride in the colour maps (the
  composed image's alpha is the height, at the larger size), the blend ops and the relief are generated and packed, the keys
  write back; with no height map the program is op for op the old one; refusals (height without colour, rock keys on
  ground or on a model, out of range, a misspelt key); the tool sets, reports and refuses; the schema types the keys.
- `tests/unit/test_material_optics.cpp`: `packRelief` is zero for every reason not to march and clamps; the terrain
  ladder only rises and never exceeds a model's steps.
- `tests/unit/test_renderer_layout_guards.cpp`: the object slot guard, and the header's new offsets.
- `tests/rendering/test_set_textures_gpu.cpp` (`[height-maps][terrain]`): on flat ground with cover 0.5 rock takes the
  half where its map is white and ground the half where it is black (without heights an even mix, without cover all
  ground); a black ground map sinks a colour edge to where the geometry puts it; depth 0, the march off, Realtime and Preview are
  hash-identical; a grazing sun darkens the grooves; Draft lists the feature, turns the march down and Full comes back
  bit-identical; a cold renderer draws the identical frame. `tests/rendering/test_draft_view_gpu.cpp` counts the new
  declaration.
