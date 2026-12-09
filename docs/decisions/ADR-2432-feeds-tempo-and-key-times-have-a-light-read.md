# ADR-2432: The feeds, the tempo override, the beat anchor and a track's key times have a light read

- Status: Accepted (2026-12-08), eng/113-edit-gaps
- Used by: Studio's **E-7 Audio** tab (feeds, tempo, anchor) and **E-8 Timeline** tab (key times), `ui/114-e7e8`, which read
  `document.get {project}` today.
- Code: `src/ai/engine_tools.cpp` (`audio.get_feeds`, `sequencer.get_state`).
- Tests: `tests/unit/test_api_edit_gaps.cpp` (`[adr2432]`).

## Context

The only source of the feeds, the artist's tempo, the beat anchor and the exact time of a key was `document.get {project}`:
a whole-document serialisation, `never` in a show (ADR-2411) and heavy outside one. A tab that shows two numbers should not
need it.

## Decision

- **`audio.get_feeds`** (read-only, **Safe**): `{feeds, transport, tempoOverride, beatAnchor}`. `feeds` and `transport` are the
  project document's own blocks, as `Engine::projectBlock` writes them (the shape `document.patch` edits; `{}` when the
  project has none, meaning the mix feeds everything and no loop or tempo is set), and `tempoOverride` (`{bpm, source}`) and
  `beatAnchor` are lifted out of `transport.tempo` (null when unset). Only a tempo the artist set is here; the detected
  tempo is `audio.get_analysis`. Cost: two small block writers, no document, no file reads.
- **`sequencer.get_state {keys?, target?}`** (still Safe): `keys: true` adds `keyTimes` to each track, the exact times in the
  track's own time base, ascending: the names `sequencer.move_key` and `sequencer.delete_key` take. `target` limits the tracks
  to one parameter path so a per-row poll stays small. Without `keys` the answer is unchanged.
- Shots and markers already have a light read: `sequence.get_state`.

## Consequences

- One tool added (`audio.get_feeds`, since 3, Safe: a read states its tier by the registration helper, so the live-policy
  sweep needs no row); one optional input pair added to `sequencer.get_state`. The catalogue, docs and `tool_ids.gen.hpp` are
  regenerated.
