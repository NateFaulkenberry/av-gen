# ADR-2225: crowd commands are a time-keyed schedule; the crowd at t is a pure function of t; checkpoints make a seek cheap

- **Status:** Accepted (2026-11-26), on `eng/115-crowds` (115 programme, Agent 3). The owner **confirmed** 115 decision C3 on 2026-11-27: crowd commands are a time-keyed schedule in document data.
- **Code:**
  - `src/crowd/crowd_desc.{hpp,cpp}` (the scene file's top-level `crowd` block);
  - `CrowdWorld::advanceTo`, `advanceToStep`, `recordCheckpoint` and `pose`;
  - `Composition::updateBehaviour`, which drives the crowd before the entity early-out.
- **Tests:** `tests/unit/test_crowd_world.cpp`:
  - 801: a checkpointed seek equals a from-zero replay at 10 random seconds;
  - 803: a 30 fps play equals a cold seek, and the node is drawn where the crowd says;
  - schema round-trip.

## Context

ADR-091 split the world into a baked tier (pure, seekable) and a live tier (stateful, reset on seek). ADR-700 made the live tier exact with checkpoints.

A navigated crowd is history-dependent: avoidance has no closed form. If commands arrived as live calls, its state would also depend on when somebody clicked, and no seek could reproduce it.

## Decision

1. **The scene's `crowd` block holds:**
   - `groups`: radius, speed range and buckets, avoidance settings, seed, gait, clips;
   - `walls`;
   - `schedule`: entries `{at, group, command: goto|wander|hold|formation, points|area, policy: spread|index, arriveRadius, face, stagger, dwell, formation: {shape, spacing}}`.

   The Session tools, after API level 3, edit this block. They never push commands into a running simulation.
2. **The crowd at timeline second t is the state after `floor(t × 60)` fixed steps.**
   - A play, a seek and a range render all call `advanceTo(t)`. It steps forward, or restores the nearest checkpoint at or before the target and replays.
   - Checkpoints are taken every second of film. The set is thinned evenly past 2,048, as ADR-700 does.
   - Their validity is the input key: the block, the agents and the surface's content key. A changed key resets them.
   - The drawn pose between grid instants is extrapolated by at most one step, and never fed back. So frame rate cannot change the simulation, which ADR-990 had to fix separately for entities.
3. **Inputs are pure:**
   - every random choice is a hash of (group seed, schedule entry, member, counter);
   - the crowd reads no signal bus, no entity and no route.

   Parameters under `crowds/<group>/…` arrive in phase B3, and integrated routes onto them will be refused.
4. **The crowd keeps its own checkpoints, behind the one seek entry point.**
   - The crowd reads nothing the entity replay produces. So its seek is independent, and it works in scenes with no entities, where `updateBehaviour` returns before the entity pass.
   - **There is one entry point.** `Composition::seekWithDirector`, the only seek `Engine::seekSeconds` calls (Studio, the API, `RenderJob` and `--range` all go through it), seeks the crowd first, to the same second on the same 1/60 grid. No caller can seek one without the other.
   - **The coupling rule.** The day the crowd reads an entity (entity obstacles, ADR-2223 §7.7 of the plan), or an entity reads the crowd (density, avoidance of the crowd), the crowd must join `EntityWorld::seek`'s `SeekHooks.capture/restore`, so one replay drives both. Short of that, the two seeks must be proven to agree.
   - **Enforced by** `tests/unit/test_crowd_world.cpp`, "crowd lab 804". In a scene with both wandering entities and a crowd, one `seekWithDirector` from a warmed state must equal a play from zero, for the crowd's state hash and every entity's position. The targets fall inside schedule entries: mid-departure-stagger, mid-walk, mid-dwell. The test asserts that all three states were in fact hit.

- **Schema.** `/crowd` is registered `x-avgen-untyped` in `src/api/schema_types_scene.cpp` (a data-only line, under the L3-gate exception the orchestrator granted). It must be typed before the phase B3 `crowd.*` Session tools land.

## Consequences

- A scrub replays at most one second of crowd (warm). A cold first seek deep into a film replays from the nearest checkpoint, or from zero. A background pre-roll at load is phase B3 work.
- The rig's cross-fade is player state. A seek that lands inside a 0.2 s idle/walk fade draws the incoming clip without the fade. The crowd's own state is exact.

## Amendment (2026-12-01, phase B3b): the `formation` command

Group formations are a schedule command, so they are document data and seek-exact like the rest. These are **not** ADR-2222's "formations", which are the bobbing islands' per-island local navmeshes (research report §2.3). Those are a later item, tied to Agent 5's Neon Dreams needs.

1. **The command.** `{"command": "formation", "points": [[x, z]] | "area": {...}, "formation": {"shape": "line|column|wedge|cluster", "spacing": metres}}`. The destination is the area's centre, or the first point.
2. **The anchor.** A virtual leader starts at the members' centroid and gets one route to the destination when the command fires.
   - Each step it walks that route at the group's slowest cruise speed, scaled by the smaller of `clamp((3 - e) / 2, 0, 1)` and `clamp((4 - m) / 3, 0.25, 1)`. Here `e` is the members' mean distance from their slots and `m` the largest. So it waits for the group, and for a queue at a portal. It also slows for its worst straggler, but never below a quarter of its speed on that account, so one wedged member cannot freeze it. (Mean alone left two stragglers among 16 closing at 0.5 m/s: 902 took 10.3 s to form again.)
   - It skips to the next route corner whenever that corner is in plain sight, as agents do, so a grid route's chain of cell corners does not make it zigzag.
   - Its heading turns toward the next corner no faster than the outermost slot can follow: `omega = clamp((0.95 maxSpeed - v) / reach, 0.1, 1.5)` rad/s, with `reach` the farthest slot from the anchor. (At a flat 1.5 rad/s the end slot of a 16-wide line would move at up to 12 m/s, far beyond any member.)
3. **The slots.** They are placed relative to the anchor and turned to its heading:
   - line: side by side, the anchor at the centre;
   - column: two abreast, the anchor at the head;
   - wedge: a V opening backwards from the anchor;
   - cluster: a golden-angle spiral round the anchor.
4. **Slot assignment** happens once, when the command fires, as a pure function of the positions at that step (ties: member order).
   - **Line, column and wedge:** members and slots are both ordered along the formation's own axes and paired in that order. A line is ordered left to right; a column and a wedge front to back, then left to right. Nobody crosses anybody to reach a slot.
   - **Cluster:** slot j, centre outwards, goes to the nearest member not yet placed.
   - (Nearest-member pairing for every shape had two members swap places when a wedge became a column. They blocked each other 1.3-1.7 m off their slots for the whole leg.)
5. **Keeping station.** Each step a member's goal is its slot, pushed clear of static solids.
   - **In sight of the slot:** the member's preferred velocity is the anchor's velocity plus 1.5/s times the offset to the slot. It is capped at 0.95 of the group's maximum speed, or by the Reynolds arrive once the anchor has stopped.
   - **Out of sight** (round a corner, or beyond a door): the member asks the counted path queue for a route to the slot, but only when its current route ends more than 2 m from where the slot now is.
   - A member arrives when the anchor is at the destination and the member is within `arriveRadius` of its slot. It then faces the way the formation walked, unless the entry sets `face`.
6. **Portals.** Formation members are ordinary portal members (ADR-2224). A line too wide for a door degrades to the portal's one-way queue, and the anchor waits for the members to catch up beyond the door, so the formation re-forms there.
7. **State.** The anchor, heading, route, cursor, done flag and each member's slot are `CrowdState`. They are checkpointed and hashed.

**Tests:** `tests/unit/test_crowd_world.cpp`, on lab e09:
- 901: each shape is kept while walking (median member's slot error at most 0.3 m, the 90th-percentile member's at most 0.5 m), with no overlap or penetration;
- 902: a line through e04's 2 m door gives way to a queue (some member more than 2 m off its slot), forms again within 10 s of the last member crossing (every walking member within 0.5 m of its slot), and all 16 arrive;
- 906: a checkpointed 8-thread seek equals a 1-thread replay from zero across all the legs.


## Amendment (2026-12-06, phase B3b part 2): the crowd's parameters

Item 3 above said parameters under `crowds/<group>/…` would arrive in B3 and that integrated routes onto them would be refused. This is that. `crowds/<group>/…` is where ADR-2117's `look`, `sway`, `lag` and `lookTarget` already live; the group's name is the one crowd concept (115 O2).

1. **Simulation parameters.** `speedScale` (0.5..1.5, default 1), `gather` (0..1, default 0) and `density` (0.5..2, default 1) change what the crowd *does*, so they are inputs of the 1/60 step, never of the frame being drawn. `CrowdWorld::setInputs(fn, key)` takes `fn(group, step)`; the step's inputs are `fn` at that step.
   - `look`, `sway`, `lag` and `lookTarget` stay pose-only inputs, read per frame (ADR-2117).
2. **`speedScale`** multiplies every member's cruise speed (the seeded, bucketed draw of ADR-2226). The scale is clamped to 0.5..1.5 and snapped to steps of 0.05, so the walking rate takes a few values and pose sharing (ADR-2116) survives; 1.0 is exact, and a scale of 1 leaves every state bit unchanged. A scale above 1 never takes a member past `maxSpeed`.
3. **`gather`** (0..1, default 0) blends a member's goal toward the group's destination: 0 is the goal the schedule gave (its slot, or wander point), 1 is the destination, which is the area's centre or the mean of the command's points. It is read **at the step a goal is set** (a goto or wander command firing, a wanderer choosing its next point), so a goal is state and the parameter's later changes do not drag a walker already on its way. It does not apply to formations: a member's slot already follows the anchor. Clamped to 0..1; neutral at 0, bit for bit.
4. **`density`** (0.5..2, default 1) scales the spacing of slots. In a destination *area* the goals are scaled about its centre (explicit points have no spacing), read at the step a goal is set as `gather` is. A *formation's* `spacing` is scaled every step, so the shape breathes as the parameter moves and the members re-seat. Clamped; neutral at 1, bit for bit.
5. **Where the values come from.** Offline: what a play would build at each instant of the 1/60 grid -- the base, then the timeline's tracks (ADR-018 order; a beat-timed one on the song's beats), then the routes in op order -- from the engine's **one route record** (`Engine::ensureRouteRecord`, ADR-1998's tile-motion record generalised): the routes onto the union of the moving ground's and the crowd's parameters run once over the song, and each surface composes its own series from that record. The series' content key (the record's key, the bases and the tracks) is the crowd's *inputs key*; a different key drops the crowd's checkpoints and starts again from step 0, exactly as a changed block does. A route the record cannot rebuild (a control, state or entity source) leaves the parameter on its base offline and is reported once. Live there is no seek, so the crowd reads this frame's final value.
6. **Integrated routes are refused.** A route whose chain integrates (`chain.integrate`) onto `…/crowds/<group>/{speedScale,gather,density}` is rejected by `Modulator::bind` with a message naming the parameter and the reason; it does not bind and moves nothing. A route that smooths (attack, decay) is allowed: its replay is exact (ADR-901, ADR-2239). The refusal is kept after ADR-2239 because the crowd replays from its own checkpoints, not from the route's chain.

