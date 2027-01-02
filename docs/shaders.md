# Shaders

Decisions: ADR-006 (engine shaders), ADR-014 (user shader contract). Research:
`docs/research/shaders.md` and the WGSL re-routing in `docs/research/architecture-options.md` §12.

## Engine shaders

- Language: WGSL. Files under `shaders/`, loaded at runtime by `gpu::ShaderLibrary` (search order
  in `docs/build.md`). `#include "file.wgsl"` at the start of a line is expanded textually.
- Files: `common.wgsl` (uniform structs incl. lights, vertex stage, env rotation, hash noise),
  `pbr_shade.wgsl` (the shared fragment shading `shadePbr(...)`: glTF metallic-roughness with GGX
  + height-correlated Smith + Schlick, punctual lights, split-sum IBL, derivative-based normal
  mapping, occlusion, emissive, alpha mask/blend, unlit, distance fog; declares the material and
  IBL bindings), `pbr.wgsl` (entity pipeline: common vertex stage + `shadePbr`), `procedural.wgsl`
  (ADR-023: instanced vertex stage reading `InstanceRecord`s from storage, the deformer stack —
  bend, twist, sine, noise, displacement — finite-difference normals, `pcg3d` value-noise fBM
  that `scene::fbm3` mirrors on the CPU; fragment = `shadePbr` with per-instance colour/emissive
  multipliers), `grid.wgsl`, `skybox.wgsl`, `environment.wgsl` (IBL preprocessing passes),
  `tonemap.wgsl` (ACES fitted, sRGB).
- **Hot reload (0.4):** the application watches these files (polling, 0.5 s) and calls
  `SceneRenderer::reloadEngineShaders()`. Each pipeline is rebuilt from its module; a shader that
  fails to compile keeps its previous pipeline and the error is shown in the Control window.
- Diagnostics: compile errors return an `Error` with `file:line:col: error: message`.

### Binding contract (engine passes)

| Group | Binding | Stage | Content |
|---|---|---|---|
| 0 | 0 | vertex+fragment | `FrameUniforms` (uniform) |
| 1 | 0 | vertex+fragment | `ObjectUniforms` (uniform, dynamic offset) |
| 2 | 0..5 | fragment | material sampler; baseColor, metallicRoughness, normal, emissive, occlusion `texture_2d<f32>` |
| 3 | 0..3 | fragment | IBL sampler; irradiance `texture_cube`, prefiltered `texture_cube`, BRDF LUT `texture_2d` |
| procedural 1 | 0 / 1 / 2 | vertex+fragment / vertex / vertex | `ObjectUniforms` (uniform, dynamic offset, 256-byte slots); `array<InstanceRecord>` (read-only storage, 96 B each); `ProceduralUniforms` (uniform, 528 B: timeInfo + 8 x 64-byte `DeformerUniform`) — groups 0, 2, 3 as above |
| tonemap 0 | 0 / 1 | fragment | HDR `texture_2d<f32>` (unfilterable, `textureLoad`) / `TonemapUniforms` |
| env 0 | 0..3 | fragment | `EnvUniforms` (dynamic offset); sampler; source equirect `texture_2d`; source `texture_cube` |

## User shaders (milestone 0.4)

A user shader is a `.wgsl` file that starts with an ISF-style JSON header in a block comment and
defines `fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32>`. The engine generates
the rest. Load one with `--shader file.wgsl` (background), `--post file.wgsl` (post effect), the
File menu, the Modulation window's Shaders tab, or by dropping the file on the window.

