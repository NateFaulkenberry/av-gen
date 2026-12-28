# ADR-3374: Work moved out of the window's frame: render textures, frame hashes, unchanged frames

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

## Create's own frames

### Context

The same samples: with a long conversation the Create window's own drawing filled half of a frame's time. Every frame it
made the whole thread again (a deep copy of each iteration), the header, every result group (with a `stat` of each preview
file, and a walk of the references folder each second), the store's agent lines (which walked the painting libraries to
ask which applications can run), and laid out every result card; and each time on screen was parsed with `timegm`, which
looks the time zone up.

### Decision

- **Made again when something changed**, told by counters: `IterationLog::revision`, `AgentTask::changes`,
  `NotesModel::revision`, the outputs' and the journal writes' counts. A running task's durations move once a second, and
  result groups are looked at again each minute ("Today").
- **No file is looked at in a frame.** `DiskWatch` looks at a preview when it first comes up, and after that on a thread
  of its own about once a second; its revision moves when a file went or a picture came.
- A result card out of sight takes its room and reads and formats nothing.
- Times are counted with `std::chrono` calendar types, not `timegm`.

### Numbers

`[.create-bench]`, mean milliseconds in the workspace per frame, one machine, before and after:

| iterations (results) | before | after |
|---|---|---|
| 10 (60) | 0.92 | 0.06 |
| 50 (300) | 4.7 | 0.10 |
| 100 (600) | 14.4 | 0.14 |
| 200 (1200) | 28.3 | 0.26 |

What is left grows slowly with the length (walking the lists). Details, when open, still copies the selected iteration's
steps each frame.

### Tests

`tests/rendering/test_ui_create_frame_cost.cpp`: over frames in which nothing changed none of the counts of work moves; a
preview deleted on disk and a new output still show.

The conversation, while it is followed, is scrolled to the end of what was laid out this frame (not to the row below the
list, which a row taller than its estimate reaches past, leaving the thread a few points short).

## A frame's hash

The samples of rendering proper: `gpu::hashImage`, a second pass over every byte of a frame, took three quarters of the
window thread's time inside the render job. It is now taken on a thread of the job's own, in frame order, between the
readback and the encoders. The frame hashes, the sequence hash and the preview's hash are the same numbers; a job's
`progress()` can be a frame behind its readback.

What the window's thread still does for a render: making the renderers and their pipelines a part at a time (a single part
can be seconds on a cold start), each frame's engine update, encoding and submitting, copying the readback, the black-frame
and brightness passes over it, and the texture upload in pieces. Moving the job's rendering to a thread of its own would
need the GPU context and the engine to be used from two threads; not done.