**Tests (part 2):** `tests/integration/test_crowd_route.cpp` (a route and a track onto speedScale reach the offline crowd and equal a seek; an integrating route is refused) and `tests/unit/test_crowd_params.cpp`: the quantiser; the path rule; the refusal (and that a smoothing route and an integrating route elsewhere bind); scale 1 is bit-identical to no inputs and a larger scale walks farther; a changing scale equals a replay from zero on a checkpointed seek, and a new key drops the checkpoints; the composition registers `speedScale`, `gather` and `density` and reads their bases; gather draws arrivals toward the destination and density packs or spreads slots; both are neutral at their defaults and clamped; changing gather and density equal a replay from zero on e08 and e09.

## Amendment (2026-12-09, piece E): the nav.* and crowd.* Session tools

The Session tools the first paragraph of this ADR promised. They edit the `crowd` block; none pushes a command into the
simulation, so the crowd stays a function of (time, block, surface) and a seek agrees with a play.

- **How an edit works.** The tool reads the block (`crowdToJson`), changes it, validates it with `crowdFromJson` (the same
  validation a scene load runs, so an edit the scene file would refuse is refused with `INVALID_ARGUMENTS` and the block
  untouched), installs it with `Composition::setCrowdDesc` (crowd, navigation mesh, and the parameters of a crowd name that
  is new), and rebinds the engine.
