# ADR-3171: Agents place the engine's water: `scene.create_water` and `scene.set_water`

- Status: Accepted (2026-12-22), eng/water-step1.
- Code: `src/scene/water_sheet.{hpp,cpp}` (the sheet), `src/api/water_tools.cpp` (the tools), the `water` entry of
  `scene.get_node`'s materials (`src/ai/engine_tools.cpp`), the `water` capability text (`src/ai/capabilities.cpp`).
- Tests: `tests/unit/test_water_tools.cpp` (`[water-tools]`), `tests/rendering/test_water_tools_gpu.cpp`
  (`[gpu][water-tools]`).
- Skills: a Water section in `scene-authoring` (engine agent) and `art-handoff` (art agent).

## Context

In a Studio run asked for "a stone bridge over a forest stream", the agents drew the stream as a flat box with a
glossy, see-through material and told the person "the engine has no real water surface". It has: ADR-2020 draws any
glTF node's named material as the engine's water (ripples, a shoreline that fades against the ground, depth colour,
reflections of the surrounding scene), through the node's `waterMaterials` key. Three things kept the agents from it:

1. `capability.list` said of the water domain "Not exposed in this pass ... being reworked concurrently".
2. `waterMaterials` needs a mesh with a named material, and no tool makes one (`scene.create_node` takes a model,
   a group or a scatter). The art agent was never asked for one.
3. No skill mentions water at all.

## Decision

- **`scene.create_water`** makes a body of still water from an `outline` ([x, z] points round the bank), an `ellipse`,
  or a `path` (a centreline of [x, z] or [x, y, z] points and a `width`, smoothed by a Catmull-Rom curve into a
  channel), at a world `level`. The engine builds the sheet itself: one ring in the xz plane, each point keeping its
  own height (so a stream bed can step down), ear-clipped into triangles facing +Y, written as a GLB with one material
  named `Water` into `assets/water/<name>.glb`, with a gltf node at the ring's centre whose `waterMaterials.Water` is
  the settings. The node and the file are one undo step and a rollback removes the file. No renderer change.
- **The extent is the sheet.** A local body is a local sheet: water appears inside the outline, where the ground is
  below the level, and the shoreline fades out where the ground rises through it (the scene's own depth, unchanged).
  So the tool needs no terrain knowledge and works against a generated terrain or any imported ground model.
- **`look`** (pond, lake, stream) and **`reflections`** (`scene`: the frame march, sky mirror, refracted bed, and
  blended meshes in the reflection; `sky`: the environment alone) start the settings from daylight values (the
  engine's defaults are tuned for a night river). **`water`** overrides single settings.
- **Unknown keys are refused**, with the near names. The scene reader still ignores them (ADR-2020 kept that on
  purpose); the tool does not let a misspelt `clarty` through.
- **`scene.set_water`** edits an existing body (settings, look, reflections, level) by a patch of the node's
  `waterMaterials` (and position); it takes any gltf node with a water material.
- **Refusals**: a name in use, no shape or two, an outline that crosses itself, a channel bend tighter than its width,
  a 9th surface (`kMaxWaterSurfaces`), a value the scene reader refuses (nothing is written then).
- **`scene.get_node`** lists a material's `water` settings when it is drawn as water.
- **Capability text** now says what exists (still bodies) and what does not (flow, falls, routing).

## Not done (step 2 builds on this)

- **Flow.** A glTF sheet is still water: its flow speed is the 0.05 m/s still floor, `rippleSpeed` scales it, and the
  flow direction is the vertex normal's xz (a flat sheet has none, so ripples drift along +X). A stream that runs
  needs the flow direction and speed lanes written into the sheet's vertex normals along the channel (the terrain
  water bakes them from a `WaterBody`), and a per-surface `fastestFlow`. `waterChannelRing` already produces the ring
  down a centreline; it can emit the lanes with it.
- **Parameters and routes** for a gltf water (ADR-2020 rejected them): the settings are set, not modulated.
- **A ground-height read** so the tool can check the level against the ground (today the skill says to look).
- **Cost**: at most 8 surfaces; `scene` reflections are about +2-3 ms at 1080p for half a frame of water (ADR-2020).
