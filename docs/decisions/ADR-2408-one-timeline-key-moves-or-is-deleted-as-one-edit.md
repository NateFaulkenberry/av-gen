# ADR-2408: one timeline key moves or is deleted as one edit

- Status: Accepted (2026-12-07), eng/single-key-e40
- Code: `src/ai/engine_tools.cpp` (`sequencer.move_key`, `sequencer.delete_key`), `src/api/session.cpp` (the live
  policy's by-name list)
- Tests: `tests/unit/test_api_single_key.cpp`

## Context

A timeline's keys could be added (`sequencer.add_keyframe`) and a whole track removed (`sequencer.remove_track`), but
not edited one at a time. A Timeline panel that drags a key or deletes one had to remove the track and key it again,
which loses interpolation, tangents and mode on every other key. Plan E-14 needs the two single-key edits.

## Decision

- **`sequencer.move_key {target, component?, time, newTime}`** moves one key and keeps its value, interpolation and
  tangents. **`sequencer.delete_key {target, component?, time}`** deletes one.
- **A key is named by its track and its time** (in the track's own time base). A key has no id of its own, and its time
  is unique within a track: `Track::addKey` already merges keys within 1e-6 of each other. Matching uses the same
  1e-6.
- **Refused, with nothing changed:** no such track or key (`NOT_FOUND`); a move onto another key's time (`CONFLICT`:
  a move never replaces a key); a negative or non-finite `newTime`; the delete of a track's only key (`CONFLICT`: a
  track with no keys animates nothing, so `sequencer.remove_track` is the call).
- **Class rebind, undoable, one undo entry.** The edit capture already measures the whole timeline, so one call (or one
  transaction of several) is one history entry, and a rollback restores the timeline.
- **Refused during a show** like `sequencer.set_playhead`: both tools are on the live policy's by-name list, so a live
  host answers `BUSY` while a show runs. Studio's own sessions keep their exemption (the UI's live overlay is its own
  table and is not changed here).

## Consequences

- `schemas/tool-catalogue.json`, `docs/api/tools.md`, `docs/api/mcp.md` and `src/ui/session/tool_ids.gen.hpp` are
  regenerated (two new tools; additive).
- A track owned by an installed sequence is replaced when the sequence is re-installed, so a key edited on it does not
  survive that, exactly as `sequencer.add_keyframe` on it does not.
