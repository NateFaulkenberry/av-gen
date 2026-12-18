# ADR-2970: A folded timeline group draws an overview lane of its tracks' activity

Status: accepted

## Context

A folded group (ADR-2900) hid its tracks entirely: its row said how many tracks were inside but not when any of them
did anything, so finding the moment a folded crowd starts moving meant unfolding it and scrolling.

## Decision

A folded group's row draws, on the time axis, where the tracks inside it (nested groups included) are active, and how
many. An actor is active:
- in the span of every named clip cue (to the next cue or the end of the piece, as the strip draws it);
- in its path's span when the path is on;
- from its first key to its last when it has two keys at different times;
- **wherever a parameter-timeline track on its node moves** (owner's decision on the plan's Q2, 2026-12-18): a track
  whose target is `nodes/<node>/...` (the actor's `node`, or its id when that is empty; a child node's path counts for
  its outer node) is active from a key to the next one whose value differs in any keyed component, runs merged. A
  disabled track counts for nothing; a looping track that moves counts from its first key to the end of the piece; a
  track timed in beats is not counted (the bins are seconds). This is what makes Neon Dreams' walkers, whose motion is
  `nodes/<n>/position|rotation` keys rather than actor keys, show on their group's lane.

`seq::GroupActivity` (`src/seq/timeline_activity.*`, ImGui-free; first in `src/ui/timeline/`, moved beside the groups model by ADR-2971 so the `timeline.group_activity` tool can read it) cuts the piece into a power of two of bins (about eight
a second, 64 to 4096), merges each actor's spans into bin ranges so a track counts once per bin, sums the ranges of
every group's tracks with a difference array, and keeps a max pyramid per group, so the largest count under one pixel
column is an exact segment-tree read of a few entries at any zoom. Every group is built at once and the lot is kept
until the sequence revision, the groups revision, the project revision (`Engine::revisions().project`, which every
authored edit bumps, the parameter timeline's and undo's included: the timeline has no revision of its own), the cast
(count, first and last id) or the piece's length changes;
nothing is built while no group is folded. A frame that changes none of these builds nothing (`builds()` counts).

Drawing: one bar per run of pixel columns with the same count, as tall and as bright as the count is of the group's busiest moment
(at least a third of the lane), in the group's colour (the accent when it has none). Hover shows "N of M tracks
active" for the column under the pointer, with a hand cursor. A press on a column with activity unfolds the group and
moves the playhead to the moment pressed; a press where there is none is empty lane space, as before (a band starts).

## Consequences

500 tracks, 10k cues and 36 groups four levels deep rebuild in well under the plan's 1 ms (unit test `[timeline-activity]`).
The overview is presentation only: no project data, no undo entry. Keying on the project revision means any authored
edit (a slider drag elsewhere) rebuilds the lanes once per edit while a group is folded; the rebuild is cheap enough
that a finer key was not worth a timeline revision threaded through its 26 writers.
