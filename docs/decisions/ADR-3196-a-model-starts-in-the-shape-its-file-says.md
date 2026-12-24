# ADR-3196: A morphing model starts in the shape its file says

- Status: Accepted (2026-12-23), eng/morph-followups. Closes a known gap of ADR-3160.
- Code: `cmake/Dependencies.cmake` (the corrected fastgltf source), `assetMaterialParts` in `src/scene/asset_parts.cpp`.
- Tests: `tests/unit/test_morph_targets.cpp` ("Morph targets import").

## Context

A glTF node may carry `weights`, the starting weights of its mesh's morph targets, which win over the mesh's own. Two
things kept a model from starting in that shape:

- **The file did not load at all.** fastgltf v0.9.0 has the success check of a node's `weights` the wrong way round: it
  returns "invalid glTF" when the array is there. So the model was refused, not misread. A mesh's `weights` are read
  correctly. Blender writes only those, which is why nothing had shown it.
- **Instances were made from the rest shape.** A scatter, a city or an ecology layer cuts a model into still parts, and
  took the vertices with no weights at all, neither the node's nor the mesh's.

## Decision

- **fastgltf is compiled from a copy of its one source with that check put right.** CMake writes the copy into the build
  folder and points the library's target at it. The pinned checkout stays clean and nothing is downloaded again, which a
  CPM patch would have caused in every checkout (the patch is part of its cache key). If the line is not found, the
  configure stops and names this record: a newer fastgltf has to be looked at, and the copy dropped once it is right.
- **Instances are cut in the default shape,** positions and normals, blended as a draw blends them.

## Rejected

- Rewriting the file's JSON before parsing: a second parse of every model that has a `weights` key, to avoid one line.

## Consequences

- An instance of a morphing model stands still in its default shape. It does not play its clip, as before.
- Two nodes that share a mesh can start in different shapes.
