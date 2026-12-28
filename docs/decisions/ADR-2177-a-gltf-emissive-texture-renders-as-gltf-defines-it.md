# ADR-2177: a glTF emissive texture renders as glTF defines it -- sampled as it asks, through its UV set and transform, and an audit that reads the factor

- Status: Accepted (2026-11-26), eng/emissive-texture
- Code: `rendering/scene_renderer.cpp` (`materialSamplerRef`, used by `materialBindGroup` and `materialKey`),
  `assets/gltf_loader.cpp` (`UvChannel`, `uvChannelFor`, `channelOf`, `uvSetOf`; `convertPrimitive` reads the
  channel; `textureRef` no longer warns per texture), `scene/route_liveness.cpp` (`surfaceEmits`),
  `scene/scene_types.hpp` (`TextureRef::uvSet`'s comment). No shader changes.
- Docs: `docs/api/gltf-export.md` (Emission, PBR, Winding, UV sets and texture transforms, the checklist),
  `docs/assets.md`
- Tests: `tests/unit/test_emissive_texture.cpp` (`[adr2177]`: the importer, the split channel, the route audit),
  `tests/rendering/test_emissive_texture_gpu.cpp` (`[gpu][adr2177]`), `tests/support/gltf_fixture.hpp` (textures,
  UV sets, transforms and emission in the in-memory GLB)
- Related: ADR-2178 (what the path tracer needs, and the before/after record of every shipped example)

## Context

The S8 clean-room run reported that emissive textures do not render: the art agent's three bass rings carried a cyan
seam in an emissive texture (factor (1, 1, 1), strength 4), and "a ring alone at emissiveBoost 1 and 8 gave identical
frames; at 50 only specks appeared". `gltf-export.md` listed emissive textures as supported. The owner decided that
they must render and accepted that existing projects might change.

**What was measured first, on main fa5284b8d** (one lock hold, `--composition <scene> --render`, 480x270, one frame):

| Scene | emissiveBoost 1 | emissiveBoost 8 |
|---|---|---|
| the clean-room `Bass_Ring_0.glb`, as exported | `5763a9f534952963` | `5763a9f534952963` (identical: the report reproduced) |
| the same ring with no emissive texture (factor only) | `5763a9f534952963` | `5763a9f534952963` |
| the same ring, base colour 0.8 and metallic 0 | `5763a9f534952963` | `5763a9f534952963` |
| the same ring, its U divided by 40 (UVs in 0..1) | `5763a9f534952963` | `5763a9f534952963` |
| the same ring, **every triangle's winding reversed** | `5a961fa750696a55` | `09f8d5d98f6b8bd0`: the seams glow cyan where the texture puts them |
| `alien-scout.glb` (emissive texture, factor 1, strength 25) | `0ee260ae6737c6ef` | `437cd16ce40a7414`: the eyes glow |

`5763a9f534952963` is the empty frame: **the ring was never drawn**, with or without its texture, whatever its colour.
Its triangles are wound clockwise seen from outside (the Blender script built each quad inside out) and its material
is single-sided. AV Gen's depth prepass is not culled (`createDepthOnlyPipeline`, `CullMode::None`) while the opaque
colour pass culls back faces (`LitVariant::OpaqueCull`) and tests `LessEqual`: the prepass lays down the near
surface, the colour pass culls it, and the far surface fails the depth test. A strict glTF viewer would show the far
half from inside; AV Gen shows nothing. Reversing the winding is the only change that made the ring appear, and then
its emissive texture rendered and `emissiveBoost` moved it. **So the clean room's conclusion was wrong: emissive
textures rendered on main.** The aliens' eyes (in ten shipped examples) are an emissive texture, and they glow.

What was genuinely wrong with emissive textures, found while proving the above:

1. **An emissive-only material was sampled with the default sampler.** A material has one sampler (binding 0), made
   from its base colour texture's wrap and filter, and every slot samples through it. A material with an emissive
   texture and no base colour texture (the clean-room rings; 79 materials in the local corpus, all in Neon Dreams' kit:
   its windows, garden, lamps, lanterns and condensery lights) got the default, repeating and trilinear, whatever its emissive texture's
   sampler asked: Neon Dreams' `NEAREST` window and garden maps were smeared. The GPU test's fixture asks for
   `NEAREST`: on main the black half of its texture emitted (5.2 in the emission view at boost 1, where it must be 0)
   and 1,152 pixels outside the white half changed between boost 1 and 8.
2. **The texture's `texCoord` and `KHR_texture_transform` were ignored**, with a warning per texture: an emissive map
   on `TEXCOORD_1` was sampled through `TEXCOORD_0`, and a transformed one untransformed.
3. **The route audit counted a texture as emission.** `surfaceEmits` returned true for `emissiveIntensity > 0` and an
   emissive texture even with a black factor. glTF's emission is texture x factor x strength, so that surface emits
   nothing, and a boost on it is dead; the audit called it live.

## Decision

1. **A material without a base colour texture takes its emissive texture's sampler** (`materialSamplerRef`): binding
   0 is made from the base colour texture's wrap and filter as before, or, when there is none, from the emissive
   texture's. `materialKey` hashes the same choice. No binding is added and no shader changes. Every pass that shades
   a glTF material shares this bind group (entities, skinned entities, procedural objects and their glTF parts,
   meshed SDFs), and the emission AOV, the stylised path, the toon path and every quality tier read the same
   `emissive` value, so all of them take it.
2. **One UV channel per material, read into the vertex.** A vertex carries one UV and every slot samples through it.
   The loader chooses, per material, the `TEXCOORD_n` set and the `KHR_texture_transform` its textures name (the
   extension's own `texCoord` overriding the texture info's) and, when every texture of the material agrees, reads
   that set into the vertex UV and bakes the transform into it (T x R x S, as the extension specifies), once at load.
   An emissive-only material always agrees. When the textures disagree, all of them use `TEXCOORD_0` untransformed,
   which is what every texture did before, with one warning naming the material and each slot's set. A named set the
   primitive lacks falls back to `TEXCOORD_0` with a warning. The shader pays nothing.
3. **The audit reads the factor.** A surface emits (for `node-emits-nothing`) when its intensity is positive and its
   factor is not black; the texture only localises and colours that.
4. **The contract says what is true.** `gltf-export.md`: emission is texture x factor x strength, the texture is sRGB
   (alpha unread), the factor is required (glTF's default is zero), `emissiveBoost` multiplies the result, the audit's
   rule; colour spaces for every slot; one sampler per material and which; UV sets and transforms; and the winding
   hazard above, with its cure (normals outside, or `doubleSided`).

## Rationale

- **Why not a sampler binding of its own.** It was built first (binding 12, `emissiveSampler`, read in
  `pbr_shade.wgsl`), rendered every example and measured. Its pixels were the ones the choice above gives, but it
  changes the lit shader and the material layout every glTF pipeline shares, and its cost could not be cleared: the alien
  squad's scene pass read 12.08-12.69 ms against main's 11.40-11.73 in one hold, while main alone read 12.26-12.68 in the
  next (ADR-2178). The choice above gives the same pixels for every asset on this machine, at no cost by construction:
  no material in the local corpus has a base colour and an emissive texture with different samplers (40 have both, all
  with one sampler), and no emissive-only material has another texture whose sampling the choice could move (0 found).
- Baking the channel into the vertex UV is free at draw time and follows the path every texture already used. A second
  UV stream would cost every static vertex 8 bytes (32 to 40) and a pipeline variant for a case no shipped asset has:
  the scan of every glTF that every shipped example loads found no texture on a set other than 0 and no
  non-identity transform.

## Consequences

- Projects with emissive-only materials whose map asks for another sampler change: Neon Dreams (its `NEAREST` kit),
  as ADR-2178 records with before/after images. Every other shipped example rendered bit-identical.
- A material whose base colour and emissive textures use different samplers samples both with the base colour's
  (documented; none on this machine).
- The clean-room rings still draw nothing: their winding is the defect, and it is not an emissive-texture defect. The
  contract now says so. The engine-side fix (cull the depth prepass as the colour pass culls a single-sided material,
  and flip the front face for a negative-determinant transform, which glTF requires and AV Gen does not do) changes
  what every inside-out or mirrored mesh in every project looks like, so it is its own decision, not this one's.
- A material whose textures use two UV sets samples all of them through `TEXCOORD_0`, as before, with a warning.

## Alternatives considered

- **A sampler binding for the emissive slot.** Rejected: measured above.
- **A second UV attribute** for the emissive (or every) slot. Rejected: it widens every vertex and adds a pipeline
  variant for a case no shipped asset has; the channel covers every agreeing material for nothing.
- **A per-object UV transform uniform for the emissive slot only.** Rejected: it would sample the emissive texture
  through a different UV from the base colour on the same material, a parallel path, and still not honour `texCoord`.
- **Fixing the prepass culling here.** Rejected: see Consequences; it is outside emissive textures and moves every
  inside-out mesh in every project.

## Owner decision on culling (2026-11-27) -- superseded by ADR-3365 (2026-12-28)

What follows was the rule until ADR-3365. The prepass now culls as the colour pass does, for every model.

Keep the current behaviour. A single-sided mesh whose triangles are wound inside out still draws nothing: the depth
prepass does not cull, while the colour pass culls back faces. A mirrored (negative-determinant) transform still does
not flip the front face. The cure stays on the asset side, as `docs/api/gltf-export.md` (Winding) states: export with
the normals pointing outward, or mark the material `doubleSided`. Changing the culling would alter every such mesh in
every project, so it is not done here.

## Revisit triggers

- An asset that needs two UV sets in one material (a lightmap-style emissive on `TEXCOORD_1` beside a base colour on
  `TEXCOORD_0`): add the second UV stream as an opt-in vertex buffer, like the skin influences.
- An asset whose textures need different samplers within one material.
