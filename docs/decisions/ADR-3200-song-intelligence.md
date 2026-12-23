# ADR-3200: Song intelligence reads finished analysis and changes nothing that plays

Status: accepted

## Context

The engine analyses a whole song and every stem and keeps the result, but an agent can read only the frame at the
playhead, and a song's sections are found only while Studio's sequence panel is drawn (docs/music-intelligence/01). The
plan (03-plan.md) adds a song overview, timelines, stem comparison and sections with no window open.

## Decision

- A new folder, `src/music/`, in `avgen_core`: pure functions from finished analysis (`AnalysisTrack`, `StemTrack`, the
  beat clock's `TrackedGrid`, `Meter`) to plain result types (`music/types.hpp`). No engine, no thread, no signal.
- Every estimated value carries its kind, source, confidence (or none) and basis. What cannot be given is absent and
  listed with a reason; it is never 0.
- Sections found this way are kept in the analysis cache (ADR-3071) under a key built on the song's own key
  (`Engine::trackKey()`). A reader sees the project's own sections first, so a person's edit always wins.
- Stems are described by what they do. Nothing names an instrument (ADR-1784).
- Agents reach it through `audio.analyze_song` (a CPU job that finds sections), `audio.get_song_overview`,
  `audio.get_timeline`, `audio.compare_stems`, `audio.set_feeds` and `audio.apply_sections`. The last two are undoable
  edits over the project-block path. In a show only the overview and the timeline answer: the job is new work, the edits
  rebuild what is playing, and a comparison grows with the square of the stem count on the host thread.
- "Together" is only said against a chance level: the same share with one stem moved along the grid. The tracked beat can
  be wrong, and moves along a wrong beat miss the grid the stems share, so the pair's own pulse (80 to 220 ms, read from
  their onset differences) is tried too and the higher level counts.
- Beats per bar is reported as assumed, never detected, and a tempo with weak evidence says it may be no beat at all.
- The Music Lab's truth and estimate files share one shape (`tools/music_lab/FORMAT.md`), so the engine and any other
  method are scored by the same code.

## Alternatives considered

- Publishing the new values as signals: rejected. A signal is a playback contract, and none of this needs to run per
  frame.
- Letting the background job write sections into the project: rejected for the job itself. A worker must not touch the
  document; writing them is a separate, undoable tool on the host thread.
- Extending the Audio Response Lab's manifest: rejected. It describes sample-exact events of one fixture; this one has
  to describe real songs with parts unknown, and other people's annotations.

## Consequences

Playback, saved scenes and renders cannot change through this folder. Results cost a read of stored frames, so they are
worked out on request; only section detection is worth caching.

## Revisit when

A result is needed per frame, or a provider outside the engine is adopted.
