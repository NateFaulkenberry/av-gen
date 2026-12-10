# Parity checklists: the legacy Environment, Lights and Parameters panels against Edit's inspector

> **Outcome (ADR-2465, G-3):** the three panels are retired. The MISSING rows below were built, moved or accepted there; the
> source files named under them are gone. Kept as the record of what each panel had.

ADR-2422 (Studio UI overhaul, Phase E, E-3), for Phase G (G-3): a legacy panel retires only when every control on its list
lives somewhere else or is recorded here as given up on purpose. **MISSING** blocks the retirement of that panel until it is
built or the owner accepts the loss. Source of each list: `src/ui/environment_panel.cpp`, `src/ui/lights_panel.cpp`,
`src/ui/control_panel.cpp` (`drawParameters`), `src/ui/param_widget.cpp`.

Reading the status column: **in Edit** the control exists with the same effect; **changed** it exists and behaves differently
in a way recorded in the note; **MISSING** it does not exist in Edit yet.

Two differences apply to every row of all three panels, and are not repeated below:

- **Undo.** The legacy rows wrote through `setAuthoredBaseWithoutUndo`: a drag was not in the undo history. Every Edit row is
  one gesture and one undo entry (changed, an improvement).
- **Modulated value, key, route.** Every Edit row also shows the modulated value (`~0.51`), a key dot, a route badge and a
  reset; the legacy rows showed `= 0.51` and (Parameters only) `[A]`.

## 1. Environment (`drawEnvironmentPanel`; Edit: select Environment in the outline)

Where: Inspector > Environment > Sky and fog / Sky / Wind. Rows the scene does not register are dropped, as the legacy panel
dropped them.

