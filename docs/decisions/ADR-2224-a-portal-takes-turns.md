# ADR-2224: a portal takes turns: counter-flow through a doorway is crowd-level state, not avoidance

- **Status:** Accepted (2026-11-29), on `eng/115-crowds-b3`, phase B3a.
- **Code:**
  - `crowd::PortalDesc` and the crowd block's `portals`;
  - `CrowdWorld::updatePortals`;
  - `CrowdState::{portalActive, portalSliceStart, portalSwitches, heldAt, queuedAt, portalMember, admittedAt, portalLane, portalRow}`;
  - `CrowdWorld::{portalGeometry, queuePoint}`, and the queue point in `preferredVelocity`;
  - the debug layer's portal line and the colours of a held agent (pale yellow) and a queued one (violet).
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
   - `slice` defaults to 5 s, the best of the tuning sweep (below).
3. **A turnstile admits at most K at a time; everyone else stands at a queue point.** (Added in review: the first controller left the admitted side to press into the door, 70-79 stuck agent-seconds at 200 agents, and neither a headway cap nor a doorway-clear guard helped; see the sweep below.)
   - Every agent crossing a portal is a **member** of it from entering the `approach` box until it has crossed. Membership is sticky, so a queue longer than the box keeps its back rows.
   - A member that is not admitted stands at a **queue point**: lane `l`, row `r` on its own side. Lanes are files standing back from the wall on both flanks of the door, alternating flanks, the first 1.2 m beyond each jamb and the rest one spacing further out, as far as the `approach` box. Row 0 stands `holdBack` metres from the wall's line; later rows step back one spacing each. The space straight in front of the door stays a corridor for those coming through. A newcomer joins the shortest lane on its side (ties: nearer the jamb) at the back, and rows compact toward the wall as the front leaves.
   - (A first layout put the lanes square in front of the door, 11 across. Every agent coming through then walked into the other side's block: on 401 only 71 of 200 arrived by 120 s and 274.7 agent-seconds were stuck. Hence the flanks.)
   - A member of the admitted direction is **queued**; one of the other direction is **held**. Both are explicit, checkpointed and hashed controller states.
   - At most **K** members hold an admission. The front of the admitted side's lanes is admitted, nearest the door first. An admission lasts until the agent has crossed. A body already in the doorway is admitted whatever the count.
   - After a switch, the new direction is admitted only once the old direction's admitted agents have all crossed, so the two never meet in the door.
   - The geometry is derived, not authored: spacing = 2 r + 0.3 m (r the largest body); lanes = 2 (floor((`approach` - door width / 2 - 1.2 m) / spacing) + 1); K = 2 floor(door width / (2 r + 0.1 m)). At e04 (2.3 m door, r 0.3 m, `approach` 8 m) that is 0.9 m, 14 lanes (7 a flank) and K = 6.
   - Waiting at a portal is not counted as being wedged, so it triggers no replans.
4. **The controller is checkpointed crowd state** (ADR-2225). A seek, a replay and any thread count give the same turns (test 403).

## Consequences

- Portals are authored. Detecting narrow navmesh edges automatically is a later item.
- A queue point is a preference that ORCA resolves, not a wall; a body pushed off its point is measured as such (below).
- Queue points are placed by geometry alone. They do not yet test the navmesh, so a portal next to a wall or an obstacle can put a lane where nobody can stand. Checking the points against the surface is a later item.
- **Measurement.** The lab counts three non-moving buckets separately. *Held* is any held agent. *Queued* counts only while a queued agent stands within 0.5 m of its assigned point. *Stuck* is a Moving agent under 0.05 m/s that is neither. A queued agent pressing into a doorframe is therefore stuck, not queued.

## Tuning sweep (before the turnstile)

On 401 (200 agents, 180 s), 12 combinations of `slice` {8, 5} x a doorway-clear switch guard {off, 1 m} x a headway speed cap {off, 0.4 s, 0.8 s}:
- with neither guard, `slice` 8 gave 78.6 stuck agent-seconds and `slice` 5 gave 70.0 (all 200 arrived);
- the headway cap jammed the admitted queue (57-195 of 200 arrived, 1092-7711 stuck);
- the doorway-clear guard stalled the switch (2 or 0 switches, 448 or more stuck).

Neither guard was kept.
