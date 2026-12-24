# Contact and interaction: what exists today

Survey of main at 7fc35eec7. **Measured** means a program was run for this document; **read** means it comes from the code or an existing decision record; **inferred** is marked as such. No product code was changed, no test suite was run and no GPU work was done.

## 1. Summary

- The engine has most of the raw parts: foot-contact spans found in clips, two-bone reach and foot IK, checkpointed exact seek for bodies, a deterministic crowd, history recording, event signals, and shaders that bend every plant.
- **They are not connected.** Nothing turns a foot landing into an event, no character can push a plant, no surface remembers anything outside tile terrain, and no tool can say what touched what.
- **There is a determinism defect to fix first.** After a seek, bodies are in the right place but their legs are at a different point in the walk cycle than after a play (section 3). Any foot-contact system on top of that would give different contacts for a scrub, a range render and a full render.
- **There is no sound playback for sound design.** The engine plays one audio file. A footstep cannot make a sound today (section 6).

## 2. Against the spec

| Spec item | Exists | Reachable by an agent or scene | Gap |
|---|---|---|---|
| Foot contact | Spans per clip and joint: `src/scene/motion_analysis.hpp` (`detectContacts`, `ContactTrack`), kept in `SkinnedRig::clipContacts` | Yes, a glTF node's `contacts` joint list; consumed only by foot IK in `src/scene/composition.cpp` (`driveLayers`) | No event, no surface, no record |
| Hand and body contact | `ContactKind` lists Hand, Body, Custom | No. Nothing produces or reads any kind but Foot | All of it |
| Object and UFO landing | Tile terrain springs: `src/world/ground_source.hpp` `landed()`, `src/scene/tile_dynamics.hpp` | Tile terrain only | General landing detection |
| Bodies against plants | `DisturbanceField` in `src/core/plant_chain.hpp`, integrated chains in `src/spatial/vegetation_sim.hpp` | Camera wake only. **`DisturbanceField::add` has no caller** | Characters and objects |
| Sit, lean, climb | `InteractionDesc` in `src/entity/action.hpp` can name an activity | Partly: an activity clip can play at a prop | Fit to the prop, contact points |
| Plants bend | Vertex shader bend for wind: `shaders/wind_field.wgsl`, `shaders/procedural.wgsl` | Wind only | A contact input to the same bend |
| Footprints, wetness, flattening, trails | None | None | All of it |
| Plants and moss react to touch | About 50 effect kinds in `src/world/effects/kinds/`, triggered by beat, marker, proximity, signal: `src/world/effects/effect_trigger.hpp` | Yes, by proximity to a named node; not by contact, not per plant | Contact as a trigger |
| Water ripples and splashes | Procedural waves, and foam where obstacles meet water: `shaders/water.wgsl`, `src/rendering/water_renderer.*` | No contact input | Ripples, splashes |
| Dust, spores, leaves | GPU particle emitters | Yes, but not equal after a seek (ADR-360, a documented relaxation) | A seek-exact burst |
| Reach and touch | `Reach` pose layer, solver `src/scene/ik.hpp` | Parsed and tested, manual drive only, no example scene uses it | Link to an interaction, timing, touch points |
| Look at the thing | Look layer and gaze (ADR-989) | Yes | Link to an interaction |
| Pick up, carry, put down | Equip and Unequip hang a node on a socket | Crudely: no reach, no hand contact moment | Timing, hand fit, put down on a surface |
| Interact with other characters | `exclusive` interactions and sockets on a prop | Not character to character | Paired interactions |
| Direction and timeline | Sequence triggers `interactionComplete`, `volumeEnter`, `volumeExit`: `src/seq/events.hpp` | Live tier only; not fired again on a scrub (ADR-832) | Contacts as timeline data |
| Audio and music feeds | Event signals: `src/signals/signal_bus.hpp` | No contact source | Contact signals; sound playback |
| Crowds | `src/crowd/crowd_world.hpp`: fixed 1/60 steps, own checkpoints, clip phase in its state | Yes, `crowd.*` tools | No contacts |
| Level of detail | Crowd LOD, plant simulation budget | Partly | Contact tiers and budgets |

### Surface identity

There are three partial answers and none names a material you could step in:

- `GroundCategory` {Unknown, Terrain, Water, Authored}, `src/scene/ground_query.hpp`
- `SurfaceClass` {Vegetation, Terrain, Water, Rock, Architecture, Character, Effect, ...}, `src/scene/scene_types.hpp`
- Biome weights, `src/world/biome.hpp`, and slope, moisture and water depth from the terrain query

