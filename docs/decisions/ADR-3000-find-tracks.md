# ADR-3000: Find tracks on the timeline: search and filters, as view state

Status: accepted

## Context

A project with hundreds of tracks (Neon Dreams has 205 actors, the 500-actor test project 500) needs a way to find
one by name or by what it is doing, without unfolding every group or scrolling.

## Decision

A **Find** row above the Sequence panel's strip has these controls:
- a text field;
- three toggles: **Active now**, **Clips in view** and **Selected**;
- **Clear**, and a count of the tracks shown ("3 of 205 tracks"), both only while a search is on.

`seq::TrackIndex` (`src/seq/timeline_filter.*`, ImGui-free) holds the words each track can be found by:
- its id;
- the node it drives;
- the names of every group above it;
- its clip names.

It also holds when the track is active (the Phase 2 activity: clips, path, keys and its node's parameter motion) and
its named clips' spans. It is rebuilt only when the sequence, the groups or the project revision changes. The project
revision is in the key because the parameter timeline has no revision of its own.

A filter keeps a track when both of these hold:
- every word of the text is found in one of its names (case ignored);
- every toggle that is on holds: active at the playhead, a named clip overlapping the time shown, or selected.

What the filter keeps is measured every frame, since the playhead and the view move, but the rows are rebuilt only
when that changes.

The rows are the kept tracks and every group above one (`seq::filteredGroupRows`), all shown open with the count of
kept tracks below. The folded set is never touched, so Clear gives back exactly the rows there were.

The search is view state: it is never saved in the project and never an undo entry.

## Consequences

- Dragging rows while a search is on moves them within the tree as it is, since a row's place is its place in its
  group.
- The index sees sequence actors only, the only tracks the strip has rows for.
