# ADR-2441: `asset.get` has a cheap tier: file facts and a header, no decode

- Status: Accepted (2026-12-09), eng/113-asset-tools
- Code: `src/assets/asset_probe.{hpp,cpp}` (`readImageHeader`, `readAudioHeader`, `readModelHeader`, `probeAsset`),
  `src/ai/engine_tools.cpp` (`asset.get`).
- Tests: `tests/unit/test_api_asset_tools.cpp` ("asset.get cheap tier ...", "... drift ...").

## Context

`asset.get` already resolved one file directly (ADR-2173) and returned the manifest's entry, but a UI could not tell a
file's size, kind or format from it, nor a broken file from a good one, without importing it.

## Decision

`asset.get` adds, all additive: `file {exists, size, modified}` (one stat), `kind`, `decodable`, `header`, `headerError`,
`drift` and `preview`.

- `header`: an image's `stbi_info` (width, height, channels, bitDepth 8/16/32, hdr, container read from the bytes) or its
  EXR header (channels and pixel types, tiled, multipart); an audio file's decoder format without decoding (rate,
  channels, native format, declared frames and seconds); a model's container, generator, version and extensions (a GLB:
  the 12-byte header and the JSON chunk only).
- A header that will not parse is a success: `header` null, `headerError` says why, `decodable` false. A UI shows a
  broken file; it does not get an error for looking at one.
- `drift` compares a project asset's size with its manifest entry: `none`, `size`, `missing`, `unlisted`. It never
  hashes: hashing is O(size) and belongs to `asset.inspect`, which reports `hashMatches`.
- `preview` is `{cached, path}` when the content-hashed thumbnail (ADR-2444) already exists, else null. Nothing is
  generated.

The rule this tier keeps: a read-tier tool never decodes pixels, PCM or geometry. It stays `liveShow: safe`.
