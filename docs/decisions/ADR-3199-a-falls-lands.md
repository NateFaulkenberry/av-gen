# ADR-3199: A falls: strands down its face, a boil where it lands, and spray

- Status: Accepted (2026-12-24), eng/water-polish. Builds on ADR-985 (cascade shading), ADR-3183 (whitewater),
  ADR-3184 (small falls), ADR-914 (bounded advection).
- Code: `scene::laneModelledSheet` (`src/scene/water_sheet.cpp`); `scene.set_water` (`src/api/water_tools.cpp`); `cascadeVeil`, `cascadeDropPoint` and the `plunge (ADR-3199)` blocks of `shaders/water.wgsl`;
  `shaders/water_spray.wgsl`; `src/scene/water_plunge.{hpp,cpp}`; `WaterRenderer::uploadPlunges` and `drawSpray`;
  `WaterSettings::splash`.
- Tests: `tests/unit/test_water_plunge.cpp` (`[plunge]`), `tests/rendering/test_water_plunge_gpu.cpp` (`[plunge]`); `[drop]` in `test_water_cascade_gpu.cpp`; `[pulse]` in
  `test_water_flow_gpu.cpp`; `[model-water]` in `tests/unit/test_water_tools.cpp`.

## Context

The first falls made with the tools read as a flat sheet with wood-grain rings on it and arrow-like marks at its top.
Its pool had a thin line of foam, and there was no spray.

- **The rings and the arrows** come from one thing. Every travelling pattern on the water is laid in plan (x and z). A
  face past 50 degrees has almost no width in plan, so the pattern is drawn out down it into long loops, and it folds
  where level water turns over the lip. ADR-985 was made for a falls of 30 to 44 degrees, where plan still works.
- **The pool** had only what the channel's own speed carried on below the step. A falls drawn as one sheet landing in
  a pond drawn as another had nothing at all.

## Decision

**1. On a steep face the pattern is read in the drop's plane.** The distance fallen is added to the distance along the
flow: `xz - flow * y`. Moving down the face then moves through the pattern exactly as moving along level water does. The
measure along the surface is 1 to 1.41 times true distance at any slope, and it is continuous over the lip because it
depends on the position and the flow alone. It takes over between 50 and 60 degrees, so ADR-985's falls draw as they
did. The ripples, the whitewater's grain and the cascade all use it there. The cascade there is `cascadeVeil`: strands of
two widths with dark water between them.

The whole face carries its pattern one way, at the sheet's one speed. A drawn channel's line is still turning a little
between the lip and the foot, and it runs faster midstream than at its banks. Carried by either, the pattern sheared as
it fell and its strands bent into arrows. So `buildWaterChannel` gives each run of steps past 45 degrees the direction
from its top to its bottom, unless the run bends more than 25 degrees from it: a winding chute keeps its bends. The
direction is stored in the sheet when it is made, so a falls made before this keeps its own until it is made again.

A rock standing before a falls keeps the sheet whole beside it. The look through the water is bent by the ripples, and beside the
rock it lands on the rock, which is in front of the water: the sheet was cut away there, in an outline that jumped every
frame. On a steep face a bent look that meets something in front, or less than `edgeFade` behind, is drawn straight.
Level water still bends its waterline, as it did.

**2. The foot is found, not marked.** `findWaterPlunges` takes the connected parts of a sheet steeper than 45 degrees and
at least 0.15 m tall. For each it keeps where it ends, how wide it is there, which way its water runs and how far it fell.
A foot modelled below a level sheet is lifted to that sheet, where the water really lands. The search runs when a sheet
changes or moves, not every frame. At most 16 feet are drawn, the tallest first.

**3. Any water there takes the churn.** All surfaces read the same list, so a curtain in one sheet boils a pond in another:
a bright boil along the foot and up the curve above it, breaking into froth thrown outward, and rings leaving it. The size goes with the square
root of the drop, which is the speed the water lands at. The foam is the falling sheet's colour.

**4. Spray is a formula, not a simulation.** Each foot throws 560 drops and 80 soft puffs of mist. A drop's place is a
closed form of the timeline second: which of its lives it is in seeds it, and its age places it on its arc. So play, seek
and render agree without a pre-roll. A drop smaller than a pixel is drawn a pixel wide and fainter, so it dims with
distance and does not flicker.

**5. One setting,** `splash` (0 to 4), on the sheet that falls. 0, the default, draws nothing new. The stream look sets 1.

**6. A model's own water becomes the engine's in one call.** ADR-2020 draws a named glTF material as water, but only a hand
edit of the scene could name one: `scene.set_water` refused a model that had none yet. With `material` it now makes the
entry, from a look, and lays the material's own colour, roughness and glass absorption (KHR_materials_volume) over it
where the file states them as numbers. The answer lists what it took. A modelled sheet that slopes also had no lanes: its
normals' height is a slope, which the shader read as a speed, so an upright curtain stood still. With a `flow` set,
`laneModelledSheet` gives it lanes, downhill at the sheet's own speed.

**7. A seam for contact.** `waterContactDisturb` and `waterContactFoam` are called where a slope and foam join the
surface, and answer nothing yet. What touches the water is another system's to say.

## Consequences

- No scene saved before this gets a splash. A falls steeper than 50 degrees with `cascade` or `whitewater` changes its
  pattern; that is the fix.
- Spray does not cast shadows, is not lit by the scene's lights (the water's foam is not either), and does not appear in
  the water's reflection.
- The boil ignores rocks standing in it.
- Flat water draws what it drew, but for rounding. The rule about what stands in front of a falls is code flat water never
  runs, and with it in the shader up to 14 of 45,056 pixels on the QA river come out one half-float step different, in 10
  of 20 frames measured; without it, none do. Three other ways to write it moved the same pixels. That the compiler groups
  the arithmetic differently is the likely reason, not checked in the compiled code. The river's test therefore allows 30
  pixels a frame by one step, and holds deliberate mistakes that must break that (as ADR-3198's does).
- The pool does not reflect the falls: its reflection is marched against a picture taken before any water is drawn, so it
  shows the hill and sky behind the falls.
- The drop's plane adds the height to the plan position, so a falls that both drops tens of metres and bends sharply
  would shear its pattern along the bend.

## Rejected alternatives

- **Triplanar or 3D noise carried along the surface.** The direction of travel turns at the lip, so the pattern is torn
  there: the arrows again.
- **A distance along the flow stored on each vertex.** Exact, but only for sheets this engine makes; an imported curtain
  has none, and the vertex has no free channel.
- **The engine's particles for the spray.** They are simulated, so a seek needs a pre-roll, and a scene would have to
  carry a system for each falls and keep it in place.