```wgsl
/*{
  "DESCRIPTION": "Plasma",
  "INPUTS": [
    {"NAME": "speed", "TYPE": "float", "DEFAULT": 1.0, "MIN": 0.0, "MAX": 10.0, "LABEL": "Speed"},
    {"NAME": "tint",  "TYPE": "color", "DEFAULT": [1.0, 0.5, 0.2, 1.0]},
    {"NAME": "center","TYPE": "point2D", "DEFAULT": [0.5, 0.5]},
    {"NAME": "invert","TYPE": "bool", "DEFAULT": false},
    {"NAME": "steps", "TYPE": "long", "DEFAULT": 4, "MIN": 1, "MAX": 16},
    {"NAME": "shape", "TYPE": "long", "VALUES": [0, 1, 2], "LABELS": ["Round", "Square", "Star"], "DEFAULT": 1},
    {"NAME": "flash", "TYPE": "event"}
  ],
  "PASSES": [
    {"TARGET": "trail", "PERSISTENT": true, "FLOAT": true, "WIDTH": "$WIDTH/2", "HEIGHT": "$HEIGHT/2"},
    {}
  ]
}*/
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
    let previous = textureSample(trail, linearSampler, uv);
    if (sys.passIndex < 0.5) { return vec4<f32>(previous.rgb * 0.95 + inputs.tint.rgb * sys.audio.y, 1.0); }
    return previous;
}
```

Every layer but a surface shader also has `shader/<layer>/opacity` (ADR-3390), a fade the engine applies: at 1 the layer
draws with the pipeline it always had, at 0 none of its passes run.

What the engine provides to the body:

| Name | Type | Meaning |
|---|---|---|
| `sys.time`, `sys.timeDelta`, `sys.frameIndex`, `sys.passIndex` | f32 | render time (audio position while playing), delta, frame, pass |
| `sys.renderSize`, `sys.passSize` | vec2 | layer output size, current pass target size |
| `sys.audio` | vec4 | rms, bass, mid, treble (0..1) |
| `sys.audio2` | vec4 | lowMid, highMid, onset strength, beat phase |
| `sys.beat` | vec4 | bpm, beat count, bar phase, track progress |
| `inputs.<NAME>` | per INPUT type | float→`f32`, long→`i32`, bool→`u32`, color→`vec4`, point2D→`vec2`, event→`f32` |
| `linearSampler` | sampler | clamp, linear |
| `inputImage` | texture_2d | Post stage: the HDR scene image; else 1x1 black |
| `audioSpectrum` | texture_2d | binCount x 1: r = log spectrum 0..1, g = linear magnitude |
| `<TARGET>` | texture_2d | one per named pass target; PERSISTENT targets hold last frame's result; any other target reads black in the pass that draws it |

Rules: identifiers are WGSL identifiers and may not shadow generated names (`sys`, `inputs`,
`mainImage`, …); `std` is a WGSL reserved word. Passes run in order; a persistent target is
double-buffered so a pass may sample its own previous frame. It keeps its contents when the resolution changes
(live quality): a target of fixed size is untouched, and one that follows the output is scaled, each texel copied from
the nearest. Keep numbers that live at particular texels in a fixed-size target. A changed shader starts clean
(ADR-3399). The last pass must have no
`TARGET` (one is appended with a warning if missing). `uv` runs 0..1 with (0,0) top-left.

**Inputs are parameters** at `shader/<layer>/<input>`: they appear in the Parameters window,
can be modulated by any route (e.g. `audio.onset -> shader/plasma/flash`), are saved in projects
and presets, and keep their values across hot reloads.

A `long` may name its values, as ISF does: `VALUES` and `LABELS` in pairs (`LABELS` alone counts up from `MIN`). The
Parameters window and the Inspector then show a list of the names, and `shader.list`, `shader.check` and `parameter.get`
give them as `choices`. The value stays a whole number, so a route or a MIDI control moves it as before; with no `MIN` and
`MAX` its range is the listed values'.

**Stages.** Background layers draw full-screen inside the scene pass before geometry (depth
write off, so geometry occludes them). Post layers read the HDR scene and write a ping-pong HDR
target before tone mapping; several post layers chain in list order.

**Scene depth.** `"DEPTH": true` in the header lets a post or late layer read what the camera sees at a pixel:
`sceneDistance(uv)` (metres along the line of sight, 1e7 for sky), `scenePosition(uv)`, `sceneRay(uv)`,
`sceneIsSky(uv)`, `sceneProject(world)`, `sceneHidden(world, margin)` and `sceneCamera.position`. The reads take the
nearest texel of the depth buffer the scene pass stored; no prepass is needed. Transparent surfaces, water, most
particles, ribbons, clouds and fog write no depth. A background layer runs before the geometry and sees sky everywhere
(the tools refuse one; opening a file warns). A layer without the key gets none of this and costs nothing more
(ADR-3330).

