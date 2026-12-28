# ADR-3374: Work moved out of the window's frame: a render's textures

Status: accepted. Builds on ADR-3354 (the replay) and the yielding render job.

## Context

The owner: Studio is sluggish while a render runs. A sample of Studio's main thread during its agents' renders (28 Dec)
showed it inside one step of a render job for the whole 3 s of two of three samples, and no window frame drawn:
`SceneRenderer::render` → `uploadTextures` → `gpu::uploadTexture` → the CPU mip chain, much of it `std::pow`. A job
stepped with a 10 ms slice has no way to stop in the middle of that. It happened twice per render start, once for the
warm-up's renderer and once for the job's.

## Decision

- **The chains are built on worker threads** (`image::MipPrep`: at most four, below the window's priority), once per
  render start, and both renderers upload from them.
- **The upload is made in pieces** (`SceneRenderer::prepareTextures`): at least one texture a call, then until the slice
  is spent. The job's start waits (`StartStage::Textures`, and before the warm-up's first frame); the window does not. A
  frame is still never rendered with a texture missing: `render` finds them uploaded, or uploads all of them itself.
- **Every other upload builds its chains on the same workers and waits** (`uploadTextures`: opening a project, the first
  frame after an edit to the scene's textures, a command-line render). Still one stall, a shorter one.
- **The sRGB encode is a table**, not `std::pow`: a float's high bits pick a bucket that holds at most one byte's
  beginning, then one comparison. It gave the formula's byte for every float in [0, 1] (1,065,353,217 compared). A 2048
  square sRGB chain went from 39 ms to 16 ms of one core. No mip byte and no render hash changes.

## Not done

Chains are not kept between renders: the next render of the same scene builds them again, on the workers, and holds them
(a third of the textures' level 0 bytes) only until its start is over. A cache would need the content of every texture
hashed to know it again.

## Tests

`tests/unit/test_mip_prep.cpp`: the encode at every boundary, the worker chains against `mipChainRgba8`, dropping a prep
while it works. `tests/rendering/test_texture_prep_gpu.cpp`: the longest call and the same picture (GPU).
