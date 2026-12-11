# ADR-2492: a long hybrid render resumes where it stopped and says how long is left

- Status: Accepted (2026-12-11), eng/115-hybrid-shots (115, the whole-film hybrid render of Neon Dreams)
- Builds on ADR-2341 (the hybrid is an API renderer; `--hybrid`), ADR-2235 (the range pre-roll), ADR-2383 (frame
  instants), ADR-2445/2471 (a black frame fails the render).
- Code: `src/app/hybrid_cli.cpp` (`--resume`, the progress line), `src/app/render_settings.{hpp,cpp}`
  (`RenderSettings::firstFrameNumber`), `src/app/application.{hpp,cpp}` (`--resume`), `tools/encode_sequence.py`
- Tests: the 30 s proof in `115-parallel-engine/20-hybrid-rt/13-hybrid-shots/proof/` (stopped on purpose, resumed,
  compared with an uninterrupted run, encoded with the song)

## Context

A whole Neon Dreams film in hybrid is about 2,100 frames at about 22 s a frame at 1080p: some 13 hours in one process
that holds the GPU lock all night. A video output cannot be appended to, so any stop (a crash, a reboot, the macOS GPU
watchdog, a person needing the machine) threw the whole night away. The run also logged only `frame N t=...`, with no
total and no time left.

## Decision

- **`avgen --hybrid DIR --format png|exr --resume`** starts at the first frame of the range whose file is not in the
  folder. Frame files are published by a rename (`assets::writePng` / `writeExr`), so a file that exists is whole and the
  frame after the last one on disk is where the work stopped.
  - The rest of the range starts at the stopped frame's own instant (`FrameRange::timeOf`, the clock's arithmetic), so
    its frames are the same instants a run from the start would draw. The job seeks there with the usual pre-roll
    (ADR-2235): one pre-roll per resume, 30-60 s on Neon Dreams.
  - `RenderSettings::firstFrameNumber` (not persisted) numbers the files as the whole range does, so the folder is one
    gap-free sequence whatever the number of resumes.
  - Every frame on disk: it says so and exits 0. A video output with `--resume` is refused (render the frames, then
    encode them).
  - The tracer's random numbers are seeded per pixel and sample, not per frame, so a resumed frame's noise is the
    uninterrupted run's.
- **The progress line** gives the frame's number in the whole range, the run's mean seconds a frame (measured from the
  first traced frame, so the pre-roll does not count) and the time left at that pace:
  `hybrid: frame 412 of 900 t=35.7000s; 21.8 s a frame, 2h57m10s left`.
- **`tools/encode_sequence.py`** turns the finished folder into the deliverable: the frames at the render's rate and the
  project's `assets.audio` cut from the range's start, through ffmpeg (x264, CRF 14 by default). It refuses a folder with
  a gap, so an unfinished render is never encoded by accident.
- The API job path (`render.start {renderer: hybrid}`, the Render workspace) is unchanged: it renders in one job, holds
  the lock throughout and reports progress through `job.status`. The whole film is a command-line run.

## Consequences

- A whole-film hybrid render is: `avgen --project P --hybrid DIR --format png --range 0:70.2 --size 1920x1080 --fps 30
  --pt-samples 16` (denoised by default, ADR-2490), rerun with `--resume` after any stop, then
  `tools/encode_sequence.py --project P --frames DIR --fps 30 --start 0 --out film.mp4`.
- A resumed seam is a seek with pre-roll, like any range that starts after 0; the proof measures how close the frames
  after it are to an uninterrupted run's.
- Memory: about 21 GB at 1080p (H7), steady over a range (the proof samples RSS every 15 s).

## Revisit triggers

- A stop that leaves a partly written frame file (the rename makes that impossible today).
- A need to resume an API job (then the job path gets the same start-at-first-missing rule).
