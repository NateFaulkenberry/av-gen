# ADR-3354: A render in Studio is positioned on a thread of its own

- Status: Accepted. Follows ADR-3352, which bounds previews; this one is for the replays that stay whole.
- Code: `core/replay_control.hpp`, `app/replay_worker.*`, `app/render_job.*` (`startSlice`), `app/engine.*`
  (`setReplayControl`, `setOffMainThread`), `api/engine_host.cpp` (`stepJobs`), `api/jobs.hpp` (`GpuRenderJob`).
- Tests: `tests/rendering/test_late_playhead_gpu.cpp`, `tests/unit/test_replay_window.cpp`.

## Context

A still up to 10 minutes in and every range are exact, so their engine is played forward from 0 before the first frame.
Studio steps its jobs on the thread that draws the window, and that replay was one step: seconds to minutes of a window
that does not answer.

## Decision

1. In a job that yields to a window, the warm-up's seek and the positioning before the range run on a worker thread. They
   use the job's private engine and no graphics call. A job that blocks (the command line) is unchanged, and both make the
   same frames.
2. The job owns everything the worker touches. The job's thread polls, and until the worker is done looks only at the
   atomics of its `ReplayControl`.
3. A cancel, a closed session and a removed job do not wait. The worker stops at its next step; the host keeps the job until
   it has, and then destroys it, and its graphics objects, on the window's thread. Quitting waits for that one step.
4. One worker at a time: a job does not start loading while a cancelled one is still stopping.
5. A show holds the replay between two steps. It goes on from there afterwards.
6. The job's phase says where it is going and how far it is: "preparing: replaying to 9:42 (pass 2, 41%)". A start makes
   several passes (the characters, the signals, the particles' numbering), so the percentage is of the pass.
7. An engine worked off the window's thread leaves the interface's latency log alone. That log belongs to one thread; it is
   skipped, not locked.

## Consequences

- The replay takes as long as before. What changes is that the window draws meanwhile and a cancel gets through.
- The longest step left is the renderer's own setup, which this does not change. `SceneRenderer::initPart` builds the fixed
  pipelines in three parts of about 1.1, 0.9 and 0.6 s, for the warm-up renderer and again for the job's own, before either
  has seen the scene. They are the same at 0 s, 599 s and 35,000 s, and the same before this change. With a filled pipeline
  cache, as in Studio, each is under 0.1 s. A cache that is empty makes the first render on it wait much longer (29 s for one
  part on a busy machine); that code is unchanged.
- Measured on the made-up scene at 35,000 s: the longest step went from 16 s to 1.1 s without a pipeline cache, all of it
  that setup. A window's frame of 5.6 ms (median) took 5.7 ms while a replay ran beside it.
