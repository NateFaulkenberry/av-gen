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
   - `slice` defaults to 8 s. A 5 s slice lowered 401's stuck time (70.0 against 78.6) but cost throughput: 402 with the portal got 152 of 200 through by 120 s against 175, which misses the acceptance rule below (four times the no-portal 39 is 156).
3. **A held agent waits beside the door, not in front of it.** It stands `holdBack` metres from the door and off its axis, so the admitted flow has a corridor through.
   - Waiting is not counted as being wedged, so it triggers no replans.
   - An agent already in the doorway always finishes crossing.
4. **The controller is checkpointed crowd state** (ADR-2225). A seek, a replay and any thread count give the same turns (test 403).

## Consequences

- Portals are authored. Detecting narrow navmesh edges automatically is a later item.
- A portal inside a dense crowd still lets waiting bodies drift. The hold point is a preference that ORCA resolves, not a wall.

## Acceptance: the stuck limit is relative to one-way flow (owner, 2026-12-01)

The research plan's limit was absolute: at most 10 stuck agent-seconds per 100 agents, 20 at 200. It was set before anything was measured, and the measurements showed it cannot be met by a door at that density. Stuck time grows much faster than the crowd: one-way flow through the same 2 m door with no portal leaves 3.8 agent-seconds at 50 agents (301), 19.3 at 100 (302) and 197.4 at 200 (303). Counter-flow through a portal can do better than one-way flow with no portal, but not ten times better.

The owner replaced it with a relative limit and three companions, all asserted by the tests:
1. **401's stuck time is at most half of one-way flow at the same size.** 401 measures the baseline itself in the same run (e03, 200 agents, 120 s), so it is never a number written down.
2. **401: all 200 arrive by 180 s**, overlap at most 0.03 m, and no wall penetration (at most 1 mm, float slack).
3. **402: the portal at least quadruples arrivals by 120 s** against the same scene without it.
4. **303's baseline is pinned to 197.4 agent-seconds, plus or minus 10%**, so the reference cannot drift unseen.

At acceptance (slice 8): 401 stuck 78.6 against a limit of 98.7 (half of 197.4); 200 of 200 arrived, overlap 0.0068 m, no wall penetration; 402 175 against 39 (4.5 times).

## What was tried against 401's stuck time (2026-11-30 to 2026-12-01)

401 (200 agents, 180 s) leaves 70-79 stuck agent-seconds: bodies of the admitted direction compressing at the door. One-way flow through the same door without a portal leaves 197.4 at 200 agents (303) and 19.3 at 100 (302). Nothing below was kept.

- **Tuning sweep**, 12 combinations of `slice` {8, 5} x a doorway-clear switch guard {off, 1 m} x a headway speed cap {off, 0.4 s, 0.8 s}. With neither guard, `slice` 8 gave 78.6 and `slice` 5 gave 70.0, all 200 arriving. The headway cap jammed the admitted queue (57-195 of 200 arrived, 1092-7711 stuck). The doorway-clear guard stalled the switch (2 or 0 switches, 448 or more stuck).
- **Turnstile v1**: at most K = 6 admitted, everyone else at queue points in lanes square in front of the door. Everyone coming through walked into the other side's block: 71 of 200 by 120 s, 274.7 stuck, 19951 agent-seconds not moving (held + queued + stuck).
- **Turnstile v2**: the same, with the lanes along the wall on both flanks and a corridor at the door. The queue was orderly but the admission rate starved the door: 52 of 200 by 120 s, 244.8 stuck, 24749 not moving.

