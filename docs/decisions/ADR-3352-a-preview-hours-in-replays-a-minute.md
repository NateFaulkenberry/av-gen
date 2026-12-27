# ADR-3352: A preview hours into a project replays the last minute, not everything

- Status: Accepted. Amends ADR-2393 and ADR-2235 for previews only.
- Code: `app/render_job.*` (`setReplayWindow`), `app/engine.*` (`setReplayWindow`, `setReplayStop`), `entity/entity.*`,
  `crowd/crowd_world.*`, `api/jobs.hpp` (`previewReplayWindow`), `api/shader_tools.cpp`, `api/render_tools.cpp`,
  `ai/engine_tools.cpp`.
- Tests: `tests/rendering/test_late_playhead_gpu.cpp`, `tests/unit/test_replay_window.cpp`.

## Context

A live project's playhead runs for as long as the show does. `shader.check` takes the playhead when it is given no time, and
so does Studio's full-frame still. Positioned hours in, a one-frame job replayed the piece from 0 for the particles' spawn
numbering (ADR-2393) and for the characters, the crowd and some routes on each of its seeks, on the thread that draws the
window. Ten hours in, that is over a million frames, and the window stood still for as long as they took.

## Decision

1. `shader.check` replays at most the last 60 seconds before its frame. Up to 60 seconds in it is exact, as before.
2. A single still sought to its time (`render.capture`, Studio's full-frame still) is exact up to 10 minutes in and draws the
   frame a sequence has. Past that it replays the last 60 seconds.
3. `render.capture` without `history` plays from 0 up to 10 minutes in, and past that is a sought still under rule 2. A caller
   that says `history: play` gets it at any time.
4. The bound holds for the whole job: every seek, the warm-up's too, starts the characters, the crowd, the signals and the
   routes that far back; the particles' pre-roll begins no further back; their spawns are not numbered from 0.
5. The result says so: a warning, and `replayedSeconds` (null when the frame is exact). `render.probe` and `render.coverage`
   follow rule 2 and answer with a `note`.
6. A range is never bounded.
7. Every replay loop asks a stop flag at each step, so a job that is being thrown away stops at once.

## Consequences

- Past the bound the particles are the right number, in the right places, but not the same ones; a sum over the whole piece
  (an integrated route, a character's walk since the start) is only the last minute's.
- An exact still or range is still positioned in one go on the window's thread. That is a separate change.