| # | Legacy control | Path | Status in Edit |
|---|---|---|---|
| 1 | Fog density | `scene/volumeDensity` | in Edit, Sky and fog |
| 2 | Fog takes the sky's colour (with the hint line shown only above 0) | `scene/fogSky` | in Edit; the hint is always shown (changed) |
| 3 | ...all sky colour from (shown only when row 2 is above 0) | `scene/fogSkyDistance` | in Edit; always shown (changed) |
| 4 | Fog height | `scene/fogHeight` | in Edit |
| 5 | Horizon falloff | `scene/fogHeightFalloff` | in Edit |
| 6 | Upper density | `scene/fogUpperDensity` | in Edit |
| 7 | Height curve | `scene/fogHeightCurve` | in Edit |
| 8 | Follow ground | `scene/fogGroundFollow` | in Edit |
| 9 | Hint "this scene has no terrain: the layer stays flat" (shown when row 8 > 0 and there is no terrain) | needs the scene's terrain | **MISSING**: Edit states the rule in a fixed note and cannot read whether the scene has terrain |
| 10 | Pool in valleys | `scene/fogPooling` | in Edit |
| 11 | Hints "no terrain: nothing to pool in" and "at 1 ... Follow ground has no effect" | needs the scene's terrain | the second is a fixed note (changed); the first is **MISSING**, as row 9 |
| 12 | Horizon density | `scene/horizonDensity` | in Edit |
| 13 | Fog shadow steps (integer slider) | `scene/volumeShadowSteps` | in Edit (integer slider); the cost hint is a fixed note |
| 14 | Fog shadow strength | `scene/volumeShadowStrength` | in Edit |
| 15 | Local lights in fog | `scene/volumeLocalLights` | in Edit |
| 16 | Fog march distance (logarithmic) | `scene/volumeMaxDistance` | in Edit (logarithmic) |
| 17 | Surface fog follows layer | `scene/fogHeightAmount` | in Edit |
| 18 | Ambient | `env/intensity` | in Edit |
| 19 | Sky intensity | `env/sky/intensity` | in Edit |
| 20 | Wind: "This scene has no wind field." | `scene/windSpeed` absent | in Edit |
| 21 | Wind: Enabled (greys the rest when off) | `scene/wind/enabled` | in Edit (the group's gate) |
| 22 | Wind: Speed, Direction | `scene/windSpeed`, `scene/windDirection` | in Edit |
| 23 | Wind: Gust amount, scale, speed, sharpness | `scene/wind/gust*` | in Edit |
| 24 | Wind: Turbulence, scale, speed | `scene/wind/turbulence*` | in Edit |
| 25 | Wind: Region scale, amount, drift; Flutter scale | `scene/wind/region*`, `scene/wind/flutterScale` | in Edit |
| 26 | "Give a group a wind body..." (creates a wind body on a group node) | `Composition::setNodeWindBody` + rebind | **MISSING**: no Session tool. Route: `document.patch` adding the node's `wind` key (the scene schema has it), one undo entry |
| 27 | The note that a tree's response to the air is edited where the tree is | text | in Edit as the node's own wind sub-group under Exposed parameters |

Also in Edit and not in the legacy panel: the sky colours, the sun, the environment's rotation, scene brightness, key-light scale,
fog scattering and the stylized switch (the rest of `environment.get`'s vocabulary, which the Parameters list showed); the HDR
environment's file and the exposure compensation as a read-only line.

**Verdict: blocked by rows 9, 11 (terrain hints) and 26 (wind body).** Rows 9 and 11 are hints, and the owner may accept their
loss; row 26 is a creation tool and needs the `document.patch` route.

## 2. Lights (`drawLightsPanel`; Edit: select a light in the outline, or Add light...)

Where: Inspector > Light, and the Lights actions at the foot of the inspector (Add light..., Duplicate, Remove, Rename).

| # | Legacy control | Status in Edit |
|---|---|---|
| 1 | + Add Light > Point, Spot, Directional, Area, placed in front of the camera and aimed where it looks, selected | in Edit (Add light...); placement uses the film camera's `effective` pose, not the editor viewpoint (changed) |
| 2 | The problem line when the scene refuses the new light | in Edit (the line under the buttons) |
| 3 | "This scene authors no lights" with the default-key explanation | **MISSING**: the outline's Lights group shows a count of 0; the explanation is not repeated |
| 4 | The list: enabled checkbox per light, a glyph per kind, the type label | the outline's Lights group lists names and kinds; the per-light enabled checkbox is **MISSING** from the list (the light's Enabled row is in Edit once selected) |
| 5 | Selecting by click, Shift to add to the selection | in Edit (the outline); edits apply to the primary light only |
| 6 | Rename (Enter), the id line and "(parameters keep this id through a rename)" | in Edit (Rename on Enter; the id in the section hint; the rename pins the old id) |
| 7 | Emission: Intensity (per-kind unit, logarithmic), Colour (HDR), Temperature, Tint, and the colour-times-temperature note | in Edit |
| 8 | Placement: Position (three-component drag) | in Edit |
| 9 | Azimuth, Elevation for a directional light and a spot, with "where the light comes FROM" | in Edit |
| 10 | "Rides the node '<node>'; position is in its local frame" | **MISSING**: Edit does not know the light's node (`lighting.list` does not report it) |
| 11 | "A directional light's position does not shade; it is where the gizmo sits" | **MISSING** (a one-line note) |
| 12 | Shape: Range, the "0 is no cutoff" note | in Edit |
| 13 | Shape: Inner cone, Outer cone and the 90 degree note | in Edit |
| 14 | Shape: Width, Height, Radius and the area-light notes | in Edit |
| 15 | Shadows: Cast shadows, Shadow strength, Angular size, Shadow bias, Contact shadows, and the cascade and cube-map notes | in Edit |
| 16 | Atmosphere: In-scatter | in Edit |
| 17 | The light's effect stack (the `EffectsSection` for `light:<id>`) | **MISSING**: waits on E-14 (the project patch's `effects` block) |
| 18 | Duplicate ("<name> Copy", then "Copy 2") | in Edit; the copy is named "<name> Copy" and a name clash is the engine's to refuse (changed) |
| 19 | Delete | in Edit (Remove) |
| 20 | Derived lights (ecology and rig) listed read-only | in Edit (the outline; they have no controls) |
| 21 | Every edit in the undo history ("Add light", "Delete light"...) | in Edit; each is one document.patch entry named for what it did |

