# Contact and interaction: options and recommendations

Each section gives the real alternatives, then a recommendation. Costs marked **est.** are estimates to be checked in the milestone that builds them.

## 1. Where contacts come from

| Option | For | Against |
|---|---|---|
| A. Analytic: clip contact spans, body paths, ground height | Cheap, sub-frame times, no posing; works for crowds | Knows only what the clip and path say |
| B. Swept body shapes against a spatial grid | Catches brushes, bumps and objects | Needs shapes per body; false touches if used for intent |
| C. Authored | Exact, intentional | Manual |
| D. Physics engine contacts | General | Accumulated state, cost, and a dependency the spec does not require |

**Recommend A for feet, B for bodies and objects, C for hands and overrides**, all writing the same record. Hands come from interactions, not proximity, which is what makes them look intentional. Unreal similarly marks footfalls in the animation itself with notifies [1], and its notifies can be skipped by blend weight or level of detail. Here, detection never depends on either.

## 2. How contacts stay a function of time

| | Pure formula of t | Record on play, replay | Fixed steps, log and checkpoints |
|---|---|---|---|
| Seek | Free | Only where recorded | Existing seek, plus a log truncate |
| Live | Free | Free | Free |
| Offline full | Free | Needs a first pass | Free |
| Range render | Free | Needs the recording | Same as a seek |
| Limits | Impossible for simulated characters | Stale after any edit; a second truth | Needs the walk clock fixed |

**Recommend fixed steps with an append-only log.** Each checkpoint stores the log length and the open contacts. A seek restores the nearest checkpoint, cuts the log to that length and replays to the target. This is what the entities and history already do. Unreal's documented answer for simulations in a sequence is the middle column, a cache of each frame [2]; it says scrubbing back otherwise resets the simulation. Riot and Blizzard describe the third approach for game replays [3][4].

**Fixing the walk clock** (assessment, section 3):

| Option | Result |
|---|---|
| A. Compute clip phase from distance walked | Clean, but changes every existing film |
| B. Replay the clip requests during a seek and checkpoint the small player state | Seeks now match the play; a full play should be unchanged |

**Recommend B.**

### Which answer is the truth

Live frame times vary, so a live log can differ in detail from a render. **Queries therefore do not read the live log.** They read a *scan*: the same step code run without rendering, at the project's output frame rate, cached and invalidated by edits. A play, a scrub and an offline render all get the same reply because they all ask the same scan, and the offline render's own log must equal it exactly. Live drawing uses the live log. When live input (MIDI, live audio) moves characters, no scan can know it, so the reply says it came from the live log.

