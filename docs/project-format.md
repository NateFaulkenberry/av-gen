# Project format

Decision: ADR-010 (serialisation) and ADR-011 (what is serialised). Implemented in
`src/params/serialization.cpp`; used by tests today and by the project system in 0.9.

**Machine-readable schemas (ADR-2152).** `schemas/avgen-project.schema.json` and
`schemas/avgen-scene.schema.json` are generated from the engine (`avgen --describe schema:project`,
`schema:scene`; `tools/gen_api.sh`). Their keys are the parsers' own key lists and their types a
typing table in `src/api/schema_types_{project,scene}.cpp`; a block marked `x-avgen-untyped` is read
by the engine but not typed yet, `x-avgen-unknownKeys` says what an object does with a key it does
not read, and `x-avgen-notWrittenBack` lists what a save does not write back as read. They are JSON
Schema 2020-12 in the subset the engine's own validator enforces, and every shipped example
validates (tests/unit/test_api_schemas.cpp). This page is the prose; where the two disagree, the
schema is the code.

Version 2 (milestone 0.3) adds modulation sources, presets and per-route polarity. Version 3
(milestone 0.8) adds `"shaders"` (written by the engine since 0.4) and `"timeline"`. Version 4
(milestone 0.9) adds `"assets"` (audio / scene / environment references) and `"app"`
(`{ "name", "version" }` of the writer); both are filled in by the engine.

Version 4 also carries three blocks that are *optional and unversioned by the envelope*, because
their absence is meaningful and needs no migration: `"composition"` (ADR-083, the 2D layer stack,
with a `version` of its own), `"timeline"`, and `"sequence"` (ADR-089, the cinematic sequence). A
project written before any of them existed simply has no such key, and loads with none.

Older documents are upgraded in memory by `params::migrateProject`, one version at a time,
before loading (the file on disk is only rewritten on save, at the current version); every step
is logged at info level. 1 -> 2: routes without `polarity` get `"unipolar"`, empty `sources` /
`presets` are added. 2 -> 3: an empty `shaders` array is added (`timeline` stays absent, meaning
none). 3 -> 4: `"assets": {}` and `"app": { "name": "avgen", "version": "unknown" }` are added.
Keys that already exist are kept, and unknown keys survive. A `version` newer than the reader's
is rejected.

```json
{
  "format": "avgen-project",
  "version": 4,
  "parameters": {
    "orb/scale": 1.0,
    "orb/baseColor": [0.75, 0.2, 0.9],
    "scene/brightness": 1.0,
    "sources/wobble/rate": 0.5,
    "macros/energy": 0.7
  },
  "routes": [
    {
      "source": "audio.bass",
      "target": "orb/scale",
      "component": -1,
      "amount": 1.2,
      "op": "add",
      "polarity": "unipolar",
      "enabled": true,
      "chain": {
        "gain": 1.0, "offset": 0.0,
        "curve": "power", "curveAmount": 0.8,
        "clampEnabled": false, "clampMin": 0.0, "clampMax": 1.0,
        "threshold": "none", "thresholdLevel": 0.5,
        "attackMs": 15.0, "decayMs": 180.0,
        "envelope": "none", "envelopeHoldMs": 0.0, "envelopeFallPerSecond": 4.0,
        "remapEnabled": false, "remapInMin": 0.0, "remapInMax": 1.0, "remapOutMin": 0.0, "remapOutMax": 1.0
      }
    },
    { "source": "lfo.wobble.bipolar", "target": "orb/rotationSpeed", "polarity": "bipolar", "amount": 0.5 }
  ],
  "sources": [
    { "kind": "lfo",      "name": "wobble", "settings": { "shape": "sine" } },
    { "kind": "envelope", "name": "hit",    "settings": { "trigger": "audio.onset" } },
    { "kind": "noise",    "name": "drift",  "settings": { "seed": 1 } },
    { "kind": "random",   "name": "pick",   "settings": { "trigger": "audio.onset", "seed": 1 } },
    { "kind": "timeline", "name": "intro",  "settings": {
        "keys": [ { "time": 0.0, "value": 0.0, "interp": "smooth" }, { "time": 8.0, "value": 1.0, "interp": "linear" } ],
        "loopLength": 0.0 } },
    { "kind": "macro",    "name": "macros", "settings": { "knobs": [ { "name": "energy", "default": 0.7 } ] } }
  ],
  "presets": [
    { "name": "calm", "values": { "orb/scale": [1.0], "orb/baseColor": [0.2, 0.3, 0.9], "macros/energy": [0.2] } }
  ]
}
```

Rules:
- `parameters` holds base values only (finals are derived every frame); numbers for float/int,
  booleans for bool, arrays for vectors and colours. Only parameters flagged `serialized`.
- **`parameters` holds the project's overrides, not every registered value (ADR-2132).** It is applied
  over the scene, so a save writes a parameter only when (a) its base differs from its *origin* (the
  value it had when the document was opened, i.e. the scene's own value, or its registered default
  for one that appeared later), or (b) the loaded document named it. A path the loaded document named
  that this build does not register is written back verbatim. Before ADR-2132 a save wrote every
  registered parameter (measured: 2 -> 564), pinning the scene's camera and transforms; such files are
  kept as they are by every save, reported at load, and cleaned only on request with
  `--drop-pinned-overrides`.
- **Unknown top-level keys are kept (ADR-2132).** A key this build neither reads nor writes
  (`Engine::isProjectKey`) is carried through load and save unchanged. Source
  settings that are parameters (`sources/<name>/rate`, `macros/<knob>`, ...) live here, not in
  `sources`.
- Enums are lower-case strings: curve `linear|power|log|exp|scurve`; threshold
  `none|gate|binary|subtract`; envelope `none|peakhold|linearfall`; op
  `add|multiply|replace|min|max`; polarity `unipolar|bipolar` (missing = `unipolar`; `bipolar`
  maps the source 0..1 to -1..1 before the chain); LFO shape
  `sine|triangle|saw|square|samplehold`; keyframe interp `step|linear|smooth` (declared on the
  left key of each segment).
- Missing chain keys take defaults; unknown enum strings are errors.
- `sources` is an ordered array of `{ kind, name, settings }`. `kind` is one of
  `lfo|envelope|noise|random|timeline|macro`; `name` is unique per kind. `settings` holds only the
  non-parameter settings of that kind (see the example); a missing `settings` uses defaults.
  Unknown kinds are skipped with a warning (forward compatibility); malformed settings are errors.
  Loading replaces the whole rack; the caller attaches it again and re-binds the modulator.
