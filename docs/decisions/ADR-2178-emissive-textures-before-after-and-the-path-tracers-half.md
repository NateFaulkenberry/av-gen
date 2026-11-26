# ADR-2178: emissive textures, the record -- what ADR-2177 changed in every shipped example, what it costs, and what the path tracer needs

- Status: Accepted (2026-11-26), eng/emissive-texture
- Related: ADR-2177 (the decision), ADR-2169 (the same `--render` recipe)
- Review folder: `~/Desktop/av-gen-review/113-engine-architecture/07-emissive-textures/` (`table.md` and the images;
  render outputs only, no assets)

## Context

The owner accepted that making emissive textures render could change existing projects, and asked for the list:
every shipped example whose output could change, rendered before and after, and proof that everything else is
bit-identical.

## The method

- **Before**: a clean worktree at fa5284b8d under `/private/tmp`, its own build, its own shaders. **After**: this
  branch. One recipe for both: `avgen --project <example> --render <dir> --range 0:1 --size 320x180 --fps 24`, and,
  for every candidate, the whole piece at `--fps 0.2` (`--range 0:`, a frame every 5 s), so a frame with the emissive
  assets in view is covered even where the first second has none. "Changed" is decided on the frame files, byte for
  byte, not on the hash alone.
- **Candidates**: the shipped examples (`examples/index.json`, including the gitignored generated scenes, built or
  copied in for the run) whose loaded glTF files hold an emissive texture: every file each project references,
  resolved recursively, cross-checked against the glTF files each render logged. 13 examples: the alien squad, the
  character animation lab, five Glowmere valleys, Strange Attractor, both Rainbow Worlds, both Musical Geographies and
  Neon Dreams. **Controls**: 14 examples that load no emissive texture.
- Every loaded glTF of every shipped example uses texture set 0 and no non-identity `KHR_texture_transform`, so the
  UV-channel half of ADR-2177 cannot move any of them; the sampler half moves only a material with an emissive
  texture and no base colour texture whose map asks for something other than repeat and trilinear.

## Results

| | 0-1 s | whole piece |
|---|---|---|
| Neon Dreams | `b0012ec016e7f38b` -> `fadfd931977ea5e0`, **changed** | `7fa227181fe91f17` -> `b609d6e0a91d4ee0`, **changed** |
| the other 12 candidates | bit-identical | bit-identical |
| 14 controls | bit-identical | (not swept) |

Every hash is in `table.md`. **Neon Dreams** is the one change: its kit's emissive maps (79 materials with an
emissive texture and no base colour texture: windows, garden, lamps, lanterns, the condensery's lights) ask for
`NEAREST` sampling, and main drew them trilinear; the branch draws them as asked. Frame 0 is identical; the difference
is confined to lit windows and lights (images 01 and 02, with a x8 difference panel). Both arms are deterministic
(main and the branch each rendered Neon Dreams' first second twice, identical).

Two traps, both found and closed: two examples (the floating island, Glowmere atmospherics) reach an audio file on the
Desktop by a relative path that does not resolve from `/private/tmp`, so the first main renders had no audio and
differed; and Rainbow World's first cold main run differed by one channel value in frame 0 and never again. Their
"before" is the main binary, with main's shaders, run on the branch worktree's identical example files, twice; all
identical to the branch.

**Frame cost.** ADR-2177 changes no shader and no binding, only which sampler binding 0 is made from, so the frame
cost cannot move. Measured anyway, in one lock hold, three interleaved runs per arm (`--live-profile --mode headless
--size 1920x1080 --quality ultra --warmup-frames 60 --measure 5`), GPU median frame:

| | main | branch |
|---|---|---|
| Neon Dreams | 388.3, 389.1, 390.1 ms (scene pass 65.2-66.0) | 389.0, 389.8, 390.4 ms (scene pass 65.2-65.3) |
| alien squad | 14.08, 14.15, 14.65 ms (scene pass 12.26-12.68) | 13.96, 14.00 ms and one 8.31 ms outlier (scene pass 12.00-12.15) |

Within noise. The first version of ADR-2177 added a sampler binding (and a shader change); in its hold the alien
squad's scene pass read 12.08-12.69 ms against main's 11.40-11.73, but main itself read 12.26-12.68 in the next hold,
so that number does not separate the arms either way. The binding was dropped because the choice that replaced it gives
the same pixels on every asset on this machine at no cost by construction (ADR-2177, Rationale).

## What the path tracer needs (for `eng/hybrid-rt`; `src/pathtrace/` is not touched here)

Everything it needs is already in the scene it snapshots; nothing in its interface changes.

- **The texture**: `scene::Material::emissiveTexture` (`scene::TextureRef`): `texture` indexes `Scene::textures`
  (`scene::TextureData`, format `Rgba8Srgb`, 8-bit sRGB to decode to linear; alpha is not part of the emission), with
  its `wrapU`, `wrapV` and `linearFilter`. The rasteriser samples it with binding 0's sampler: the base colour texture's
  when the material has one, else the emissive texture's (`materialSamplerRef`); for parity, sample it with the same
  choice.
- **The factor layout**: emitted radiance = `emissiveColor` (glTF `emissiveFactor`, linear RGB) x `emissiveIntensity`
  (`KHR_materials_emissive_strength`; 0 when the factor is zero and there is no texture) x the texel's linear RGB x the
  entity's `emissionGain` (the node's `emissiveBoost`, which `snapshot.cpp` already folds into the intensity). A black
  factor emits nothing whatever the texture holds.
- **The UV**: `scene::Vertex::uv`, as it is. ADR-2177 reads the material's `TEXCOORD_n` into it and bakes the
  `KHR_texture_transform` there at load, so no texture coordinate set or transform reaches the tracer.
- **What it does today, and what it needs to change** (read-only audit): `resolveMaterial` (`path_tracer.cpp`) already
  samples the emissive texture at a BSDF hit. The emitter list does not: `snapshot.cpp` builds `emissiveTriangles`
  with a flat `emissiveColor x emissiveIntensity` per triangle (its comment says "there is no emissive texture lookup
  here"), selects them by area alone, and `lights.cpp` returns that flat `tri.emission` as the light-sample radiance.
  For a textured emitter the two MIS strategies then disagree: next-event estimation lights the scene from the map's
  black texels at full factor while BSDF hits see the texture. It needs (1) the texel at the light sample's
  barycentric UV (the three vertices' `uv`) multiplied into the returned radiance, (2) the selection weighted by
  emitted power (area x luminance of factor x strength x the triangle's mean texel over its UV footprint) rather than
  area, and (3) a triangle whose footprint is all black dropped from the list.

## Consequences

- The owner's list is one project: Neon Dreams' windows and lights now sample as their maps ask.
- The path tracer's half is a stated task for `eng/hybrid-rt`, not done here.

## Revisit triggers

- A shipped example gains an asset with a second UV set, a texture transform, or a material whose textures need
  different samplers: re-run this record for it.