At 12 ms per film second, a four-minute piece should scan in roughly 3 s (**est.** from ADR-700's figure; a large cast costs more). Range queries reuse the cached scan.

## 3. One record, one stream

Every producer writes this and every consumer reads it.

| Field | Meaning |
|---|---|
| id | Stable: source, part, ordinal |
| kind | foot, hand, body, object, landing, water |
| state | touched, near miss, attempt failed |
| begin, end | Seconds, interpolated inside the step; end open while held |
| a, b | Who touched, and what (node, crowd agent, plant instance, ground) |
| part | Left foot, right hand, named landing point |
| point, normal, direction | World space |
| surface | Name from section 4 |
| speed, intensity | Closing speed, and 0 to 1 |
| gap | Measured distance at the contact, in metres |
| origin | detected, interaction or authored |
| reason | For attempts: too far, joint limit, blocked, timing, target moved |

A second table in the same log holds **responses**: contact id, rule, what fired or was suppressed, and why (budget, tier, disabled, replaced by an override). A third holds **path samples** of moving bodies every 0.25 m, which plant bending and trails need between contacts.

Consumers never call detectors, and detectors do not know consumers. Contacts reach signals one step later, so a contact can drive motion without a loop inside a step.

### Design test: add a new surface reaction

*Ice that cracks with light under a foot.*

| Case | Files touched |
|---|---|
| Built from existing responses (mark, glow, burst, sound) | **None in the source.** One surface name and one rule in the scene |
| A new kind of response | `src/contact/responses/crack.cpp` (new), its line in `src/CMakeLists.txt`, `shaders/contact_crack.wgsl` (new), one include and call in the surface shader, one test (new), and the regenerated catalogue |

Not touched: `src/scene/animation*`, `src/scene/pose_layers*`, `src/entity/*`, `src/crowd/*`, `src/contact/detect_*`. A test will add a dummy response and fail if it needs any change to detection.

## 4. Surface identity

| Option | Verdict |
|---|---|
| Guess from the shaded material's colour or roughness | Unreliable |
| Fixed list of surface types in code | Magical surfaces become second-class |
| Free names, resolved by a fixed order | **Recommended** |

Order, as built in M1a: a known word in the material's name, a known word in the node's name, the material's name tidied, the node's name tidied, then a default by category (ground, water, plant, character). Terrain answers with the name of its strongest biome. The material comes first because an imported ground is often one node with several materials. A painted or authored region will go in front of all of these when it exists. Names are free text; `snow` and `singing moss` are equals. The reply says which step decided. Unreal projects usually trace down from the foot and read a physical material [5]; naming on the material is the same idea.

## 5. Surface memory

| Option | Seek | Cost | Limits |
|---|---|---|---|
| A. GPU simulation with checkpoints (`GridField`) | Exact by replaying up to 5 s | Checkpoint memory; eight-grid limit | Right for spreading fluids |
| B. Short list of recent contacts read in shaders | Free | Every pixel or vertex loops the list | About a dozen; not crowds |
| C. **Contact map redrawn each frame from the log** | Free: pure function of time | One small splat per live mark | Marks outside the window use the coarse map |

**Recommend C**, keeping A for later effects that really spread. Each mark's strength is a function of its age, so nothing accumulates. Marks combine with a "take the maximum" blend, which gives the same picture in any order.

- **Near map**, 40 m, 2048 px, about 2 cm per pixel: depth, wetness, glow, mark age.
- **Wide map**, 160 m, 1024 px, about 16 cm per pixel: push (four one-sided channels), flattening, glow.
- Windows follow the camera and snap to whole pixels so marks do not swim.
- Published snow systems keep a deformation height map around the action [6][7]; they accumulate, and ours must not.

A footprint is **shaded** (relief, colour, wetness), not carved into geometry. Terrain meshes are far coarser than a foot. At a very low camera angle the edge will look flat. Real displacement would need finer ground near the camera and is left out.

## 6. How responses are declared

| Option | Verdict |
|---|---|
| Built-in behaviour per surface type | Realism becomes the default, magic an exception |
| Code per response | Agents cannot direct it |
| Rules: *when this touches that, do these* | **Recommended** |

```json
"contacts": {
  "surfaces": [{"name": "singing moss", "match": {"material": "moss"}}],
  "rules": [{
    "name": "moss wakes",
    "when": {"kind": "foot", "surface": "singing moss", "minIntensity": 0.1},
    "do": [
      {"glow":  {"color": [0.2, 1.0, 0.8], "radius": 0.6, "fade": 4.0}},
      {"bend":  {"amount": 0.4, "recover": 1.5}},
      {"burst": {"look": "spores", "count": 24}},
      {"signal": {"name": "contact.moss"}}
    ]}],
  "overrides": [{"shot": "close-up", "rule": "moss wakes", "set": {"glow.radius": 2.0}}]
}
```

Responses: `bend`, `mark`, `glow`, `ripple`, `burst`, `sound`, `signal`, `effect` (starts any existing effect kind) and `pulse` (nudges a parameter). A realistic mud print and a glowing one use the same path.

**Particles.** Existing emitters are not equal after a seek. `burst` is new and closed-form: each speck's position is computed from its launch and its age. It cannot collide or swirl in a simulated fluid.

## 7. Plants at crowd scale

| Option | Verdict |
|---|---|
| Integrated chains (today's Tier 1) | Path dependent, budgeted near the camera |
| Test every plant against every body on the CPU | Fine for records, poor for drawing 26,000 plants |
| Every plant reads the push map in its vertex shader | **Recommended** |

One map read per vertex, with cost independent of the number of characters. After a body passes, the plant springs back by a damped formula of time since release. The same push also applies in the shadow and depth passes. The camera wake moves to this path and the disturbance set is removed. Skyrim's community shader mod uses a similar displacement texture around the camera [8], and Crysis 3 describes a coarse force buffer for grass [9].

Cost of the choice: at 16 cm per pixel, neighbouring blades move together. The hero answer is per-plant records plus the near map, not chains.

## 8. Intentional interactions

| Option | Verdict |
|---|---|
| Hands grab what is near | What the spec asks us to avoid |
| Baked clips per prop | Best look, needs an asset per prop |
| Prop offers touch points; the character approaches, looks, reaches, holds, releases | **Recommended**; clips still welcome |

Extend `InteractionDesc`: touch points (position, normal, which hand), approach spot, and times for look, reach, hold and release. The `Reach` layer's weight is a pure function of those times, so it scrubs. This matches Unreal's Smart Objects cycle of find, claim, use, release [10]. The solver's reach numbers supply the failure reason. Reach has no joint-angle limits today, so "joint limit" needs simple limits per arm, in the same milestone.

Two-bone reach on an unsuitable clip can look stiff. Reach plus a look and a small body lean covers standing touches. Sitting and climbing need suitable clips.

## 9. Tiers

| | Crowd | Featured | Authored for a shot |
|---|---|---|---|
| Who | Crowd agents, by default | Named characters and objects, by default | Named entity, time range |
| Detects | Feet, body as a disc | Feet, body shapes, hands through interactions, near misses | What is written |
| Records | Contacts; plants as a count and area | Contacts, each plant, near misses, attempts | Same as featured |
| Responds with | Map marks, bend, shared glow; bursts and signals within budget | Everything | Exactly what is written |
| Detection cost per contact | **3 to 6 µs** (derived from the microbenchmark, plant lookup included) | **17 to 80 µs** measured; **1.6 to 3.8 ms** when the drawn foot is measured too, which only the scan does | **0.02 µs** measured, to write one |
| Memory per contact | none: counted by the second | **96 bytes** a record; **100 to 260** with the body's path, measured | 96 bytes |

**Measured in M1a** (30 s of each piece, 60 steps a second, best of three on a shared machine; `avgen_tests "[contact-measure]"`):

| Piece | Bodies | Contacts | Extra seek time, recording | Whole scan |
|---|---|---|---|---|
| Imported clearing, almost nothing else to do | 24 | 1,445 | 25 ms on 14 | |
| Glowmere Valley 3 | 21 | 1,111 | 48 ms on 792 (6%) | 6.2 s |
| Glowmere Valley 2 | 22 | 1,001 | within the noise on 1,229 | 4.0 s |
| 100 motion-matched characters, none of them counted as a crowd | 100 | 5,634 | 0.44 s on 4.5 (10%, on a busy machine) | 25 to 43 s |

The estimate for a featured contact held for recording and was far too low for the drawn foot: a measured foot needs its skeleton posed at every step, IK included. So the gap is measured in the scan, in the background, and never while seeking or playing.

- **Choosing.** The tier belongs to the entity in the document. Camera distance never changes it.
- **Setting.** `contact.set_tier` for a group, a character or a time range; budgets sit beside it.
- **Winning.** Shot override, then entity, then group, then default.
- **The guarantee.** For a featured character, changing detail or budget changes only responses. Contacts are found before budgets are applied, and anything dropped is recorded as suppressed with the reason. A test compares the contact list at every detail level.
- **What crowds give up.** Hands, reach, near misses, per-plant records, foot gap and IK, and one-by-one bursts and sounds. A person promoted from the crowd for a shot keeps the same foot contacts and gains the rest.

**Default budgets** (all settable): 4,096 marks near, 16,384 wide, 64 bursts and 32 sounds at once. Oldest and weakest go first, featured last, chosen by a fixed order rather than by frame time, so the choice is reproducible.

## 10. Sound

| Option | Verdict |
|---|---|
| None; contacts only drive signals | Works with the core milestones |
| Mix sound events into the render and preview | Small, deterministic, reuses the mixdown |
| Live voices as well | Needs a voice mixer in the audio callback |

**Recommend the second as its own step after environmental responses, then live voices if wanted.** Scope is the owner's decision.

## Sources

Read: [1], [2], [10], and the 80.lv article on God of War's vegetation talk, which lists topics but gives no method. The rest are known from search summaries, slide titles or prior reading, and were **not read in full**; treat them as pointers.

1. Unreal, Animation Notifies: https://dev.epicgames.com/documentation/unreal-engine/animation-notifies-in-unreal-engine
2. Unreal, Caching and Reusing Your System: https://dev.epicgames.com/documentation/unreal-engine/caching-and-reusing-your-system
3. Riot, Determinism in League of Legends: https://technology.riotgames.com/news/determinism-league-legends-introduction
4. Overwatch replay, GDC: https://www.gdcvault.com/play/1024053
5. Unreal forum on footstep traces: https://forums.unrealengine.com/t/footstep-sounds-line-trace/418954
6. Deformable snow, Batman: Arkham Origins, GDC 2014: https://www.gdcvault.com/play/1020177
7. Deferred snow deformation, Rise of the Tomb Raider, GPU Pro 7: https://doi.org/10.1201/b21261-5
8. Skyrim Community Shaders, grass collision (DeepWiki page)
9. Rendering technologies from Crysis 3, GDC 2013 (slides)
10. Unreal, Smart Objects overview: https://dev.epicgames.com/documentation/unreal-engine/smart-objects-in-unreal-engine-overview
11. Interactive Wind and Vegetation in God of War, GDC 2019: https://www.gdcvault.com/play/1026036
12. Jahrmann and Wimmer, Responsive Real-Time Grass Rendering, 2017