**A composition layer.** One input of TYPE `image` makes the layer an effect on one text or shape layer (stage `over`, project
entry `"source": <layer id>`). `<NAME>` is a texture with that layer alone at the output's size, in display colours multiplied
by their alpha; `mainImage` returns the same, drawn in the layer's place with its blend mode. `opacity` mixes from the plain
layer (0) to the effect (1); several on one layer chain in list order (ADR-3394).

**A model's surface.** A shader of the stage `surface` defines `fn surface(p: SurfacePoint, base: Surface) -> Surface`
instead of `mainImage`, and its project entry names a `node` (a model file's) and, if it draws one of its materials only,
a `material`. `base` is the model's material with its textures applied; the engine lights what the function returns.
`SurfacePoint` has `position`, `local`, `normal`, `view`, `uv`, `distance` and `pixel`; `Surface` has `color`,
`roughness`, `emission`, `metallic`, `normal`, `opacity` and `occlusion`; `surfaceBump` and `surfaceBumpLocal` tilt a
normal by a height's slope. `sys` and `inputs` are a layer's. There are no textures, PASSES or DEPTH. The body is compiled
into a copy of the entity shader (`src/shaders/surface_shader.cpp`), its own names prefixed so they cannot meet the
engine's; other models keep their pipelines. Live, the model shows its own material until the pipeline is ready and the
last good version while a new one compiles; a render waits, and stops with the shader's name and line if it fails.
Skinned models, scatters and primitives do not take one; path-traced pictures, glass refraction and the glossy
reflection pass use the model's own material (ADR-3345).

**Hot reload.** The file is polled every 0.25 s; on change it is re-parsed and recompiled. Parse
or compile errors keep the previous pipelines (or show a magenta stripe pattern when there were
none) and the message appears in the Shaders tab with Tint's line numbers; `bodyLineOffset` and
the generated prologue length map them back to the file.

**Examples:** `tests/fixtures/shader-layers/plasma.wgsl` (single pass, audio-reactive) and
`tests/fixtures/shader-layers/feedback.wgsl` (persistent half-resolution trail, beat-driven).

### Layers an agent writes

The assistant's engine agent can write a layer itself, through the shader tools (`docs/api/tools.md`):
`shader.check` checks a source and renders a preview of the project with it, changing nothing; `shader.add` adds a
passed check's source to the project as `shaders/<name>.wgsl` (a new file per version) in one undo step;
`shader.set`, `shader.remove` and `shader.list` do the rest. A project entry may name its layer (`"name"`), so the
parameters stay `shader/<name>/...` when the layer's file changes.

Such a layer must pass a static guard before any GPU sees it, then a compile and a timed probe on the GPU:

- no `loop` or `while`; a `for` counts a `var` from an integer literal or module-scope `const` to another by a fixed
  step towards it, at most 256 times, and never writes its counter in the body;
- at most 4096 loop trips per pixel, nested loops and calls into looping functions multiplied;
- at most 4 passes, no pass target larger than the frame, at most 2 FLOAT targets, 32 inputs, 64 KB of source, private
  arrays of at most 1024 elements, and no `@group`/`@binding` of its own;
- compile errors are reported on the author's lines; the layer alone is drawn at 64x36 first (each frame waited for
  with a timeout) and refused when its estimated cost at 1920x1080 is over 25 ms.

Files a person loads or edits are not held to this (ADR-3186, ADR-3187, ADR-3188). A layer that reads depth is probed against a stand-in depth
picture, and the verdict adds `estimatedDepthMsAt1080p`.

## Later

- GLSL/ISF bodies via a translation front end (Tint's SPIR-V reader with a from-source Dawn, or
  Slang → WGSL); Shadertoy wrapper; `image`/`audio` ISF input types.
- Compute passes in user shaders; user vertex/material shaders; reflection via Tint's inspector.
- Post layers become nodes of the 0.6 post-processing graph (bloom, DoF, grading).
