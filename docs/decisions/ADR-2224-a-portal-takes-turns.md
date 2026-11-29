# ADR-2224: a portal takes turns: counter-flow through a doorway is crowd-level state, not avoidance

- **Status:** Accepted (2026-11-29), on `eng/115-crowds-b3`, phase B3a.
- **Code:**
  - `crowd::PortalDesc` and the crowd block's `portals`;
  - `CrowdWorld::updatePortals`;
  - `CrowdState::{portalActive, portalSliceStart, portalSwitches, heldAt}`;
  - the held-agent hold point in `preferredVelocity`;
  - the debug layer's portal line and the colour of a held agent.
- **Tests** (`tests/unit/test_crowd_world.cpp`):
  - "crowd lab 401": counter-flow with a portal;
  - "crowd lab 402": the same scene without the portal, as the control;
  - "crowd lab 403": checkpointed seek with 8 threads equals a 1-thread replay from zero.
- **Lab:** `examples/labs/crowd/e04-intersecting`.

## Context

The 115 Stage A spike measured the textbook ORCA failure. When opposing dense flows meet at a 2 m door they deadlock: 66 of 100, and 86 of 200, got through in 180 s. Better avoidance does not fix this, and keep-right lanes inside the door made it worse. The fix the spike measured is a door that takes turns. With it, 200 of 200 got through in 127 s with 0 stuck agent-seconds.

## Decision

1. **A portal is document data.** It is two jambs plus `approach`, `slice` and `holdBack`, written in the crowd block. Agents approaching to cross a portal are those within `approach` metres whose goal is on the other side of the jambs' line.
2. **One direction is admitted at a time.**
   - The first approaching agent, in agent order, sets the first direction.
   - The direction switches when the other side has someone waiting and either nobody admitted is still approaching, or the admitted direction has held the door for `slice` seconds.
   - Every count is per step, so there is no clock in it.
3. **A held agent waits beside the door, not in front of it.** It stands `holdBack` metres from the door and off its axis, so the admitted flow has a corridor through.
   - Waiting is not counted as being wedged, so it triggers no replans.
   - An agent already in the doorway always finishes crossing.
4. **The controller is checkpointed crowd state** (ADR-2225). A seek, a replay and any thread count give the same turns (test 403).

## Consequences

- Portals are authored. Detecting narrow navmesh edges automatically is a later item.
- A portal inside a dense crowd still lets waiting bodies drift. The hold point is a preference that ORCA resolves, not a wall.
