# ADR-2540: a crowd schedule entry names what its members do on arrival, and the walkable layer they route on

- **Status:** Accepted (2026-12-12), on `eng/115-crowd-follow-ups`. These are E-C1 and E-C2 of the Neon Dreams integration plan (115, Stage B, section 6).
- **Code:**
  - `src/crowd/crowd_desc.{hpp,cpp}`: `ScheduleEntry::arrivalClips` and `layer`, and the scene file's `clip`, `clips` and `layer` keys;
  - `CrowdWorld::pose` (the arrival clip) and `CrowdWorld::layerOf` (the layer hint);
  - `src/nav/nav_surface.hpp` and its two backends: `findPath`, `staticObstacles` and `lineClear` take an optional layer height (`nav::kNoLayer`: none);
  - the `/crowd` schema and the `crowd.schedule` tool text; `docs/crowd-lab/README.md`.
- **Tests:** `tests/unit/test_crowd_followups.cpp` (a two-level fixture: ground, deck on posts, ramp).

## Context

ADR-2225 gave a group one idle clip, so "wait at home on one clip, dance on another" cost one group per clip. ADR-2221 left the navmesh surface one `layerHint_`, the highest surface, so an agent could not be sent under a deck.

## Decision

1. **`clip` or `clips` on a schedule entry (E-C1).**
   - It is what members do while they stand at that entry's destination: arrived (`goto`, `formation`), dwelling (`wander`) or held (`hold`). Unset: the group's idle clip, as before.
   - A list gives each member one by a seeded draw (group seed, entry, member index), so it is a pure function of the block.
   - An empty name releases the member: `pose.clip` is null, so the composition pushes no clip and a sequence cue (or the node's own animation) plays. That is the room for cues on arrived members.
   - **No new state.** The clip is read from the command each member already holds (`CrowdState::command`), so the checkpoints and `stateHash` do not change, and a seek shows what a play shows. A walking member keeps its walk clip; the entry's clip starts when the member stops. A `hold` on a member already standing changes the clip at once, with no cross-fade (the activity did not change).
   - The group's `clips.idle` stays as the default; nothing is replaced, so no scene needed migrating.
2. **`layer` on a schedule entry (E-C2).**
   - It is the height (metres) of the walkable layer the destination is on. While an entry with a layer is a member's command, the member's path query starts on the layer it stands on (its own height) and ends on `layer`, and its corridor shortcuts, wall steering and slot clearing ask the surface about its own layer. A formation's anchor routes from the members' mean height to `layer` and walks on `layer`.
   - Unset: every question carries `kNoLayer` and the surface answers with its one hint, exactly as before. The grid ignores the layer.
   - The layer is read from the command, as the clip is, so it is not new state, and the input key moves only for blocks that set it (the key hashes the block's JSON, which writes the new keys only when set).
3. **Not done: E-C3, the beat-locked stride.** It needs a tempo the crowd may read. The crowd reads no signal bus and no route (ADR-2225), so the tempo would have to be document data (a `bpm` and offset in the crowd block, or in each group) and the cruise bucket, `Gait::playbackRate` and the clip phase would have to be nudged together so that contacts land on the beat without leaving the 1/32 rate quantum that pose sharing (ADR-2116) depends on. It changes every walker's rate and so every Neon Dreams frame that has a walker once it is switched on. Not small, and it wants the owner's look review; written up here, not built.
4. **Not done: E-C4** (a pre-roll before t = 0), as requested.

## Consequences

- Neon Dreams' crowd data is unchanged by this: none of its entries sets either key. Using the keys there is integration work.
- A member's layer is its own height, which the surface sets from where it stands (`ground`), so an agent that starts on a layer the surface does not have at its XZ is moved to the nearest one within 3 m, as it was before.
