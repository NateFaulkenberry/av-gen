# ADR-3065: an image is decoded once per project load, keyed on its bytes

Status: accepted (2026-12-19), eng/project-loading-s1

Builds on ADR-017 (the asset registry), ADR-1392 (a project load brackets its composition with `beginUse` and
`releaseUnused`), ADR-2110 (two assets naming one image file share its texture in the flattened scene).

## Context

The registry caches whole glTF files; each file decodes its own images. Neon Dreams builds its city from about thirty kit
files that name the same five shared PNGs, so an open decoded each of those PNGs about thirty times: `stbi_load` under
`Importer::textureRef` was 3.3 s of a 9.0 s open, all on the main thread (2026-12-18 `sample` of the open, Phase 1).

## Decision

`assets::ImageDecodeCache`, owned by the `AssetRegistry` and passed to `loadGltf` through `GltfLoadOptions::images`:

1. The key is what the image is: the SHA-256 of its encoded bytes, how it was read (a file, or bytes inside the glTF)
   and the colour space. A name never keys it, so two files with one name and different pixels never share.
2. A file's hash is kept by path, size and modification time (ADR-1981's rule), so a file named by thirty glTFs is read
   and hashed once, and an edited file is hashed again.
3. A miss decodes through the call the loader always made (`loadImage` for a file, `loadImageFromMemory` for bytes), so
   a hit hands back the pixels a fresh decode would. The texture's name and `source` stay the asking file's own.
4. Errors are not kept. `releaseUnused` and `clear` empty the cache: decoded pixels last a load, not a session.

`loadGltf` without the option (every other caller) decodes as before.

## Consequences

An open decodes each distinct picture once. The scenes still hold their own copies of the pixels (unchanged); the cache
adds one more copy of each picture for the length of the load only.
