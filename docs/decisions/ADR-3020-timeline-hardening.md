# ADR-3020: Timeline hierarchy hardening: what grouping must never change, and the budgets it is held to

Status: accepted

## Context

Phases 1-4 added groups, overview lanes, Find and the layout controls. Each phase tested its own feature. Phase 5 asks
the questions that span all of them: does any of it reach playback, does undo walk every edit back exactly, do old
projects and Neon Dreams round-trip, and does the strip still fit the plan's budgets at its target size.

## Decision

The guarantees, each held by a test:

- **Grouping changes nothing that plays.** A project with nested, coloured and locked groups, folds, a track height and
  the flat view bakes the same timeline and plays the same frames as the same project without them, forward and by
  jumps. Saved again, the two files differ only in `timelineGroups` and `editor.timeline`.
  (`tests/integration/test_timeline_hardening.cpp`.) A two-second `--range` render of a Neon Dreams copy with and
  without groups gives byte-identical frames (checked in the phase report, not in a suite: it needs the owner's cast).
- **Neon Dreams round-trips.** With every actor in a group, the first locked and folded and the density set, its
  sequence and bake are unchanged and the organisation saves back as it was loaded (`[neon][generated]`, skipped when
  the generated scene is absent).
- **Undo and redo are exact.** One session through every group edit, the person's and an agent's request with its
  organising pass, snapshots the organisation and the sequence after each. Undoing all of them passes back through
  every snapshot; redoing passes forward through the same ones. Folds and track heights are view state and are not
  steps. The person's tracks keep what they play throughout. (`test_timeline_tools.cpp`.)
- **Budgets** at 500 tracks, 10,000 clip cues and 36 groups four deep, best of seven, release build
  (`tests/unit/test_timeline_budget.cpp`, `[needs-lock]`): rows plus row offsets under 1 ms; a keystroke in Find
  (matching every clip name plus the rows the match leaves) under 2 ms; the search index under 5 ms. The overview
  lanes keep their own 1 ms budget (ADR-2970).

No new agent tool. The agent tools of Phases 1-4 are in the undo sweep and covered by the playback guarantee, because
both read the project the tools write.

## Consequences

- A change that makes grouping reach the sequence, the bake or the saved file outside its two keys fails a CPU test.
- The Handbook and Live Scene Guide timeline sections wait for the owner's approval of the visuals.
