# Contact and interaction: plan

The work is closed. ADR-3258 says what was built, what was left out and what is known and not mended. This is the plan it was built from, with what changed on the way.

## 1. Architecture

```
clips, body paths, crowd state, moving nodes, interactions, authored contacts
        |
   detectors              src/contact/detect_*      run at the end of each simulation step
        |
   contact log            src/contact/contact_log   one stream; checkpointed as a length
        |
   rules -> responses     src/contact/rules         records what fired and what did not
        |
   bend, mark, glow, ripple, burst, sound, signal, effect, pulse
   timeline lane, contact.* tools, reach IK
```

| Piece | Where |
|---|---|
| Record, log, checkpoint | `src/contact/contact_log.*` (new) |
| Detectors: feet, bodies, landings, water | `src/contact/detect_*.cpp` (new) |
| Surface names | `src/contact/surface.*` (new), over `ground_query` and biome weights |
| Rules, budgets, overrides | `src/contact/rules.*`, `src/contact/responses/*` (new) |
| Contact map | `src/rendering/contact_map.*`, `shaders/contact_map.wgsl` (new) |
| Scan job and cache | `src/contact/contact_scan.*` (new) |
| Walk clock | `src/scene/animation.*`, `src/entity/entity.cpp`, `src/scene/composition.cpp` |
| Hooks in the step and seek | `src/scene/composition.cpp`, beside the history and director checkpoints |
| Tools | `src/api/contact_tools.cpp` (new), schema, generated catalogues |
| Studio | A contact lane in the timeline |

The record, rule format, surfaces, tiers and costs are in 02-options, sections 3, 4, 6 and 9.

## 2. Determinism

- Contacts are written only by the fixed step, on play and on seek replay alike.
- A checkpoint holds the log length and open contacts. Its key includes contact settings, so an edit invalidates it.
- Marks, bend, ripples and bursts are functions of the log and the current time. They hold no state and need no checkpoint.
- Queries read the scan at the project's output frame rate, so the same question has the same answer after a play, a scrub and an offline render.
- Equality is exact at the same frame rate. Two renders at different rates agree on which contacts occur in ordinary motion, but not bit for bit. Live playback is approximate, because a character's choices depend on the exact length of every frame (measured below); a paused or scrubbed frame is exact unless the seek budget is exceeded, and then the reply says so.

## 3. Queries

Four read tools: `contact.query`, `contact.explain`, `contact.responses`, `contact.summary`. Five edit tools, each undoable: `contact.set_rule`, `contact.set_surface`, `contact.set_tier`, `contact.set_override`, `contact.set_sound`, with removal by name through the same calls. All take a shot name or a start and end. Long replies are paged and summarised first. **Names and numbers below are invented.**

**1. What did this character touch during this shot?**
```json
contact.query {"entity": "visitor", "shot": "meadow"}
{"range": [12.0, 20.0], "source": "scan", "fps": 60, "exact": true, "total": 19,
 "summary": {"foot": 16, "body": 2, "hand": 1},
 "contacts": [{"id": "visitor/left_foot/21", "kind": "foot", "with": "ground", "surface": "moss",
               "begin": 12.31, "end": 12.92, "point": [4.1, 0.2, -7.7], "intensity": 0.6}],
 "next": "19:1"}
```

**2. Did the foot actually contact the ground?**
```json
contact.explain {"entity": "visitor", "part": "left_foot", "at": 14.2}
{"answer": "no", "state": "near_miss", "gap": 0.043, "tolerance": 0.02,
 "detail": "The walk plants this foot from 14.05 to 14.61, but it is drawn 4.3 cm above the ground.",
 "reason": "leg at full reach", "lastContact": {"id": "visitor/left_foot/22", "end": 13.58}}
```

**3. Which plants were affected?**
```json
contact.query {"entity": "visitor", "shot": "meadow", "with": "plants"}
{"total": 7, "plants": [{"node": "ferns", "instance": 118, "begin": 15.02, "end": 15.40,
                         "bend": 0.7, "settledAt": 17.1}],
 "crowd": {"plants": 212, "area": 38.5, "detail": "Crowd contacts are counted, not listed."}}
```

**4. Did the water reaction trigger?**
```json
contact.responses {"shot": "shore", "surface": "water"}
{"fired": 5, "suppressed": 1, "responses": [
  {"contact": "visitor/right_foot/40", "rule": "shore ripples", "do": "ripple", "fired": true, "at": 31.07},
  {"contact": "visitor/right_foot/40", "rule": "shore ripples", "do": "burst", "fired": false,
   "reason": "budget", "detail": "64 bursts were already active."}]}
```
With no contact at all: `{"fired": 0, "contacts": 0, "nearest": {"part": "right_foot", "gap": 0.31, "at": 30.9}}`.