- `"kind": "signal"` (ADR-1602) is a conditioned signal, `signal.<name>`: a route's chain whose output is a bus
  signal, on its inputs' frame. `settings`: `inputs` (each `{ source | constant, polarity, amount, chain,
  depthSource, depthMin, depthMax, depthDefault, gate }`, a route's front half onto a target at 0), `combine`
  (`firstActive` (default) | `sum` | `mean` | `max`, over the ACTIVE inputs: an input is active when its source is on
  the bus and its gate -- `gate`, else the source's own `<prefix>.active` when the bus has one -- reads above 0.5),
  an optional output `chain`, and `event` (true: publish an event that fires with the selected input). It updates in
  the rack's second pass, in list order with envelope/random/interpret, so a signal reading another is listed after
  it. Use it instead of a route into a macro knob (one frame late) or a stem route with a main-mix twin.
- `presets` is an array of `{ name, values }` where `values` maps parameter paths to arrays of
  components (a bare number or boolean is accepted as one component). Presets store base values
  only; paths unknown to the current parameter set are kept and ignored on apply. Loading
  replaces the bank.
- Load order: `sources` (rack replaced, and attached when it already was, so their parameters
  exist), `parameters`, `routes` (replaced), `presets` (bank replaced). A document without a
  `sources` or `presets` section (e.g. version 1) leaves an empty rack / bank when the caller
  passes them; a caller that passes no rack / bank keeps its own untouched.
- Loading validates everything first (including `sources` and `presets`, whether or not the
  caller loads them) and changes nothing on failure. Unknown parameter paths are not applied, with a
  warning, and are kept for the next save (forward compatibility); a type mismatch is an error. `version` greater than the
  reader's is rejected; older versions are migrated in order (see above).
- Paths are the identity for parameters everywhere: UI, presets, OSC addresses (`/orb/scale`).


## Timeline (milestone 0.8, ADR-018)

```json
"timeline": {
  "enabled": true,
  "tracks": [
    { "target": "orb/scale", "component": -1, "timeBase": "seconds", "mode": "replace",
      "loopLength": 0.0, "enabled": true,
      "keys": [ { "time": 0.0, "value": [1.0], "interp": "easeInOut" },
                { "time": 4.0, "value": [2.0], "interp": "bezier", "tangentOut": [0.0], "tangentIn": [-1.0] } ] },
    { "target": "orb/emissive", "timeBase": "beats", "loopLength": 4.0,
      "keys": [ { "time": 0.0, "value": [3.0], "interp": "easeOut" }, { "time": 1.0, "value": [0.5], "interp": "step" } ] }
  ],
  "cues": [ { "time": 16.0, "name": "drop", "preset": "big", "morphSeconds": 0.5, "timeBase": "seconds" } ]
}
```

Tracks write the target's final value (after the base, before modulation routes) with
`replace`, `add` or `multiply`; `component` -1 keys every component (one `value` entry per
component), otherwise a single component. `timeBase` `beats` reads the beat clock and pairs
with `loopLength` for repeating patterns. Interpolations: `step`, `linear`, `smooth`, `easeIn`,
`easeOut`, `easeInOut`, `bezier` (tangents in value units per time unit). Cues recall a preset
from the project's bank at their time, morphing over `morphSeconds` (beats for beat-based cues);
an empty `preset` is a marker.

## The Auto-director (ADR-225)

```json
"autoDirector": {
  "mode": "edited", "minShot": 5.0, "minBuildShot": 2.0, "maxShot": 12.0,
  "wide": 24.0, "hero": 50.0, "maxSpeed": 0.4, "maxSwing": 8.0, "dwell": 6,
  "holdScenario": "abduction", "holdRole": "target", "holdRelease": 1.0, "seed": 1
}
```

The controls the Auto-director cuts from, saved with the project because they are part of the work
rather than a preference about this machine — and because an offline render sees only this document,
so a setting that lived in the panel was one no exported frame ever saw.

`autoDirector`, not `director`: `director` is the World Director's knob mappings (ADR-088), which is
a different block entirely. The keys inside are the ones `--director` uses on the command line.

Written only when something has been moved off its default, so a project nobody directed carries no
block and a save/load/save leaves the file as it was. An absent block loads the defaults silently.
Values are refused rather than clamped when they fall outside what `AutoDirectorSettings::validate`
accepts: shot lengths in (0, 120] s with the build's minimum no longer than the ordinary one, focal
lengths in [8, 400] mm with the wide no longer than the hero, `maxSpeed` 0 (off) or 0.1–2000 m/s,
`maxSwing` 0 (off) or 1–720 deg/s, and `dwell` 1–12 shots.

`holdScenario` (ADR-217) names a `staging` scenario in the loaded scene, or is absent/empty — the
default — for off. While that scenario holds `holdRole` bound and the shot the playhead is in was cut
for the scenario's own actor, the camera keeps that shot's framing on the actor and rides along with
it, rejoining the cut over `holdRelease` seconds when the scenario lets go. A named scenario with an
empty `holdRole` is refused; `holdRelease` must be 0–30 s.

## Scene composition files (milestone 0.7, ADR-017)

A scene file is a separate document (`"format": "avgen-scene"`, version 1) describing a
`scene::Composition`: a list of nodes flattened into one renderable scene. Asset paths are
relative to the scene file's folder (the engine relativises them on save). A project file
continues to hold parameters, routes, sources, presets and shader layers; a scene file holds
*what* is in the scene, so a project can drive any scene and a scene can be reused in another
scene (`"kind": "scene"`, nested up to four levels; a file that includes itself is refused).

```json
{
  "format": "avgen-scene",
  "version": 1,
  "name": "stage",
  "camera": { "distance": 0.0, "height": 0.35, "orbitSpeed": 0.15, "fov": 45.0 },
  "environment": { "map": "hdr/studio.hdr", "intensity": 1.0 },
  "nodes": [
    { "name": "helmet", "kind": "gltf", "asset": "models/DamagedHelmet.glb",
      "position": [0, 0, 0], "rotation": [0, 90, 0], "scale": [1, 1, 1],
      "visible": true, "emissiveBoost": 1.0, "roughnessScale": 1.0 },
    { "name": "orb", "kind": "orb", "position": [2.5, 0.5, 0], "scale": [0.4, 0.4, 0.4] },
    { "name": "floor", "kind": "grid" },
    { "name": "dust", "kind": "particles",
      "particles": { "maxParticles": 20000, "spawnRate": 400, "shape": "sphere", "blend": "additive" } },
    { "name": "backdrop", "kind": "scene", "asset": "scenes/backdrop.json", "position": [0, 0, -6] },
    { "name": "lamp", "kind": "orb", "parent": "helmet", "position": [0, 1.2, 0], "scale": [0.2, 0.2, 0.2] }
  ]
}
```

Node kinds: `gltf` (a glTF 2.0 file; instances of the same file share meshes and textures),
`orb` (the built-in orb mesh and material), `grid` (the reference floor), `particles` (a GPU
particle system, every `ParticleSystem` field optional with the defaults from `docs/rendering.md`),
`scene` (another scene file). `camera.distance` 0 means "fit to the scene bounds".

A scene save keeps what it does not read (ADR-2151). A top-level key the parser does not know is warned about on
load (ADR-278) and written back verbatim on every save, and so is every `_`-prefixed key (`_note`, the comment
convention), at the top level and on a node. A node skipped because its asset is missing is written back as it was.
The assistant's rollback snapshot uses the same serialisation, so it keeps them too. A key the engine writes itself
always comes from the live scene, never from the kept copy. A few things are normalised rather than kept: a
top-level `lightRig` is written as `environment.lightRig`, an empty list such as `"lights": []` is left out, a value
equal to its default is left out, and numbers come back at float precision (`0.13` is written as
`0.12999999523162842`; a second save writes the same).

A `gltf` node may carry `"castsShadow": false` to keep its meshes out of the shadow maps (ADR-1547), for something
made of light, such as a rainbow or a glow card. It defaults to true and is written only when false. Procedural
nodes take the same key in their `procedural` block (ADR-1545).

A `gltf` node may carry `"waterMaterials"` (ADR-2020) to draw some of its glTF materials as water, the terrain water's
cinematic path (the march and the [sky mirror](water.md#sky-mirror-adr-1650)). The key is an exact, case-sensitive
glTF material name; the value is the object `terrain.water` takes, read by the same reader (same keys, ranges and
defaults; `enabled` defaults to true):

```json
{ "name": "environment", "kind": "gltf", "asset": "alpine.glb",
  "waterMaterials": { "Lake": { "fresnel": 0.04, "roughness": 0.04, "rippleSpeed": 0,
                                "ssr": 1, "ssrDistance": 2000, "ssrSteps": 128, "skyMirror": 1 } } }
```

Every entity of the node with that material becomes a water surface. The node's `program` does not apply to it, and
neither does `roughnessScale`. Skinned entities are skipped with a warning. A name that matches no material is a
warning listing the names the asset has, and is also one of the project's warnings. A scene draws at most 8 water
surfaces, terrains included, and asking for more is refused at load. Absent, the key changes nothing. It is written
back as authored. Its pixels carry the lake's own identifier in the id AOV (ADR-2021). See
[water.md](water.md#water-on-an-imported-mesh-adr-2020); the water keys `ssrTint`, `ssrBlur` and `ssrEdgeFade`
([water.md](water.md#shaping-the-frames-reflection-adr-2021)) shape what the lake reflects, and `reflectBlended`
(ADR-2022) puts the frame's alpha-blended meshes, such as a translucent waterfall, in its reflection.

A `gltf` node may carry `"materialTextures"` (ADR-3110) to point some of its glTF materials at image files in the
project, which replace the asset's own maps: `baseColor`, `normal`, `orm` (or `occlusion`, `roughness`, `metallic`),
`emissive` and `height`, each `{"asset": file}`, with `uvScale` and `normalConvention`. A `height` map (ADR-3147),
white high and black low, draws the material with parallax occlusion mapping: `heightDepth` is how many metres its black
sits below its white (default 0.02, at most 0.5). It applies to opaque, lit materials; the Preview tier draws it flat.
`material.set_textures` writes the key.

```json
{ "name": "oak", "kind": "gltf", "asset": "art/out/oak.glb",
  "materialTextures": { "bark": { "baseColor": { "asset": "art/materials/bark/bark_baseColor.png" },
                                  "normal": { "asset": "art/materials/bark/bark_normal.png" },
                                  "height": { "asset": "art/materials/bark/bark_height.png" },
                                  "heightDepth": 0.03, "uvScale": [2, 4] } } }