Nothing says mud, sand, snow, moss or ice.

## 3. Determinism: what holds and what does not

**Holds (read).** Entities replay in exact steps from checkpoints one second apart (ADR-700, `src/entity/entity.cpp` `seekExact`). The offline clock steps exactly one frame (ADR-990). A render job seeks at its own frame rate (ADR-2239). The crowd's poses are seek-exact and tested (`tests/unit/test_crowd_seek_pose.cpp`). `HistoryBank` records on play and on seek replay.

**Does not hold (measured).** `tools/foot_probe` on `examples/world/glowmere-valley-2-multicam.json`, 60 fps, CPU only. Same film second reached by playing from zero and by seeking there:

| Character | Body position | Largest joint difference at 10 s / 40 s |
|---|---|---|
| ember | same to the printed mm | 0.61 / 0.61 m |
| rook | same | 0.24 / 0.62 m |
| horse-2 | same | 0.32 / 0.06 m |
| cow-3 | same | 0.92 / 1.34 m |

Bodies match and legs do not. One example: rook's clip time at 40 s is 0.082 s after a play and 0.639 s after a seek. Characters with procedural motion on differ too, and their root moves by 0.02 to 0.26 m through body compensation. The probe came from a build of a nearby branch, not this exact commit.

**Cause (read).** `AnimationPlayer` (`src/scene/animation.cpp`) stores the time each state was requested. A seek replays the entities but not those requests, so the clip restarts from the seek. The existing parity tests compare bodies, not rigs, so they pass.

**Consequence.** A scrub or range render already draws different feet from the full render. This is worth fixing whether or not contacts are built.

Other known limits:

| Item | Status |
|---|---|
| Integrated plant chains and the camera wake | Path dependent and not reset on a live seek |
| Foot lock in `Stance` mode | Holds an anchor in rig memory; not scrub exact |
| GPU particles | Relaxed after a seek, by decision |
| Live playback | Variable frame time, so not bit-reproducible, by decision |
| Very large casts in the editor | Past 400,000 body steps a seek falls back to a window and reports itself inexact |

## 4. Reusable parts

| Part | Use |
|---|---|
| Clip contact spans | Foot landings with sub-frame times, without posing the rig |
| `src/scene/ik.hpp` status, requested, achieved and maximum reach | The measured reason a hand fell short |
| `HistoryBank` and checkpoints | The pattern for a log that is right after a seek |
| `TriggerClock` derived signals | Existing effects can answer to a contact by name |
| `pulseOffset` in `shaders/common.wgsl` | Precedent for a response that is a pure function of age |
| `crowd.*` tools | Model for tools that edit the document and query a simulated copy |
| Capability and reactive catalogues in `src/directing/` | Agents discover new responses from generated data |

## 5. Costs measured

**Microbenchmark, not the engine.** Synthetic: 26,000 plants on 200 x 200 m, two feet per walker, on an M2 Max under heavy load from other jobs. Read as order of magnitude.

| Walkers | Foot detection per step | Plant lookups per step | Contacts per minute | Log at 88 bytes each |
|---|---|---|---|---|
| 20 | not timed separately | not timed separately | 2,786 | 0.25 MB |
| 100 | not timed separately | not timed separately | 13,956 | 1.2 MB |
| 500 | 11 µs | 50 µs | 69,407 | 6.1 MB |
| 1,000 | 43 µs | 182 µs | 138,761 | 12.2 MB |

Finding contacts is cheap. Drawing the responses is where the cost will be, and that has **not** been measured. Existing record for the seek itself (ADR-700): about 12 ms per film second replayed, 15 to 30 ms for a typical scrub after the first.

## 6. Sound today

- `src/audio/arrangement.hpp` mixes placed clips into one buffer offline (start, trim, gain, fades). `audio_player` plays that one result.
- A render attaches that one file (`src/app/render_job.cpp`).
- There is no sampler, no one-shot, no voice mixer and no per-event sound.

Needed for footsteps and splashes: a deterministic list of sound events (sample, time, gain, pan) made from contacts, mixed by the existing offline mixdown. Hearing them live also needs a small voice mixer in the audio callback. Music analysis must keep reading the music alone, or footsteps would start driving the visuals as if they were part of the song.