**5. What audio events were generated?**
```json
contact.responses {"shot": "meadow", "do": ["sound", "signal"]}
{"signals": [{"name": "contact.moss", "at": 12.31, "strength": 0.6, "contact": "visitor/left_foot/21"}],
 "sound": "No rule plays a sound: contact.set_rule gives one {\"sound\": {\"play\": \"step\"}}."}
```

**6. Why didn't the character's hand reach the object?**
```json
contact.explain {"entity": "visitor", "part": "right_hand", "target": "lantern", "shot": "meadow"}
{"answer": "not reached", "attempts": [{"begin": 17.0, "closestAt": 17.8, "gap": 0.22, "reason": "too_far",
   "needed": 0.81, "reach": 0.59, "detail": "The character stopped 22 cm short of arm's length."}],
 "suggest": "Move the approach spot 25 cm closer."}
```
If nothing was attempted: `{"answer": "not attempted", "detail": "No interaction asked this hand to reach the lantern."}`

| Reason | How it is known |
|---|---|
| too_far | Target distance exceeds the arm's reach |
| joint_limit | Within reach, but the arm angle is past its limit |
| blocked | An obstacle lies between shoulder and target, or the claim was held by someone else |
| timing | The reach ended, or was interrupted, before the hand arrived |
| target_moved | The target moved more than the tolerance after the reach began |

The foot gap is worked out on a scratch copy of the rig when asked, so it costs nothing in a normal frame.

## 4. Direction, timeline and audio

- **Agents.** One new skill section: read contacts before judging a shot, name surfaces, add a rule, override for a shot, set tiers. Response kinds appear in the generated catalogues.
- **Timeline.** A read-only contact lane for the selected character, filled from the scan. Clicking a contact seeks to it. The lane is always present and is empty or disabled when there is nothing to show.
- **Signals.** A rule's `signal` publishes an event signal such as `contact.moss`, usable wherever signals are today and derivable after a seek.
- **Music feeds.** `feeds.hits`, `low` and `onset` take the name of a contact rule's signal, and `response.low` and `response.onset` are then those contacts (ADR-3256).
- **Musical sync.** The scan knows contacts in advance, so a tool can report how far footfalls sit from the beat. Moving characters to match the beat is not in this plan.

## 5. Milestones

Each is one branch, merges alone and ends in something visible. Demos use the repo's `assets/imported` alien (idle, walk and run clips) and UFO, both CC0, `assets/kenney` plants and generated terrain. Sizes are relative.

### M1. Foundation, inspection, plants that move (large, in three parts)
**M0. The walk clock survives a seek** (built). The clips a body asked for are replayed with the body, so a pose after a scrub or a part-way start equals a full play's (ADR-3230). Measured on two real pieces, starting 10 s in: the worst joint was 2.03 and 2.15 m off before, and none differs after.

**M1a. Detection and inspection** (built; ADR-3231 to 3234).
1. Contact log; detectors for feet, bodies against plants and each other, and things landing; surfaces from names.
2. Imported ground and imported plants, unprepared. Layered ground: the first surface below the foot wins, so a floor or a bridge hides what is under it and a ceiling is not ground.
3. Scan, `contact.query`, `contact.explain`, `contact.responses`, `contact.summary`; near misses with gaps; crowds counted; the timeline lane.

Checked in M1a: a scan, a play at even frames and a seek with any stops on the way give the same contacts, record for record, on five pieces (Glowmere Valley 2 and 3, foot IK, motion matching, 100 matched characters).

How far a live show drifts from the scan over 30 s, with frames up to 6% uneven and one in thirty dropped (simulated on the processor, not a real window):

| Piece | Contacts, live and scan | Apart in time: middle, 95% | Apart in place: middle, 95% |
|---|---|---|---|
| Imported clearing | 1,445 and 1,445 | 9 ms, 36 ms | 1 mm, 7 mm |
| Glowmere Valley 3 | 1,123 and 1,111 | 5 ms, 0.39 s | 2 mm, 0.62 m |
| Glowmere Valley 2 | 1,019 and 1,001 | 6 ms, 0.50 s | 2 mm, 16 m |
| 100 motion-matched characters | 4,313 and 5,634 | 76 ms, 0.97 s | 0.13 m, 4.4 m |

Most characters stay within a frame. The far tail is characters who made another choice and walked somewhere else. Motion matching drifts most, and its live run has a quarter fewer footfalls: it picks its clip pieces by the clock. That is the character's movement, not the recording of it.

**M1b. Plants that move** (built, ADR-3235). One wide contact map with push only; every plant, imported or not, single or scattered, bends and springs back; the camera wake is one more press and the old disturbance set is gone. `motion.givesWay` says how far a plant leans. The lab `examples/labs/contact/contact-meadow.json` has imported ground, ferns, grass and bushes, a walker and a landing craft.