- **Tools.** `nav.get_state`, `nav.query_path` (Safe reads); `nav.set_surface`, `nav.set_wall`, `nav.remove_wall`,
  `nav.set_portal`, `nav.remove_portal`, `nav.build`; `crowd.get_state` (Safe read); `crowd.get_state_at` (Paused);
  `crowd.set_group`, `crowd.remove_group`, `crowd.assign_nodes`, `crowd.schedule`, `crowd.unschedule`.
- **Show tiers.** Every block edit is Never: it installs the crowd again and may rebuild a navigation mesh, which a show
  cannot afford, and a structural edit is never held for later. `nav.build` is Never as a job. `crowd.get_state_at`
  simulates a copy of the crowd forward on the main thread, so it is Paused. The two reads are Safe. The sweep in
  `test_api_live_policy.cpp` pins each.
- **No `crowd.set_params`.** The per-group parameters (`crowds/<group>/speedScale`, `gather`, `density`, `look`, `sway`,
  `lag`, `lookTarget`) are ordinary parameters, so `parameter.set`, timeline tracks and modulation routes already drive
  them, with the same hold tier as any other parameter. `crowd.get_state` lists each group's paths.
- **Deviations from the plan.** `nav.build` carries the Job execution class as a label; it runs inside the call and does
  not go through the job table. Measured on the lab scenes (a navmesh surface on e03, 200 agents, 206 nodes): a fresh build
  is 15 ms and a cached one 1 ms (e02: 6 ms), so a job would cost more than the work. A scene with far more static
  geometry would change that; the mesh build reads the composition, so it would have to be split into a gather on the host
  thread and a cancellable build on a worker first. Regions are the block's walls and portals; there are no reachability
  or off-mesh link tools. Nodes are not spawned (an agent is a node that exists; `crowd.assign_nodes` gives it a group).
  Baking a crowd is piece B4, not here.
- **The `/crowd` schema** is typed now (surface, portals, walls, groups, schedule, `pathsPerStep`, `threads`) with the
  required keys the parser requires, and every shipped lab scene validates against it.
