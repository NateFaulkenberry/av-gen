# ADR-2442: `asset.inspect` is a CPU job with two depths

- Status: Accepted (2026-12-09), eng/113-asset-tools
- Code: `src/assets/asset_inspect.{hpp,cpp}` (`inspectAsset`, `describeGltfStructure`, `importSummaryJson`, moved out of
  `ai/engine_tools.cpp`), `src/api/asset_tools.cpp`.
- Tests: `tests/unit/test_api_asset_tools.cpp` ("asset.inspect: ...").

## Decision

`asset.inspect {id, depth?: structure | load, limit?}` returns `{job}`. `liveShow: never` (a CPU job, ADR-2440).

- `structure` reads the glTF JSON (or the image or audio header) and decodes nothing: the node tree including empty
  nodes (`kind`, local TRS, parent, children, `isSkinJoint`, `isRigAncestor`), meshes with triangle and vertex counts
  from accessor counts, materials and their texture slots, images with whether each file exists and its header, skins
  with `skinJoints` against `rigJoints` (the loader counts the ancestors above a skin as joints, ADR-086, so the two
  numbers differ and are named differently), animations (seconds from the sampler input's `max`, and `imported`: the
  loader keeps only clips that move a skin's joints), cameras, lights, extensions (`unsupported` is `extensionsRequired`
  the loader does not enable), dependencies, totals, and the POSITION accessors' bounds, marked `approximate`.
- `load` adds the engine's own loader on a private `AssetRegistry`: the import summary verbatim as `engine`, the placed
  bounds, the loader's warnings; for an image, the decoded min, max, mean and non-finite count; for audio, exact
  frames, peak, silent and non-finite.
- Every result carries the file's `sha256` and `hashMatches` against the project manifest.
- Colour space: this engine has no per-file colour space, the consumer chooses it, so a texture reports the file's
  encoding, how each reference reads it (`usedAs {srgb, linear}`), and `notes` for mismatches (16-bit read as 8,
  EXR layers beyond RGBA, an environment that is not HDR or not 2:1).
- A file that parses with problems is a success with warnings. A file that does not parse at all fails the job
  `UNSUPPORTED`. A kind with no inspector (a scene) is refused before any job exists.

Not built (still the audit's proposals): `becomesEntities` per node (needs a node index on each loaded entity), and
`usedBy` (needs the one reference enumerator, G5). Both are additive.