```

A `gltf` node whose model has morph targets (glTF blend shapes; Blender's shape keys) plays them: the file's `weights`
clips drive them as any clip does (states, cues, `speed`, seek), and its default weights hold without one. It may carry
`"morph"`, an object of target name -> weight, to set a weight by name: it overrides the clip for every target of that
name in the model and leaves the others to the clip. Each entry registers the parameter `nodes/<name>/morph/<target>`,
so a route can move it. A name the model has no target for is a warning listing the names it has. Only `gltf` nodes take
it; a weight must be a finite number. Written back with the parameter's base value.

```json
{ "name": "flag", "kind": "gltf", "asset": "art/out/flag.glb", "morph": { "Billow": 0.4 } }
```

A `terrain` node takes the same key with two sets, `"ground"` and `"rock"` (ADR-3120): the ground is drawn from their
maps, triplanar in world space, ground everywhere and rock on steep slopes. Each set takes `baseColor`, `normal`, `orm`
and `height` (each `{"asset": file}`), `normalConvention`, `tileMetres` (one tile's size in metres, default 4) and
`antiTiling` (0 to 1, default 0.6); at most 4 maps across both sets, height maps not counted. `rock` also takes `slope`
(`[low, high]`, default `[0.28, 0.5]`). With a `height` map (ADR-3150; it rides in the set's colour map, so the set needs
a `baseColor`), rock meets ground by height as well as slope: where the slope says "partly rock", the rock shows where its
height map stands above the ground's. `heightDepth` (metres, default 0.02, at most 0.5) is the relief's depth, drawn up
close by a march from above in High and Offline renders (Preview and Realtime, the live view, draw the blend without it). `rock` also takes `cover` (0 to 1,
default 0: how much rock shows through flat ground, where its height map is high) and `blendSoftness` (0.01 to 1,
default 0.15: how soft the edge where rock meets ground is). `material.set_textures` writes the key.

```json
{ "name": "floor", "kind": "terrain",
  "materialTextures": { "ground": { "baseColor": { "asset": "art/materials/moss/moss_baseColor.png" },
                                    "normal": { "asset": "art/materials/moss/moss_normal.png" },
                                    "height": { "asset": "art/materials/moss/moss_height.png" },
                                    "heightDepth": 0.03, "tileMetres": 2 },
                        "rock": { "baseColor": { "asset": "art/materials/stones/stones_baseColor.png" },
                                  "normal": { "asset": "art/materials/stones/stones_normal.png" },
                                  "height": { "asset": "art/materials/stones/stones_height.png" },
                                  "heightDepth": 0.08, "tileMetres": 1.5, "cover": 0.4 } } }
