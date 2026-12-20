# ADR-3124: Compressed GPU textures (ASTC 4x4), a derived per-project cache

Status: accepted

## Context

Every texture map reached the GPU as RGBA8 with a CPU mip chain: a 2048 x 2048 map is 22.4 MB, a four-map PBR set about
90 MB. Material maps now arrive in sets: `material.set_textures` (ADR-3110), terrain ground and rock (ADR-3120), and
Designer and Sampler output. Memory and sampling bandwidth scale with every set in a scene.

Roadmap E2 (research note `128-substance/05-e2-compressed-textures-research.md`, plan `06-e2-plan.md`). The owner
approved one new dependency for it: ARM's astc-encoder, Apache-2.0.

Measured on this machine (Dawn v20260907.201642, Metal, Apple M2 Max):

| Feature | Present |
|---|---|
| `TextureCompressionASTC` | yes |
| `TextureCompressionBC`, `TextureCompressionETC2` | yes |
| `TextureCompressionUnaligned` | no |
| ASTC HDR | no feature in this Dawn |

## Decision

- **Format.** ASTC 4x4 for every compressed map, 8 bits a texel against RGBA8's 32:
  - `ASTC4x4UnormSrgb` for sRGB data (baseColor, emissive);
  - `ASTC4x4Unorm` for linear data (ORM, height, masks) and normal maps.
  - Larger blocks were rejected. A compressed texture's level 0 must be block-aligned here (no "unaligned" feature),
    and power-of-two maps are not multiples of 6.
- **Normal maps stay three-channel**, one encoder effort level higher than colour.
  - Two-channel normals (Z rebuilt in the shader) would change every shader path that reads a normal map, and buy no
    memory at 4x4. A follow-up if quality asks for it.
- **The encoder is astc-encoder 5.7.1.**
  - Fetched by CPM from the release archive, pinned by SHA-256.
  - Only its 22 codec sources are compiled, as our own static target. Its CMakeLists would build a universal binary
    and its command-line tool.
  - NEON on arm64, scalar elsewhere; no run-time ISA dispatch.
  - Its licence travels in THIRD-PARTY.md.
- **Mips.** Every level of the uncompressed upload's own chain is encoded. The box filter (sRGB in linear light) moved
  unchanged from `gpu/texture.cpp` to `core/image_mips`, so the compressed and uncompressed chains cannot drift.
- **The key** is a fast 128-bit hash of the decoded pixels, combined with:
  - the size and colour space;
  - the role (colour, linear, normal) and the quality;
  - the file-format and encoder versions.
  - A changed source has new pixels and so a new key; nothing is invalidated by hand.
  - Embedded glTF images and generated maps are covered as well as files.
- **The cache** is `<project>/.avgen/gpu-textures/<key>.astc`, the project's existing hidden folder.
  - Used only when the session may write the project, so never an example's folder.
  - Otherwise results stay in memory.
  - Save As copies `assets/`, `art/`, `references/` and the files the scene names, so it never carries the cache.
  - The PNG stays the source; the cache is disposable and never committed.
  - The file holds a 32-byte header (magic, version, size, levels, sRGB, the key) and the blocks. It is written to a
    temporary and renamed; any mismatch reads as a miss.
- **Encoding is a background job.** `assets::TextureCompressor` runs one worker, with astc-encoder on half the hardware
  threads.
  - The renderer uploads RGBA8 first, as before.
  - It polls one atomic generation counter a frame and swaps each texture in when its key is ready, dropping the
    material bind groups that held the old view.
  - A program-texture array (terrain maps, material-program maps) swaps whole, when every layer is compressible, all
    are one size, and all are ready.
- **Live show.** Studio passes the host's show state each frame. While a show runs:
  - no encode starts;
  - files already in the cache are still read and swapped in;
  - queued jobs wait and run when the show ends.
- **Where it is on.** Studio's interactive renderer only.
  - `SceneRenderer` defaults to off, so offline renders, stills and tests draw RGBA8. A sequence must not change
    mid-render when an encode finishes, and goldens keep their picture.
  - `AVGEN_TEXTURE_COMPRESSION=0` turns it off in Studio, for A/B.
- **Fallback.** These keep the RGBA8 upload as before:
  - no ASTC on the device (an Intel Mac);
  - an image whose sides are not a multiple of 4;
  - an HDR image;
  - an encoder error.
  - BC7 would need a second encoder, which was not approved.
- **Device.** `TextureCompressionASTC` is requested when the adapter has it. BC and ETC2 are recorded in `Capabilities`
  and logged, not requested.

### Rejected

- **Encoding at the tool call or at upload.** Seconds per map, on the wrong thread.
- **Keying by file hash.** It misses embedded and generated images. The decoded-pixel hash costs about 4 ms for a 2K map
  and is taken only when textures are (re)uploaded.
- **Synchronous encoding before an offline render's first frame.** A follow-up: offline renders are deterministic
  today and stay so.

## Proof

- **`tests/unit/test_texture_compression.cpp` (CPU):**
  - the key: pixels, size, colour space, role and quality are in it; the name and file are not; one bit changes it;
  - compressibility;
  - the round trip: every level is present, a quarter of RGBA8, and level 0 and 1 decode above 38 dB PSNR on a
    generated image;
  - sRGB against linear: the profile follows the bytes, a mislabelled flag decodes differently, and the sRGB mip chain
    is filtered in linear light;
  - a normal map's mean angular error under 1.5 degrees;
  - cache files: a round trip; refused when missing, truncated, too long, of another version or another key; no
    temporary left behind;
  - the compressor: encodes off-thread, writes, a new session reads instead of encoding, and a changed source
    re-encodes;
  - pause: a cached file is read, nothing is encoded, and the queue resumes;
  - an image that cannot be compressed is refused once and not retried.
- **`tests/rendering/test_texture_compression_gpu.cpp` (GPU):**
  - the adapter probe;
  - a 2K four-map set through `material.set_textures`:
    - the first compressed-on frame does not wait: encodes are still pending after it;
    - after the swap, all four maps are ASTC;
    - the frame matches the RGBA8 frame within mean 1.5 levels and 99th percentile 12;
    - texture memory falls about 4x, by the renderer's count and by Dawn's;
    - a second session reads the cache during a show;
    - an empty cache during a show stays RGBA8;
  - a terrain's ground arrays swap to ASTC and match.