M1b on the graphics card, at 1920x1080 on the development machine: the whole frame with plants leaning, less the same frame without, three pairs each.

| Scene | Live frame | Offline frame |
|---|---|---|
| Contact meadow, first version, every plant asks the map | +1.18 ms of 29.5 | +1.41 ms of 46.5 |
| Contact meadow as it is now, plants away from any press skip it | +0.61 ms of 25.8, void: the machine drifted | +0.73 ms of 37.3 (pairs 0.72 to 0.78) |
| Glowmere Valley 3, about 63,000 plants | +0.70 ms of 48.5, inside the noise | -0.08 ms of 71.5, inside the noise |

The map alone takes 0.03 to 0.08 ms, far under its 0.8 ms. The rest is work per vertex in the shadow, depth and colour passes. The two meadows have different cameras, so their rows do not say how much the skip saves; a like-for-like run was void. The plants' 0.3 ms was set for a scene of 26,000, which has not been measured; dense grass near the camera costs more than that.

What it adds on the processor (10 s played three times at 60 a second; a seek to 20 s):

| Piece | Plants | Most presses in a frame | A played frame, without and with | The seek, without and with |
|---|---|---|---|---|
| Contact meadow | 4,328 | 12 | 0.014 and 0.051 ms | 0.2 and 7.5 ms |
| Glowmere Valley 3 | 63,648 | 207 | 2.07 and 2.10 ms | 406 and 464 ms |
| Glowmere Valley 2 | 62,436 | 159 | 1.21 and 1.25 ms | 674 and 714 ms |

**Seen:** an alien walks through a meadow, a UFO lands, the grass parts and recovers, and the timeline shows every footfall.
**Later milestones add consumers and do not change the log.** Hands arrive as a new producer in M4.

### M2. The world answers (medium)
**Built** (ADR-3238, ADR-3239). Rules in the scene's `contacts` block say which contacts are answered, on which surface, and how; named surfaces, tiers, budgets and shot overrides narrow them. The answers are `glow`, `burst`, `ripple`, `signal` and `pulse`. Every one is worked out from the contacts and the second alone, so a play, a scrub and a render agree. Crowd footfalls are answered as a character's are. Four edit tools and a skill section go with it. The lab is `examples/labs/contact/contact-moss.json`.

Changed from the plan:
- There is no separate `effect` answer. An effect already starts from a signal, so a `signal` rule starts one.
- Plants bend through `motion.givesWay`, as in M1b, with no rule needed.

Known limits:
- A glow lights the surface it is on, a character in it faintly from below, and nothing else near it.
- The path tracer draws no glows, specks or rings.
- A character that reacts to a contact signal may react differently after a scrub, as it may with a staging beat.
- A rule added while paused shows after the next scrub or play.

Measured on the lab at 1080p: drawing the glow map takes 0.06 ms of GPU a frame live and 0.10 to 0.13 ms offline. The whole frame's time with and without the answers differs by less than it varies from run to run.

**Seen:** moss lights underfoot, mushrooms release spores, water rings spread, and a 200-strong crowd crosses the same ground.

### M3. The world remembers (medium)
Near map; `mark` with footprints for snow, sand and mud; wetness, flattened grass, glowing trails; how long each lasts.
**Seen:** a snowfield with a trail behind the alien, identical when scrubbed to any second.

**Built** (ADR-3246, ADR-3247): `mark` rules, the maps, prints in snow, sand and mud, dents, trails, trodden grass and ground a crowd wears. The scene is `examples/labs/contact/contact-snow.json`.

### S. Sound (small for renders, medium with live voices; needs the owner's decision)
`sound` response, event list mixed for preview and render, kept out of music analysis.
**Seen and heard:** the M2 scene with generated footsteps and splashes.

**Built for renders and Studio** (ADR-3241): five generated sounds, laid out from the scan as one track under the song, with a switch and a level in the Audio tab. Live voices are not built.

### M4. Intentional touch (large)
Touch points, approach, look, reach, hold, release; arm limits; attempts and failure reasons; pushing a branch aside; paired character touch.
**Seen:** the alien stops, looks, touches a mushroom, and it lights at the moment of contact. A second lantern set too far away gives a clear "why not".

**Built** (ADR-3284, ADR-3250): a performance's hand on another character or on a thing is in the log, answered by rules, and a miss says by how much. Left out: a character that works out the reach by itself.

### M5. Objects in hand (large)
Pick up, carry, put down; sit and lean where a clip suits; dropped and thrown objects on computed arcs with a few bounces, each a contact.
**Seen:** the alien picks up a lantern, throws it, and the grass and ground answer where it lands.

**Built** (ADR-3254, ADR-3255, ADR-3257): picking up, carrying, putting down, handing over, dropping, throwing and catching. Sitting and leaning are a planned contact of the hips or the back (ADR-3250). The clip closes the fingers.

