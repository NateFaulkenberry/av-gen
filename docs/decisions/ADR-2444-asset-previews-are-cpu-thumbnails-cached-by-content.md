# ADR-2444: asset previews are CPU thumbnails cached by content hash

- Status: Accepted (2026-12-09), eng/113-asset-tools
- Code: `src/assets/asset_preview.{hpp,cpp}`, `src/api/asset_tools.cpp` (`asset.preview`), `src/assets/asset_catalog.cpp`
  (the catalogue skips dot folders).
- Tests: `tests/unit/test_api_asset_tools.cpp` ("asset.preview ...").

## Decision

`asset.preview {id, width?, height?}` is a CPU job (`liveShow: never`) that writes a PNG thumbnail and reports
`{path, sha256, sourceSha256, width, height, bytes, cached, method}`.

- The cache file is `<sha256 of the source>-thumb-<w>x<h>-v<n>.png`, in `<project>/.avgen/previews/` when the session
  may write the project, else the session's scratch folder. The name carries every input, so a cached file is never
  stale, there is no index or database, deleting the folder is always safe, and a changed file simply gets a new name.
  Bumping `kPreviewVersion` retires old thumbnails. A project asset's hash is the manifest's, so a hit costs no read of the
  source; `asset.get` reports it in `preview`.
- Images and environments: a box downscale; an HDR source is tone-mapped.
- Models: a CPU software rasteriser over the engine's own load of the file (z-buffer, flat Lambert shading, the material's
  base colour, one fixed three-quarter orthographic view framed on the loaded bounds). It uses no GPU and no device.
  It does not show textures or the scene's lighting; it is a recognisable silhouette with the right colours.
- The catalogue now skips dot folders, so the cache is never listed as an asset. The `<stem>.thumb.png` convention
  Studio's old browser looked for is not produced.

## The GPU thumbnail (designed, not built)

A lit, textured model thumbnail needs the renderer. It must be an ordinary `render.capture` job over a snapshot project
holding one node with the asset, a camera framed from `asset.inspect`'s bounds and the neutral environment, so the GPU
part runs only inside a render job, under the machine GPU lock, through the existing `JobTable` and `EngineHost`. Its
output would go to the same cache folder under a `-lit-` variant name. That needs Studio on the EngineHost (S10) and
is left to when Render and Draft ask for it; `asset.preview`'s `method` already says which path made a file.