```

### `cameraDirection` — more than one camera (ADR-245)

Optional, and written only when the scene has more than the one camera it has always had, so a scene
file untouched by the multi-camera system is byte-identical to what it was. Absent means one camera,
which is what every scene written before ADR-245 has.

```json
"cameraDirection": {
  "cameras": [
    { "id": 1, "name": "Hero Free Roam", "autoDirector": true },
    { "id": 2, "name": "Valley Wide", "slug": "valleywide", "placement": "free",
      "position": [-88, 51, -52], "target": [-8, 6, 46], "fov": 52,
      "focalLength": 24, "autoDirector": false },
    { "id": 3, "name": "UFO Watch", "slug": "ufowatch", "placement": "free",
      "fov": 40, "focalLength": 35,
      "followNode": "visitor", "followOffset": [24.8, 2.6, 24.8],
      "aimNode": "visitor", "aimOffset": [0, -7, 0],
      "eventScenario": "abduction", "eventLead": 0.3, "eventTail": 1.4,
      "eventBlend": 0.0, "eventBeats": ["aim", "beam", "abduct", "depart"],
      "priority": 10, "autoDirector": true }
  ],
  "shots": [
    { "camera": 2, "start": 0.0,  "end": 7.0,  "transition": "cut",   "locked": true, "label": "establish" },
    { "camera": 1, "start": 7.0,  "end": 13.5, "transition": "cut",   "locked": true, "label": "hero" },
    { "camera": 2, "start": 26.0, "end": 31.0, "transition": "blend", "blend": 1.6, "locked": true }
  ],
  "default": 1,
  "nextId": 4
}
```

**Camera 1 is always the main camera**: the `camera` block above and the `camera/*` parameters. It
cannot be deleted, it is what the Auto-director bakes onto and what the viewport drags, and it is why
an existing project is unaffected. Only its `name` and its director metadata are read here; its
placement and transform stay in `camera`.

Every other camera registers seven ordinary parameters under `cameras/<slug>/` — `position`,
`target`, `fov`, `focalLength`, `splineT`, `lookAhead`, `splineOffset`. Keyframing a camera is
putting timeline tracks on those; modulating one is routing audio at them. `slug` is frozen when the
camera is created, because a parameter path is what a saved track names and a rename must not orphan
its animation. `placement` is `free` or `spline` — an authored camera does not orbit, because orbit
is the one placement in this engine that is not a pure function of the playhead.

`aimNode`/`aimOffset` and `followNode`/`followOffset` name composition nodes, letting a camera watch
or ride something that moves. `eventScenario` names a staging scenario; while it is running (in one
of `eventBeats`, or at all when that list is empty) the camera claims the frame, widened by
`eventLead` and `eventTail`. A `locked` shot is the author's veto: an event does not take it.

A follow or aim rig reads a filtered **reference** of its node rather than the node itself (ADR-911):
the node's own transform history (HIST) through a causal, critically damped kernel, the same
reference for the eye (at `t - followLagSeconds`, plus `followOffset`) and the aim (at `t`, plus
`aimOffset`). It is a pure function of the history, so a scrub and a render of a range land on the
frame a play from zero draws. The history is read back no further than the subject's last
**placement** -- a performance putting its body on its mark, a staging `moveTo` with neither a speed
nor a duration, a staging `show` of a body that was hidden -- so the camera starts again from where
the body was put rather than gliding there (ADR-911, amended 2026-09-27). Every key is optional,
written only when set, and absent means the raw node -- every rig written before ADR-911.

| Key | Cameras panel row | Meaning |
|---|---|---|
| `followSmoothSeconds` | follow smoothing (s) | the kernel's mean delay for X and Z, seconds |
| `followVerticalSmoothSeconds` | height smoothing (s) | the same for the height: what takes out a walker's stride bob |
| `followLead` | keep up with the subject (0-1) | 0..1: adds `lead x T x velocity` of the smoothed horizontal path; 1 cancels a steady walk's delay. Horizontal only |
| `followGround` | follow the ground | the subject walks on the terrain: its height is smoothed relative to the ground, so a descent is followed without the vertical constant's lag. Not for things that fly |
| `followLagSeconds` | follow lag (s) | the eye stands where the subject was this long ago; the aim does not lag |
| `followLocal` | stay behind as it turns | `followOffset` is in the subject's frame, turned by its heading, rather than in world axes |
| `followHeadingSmoothSeconds` | turn smoothing (s) | with `followLocal`: the kernel's mean delay for the yaw the offset turns by (the yaw alone, not the sway or slope tilt) |
| `followClearance` | ground clearance (m) | metres above the surface the eye is kept, by a 0.25 m softplus rather than a hard floor |

The smoothing keys filter whichever of `followNode` and `aimNode` the rig reads, so an aim-only rig
gets look-at damping from them too. A rig reading more than 16 s of history (lag plus four of its
longest constant) is refused at load.

Each key is also a row in the **Cameras** panel (View menu > Cameras): select the camera, and its section shows them
under the lens slider, headed "following its subject" (`scene::followControls`). The panel's ranges
(0-3 s for every time, 0-1 for the lead, 0-10 m for the clearance) always stay inside HIST's 16 s; a
row that would do nothing on that camera -- a lead with no smoothing, turn smoothing without
`followLocal`, the ground or the clearance in a scene with no terrain -- is greyed, with the reason
in its tooltip.

Resolution at any instant, highest first: a locked shot, then an event (highest `priority`, then
lowest id), then the last shot containing the time, then `default`. `Engine::activeCamera()` reports
which and why; the pose itself is `Scene::camera`, as it always was. The exception is a project
whose cut is an Auto-director continuous take (the project's `cameraContinuousTake: true`, written
by a Continuous shot bake): the take owns the frame and the main camera is live at every instant,
with the shots and event cameras kept but ignored (ADR-892).

`parent` names another node of the same file: the node's world transform is the parent's world
transform times its own local one (authored rest values plus the `nodes/<name>/position`,
`rotation`, `scale` parameter offsets), evaluated up the chain, so moving, rotating or scaling
a parent (by hand or by modulation) carries its children and grandchildren. Nodes may appear in
any order; a parent that does not exist is a warning and the node behaves as a root; a cycle
is an error (also for `Composition::addNode` / `setParent`). Removing a node re-parents its
children to its parent. Parameter paths stay `nodes/<name>/…` regardless of parenting.

Parameters a composition registers (all saveable in a project and modulatable):

| Path | Meaning |
|---|---|
| `nodes/<name>/position`, `rotation` (degrees), `scale` | offset from the node's rest transform |
| `nodes/<name>/visible`, `emissiveBoost`, `roughnessScale`, `opacity` | per-instance overrides (a node's `opacity` key, 0..1, sets the last one's starting value; under 1 the node draws blended) |
| `nodes/<name>/morph/<target>` | a morph target's weight, for each target the node's `morph` key names |
| `nodes/<name>/nodes/<child>/…` | the same for nodes of a nested scene |
| `particles/<name>/…` | the particle node's system (see `docs/rendering.md`) |
| `camera/distance`, `height`, `orbitSpeed`, `fov`; `env/intensity`, `env/rotation`; `scene/brightness`, `scene/gridIntensity`; `root/scale`, `root/rotationSpeed`, `root/impulse` | as in the orb and glTF scenes |

### `"entities"` — what moves on its own, and how it answers the music (ADR-088)

A sibling of `"nodes"` and `"heroes"`. An entity does not add geometry: it *drives* a node the
scene has already placed, which is what lets one entity type drive an imported craft, a procedural
rock or a skinned character.

```json
"entities": [
  {
    "name": "visitor",
    "node": "visitor",
    "seed": 20260911,
    "fullDetailDistance": 420.0, "coarseInterval": 0.1, "cullDistance": 900.0,
    "clips": { "idle": "Idle", "walk": "Walk", "run": "Run" },
    "behaviors": [
      { "kind": "hover", "amplitude": 0.85, "rate": 0.055, "tilt": 1.7 },
      { "kind": "spin", "signal": "audio.beat", "baseRate": 1.1, "impulse": 13.0, "damping": 0.5 }
    ],
    "reactions": [
      { "signal": "audio.bass", "target": "parts/Light/emissiveGain", "depth": 2.6,
        "chain": { "attackMs": 35, "decayMs": 260, "curve": "power", "curveAmount": 1.6 } },
      { "signal": "audio.onset", "target": "position", "component": 1, "depth": -0.28,
        "chain": { "envelope": "peakhold", "envelopeHoldMs": 8, "envelopeFallPerSecond": 6 } }
    ],
    "sockets": [ { "name": "RightHand", "joint": "mixamorig:RightHand", "position": [0, 0, 0] } ],
    "attachments": [ { "node": "lantern", "socket": "RightHand" } ],
    "perception": { "range": 60.0, "fieldOfView": 200.0, "proximityRange": 4.0,
                    "capacity": 8, "hertz": 4.0, "occlusionTestsPerSecond": 0.0,
                    "weights": { "glow": 2.0 } }
  }
]
```

**Behaviours** are autonomous, stateful motion. Every knob one owns is registered at
`entity/<entity>/<behaviour>/<knob>`, so it is keyframeable, presettable and a legal modulation
target like anything else — the music can drive a wander's speed. They run in declaration order and
each sees what the ones before it wrote, which is the contract by which `interest` points `lookAt`
at something without either knowing about the other.

| Kind | What it does | Knobs |
|---|---|---|
| `hover` | aperiodic vertical float with a matching tilt | `amplitude`, `rate`, `tilt`, `phase` |
| `drift` | lateral wander inside a radius | `radius`, `rate` |
| `bank` | leans into the direction of travel | `degrees`, `responseMs` |
| `spin` | a yaw *rate* that events push and damping pulls back | `signal`, `baseRate`, `impulse`, `damping`, `maxRate` |
| `orbit` | slow travel around a named point | `around`, `radius`, `rate`, `phase` |
| `wander` | navigable destination, walk, pause, repeat — local milling about | `speed`, `runSpeed`, `turnRate`, `arrive`, `minRange`, `maxRange`, `pauseMin`, `pauseMax`, `homeRadius` |
| `explore` | the full loop: idle, choose somewhere worth going, plan a route, walk it, arrive facing it, observe (ADR-093) | `speed`, `runSpeed`, `turnRate`, `arrive`, `idleMin`, `idleMax`, `observeChance`, `observeMin`, `observeMax`, `minRange`, `maxRange`, `homeRadius`, `runChance`, `slopeAlign`, `bodyRadius`, `headroom`, `footprint` |
| `ground` | follows the terrain and leans into it, for a character whose motion comes from elsewhere | `slopeAlign`, `smoothingMs`, `maxFloat`, `maxTilt` |
| `lookAt` | turns the body towards a subject when not travelling | `target`, `turnRate`, `weight` |
| `interest` | probabilistic stop-and-look, plus a decaying reaction to a strong audio event | `signal`, `subjects`, `observeChance`, `minDwell`, `maxDwell`, `alertThreshold`, `reactionDecay`, `reactionCooldown` |

`explore` also reads settings that are taste rather than automation, so they are authored on the
behaviour and are not registered parameters: `landmarkAffinity`, `characterAffinity`, `glowAffinity`,
`waterAffinity` and `vistaAffinity` say what a character is drawn to; `strollChance` is how often it
goes for a walk instead of somewhere; `waypointRadius`, `repathSeconds`, `stuckSeconds` and
`noveltyRadius` tune the route following. Its destinations come from the world's interest registry —
heroes, entities, luminous patches of ecology, shoreline and high ground — assembled by the
composition; `bodyRadius`, `headroom` and `footprint` are the character's own size, and 0 on any of
them takes the world's default.

**Perception** is what a body can notice, and **the key's presence is the whole of the opt-in**
(ADR-270, ADR-290). An entity without one perceives nothing and costs nothing: no spatial index is
built, no stage is entered, and every scene written before this existed is bit-for-bit what it was.
An entity with one holds a bounded working set of `Percept`s — what it noticed, how far away, how
salient, how stale, and whether the visibility was measured or assumed — rebuilt at `hertz` times a
second from two grid queries over the world's interest points and its bodies.

| Key | What it does |
|---|---|
| `range` | metres. Nothing beyond this is ever a percept. Must be above zero: a body with no senses says so by omitting the block |
| `fieldOfView` | degrees, centred on the body's facing. 360 is a herd animal; a narrow one is a character an author wants to be able to surprise |
| `proximityRange` | metres within which the field of view does not apply, so a body cannot be walked into without knowing |
| `capacity` | 1 to 64. A hard cap: sort by salience, keep the top `capacity` |
| `hertz` | sense updates per second. 4 is fifteen frames of staleness at 60, which is less than the time a character takes to turn its head. **Not a quality knob**: `Percept::seenAt` is meaningless if it is always now, and a 90 s scrub of a hundred perceiving bodies costs fifteen times more at 60 Hz than at 4 |
| `occlusionTestsPerSecond` | per body, 0 by default. A test is `world::heroSightline` and costs 1.8 ms a look on the shipped world. At 0 the visibility is 1 and `tested` is **false**, which is honest and free; when a budget runs out the percept is kept and left untested rather than dropped |
| `weights` | per interest kind — `landmark`, `character`, `glow`, `water`, `vista` — the taste model `explore` already carries as `landmarkAffinity` and the rest, lifted out so two layers can share one character's taste |

Every one of them is registered at `entity/<entity>/perception/<key>` (the weights at
`.../perception/weight/<kind>`) and read back on every sense tick, so a keyframed `range` is a
character whose senses narrow on cue rather than a knob that draws and does nothing (ADR-225).

**Reactions** are `property <- signal`, declared in data. Each compiles to an ordinary modulation
route with an ordinary `chain` (every field of `docs/control.md`'s route chain applies). What the
entity adds is addressing: a `target` is resolved against, in order,

1. the entity's own behaviour knobs — `hover/amplitude` → `entity/<entity>/hover/amplitude`
2. the driven node's transform — `position`, `rotation`, `scale`, `visible`, `emissiveBoost`
3. the driven node's geometry — `material/emissive`, `parts/<i>/tint`, and for a `particles` node
   `spawnRate`, `emissive`, `size`, `speed`, …

with `parts/<material name>/…` rewritten to the part index the asset's material landed in, so a
scene file writes the name an artist can see in the model rather than an index ordered by surface
area. `@` prefixes an absolute parameter path when none of that fits. **A target that resolves to
nothing is reported by name with the candidates that were tried and the material parts that were
available**, both in the log and in `Engine::projectWarnings`.

**Budget.** Past `fullDetailDistance` metres from the camera an entity updates every
`coarseInterval` seconds with the accumulated delta instead of every frame; past `cullDistance` it
is not updated at all and its node stays where the scene put it. 0 disables either stage.

**Characters.** `clips` maps an activity (`idle`, `walk`, `run`, `turn`, `observe`, `react`) onto
the animation state name the asset carries (ADR-086), so a behaviour never names a clip. An entity
with no `clips` drives no rig. `sockets` name a place on the entity — a skeleton joint when there
is one, its own origin until then — and `attachments` make another node follow one.

**Tags** (`"tags": ["dancer"]`) say what an entity *is*, for a field or a trigger volume to filter
on. The profile an entity was built from counts as a tag it did not have to be given.

Determinism: every behaviour draws from a per-entity PCG32 seeded from `seed` (or from the world
seed and the entity's name), and nothing reads a clock other than the timeline second. The same
scene, seed, audio and timeline produce the same frame.

### `"worldEffects"` — waves propagating through the world (ADR-207)

A top-level array beside `"heroes"`, and a sibling of it for the same reason: an effect is a thing in
the world, not hidden renderer state. Absent from a scene that declares none, so every file written
before this existed round-trips unchanged.

```json
"worldEffects": [
  {
    "name": "Camera Travel Beam",
    "enabled": true,
    "style": "Bioluminescent",
    "source": { "kind": "camera" },
    "target": { "kind": "focusHero" },
    "activation": "cameraTravel",
    "propagation": {
      "kind": "directional", "direction": "blended",
      "forwardWeight": 1.0, "velocityWeight": 0.6, "targetWeight": 1.2,
      "speed": 110.0, "range": 300.0, "frontWidth": 10.0, "trailLength": 30.0,
      "falloff": 2.2, "startOffset": 10.0,
      "verticalExtent": 40.0, "verticalGrowth": 0.15,
      "ringCount": 0.0, "beamRadius": 0.0
    },
    "appearance": {
      "color": [0.07, 0.78, 1.0], "intensity": 1.0,
      "edgeColor": [0.72, 1.0, 0.92], "edgeIntensity": 3.2, "width": 1.0,
      "rainbow": false, "rainbowSpeed": 0.35, "rainbowScale": 0.012,
      "rainbowSaturation": 0.85, "rainbowBrightness": 1.0
    },
    "sparkle": { "enabled": true, "density": 1.1, "size": 0.22, "intensity": 2.4,
                 "speed": 0.6, "fadeDistance": 85.0, "seed": 1 },
    "response": { "ground": 0.45, "foliage": 1.1, "surface": 0.7, "emissive": 1.2 },
    "timing": { "delay": 0.15, "lifetime": 0.0, "fadeIn": 0.5, "fadeOut": 1.1,
                "windowStart": 0.0, "windowSeconds": 6.0, "repeatSeconds": 2.6 }
  }
]
```

`name` may not contain a `/`: it is half of a parameter path (`worldfx/<name>/intensity`), and two
effects of one name are refused outright rather than one of them being dropped.

**`source` and `target`** (`kind`, plus `name`, `position` and `groundOffset` where they apply):

| `kind` | resolves to |
|---|---|
| `world` | the authored `position` |
| `node` | the world transform of the scene node of that `name`; falls back to `position` when the scene has no such node, so a scene swap does not send an effect to the origin |
| `hero` | the node the hero of that `name` **is** (ADR-107), and its `colorAccent`; falls back to `HeroPoint::position` |
| `camera` | the active camera's eye |
| `focusHero` | whichever hero the directed camera's cut is holding right now — no name, no wiring |

`groundOffset` drops the resolved origin by that many metres on Y, for a source whose transform sits
somewhere up its stem.

**`propagation.kind`** is `directional` (distance along an axis) or `radial` (a radius in the ground
plane). **`propagation.direction`** decides where a directional wave points: `explicit`,
`sourceForward`, `cameraForward`, `cameraVelocity`, `sourceToTarget`, `cameraToTarget` or `blended`
(a weighted sum of camera forward, camera velocity and camera-to-target). A direction that needs a
target and has none is refused at load.

**`activation`** is `always`, `window` (an authored `timing.windowStart` / `windowSeconds`),
`cameraTravel` (while the director's cut says the camera is moving between subjects) or `heroFocus`
(while it is holding this effect's source). The last two need a directed camera; with none they
simply never fire. Note that `always` opens the *window* for the whole timeline — the front still
makes one pass, so a permanently-visible effect is one with a `timing.repeatSeconds`.

**Every number under `appearance`, `sparkle`, `propagation`, `response` and `timing` is also a
parameter** at `worldfx/<name>/<property>`, so it can be keyed, preset, cued and modulated. A pulse
that answers the beat is an ordinary `beat.pulse -> worldfx/<name>/intensity` route in the project's
`routes` block; there is no audio hook inside the effect. What the *scene* stores is the authored
value, which is the default those parameters register with.

### `"effects"` of type `"volume"` — a placed volume with its own colour (ADR-3176)

A box in the world that holds a grid of densities (a Houdini smoke or pyro, still or moving) and draws it as a medium of
its own, beside the scene's fog: its own colour, density, glow and self shadow. It is one of the effects in `"effects"`
(ADR-702), the fifth placed medium after the fog bank, the vortex and the tornado; the march seats four placed media of all
kinds at once, and any past that are counted as dropped and shown on the card.

```json
{ "id": "plume", "type": "volume", "name": "plume", "owner": {"kind": "world"},
  "timing": {"fadeIn": 0, "fadeOut": 0},
  "parameters": {
    "grid": "plumeDensity", "temperatureGrid": "",
    "centerX": 0, "centerY": 12, "centerZ": 0, "sizeX": 8, "sizeY": 24, "sizeZ": 8, "yaw": 0,
    "density": 1.5, "color": [0.1, 0.8, 0.2], "scatter": 1.0,
    "emissionColor": [1.0, 0.45, 0.12], "emission": 0.0, "heat": 1.0,
    "selfShadow": 0.0 } }
```

- Like every effect it fades in over `timing.fadeIn` (0.35 s unless the block says otherwise) and an effect that is fully
  faded out is not drawn at all, so a volume without a `timing` block is not there at second 0. The Add button and the Houdini
  hand-over both write `"timing": {"fadeIn": 0, "fadeOut": 0}`; write it too.
- `grid` is the name of a **field** of the scene that reads a scalar grid (`{"kind": "grid", "reference": <grid>}`). The grid
  holds the numbers: a still volume is a grid with `initialFile` (ADR-3145), a moving one a grid with `framesFile`
  (ADR-3148), played on the scene clock so a seek shows what play showed. The box stretches the grid's data over itself, so
  where the box stands and how big it is are the volume's, and the grid's own bounds only say what its data covers. A name
  that is not an enabled field draws nothing and is logged once. `temperatureGrid` is an optional second field whose values
  (0 cold, 1 hot, higher clamps) the glow follows; empty means an even glow. Both names are text, not parameters: a route
  cannot drive them, and they are at most 39 characters.
- `centerX/Y/Z`, `sizeX/Y/Z` (metres, the whole box) and `yaw` (degrees about the vertical) place it.
- `density` is an optical depth: how much of what is behind it the volume hides, looking through its longest side where the
  grid reads 1. It means the same at any box size; a grid whose values run higher than 1 is denser by that factor.
- `color` is what the volume scatters the scene's light with (its albedo); `scatter` how much of the scene's light it takes
  (0 is a volume that only glows). `emission` times `emissionColor` is the light it gives off with no light on it, per unit
  of density; `heat` mixes that glow toward the temperature grid (0 even, 1 fully following).
- `selfShadow` shades the volume from the scene's lights through its own density (its far side darkens); 0 is off, and it is
  independent of the environment's `volumeShadowSteps`. It costs eight extra samples per light at every sample inside the
  volume, so it is off unless asked for.
- Routes can drive `color`, `density`, `emission`, `emissionColor`, `scatter`, `heat`, `selfShadow`, the box and `yaw`
  (`fx/<id>/<leaf>`, ADR-702). Fog and a volume are one medium in the march, so they overlap correctly and share the march's
  steps; a volume is marched at every quality tier, Offline included. The CPU path tracer does not represent any placed medium: a trace omits the volume and says so in its report, and a `--hybrid` render keeps it, drawn by the raster.
- The Houdini helper `avgen_export_volume` writes this effect for you: its `.volume.json` has a `volume` block (the box where
  the VDB was made, naming the field), next to `grid` and `field`. Use `environment` instead when the volume should BE the
  scene's air; use `volume` when it should stand beside the scene's fog in its own colour.

### `"entityProfiles"` — a profile library (ADR-097)

A scene-level path to one file holding many named profiles, so a crowd shares a bundle instead of
carrying a copy of it each:

```json
"entityProfiles": "profiles/night-shift.json",
"entities": [
  { "name": "dancer-01", "node": "dancer-01", "profile": "dancer" },
  { "name": "dancer-02", "node": "dancer-02", "profile": "dancer" }
]
```

```json
{ "format": "avgen-entity-profile-library", "version": 1,
  "profiles": {
    "dancer": { "tags": ["crowd"],
                "behaviors": [ { "kind": "wander", "speed": 1.2 } ],
                "reactions": [ { "signal": "audio.bass", "target": "parts/Lamp/emissiveGain", "depth": 2.5 } ],
                "clips": { "idle": "Idle", "walk": "Walk", "react": "Dance" } },
    "barfly":  { "tags": ["crowd"], "reactions": [ … ] } } }
```

An entity's `"profile"` is looked up in the library first and treated as a path if the library does
not have it, so a single-profile file (`"profile": "craft-lights.profile.json"`, resolved against
the scene's folder) still works exactly as before. A profile's behaviours, reactions, clips, sockets
and tags come first and the entity's own are appended, so a local reaction lands *on top of* a
shared one on the same property rather than instead of it; saving names the profile and writes back
only what the entity added. Profiles do not chain: one level of indirection is a library, two is a
maze. A name the library does not have is an error that lists every name it does.

### `"fields"` — trigger volumes and music influence fields (ADR-097)

A sibling of `"entities"`. A field is a place in the world that **scales the depth of the reactions
the entities inside it already have** — it never adds a reaction of its own, which is what keeps
there being one reactivity system rather than two.

```json
"fields": [
  { "name": "stage", "shape": "sphere", "center": [0, 0, -12], "radius": 14,
    "falloff": "smooth", "inner": 0.25, "strength": 1.4, "floorGain": 0.05,
    "tags": ["dancer"], "source": "singer",
    "arc": { "holdSeconds": 6, "holdJitter": 1.5, "delaySeconds": 0.4, "delayJitter": 0.8,
             "intensityJitter": 0.35, "releaseSeconds": 0.6, "refractorySeconds": 20,
             "activity": "react" } },
  { "name": "doorway", "shape": "box", "center": [4, 0, 0], "halfExtents": [1.2, 2.2, 0.4],
    "rotation": [0, 45, 0], "falloff": "constant", "scaleReactions": false },
  { "name": "column", "shape": "capsule", "center": [0, 2, 0], "radius": 2, "height": 8 }
]
```

| Key | Meaning |
|---|---|
| `shape` | `sphere` (`radius`), `box` (`halfExtents`, `rotation`), `capsule` (`radius`, `height`, `rotation`) |
| `center` | where the volume is — an **offset from `source`** when one is named |
| `falloff` | `smooth` (default), `linear`, `inverseSquare`, or `constant` for a hard-edged trigger |
| `inner` | fraction of the way out that is still full strength: a plateau, not a scale |
| `strength` | the gain at full influence. Above 1 boosts the reactions it governs |
| `floorGain` | the gain *outside* the volume. 0 (default) means a governed entity outside is silent |
| `tags` | which entities it governs. Empty governs everything. Matches an entity's `tags` **or** its profile name |
| `source` | an entity, node or hero the volume follows. Empty: it stays at `center` |
| `scaleReactions` | `false` makes it a pure trigger: edges and signals, no modulation |
| `requireScrubExact` | `true` makes a live source a reported problem rather than a surprise |
| `arc` | the reaction arc, below. A block that is present is enabled unless it says otherwise |

**Influence** is 1 at the centre, 0 at the surface, smooth between, and **a point exactly on the
surface is outside**. Two overlapping fields combine by *max*, not sum. An entity no field's filter
matches keeps a gain of exactly 1 and is never queried, so a scene with no fields — or with fields
that do not name it — is exactly the scene it was.

Set `"spatial": false` on a reaction to exempt it. The case that needs it is a `Multiply` route
whose chain rests at 1: scaling its depth to zero *mutes* the property rather than making the
reaction quiet.

**The arc** (`delaySeconds`, `holdSeconds`, `releaseSeconds`, their `*Jitter` siblings,
`intensity`, `intensityJitter`, `refractorySeconds`, `activity`, `holdStill`) is what an entity does
when it crosses in: it holds `activity` for the duration and then stops holding it, so what comes
back is whatever its behaviours are doing then — `Walking → Dance → Walking`, never
`Walking → Dance → Idle`. The jitters are drawn from the entity's own seed, the field's name and how
many times it has entered, so a crowd does not move as one and a replay redraws identically.

**Knobs.** `strength`, `scale` (one multiplier for a sphere's radius, a box's half-extents and a
capsule's length), `inner`, `floorGain` and `center` are registered as ordinary parameters at
`entity/fields/<name>/…`, so they are keyframeable on the timeline and presettable like any other.
They are **not** modulatable: the field pass runs before the routes, deliberately, so a route
pointed at one is written and wiped without ever being read — a scene that does it is told so by
name at load, and the answer is a timeline key.

**Signals.** Every field publishes `field.<name>.occupancy` (0..1, entities inside over entities
governed), `field.<name>.enter` and `field.<name>.exit` (events). A light, a material or a particle
system reacts to a volume by routing from those, with no new mechanism — an entity with `reactions`
and no `behaviors` driving any node, or an `@` absolute path for something that is not a node at
all (`"@lightrig/key/fill/intensity"`).

**Determinism (ADR-091).** A field with no source, or one following a node or a behaviour-less
entity, is a pure function of time and is scrub-safe and offline-exact. A field following an entity
with behaviours is not. Which one a scene has is logged by name at every load — `field 'stage'
(sphere reach 14.0, falloff smooth, strength 1.40) follows 'singer' -> live: this field's influence
is NOT scrub-exact (ADR-091)` — and `requireScrubExact` turns it into a warning that names the
field and the source.


### `"staging"` — the director: who decides what the actors do (ADR-209)

A sibling of `"entities"`, for the same reason entities are a sibling of `"heroes"`: the entities
already exist and already know *how* to act (ADR-096's actions, targets, completions and schedules,
whose top authority tier is already called `Director`). This says **who decides**, and it is the
only thing in the pipeline that was missing.

```json
"staging": {
 "actors": [
  { "name": "saucer", "body": "visitor",
    "parts": [ { "name": "beam", "entity": "visitor-beam" } ] }
 ],
 "scenarios": [
  {
   "name": "abduction", "actor": "saucer", "seed": 20260915,
   "autoStart": true, "maxCycles": 6, "searchInterval": 0.5,
   "params": [ { "name": "hoverHeight", "value": 23.0, "min": 5.0, "max": 80.0 } ],
   "beats": [
    { "name": "acquire",
      "find": [ { "bind": "target", "tag": "animal", "from": "actor",
                  "radius": { "param": "searchRadius" }, "pick": "nearest",
                  "clearance": { "param": "targetClearance" }, "requireNavigable": true } ],
      "cues": [], "then": "approach", "otherwise": "" },
    { "name": "approach",
      "cues": [ { "role": "actor", "steps": [
        { "kind": "lookAt", "to": "target", "duration": { "param": "aimSeconds" } },
        { "kind": "moveTo", "to": "target", "height": { "param": "hoverHeight" },
          "speed": { "param": "travelSpeed" }, "duration": { "param": "approachSeconds" },
          "clearance": { "param": "cruiseClearance" } } ] } ],
      "then": "beam" }
   ]
  }
 ]
}
```

**An actor** is a logical group of existing entities: a `body` the director moves, and named
`parts`. The transform relationship is the scene's own parenting and is *not* repeated here —
`visitor-beam` already says `"parent": "visitor"`, so moving the body moves the beam. What an actor
adds is the name, so a step can address `actor.beam` without knowing the entity is called
`visitor-beam`.

**A scenario** runs `beats` in order and then starts again, up to `maxCycles` (0 = for ever).
`autoStart` starts it on load; `startOn` and `stopOn` name signals — so a scenario may be cued by
`"audio.beat"`, by a musical event, by an OSC message, by anything the signal bus carries under a
name — and otherwise the sequencer or the editor calls `start`.

**A beat** runs its `find` queries, binds a role for each, then runs every cue in `cues` **at the
same time**. So: a cue's `steps` are the *sequence*, a beat's `cues` are the *parallel* (across
different entities, which is the case a per-entity action queue cannot express), and the scenario's
cycle is the *repeat*. `then` names the beat to continue from (default: the next one); `otherwise`
is where a failed `find` goes (default: end the cycle, drop every claim, go idle — restartable, not
stuck); `release` drops the scenario's claims as the beat ends.

**A find** is one query with different fields set: `name` (an exact entity), `tag`, `from` (the role
the search centres on) plus `radius`/`minRadius`, `center` plus `radius` (a region), and `pick` of
`nearest` / `farthest` / `random` / `first`. `clearance` rejects a candidate with more than that
many metres of canopy over it; `requireNavigable` rejects one off the map or in the lake.
`claim` (default true) holds the winner so no other cue can pick it; `excludeClaimed` and
`excludeRetired` (both default true) are what keep two actors off the same animal.

**A step** is one of `wait`, `moveTo` (`moveBy` = the relative spelling, `flyTo` = the same thing),
`follow` (`hover`), `lookAt` (`rotateTo`, `face`), `play` (`playAnimation`, `setAnimationState`),
`show`, `hide`, `set` (`fade`), `actions`, `attach`, `detach`, `release`, `retire`. It names a
`role` (defaulting to the cue's), never an entity.

- `moveTo` / `follow` take a destination as `to` (a role) plus `point` (an offset) plus `height`,
  with `aboveGround` measuring the height from the terrain. `speed` is how fast; `duration` is the
  *least* time the move may take, so both "travel speed" and "approach smoothing" are real knobs.
  `clearance` is a floor over the terrain. `spin`, `wobble` and `wobbleRate` are applied while the
  step runs. **Two cues that take their height from each other climb away** -- a craft hovering
  above a target while the target rises toward the craft reads the other's *new* height every frame
  -- so a beat shaped like that is refused at load, and `aboveGround` on one of them is the fix: it
  anchors that end to the terrain, which does not move. The horizontal half of the coupling is fine
  and is the point -- *until* `anchor` enters it (below), which is what `hold` is for.
  `travel: "walk"` hands the move to `ActionKind::Move` instead — routed, steered and
  gaited by the navigation layer, identical to a walk the entity chose for itself.
- `anchor` (ADR-218, ADR-262) is `"travel"` (the default, and what every step meant before it
  existed), `"visual"`, or `"drawn"`. It says **which point of the destination role** the step
  measures from. `travel` is `Entity::state().position()`, where the simulation put the body.
  `visual` adds the behaviours' offsets -- hover, drift, bank -- which the entity layer folds onto
  the node afterwards, on purpose; Glowmere's saucer drifts 2.4 m, so a lift aimed at the simulated
  one rises beside the beam. `drawn` asks the **flattened scene** instead, and is the only one of
  the three that can see the parent chain, the parameter finals, and what the node actually
  contains -- for a particle node it is the emitter's world point, for a mesh node the centre of the
  box those meshes occupy, and for anything else the node's own origin. The tractor beam is 2.05 m
  under a tilted saucer, so its axis is up to 0.55 m from the saucer's origin and no amount of
  entity arithmetic can find it.
- `place` (ADR-262) is the same three words asked of the **other** end: which point *of the body
  being moved* is put on that destination. A director writes an entity's position, and an entity
  drives its node's **origin**, so every `moveTo` before this field placed the origin -- which is
  only the body when the asset happens to be centred on it. A farm GLB is not: a cow's box centre is
  0.89 m from its origin at the farm's 3.6x, and that vector turns with the animal's facing, so four
  identical cows at 0/90/180/270 degrees land in four different places. `place: "drawn"` puts the
  centre of the drawn box there instead. Horizontal only: the vertical relationship is
  `aboveGround`, `clearance` and `height`, and they are authored against the origin.
- `hold` (ADR-218), on a `follow`, resolves the station **once** and keeps it — the brief's *hover*
  as distinct from its *follow*. It is also what makes `anchor: "visual"` safe: two cues taking their
  station from each other put whatever is added on the way round into a loop every frame, and a
  behaviour offset's time integral (twelve metres, for a 2.4 m drift at 0.031 Hz) is not the eleven
  centimetres a wobble's is. A beat where two roles chase each other and either measures from the
  drawn position is **refused at load**, naming both and saying to hold one.
- `play` names an **activity**, never a clip; `EntityDesc::clips` maps it per asset.
- `set` / `show` / `hide` write a parameter. A bare `target` resolves against the role's node
  exactly as an entity reaction's does, so `"spawnRate"` on a particle node finds
  `particles/<node>/spawnRate` and `"visible"` finds `nodes/<node>/visible`; a `target` containing a
  `/` is an absolute path. `set` with a `duration` ramps.
- `actions` hands a list of ordinary ADR-096 actions to the entity at `Authority::Director` and
  waits for the queue to drain.
- `retire` hides the role's node, drops its claim and removes it from every future query. What
  "the animal disappears into the UFO" is.

**Every number may be a parameter.** `{ "param": "hoverHeight" }` anywhere a number appears, naming
one of the scenario's own `params`. Each becomes `staging/<scenario>/<name>` in the parameter set,
so every director knob is keyframeable, presettable and modulatable. A `param` the scenario never
declared is a **load error** — a knob that silently read zero would be a search radius of nothing.

**Determinism.** A scenario's `seed` (or its name, hashed) seeds its draws; nothing reads a clock;
the candidate index is rebuilt on a fixed `searchInterval` against the timeline and queried through
a `spatial::PointGrid`, whose visit order is a pure function of the point set. The same seed and the
same second choose the same target offline and in the editor.

**Cost.** The candidate index holds only the entities whose tags some query mentions, and is rebuilt
on the interval, not per frame. With no scenario running the per-frame cost is one branch.


## Assets and app blocks (milestone 0.9, ADR-019)

```json
"app": { "name": "avgen", "version": "0.1.0" },
"assets": {
  "audio": { "path": "media/track.wav", "size": 52920044, "sha256": "9f86d0…" },
  "environment": { "path": "../hdr/studio.hdr", "size": 6291500, "sha256": "e3b0c4…" },
  "scene": { "kind": "composition", "path": { "path": "scenes/stage.json", "size": 812, "sha256": "…" } }
},
"shaders": [ { "path": "shaders/glow.wgsl", "stage": "post", "size": 1201, "sha256": "…" } ]
```

A shader entry of the stage `surface` also has `"node"`, the model it draws, and `"material"`, the one material of it (empty: all).

`assets.scene.kind` is `orb`, `gltf` (with `path`) or `composition` (with `path`, or `inline`
holding a whole scene document when the composition was never saved to a file). Every file
reference (`audio`, `environment`, `scene.path`, `shaders[].path`) is an object
`{ "path", "size", "sha256" }`: the path relative to the project file (`..` allowed; absolute
only across roots), the byte size and the SHA-256 of the content (hashed on save, streaming;
`src/core/hash.hpp`). The older bare-string form is still read. Node assets inside scene files
stay plain paths relative to the scene file.

On load the assets are restored first. A referenced file that is missing is searched for
under the project folder (recursively, six levels deep): candidates are files with the same
name, those with the stored size first; with a stored hash a candidate must match it (a
same-name file with other content is rejected), without one the size (or, for legacy string
references, the name alone) decides. A hit is used and reported as a warning
`relinked <audio|environment|scene|shader>: <old> -> <new>` in `Engine::projectWarnings()`
(the new location is written on the next save); otherwise the usual missing-asset warning
stands and the rest of the document still applies.

### `"sceneNodes"` — the objects this project added to, and removed from, its scene (ADR-330)

```json
"sceneNodes": {
  "removed": ["chicken-17"],
  "added": [ { "name": "beacon", "kind": "gltf", "asset": "props/beacon.glb", "position": [−9, 1.5, 2] } ]
}
```

Written only when the session's node set differs from the one the scene file holds, and only when
the scene came from a **file**: `assets.scene.inline` is `Composition::toJson` and already carries
the live node list. A project nobody edited has no such key, and that is the point — the record is a
*difference*, so the shared scene file stays the source of truth for everything else in it, and a
node added and then deleted in one session writes nothing at all.

The difference is taken **by name**. Where a node is lives in `parameters` as `nodes/<name>/position`
and friends (ADR-271); what this block owes is the set, which objects there are. Moving a node
produces no entry here.

On load it is spliced into the scene document *before* it is parsed, so the composition the engine
builds is exactly the one the parser would build from a scene file with those edits made. A removal
reparents the removed node's children to its parent, which is what `Composition::detachNode` does in
the editor. The record reaches the root scene only; a nested scene file is another document with its
own authorship.

`added` entries are nodes in the scene format (see **Scene composition files** above). Their `asset`
paths are resolved against the *scene* file's folder, like any authored node's. An export for sharing
writes the scene as it is open, so it has the added nodes and their files.

`avgen --project <project> --export-project <Name.avgen>` (or File > Export for Sharing, ADR-3413) writes a package with
`<Name>.json`, `<Name>.scene.json` and a copy of every file they use, laid out as Save As does it (ADR-3278): each
model has the files it names at the paths it names them by. `credits.txt` and `licences/` say where the files came from.
`approved`, `directingEvaluations` and `editor.draft` stay behind, `render.path` is empty, and no string holds a full path.
The copy is opened before it is put in place; a missing file is an error, and nothing is written.


## Render block (milestone 1.0, ADR-020)

```json
"render": { "width": 1920, "height": 1080, "fps": 60.0, "start": 0.0, "end": -1.0,
            "output": "video", "path": "renders/show.mov", "pattern": "frame_{:06d}.png",
            "codec": "prores422", "backend": "auto", "quality": 80, "muxAudio": true, "encoderThreads": 0 }
```

`end` < 0 means the audio duration (else the timeline's, else 10 s). `path` is relative to the
project. `output` is `sequence` (tone-mapped 8-bit PNG files named by `pattern`), `exr`
(scene-linear half-float OpenEXR files, before tone mapping; `pattern` defaults to
`frame_{:06d}.exr` when absent) or `video`. Codecs: `prores4444`, `prores422`, `h264`, `hevc` on
the native macOS backend, or any encoder name for a user-supplied ffmpeg (`backend: "ffmpeg"`).
CLI overrides: `--render <out>`, `--format png|exr|video`, `--size`, `--fps`, `--range a:b`,
`--codec`, `--quality`.

## Outputs block (milestone 1.2)

```json
"outputs": [
  { "name": "left", "display": 1, "fullscreen": true, "enabled": true,
    "mapping": { "crop": [0.0, 0.0, 0.55, 1.0], "blend": [0.0, 0.1, 0.0, 0.0], "blendGamma": 2.2 } },
  { "name": "right", "display": 2, "fullscreen": true,
    "mapping": { "crop": [0.45, 0.0, 0.55, 1.0], "blend": [0.1, 0.0, 0.0, 0.0],
                 "corners": [[0.02, 0.0], [1.0, 0.01], [0.98, 1.0], [0.0, 0.99]] } },
  { "name": "preview", "width": 960, "height": 540, "borderless": false, "alwaysOnTop": true,
    "mapping": { "brightness": 0.8, "gamma": 1.1, "flipX": false, "flipY": false } }
]
```

An array of output windows (`app::OutputManager::toJson/fromJson`); absent or empty means the
main window only. Every field but `name` is optional: `display` (index into
`platform::Window::displays()`, -1 = the default display, default -1), `fullscreen` (borderless
desktop fullscreen on that display, default false), `width` / `height` (points, used when not
fullscreen, default 1920x1080), `borderless` (default true), `alwaysOnTop` (default false),
`enabled` (default true; an output closed by the user is saved disabled), `mapping`. Names must
be unique. `mapping` is an `OutputMapping` (see `docs/rendering.md`, Outputs): `crop`
`[x, y, w, h]` in 0..1 of the source (default full), `corners` four `[x, y]` pairs in target
space for the source's TL, TR, BR, BL corners (default the unit square), `blend`
`[left, right, top, bottom]` widths in 0..1 (default 0), `blendGamma` (2.2), `brightness` (1),
`gamma` (1), `flipX` / `flipY` (false). Loading validates the whole array before replacing the
set: a bad crop, a concave or degenerate quad, widths outside 0..1, non-positive gammas, a
duplicate or empty name are errors.

## Render queue files

```json
{ "format": "avgen-render-queue", "version": 1,
  "jobs": [ { "project": "shows/a.json" },
            { "project": "shows/b.json", "render": { "path": "renders/b_4k.mov", "width": 3840, "height": 2160 } } ] }
```

Run with `avgen --queue jobs.json`. Each job's settings are the project's `render` block with
the job's `render` fields merged over it; paths in the queue file are relative to it.

## `"sequence"` — the cinematic sequence (ADR-089)

Optional, and read **last**, after every parameter a bake could name exists. The full user guide is
[docs/sequencer.md](sequencer.md); this is the shape on disk.

```json
"sequence": {
  "name": "night-shift",
  "duration": 105.0,
  "scenes": [ { "id": "plaza", "node": "plaza", "file": "plaza.scene.json" } ],
  "shots": [
    { "name": "The Walk", "start": 20.0, "duration": 20.0, "scene": "plaza",
      "in":  { "kind": "cut", "seconds": 0.0 },
      "out": { "kind": "fadeOut", "seconds": 1.4 },
      "camera": { "kind": "keys", "samples": 24, "lookAtActor": "hero",
                  "lookAtHeight": 1.15, "lookAtWeight": 1.0,
                  "keys": [ { "time": 0.0, "position": [-77, 15, 1.1],
                              "target": [-50, 1.2, -3.4], "interp": "linear",
                              "focalLength": 42.0 } ] },
      "tracks": [] } ],
  "actors": [
    { "id": "hero", "node": "walker", "visible": true,
      "keys":  [ { "time": 0.0, "position": [-62, 0, -3.4], "interp": "smooth" } ],
      "clips": [ { "time": 12.0, "clip": "Walk", "speed": 1.0 } ] } ],
  "overlays": [
    { "id": "lyric007", "kind": "text", "content": "EVERY WINDOW", "style": "lyric",
      "start": 49.0, "end": 52.15, "order": 10, "anchor": [0.5, 0.135],
      "pivot": [0.5, 0.5], "size": 1.0, "rotation": 0.0,
      "color": [0.97, 0.95, 0.92, 1.0], "preset": "fadeInOut", "presetSeconds": 0.32,
      "extra": {} } ],
  "markers": [ { "time": 40.0, "name": "CHORUS", "kind": "section" } ],
  "tracks": [ ],
  "structure": { "duration": 210.0, "tempoBpm": 122.6, "tempoConfidence": 0.8,
                 "sections": [ { "function": "chorus", "start": 57.78, "end": 83.22,
                                 "origin": "detected", "labelConfidence": 0.7,
                                 "startConfidence": 0.6, "endConfidence": 0.5,
                                 "energy": 0.55, "density": 0.4 } ] },
  "shotLanguage": {
    "intents": [ { "id": "tidal_drift", "name": "Tidal Drift", "description": "Carried.",
                   "focus": "environment", "focusStrength": 0.125,
                   "framing": { "tightest": "medium", "widest": "very-wide" },
                   "movement": 0.1875, "energy": 0.25, "variation": 0.375,
                   "cutFrequency": 0.0625, "visualDensity": 0.5,
                   "cameras": { "fewest": 1, "most": 0 }, "arc": "falling" } ],
    "types":   [ { "id": "ocean_ambience", "name": "Ocean Ambience",
                   "description": "Slow underwater environment passage",
                   "category": "custom", "defaultShotIntent": "tidal_drift" } ] },
  "sectionTimeline": {
    "duration": 210.0,
    "sections": [ { "type": "ocean_ambience", "label": "Underwater",
                    "start": 57.78, "end": 83.22,
                    "shotIntent": "floating_unconventional",
                    "edited": ["type", "label", "shot-intent"],
                    "startConfidence": 0.6, "endConfidence": 0.5,
                    "energy": 0.55, "density": 0.4 } ] }
}
```

### `"structure"`, `"shotLanguage"` and `"sectionTimeline"` (ADR-215, ADR-247)

Three optional blocks, each written only when it holds something, so a piece that never imported a
song keeps exactly the file it had.

`"structure"` is the **analyzer's report** — what the audio was found to contain. `"sectionTimeline"`
is the **film** — what a person says each passage is and how it should be treated. They are separate
because only one of them is safe to recompute: pressing Analyze replaces the first and reconciles the
second. `"shotLanguage"` carries the person's **own** section types and shot intents; the built-in
vocabulary is code and is never written, so a project that defined nothing has no such block.

`"shotLanguage"` is read **before** `"sectionTimeline"`, because a section may name a type this
project invented and nothing else knows about.

A project with a `"structure"` and no `"sectionTimeline"` — one saved before ADR-247 — gains one
derived from its analysis on load. A project that *has* one is never re-derived: that would be a
silent re-analysis, which is exactly what the override model exists to prevent.

**Confidences are written only while they still mean anything.** A confidence is the detector's claim
about its own guess, so a section whose type a person changed writes no `labelConfidence`, and one
whose boundary they dragged writes no `startConfidence`/`endConfidence`. The in-memory values are
kept — deleting the detector's record would be a second kind of data loss — but persisting them would
invite the next reader to display a number about nothing.

**`occurrence` is never written.** "Verse 2" is derived from the timeline's order and rebuilt on load,
for the same reason the baked tracks are not saved: a stored derivation is a copy that goes stale.
`"structure"`'s `beatTimes` and `novelty` are absent for the same reason, and come back from the track.

`shots[].camera.kind` is `inherit`, `move` or `keys`; a `move` carries an `app::Shot` in the
ADR-062 vocabulary. Camera and shot-local track times are **relative to the shot's start**, so
moving a shot moves its automation with it; actor, overlay, marker and sequence-level track times
are absolute. `transitions` are `cut`, `fadeIn` and `fadeOut`. `overlays[].extra` is carried
verbatim and handed to the layer system untouched, which is where anything the four built-in styles
(`lyric`, `title`, `caption`, `credit`) do not cover goes.

**What is deliberately not written.** The tracks the bake produced, the layers it realised and those
layers' parameter values are all derived from the sequence and are re-created on load. Writing them
as well would mean a load that reads them *and* re-bakes them, and two tracks writing
`camera/position` is not a blend — it is whichever one the timeline applies second. So `"timeline"`
holds what the author keyed by hand, `"composition"` holds the layers the author made by hand, and
`"sequence"` holds the piece.

## `"composition"` — the 2D layer stack (ADR-083)

Optional, versioned separately from the envelope, and read *before* `"parameters"` so that the
`layers/<id>/...` paths exist when their saved values arrive.

```json
"composition": {
  "version": 1,
  "reference": { "width": 1920, "height": 1080 },
  "layers": [
    {
      "id": 3, "kind": "text", "name": "line 1", "enabled": true,
      "blend": "normal", "start": 10.0, "end": 19.0,
      "position": [0.5, 0.185], "scale": [1.0, 1.0], "rotation": 0.0,
      "anchor": [0.5, 0.5], "opacity": 1.0, "color": [0.95, 0.99, 1.0, 1.0],
      "text": "the valley keeps its own light",
      "font": { "family": "Avenir Next", "weight": -0.4, "fallback": "Helvetica Neue" },
      "size": 0.052, "align": "center", "tracking": 0.045, "lineSpacing": 1.15,
      "glow": 0.028, "glowColor": [0.35, 0.8, 1.0, 0.45],
      "shadowOpacity": 0.35, "shadowOffset": [0.008, -0.01]
    },
    {
      "id": 1, "kind": "shape", "name": "frame", "enabled": true,
      "blend": "normal", "start": 0.0, "end": 0.0,
      "position": [0.5, 0.5], "scale": [1.0, 1.0], "rotation": 0.0,
      "anchor": [0.5, 0.5], "opacity": 1.0, "color": [1.0, 1.0, 1.0, 0.0],
      "shape": "rectangle", "size": [1.66, 0.9], "cornerRadius": 0.006,
      "strokeWidth": 0.0022, "strokeColor": [0.72, 0.93, 1.0, 0.5]
    }
  ]
}
```

`layers` is in compositing order: index 0 is drawn first, nearest the 3D render. `id` is unique
within the composition and is what the parameter paths and the timeline tracks use, so renaming a
layer never orphans a track. `end` at or before `start` means "until the end". `reference` is the
frame the composition was authored against; nothing about layout depends on it, because positions
are normalised and sizes are relative to the frame height (ADR-083).

Every animatable layer property is also an ordinary parameter and therefore also appears in
`"parameters"`. The two are kept in agreement by pulling the parameter bases back into the
authored fields before every save. A `version` newer than the reader's is rejected and nothing is
mutated; an unknown `kind` is an error for the same reason.

Fonts are referenced, never bundled: a project carries a family and a PostScript name, and the
machine that opens it supplies the face. An absent face is reported loudly (log at error level,
and in red in the inspector) rather than silently substituted.