## 6. Tests

| Test | From |
|---|---|
| **Play = seek = offline = range**: contact log equal field for field at several seconds | M1 |
| Same for joint positions of every rig, not only bodies | M1 |
| Same for the contact map and the drawn frame (GPU suite) | M1, each new channel after |
| Same query reply after a play, a scrub and an offline render | M1 |
| Render-order test: map unchanged when marks are drawn in another order | M1 |
| Full play from zero leaves existing scenes' poses unchanged | M1 |
| Contact list for a featured character unchanged across every detail and budget setting | M2 |
| Dummy response added without touching detection | M2 |
| Every suppressed response has a reason; budget choice repeats exactly | M2 |
| Marks still right after seeking backwards past their creation | M3 |
| One test for each failure reason, plus "not attempted" | M4 |
| Carried and thrown objects equal after a seek | M5 |
| Timeline lane driven by real mouse input, shown failing first | M1 |

Each milestone also runs the full CPU and GPU suites.

## 7. Performance targets

Targets, not measurements, except where stated. Reference machine: M2 Max, 1080p.

| Item | Target |
|---|---|
| Detection, 20 featured characters | 0.1 ms per step |
| Detection, 1,000 crowd agents | 0.4 ms per step (microbenchmark: 0.23) |
| Both maps with 4,096 near and 16,384 wide marks | 0.8 ms GPU |
| Plants reading the push map | 0.3 ms GPU in a 26,000-plant scene |
| Map memory | near 32 MB, wide 16 MB, at 16-bit |
| Log memory | under 15 MB per minute at 1,000 walkers (12.2 computed) |
| Extra seek time | under 10% (measured: 6% and less on two full pieces; 10% with 100 featured characters) |
| Scene with no contact block and no plants | no measurable cost |

If M1's GPU numbers miss by more than double, reduce map size before M2.

## 8. Risks

| Risk | Answer |
|---|---|
| Fixing the walk clock changes scrubs and range renders of existing films. They will match the full render, but not range renders made before | Test that a full play is unchanged; tell the owner before merging |
| Texture slots: by count the main surface pass already declares about 19 textures, above the WebGPU default of 16. The engine asks for all the adapter offers (`src/gpu/context.cpp`), and the real ceiling was not read | Read the limit first in M1; use one layered texture for the maps if tight |
| Map cost with marks is unmeasured (push alone is 0.06 ms or less) | Measure again in M3, when the marks are added |
| Moving nodes driven by live input cannot be scanned | Reply says "live log" |
| Large casts exceed the live seek budget | Existing fallback, reported as inexact |
| Existing `Stance` foot lock is not scrub exact | Near-miss gaps for those characters are marked approximate; fix with the clock if small |
| Reach looks stiff | Judge on the M4 demo before widening |
| Overlap with the music branch | Done after it landed (ADR-3256) |

## 9. Left out and postponed

Decided with the owner on 2026-12-25.

**Left out**

| What | Why |
|---|---|
| Characters that work out a reach by themselves | The largest job for the fewest seconds on screen, and hand-made movement looks better than generated. A performance reaches, and the world answers it |
| Climbing over any shape | Needs a clip and a hold for every shape. A performance can climb one that is known |
| Full physics: rigid bodies, stacking, ragdolls, cloth, fluids driven by contacts | The spec does not ask for it first, and state that builds up works against play = scrub = render. Dropped and thrown things take worked-out arcs |
| Prints that really dent the ground's geometry | From a low camera under a low sun the shaded prints already read as pressed in |

**Postponed**

| What | Until |
|---|---|
| Contact sounds in a live show | A live scene asks for them. Renders and Studio's playback have them |
| Glows lighting nearby objects | A shot needs it. A glow lights the ground it is on and, faintly, a character in it |
| Marks in the path-traced render mode | That mode is used for a piece with marks. It draws no glows, specks or rings either |

Also outside this plan: posing single fingers, feet moved to land on beats, and contacts made by particles.

## 10. Decisions for the owner

1. **Sound.** Build footsteps and splashes as playable sound? Recommended: yes for renders and preview after M2, live voices later.
2. **Existing films.** Accept that range renders and scrubs change to match the full render? Recommended: yes.
3. **How long marks last by default.** Decided: prints, dents and trails the whole piece; wetness and glow 60 seconds.

## 11. Where the spec is costly

- Hands, carrying, sitting and character-to-character contact (M4, M5) are the largest work for the fewest seconds on screen, and depend on suitable clips.
- "Nothing is just scenery" is affordable for ground, plants and water. Per-object reactions on every prop need rules that agents write scene by scene.
- Single prints of a large crowd exceed the budget in minutes, so a crowd wears the ground and only its newest prints show.
