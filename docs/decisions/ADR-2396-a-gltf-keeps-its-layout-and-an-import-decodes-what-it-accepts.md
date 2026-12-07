# ADR-2396: a .gltf keeps its layout in its own folder, and an import decodes what it accepts

- Status: Accepted (2026-12-07), eng/asset-import-fixes
- Code: `src/ai/engine_tools.cpp` (`asset.import`, `isAudioExtension`), `src/assets/image.{hpp,cpp}` (`probeImage`),
  `src/assets/asset_catalog.cpp`, `src/app/asset_browser.cpp`, `src/ui/studio/project_assets.*`, `src/platform/window.cpp`
- Tests: `tests/unit/test_asset_import_fixes.cpp`
- Source: the engine UI-readiness audit, `05-ui-readiness/03-asset-inspection.md` (G1, G2, D1-D5, D9). It is the first,
  correctness-only piece of the asset-inspection work; `asset.inspect`, the richer `asset.get`, the reference
  enumerator and thumbnails are later pieces and are not here.

## Context

The audit verified three failures in the `.gltf` import, which copied every buffer and image flat into
`assets/models/`: a buffer in a subfolder was refused, a texture in a subfolder imported with the texture silently
dropped (a loader warning was the only sign), and two `.gltf` files sharing a sidecar name overwrote one another.
Since the audit, ADR-2173 already turned the overwrite into a CONFLICT refusal, but that still made two unrelated
models unimportable into one project whenever both named `tri.bin`.

It also verified that a texture or environment was given an id without being decoded (a 19-byte text file named
`.webp`), and that `.webp`, `.m4a` and `.ogg` were listed as importable although the engine has no decoder for them (stb has no
WebP; miniaudio here has no Ogg or M4A decoder). AIFF was checked too and does decode in this build (a generated
AIFF loads), so it stays.

The third audit item, `asset.get` answering NOT_FOUND once the catalogue's 2,000-record cap is reached, was already
fixed on main by ADR-2173 (`recordForFile` resolves the one file, no walk) and has a test
(`test_api_level3.cpp`, "More files in the first read root than the catalogue walk lists"). Nothing changes there.

## Decision

- **A `.gltf` imports into its own folder** `assets/models/<stem>/`, with every buffer and image kept at the relative
  path its URI names (the audit's recommendation: preserve the layout, one folder per import). Its id is
  `asset://project/models/<stem>/<stem>.gltf`. GLB is unchanged (`models/<file>.glb`).
  - A URI is percent-decoded (as the loader does) before it is copied, and a `data:` URI needs no copy.
  - A URI that is absolute, has a scheme or backslash, or climbs out of the source folder (`..`) is refused
    `UNSUPPORTED` ("export with embedded or adjacent resources, or as GLB"); a missing one is `NOT_FOUND` with
    `details.uri`. Nothing is written in either case.
  - A different `.gltf` of the same stem is refused `CONFLICT` as before, or with `ifExists: "version"` goes to
    `models/<stem>-2/`. A folder a failed import left empty (the compensation log removes files, not folders) is not
    counted as an earlier import.
  - The "same bytes already imported" answer for a `.gltf` also requires its sidecars to match byte for byte, so the
    same JSON over different buffers is a new asset.
  - Not done: the audit's optional manifest `dependencies: [{path,size,sha256}]` list. Separate folders remove the
    staleness it would have detected; it belongs with the later reference-enumerator piece.
- **Textures and environments are decoded before anything is written** by the engine's own `loadImage`
  (`assets::probeImage`). A file that does not decode is `UNSUPPORTED` with the decoder's message and no id; an
  environment must decode as float (Radiance HDR or EXR). `import` is no longer `null` for them: it reports
  `{width, height, channels, bitDepth, hdr, container}` (the container read from the file's bytes, not its name).
  A full decode rather than a header read, so a truncated file is refused too; an 8K HDR costs about 0.5 GB for the
  moment of the call.
- **Removed, not shimmed** (the audit's "or make them work"; no decoder dependency is added):
  - textures: `.webp`;
  - audio: `.ogg`, `.m4a`.
  They are gone from `asset.import`, the catalogue's classifier, `asset.list_importable`, `audio.import_stem`'s
  extension check, Studio's browser and the audio file-dialog filter (Studio's import already refused Ogg).
- **Audio** needs no new check: `asset.import_audio` and `audio.import_stem` already decode and roll back; only the
  list of what is offered was wrong.

## Consequences

- Behaviour change: importing `.webp`, `.ogg` or `.m4a` is refused (they were accepted or listed
  before); an undecodable `.png/.jpg/.jpeg/.tga/.hdr/.exr` is refused (it was given an id); a `.gltf` imported from now
  on has a different id shape; a `.gltf` with `../` URIs is refused. Existing projects keep their `models/<name>.gltf`
  ids and files; nothing is migrated. Audio files already in a project in a removed format stop being listed.
- `asset.import`'s output schema is unchanged in shape (`import` was already free-form); the description of `import`
  changes, so the API docs and the tool catalogue are regenerated.
- `Engine::bundleInto`'s own flat sidecar copier is untouched and is the audit's separate finding.

## Rejected alternatives

- Flat copy with unique sidecar names: the glTF would have to be rewritten, and the imported file would no longer be
  the exported one.
- Adding WebP, Ogg or M4A decoders: a dependency decision for the owner, not a correctness fix.