**Verdict: blocked by row 17 (the effect stack) until E-14; rows 3, 4, 10 and 11 are small and the owner may accept them.**
Lights is the panel the plan already holds for E-14 (G-3, after E-14).

Known limit: a light renamed in the scene file keeps its old id, and Edit finds its values by the id the name would give. Rename
in Edit pins the id, so a light renamed there keeps working; one renamed by hand-editing the file shows "No values are
registered" with the reason, and Advanced edits it.

## 3. Parameters (`ControlPanel::drawParameters`; Edit: the inspector's sections, the search box, Browse by group)

| # | Legacy control | Status in Edit |
|---|---|---|
| 1 | Help header ("modulation/parameters") | **MISSING**: the Help panel stays (Help menu); Edit has no link to that page |
| 2 | Every exposed parameter, by group (a tree of groups) | in Edit: with nothing selected, Browse by group (`parameter.list_groups`) opens a group as rows; a node's, light's, camera's and the environment's values are its sections |
| 3 | Only parameters the engine marks exposed | in Edit (`parameter.get` reports `exposed: false`; those rows are hidden) |
| 4 | The World window's authoring-layer filter (`world.shows`) hides parameters of layers that are switched off | **MISSING**: Edit shows every exposed parameter of the selection |
| 5 | Sub-groups by path segment, open by default up to 8 | in Edit (Exposed parameters; closed beyond 8 groups, as the legacy list did) |
| 6 | A sub-group's `enabled` leads it and greys the rest, with "(off)" in the header | in Edit (the gate row leads and greys the rest); the "(off)" mark in the header is **MISSING** (the grey rows say it) |
| 7 | The value widget by kind: bool checkbox, int slider, colour, float slider, vectors as range sliders | in Edit; vectors are drags with no range bar (changed); the colour picker is HDR when the range passes 1 (changed) |
| 8 | `= 0.51` the modulated value beside the row | in Edit (`~0.51`) |
| 9 | `[A]` marks a value a timeline track drives | in Edit (the filled key dot) |
| 10 | The music meter's detect note (`meterDetectNote`) on `music/meter` rows | **MISSING**: the rows are reachable (Browse by group > music); the note is not drawn |
| 11 | `[ignored]` and its tooltip for camera values the mode or lens does not use; the menu item that switches the mode | in Edit for the Camera section (the marker and a fix button); **MISSING** for a camera value reached by search or Browse by group |
| 12 | Right-click: Reset to default | in Edit (the row menu and the reset button) |
| 13 | Right-click: Key at current time | in Edit (Add key, and the key dot), at the playhead |
| 14 | Right-click: MIDI Learn... (modulatable values), then opens the MIDI panel | in Edit (the row menu); the panel is not raised (changed) |
| 15 | (none) Copy path, Show in Modulation, route badge | in Edit, new |

**Verdict: blocked by rows 4 (authoring-layer filter), 10 (meter note) and 11 (the camera marker outside its section).** Row 1
and the "(off)" mark are cosmetic. G-3 retires Parameters after these are built or accepted.

## What this list asks of the owner

- Accept or build: terrain hints (Environment 9, 11), the light's node note and directional note (Lights 10, 11), the meter note
  (Parameters 10), the "(off)" mark (Parameters 6), the help link (Parameters 1).
- Build before G-3: the wind body (Environment 26), the authoring-layer filter (Parameters 4), the camera marker everywhere
  (Parameters 11), and the light effect stack (Lights 17, with E-14).
