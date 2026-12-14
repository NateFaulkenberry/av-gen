# ADR-2701: `--render` takes `--resume`, and a sequence render re-runs itself with it after a GPU failure

Status: accepted (2026-12-14), eng/115-raster-frames

Builds on ADR-2700 (a failed frame is detected and never written), ADR-2492 (`--hybrid --resume`), ADR-2239 (a range that
starts mid-film replays its history and lands where a render from zero stands).

## Context

With ADR-2700 a GPU hang ends the render with exit code 5 and the frames before the failed one on disk. Raster `--render` had
no way to go on from there (the Neon Dreams film was restarted by hand four times with `--range k/30:70.18` and the output
renumbered), and `--hybrid`'s `--resume` needed someone to run it again. Recovery inside the process is not available: the
frame's temporal state (cloud history, particles, the simulation) is gone with the discarded buffers, and after a second
discard macOS ignores the process's later submissions (kIOGPUCommandBufferCallbackErrorSubmissionsIgnored, seen at 08:15:41).

## Decision

1. `RenderSettings::resumeInto(dir, rangeEnd)` is the one implementation of `--resume` (it was inline in `hybrid_cli.cpp`):
   the leading frames of the range that exist in the folder are skipped, the settings start at the first missing frame
   and keep the range's frame numbering. `RenderJob::start` applies it when `RenderSettings::resume` is set, so `--render`,
   the API's render jobs and `--hybrid` all take it. A video is refused (it cannot be appended to).
2. `avgen --render <dir>` and `avgen --hybrid <dir>` to a png/exr sequence run under a supervisor
   (`app/render_supervisor.cpp`): the process that was started touches no GPU and takes no lock; it spawns itself with
   `AVGEN_SUPERVISED=1` as the render. A child that exits 5 (the GPU did not run the frame's commands; `--hybrid` now
   returns 5 as well, it returned 4) is started again with `--resume` after `AVGEN_GPU_RESTART_PAUSE` seconds (15, the GPU's
   own restart finishes first). Any other exit code is returned as is. Each restart that wrote no new frame (the history replay itself was hit) doubles, triples, ... the pause. It gives up after
   eight restarts in a row that wrote no new
   frame, or `AVGEN_MAX_GPU_RESTARTS` (30). It logs every restart. `--no-supervise` renders in the one process as before; a
   video render is not supervised.
3. The lock: under `tools/gpu-lock.sh` the wrapper holds it for the supervisor and its children (children see the ancestor
   holder, as the hybrid already does); outside it each child takes and releases it per run.

## Consequences

An offline sequence render recovers from a GPU hang by itself; the cost of a recovery is the process start, the warm-up,
and the range's history replay (about 20 s here) plus the 15 s pause. The resumed frames are the frames the first run would
have drawn (ADR-2239), checked in the proof run against a render that had no failure.
