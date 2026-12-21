# ADR-3148: An animated volume: a grid that plays frames from a file on the clock

Status: accepted

## Context

ADR-3145 brought one still Houdini volume into the fog: a scalar grid whose starting values come from a float32 file.
The roadmap's second volume milestone asks for a smoke or pyro sequence playing in the fog (127-houdini,
06-vdb-m2-and-animated-geo.md, part 1):

- deterministic, so a seek, a range render and a play give the same frame;
- within the grid table's limits (128 per axis, 4M floats over every grid);
- streamed or cached, without loading every frame up front when that would blow memory;
- one Houdini helper for the art agent, one patch for the engine agent.

What the engine had:

- **Stateful grids** (scalar, vector, reaction-diffusion...) replay from checkpoints on a seek (ADR-1114, ADR-1119):
  exact, but a cost that grows with the jump.
- **Bake grids** (ADR-1407) are stateless: the grid is worked out from the frame's own clock, so a seek costs nothing
  and lands where play does.

An animated volume is a stateless grid whose values come from a file instead of a field.

## Decision

### Scene keys (on a scalar grid)

- `framesFile`: one packed file, `frameCount` frames back to back, each a frame of raw little-endian float32 in the
  grid's storage order (x fastest, then y, then z). Resolved against the scene's folder (the asset registry), as
  `initialFile` is; Save As carries it with the project's `art/` folder.
- `frameCount` (2 to 10,000), `frameRate` (frames a second, default 24), `frameStart` (the second on the scene clock
  at which frame 0 shows, default 0), `loop` (default false: hold the last frame), `frameBlend` (default true).
- The scene writes the path and the keys, never the values. A grid with none of them writes none of them, so every
  other scene's file and hashes are unchanged.

### The frame at a time (`spatial::gridFrameAt`)

`u = (t - frameStart) x frameRate`. Before the start: frame 0. Inside: frame floor(u) blended toward floor(u) + 1 by
fract(u) (or held, with `frameBlend` off). Past the end: the last frame, or wrapped when `loop` (the last frame blends
into the first). A pure function of t and the keys: there is no state to reach, so a seek, a range render and a play
show the same values, and a jump costs one upload.

### Refusals (the scene does not load; the message names the file or the key)

- the file missing, or its size not `frameCount x` one frame;
- a value that is not finite: the whole file is scanned once at load, a megabyte at a time, without keeping it;
- `framesFile` with `initial` or `initialFile`; with `injectField`, `velocityField`, `diffusion`, `dissipation`,
  `seedAmount` or `ceiling` (each would do nothing); on a grid that is not scalar; `frameCount`, `frameRate` or `loop`
  with no `framesFile`.
- A grid playing frames registers no simulation parameters (inject rate, diffusion...): none would do anything.

### Reading the frames (`spatial::GridFrames`)

Opened at scene load (`loadGridFrames`), held by a `shared_ptr` on the grid, so the scene's copies share it. A frame is
read when first asked for; the next frame is read ahead on a background thread; the most recently used frames are kept
up to 256 MB (never fewer than three). A short sequence stays whole after one pass; a long one streams. A read error at
play time is logged once and the grid keeps the last frames it had.

### On the GPU (`rendering::Simulation`)

A sequence grid is stateless like a bake: no checkpoints, no catch-up. When the clock's frame pair changes, the CPU
writes the earlier frame into the grid's range of the simulation's initial buffer and the later one into buffer A
(at most twice per source frame); one kernel, `cs_frames`, writes `mix(earlier, later, blend)` into B, which is
published to the grid table. Only one frame's worth of the table is used, so a sequence fits the table exactly as a
still volume of its size does. No change to the fog march or any other shader.

### Houdini: `avgen_export_volume(..., frames=(first, last), fps=None)`

The milestone-1 helper takes a frame range. Every frame is cooked once, in order (a sim cooks forward); each frame's
active region is kept; the box is the union over the range plus a one-cell border, so the grid's bounds never move;
one averaging factor fits it to `max_resolution`; the frames go into the one file. The voxel size and origin must not
change over the range (refused otherwise). The `.volume.json` gives the grid block with the frame keys (`frameRate`
from `fps`, else the scene's), the per-frame peaks, and the same field and environment blocks as a still volume.

### Not built: a placed volume with its own colour

A fifth placed-medium kind (`volume`) with its own colour, albedo, emission and self-shadow, several at once, beside
the scene's fog: a 3D texture binding in the volume pass, a branch in about eight medium functions, a scene block, an
editor panel and froxel lighting support. About 2.5 ew; written as a proposal (06-..., 1.4). The global fog's density
field covers a smoke or a cloud as the scene's air until a scene needs two volumes or a coloured local one.

## Consequences

- One volume per scene still (the fog's density field is one global field); it may now move.
- Disk size is the sequence's: frames x resolution x 4 bytes (96 frames of 64^3 is about 100 MB). Memory is bounded by
  the cache budget, not by the file.
- A frame boundary is the file's frame exactly; between frames the blend is linear, which reads as smooth motion for a
  24 fps sim in a 60 fps show, with a slight cross-fade look on fast motion (`frameBlend: false` holds instead).

## Proof

- `tests/unit/test_grid_frames.cpp`: the frame-at-time rule (inside, before the start, past the end, looping, held);
  the file loads on demand and the scene keeps only the keys; refusals (missing, the wrong size, a value that is not
  finite in a late frame, keys that would do nothing); the store streams under a four-frame budget and answers a
  read-ahead frame without another read; save, reopen and Save As carry the file.
- `tests/rendering/test_grid_frames_gpu.cpp`: played at 30 fps, sought straight there, and sought past and back, the
  grid table holds the same bytes, the blend of the clock's two frames, with no replay; on a frame boundary it is the
  file's frame exactly; through the fog, a puff around the far box dims it at the first frame and is gone by the last,
  and a fresh renderer sought into the middle draws the played pixels exactly.
- `tests/integration/test_art_lane.cpp`, fake `claude`: the fake hython writes a three-frame sequence and the engine
  agent's one patch loads it.
- Hidden real `[.houdini]` (`tests/integration/test_houdini_lane.cpp`): the real Pyro Solver SOP on Apprentice, on the
  CPU, sources a small box of density and temperature; 24 frames exported at 24 fps (14 x 29 x 14 after averaging);
  the frames load, and the smoke's density-weighted height rises from frame 4 to frame 23. The milestone-1 case still
  passes beside it, and Houdini's preferences were unchanged.

Each test failed before the change (the GPU and CPU cases against a build with the loader stubbed; the first real pyro
script named a parameter this Houdini does not have and was rewritten to set parameters only where they exist and say
which ones were missing).
