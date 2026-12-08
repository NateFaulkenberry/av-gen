# ADR-2422: The Edit inspector's sections: node, material, exposed parameters, light, environment and camera, every value a property row in a values-scope gesture

- Status: Accepted
- Date: 2026-12-08
- Programme: Studio UI overhaul (114), Phase E (piece E-3, with the E-5 search view); builds on ADR-2406 (the kit), ADR-2409
  (values transactions), ADR-2410 (the Edit frame), ADR-2411 (the engine's live policy)

## Decision

1. **Sections for what is selected.** `ui/edit/inspector_sections.*` (ImGui-free, tested) decides the rows; the view is
   `ui/workspace/edit_inspector.cpp`. A node has **Node** (position, rotation, scale, visible, journey anchor),
   **Material** (from `material.list {node}`: Emission, Surface, Thin film, Anisotropy, Other) and **Exposed parameters**
   (the rest of `nodes/<name>/`, in sub-groups, a sub-group's `enabled` leading it and greying the rest). A light has
   **Light** (Emission, Placement, Shape, Shadows, Atmosphere, and anything the table does not know under Other). The
   environment has **Environment** (Sky and fog, Sky, Wind, from the legacy panel's own table and words). The camera has
   **Camera** (Placement, Lens, Exposure, Focus, Motion). A row whose path the scene does not register is dropped, never
   drawn empty.
2. **One kind of row.** Every value is `kit::propertyRow` over the frame's one `RowGesture`: base, modulated value, key dot,
   route badge, reset, the overridden warning, the row menu (Reset, Add key, Copy path, MIDI Learn, Show in Modulation).
   The row gained an integer slider (a step count reads "3", not "3.47"), a high-range colour picker (HDR above 1) and a
   logarithmic slider for the rows that need one (a light's intensity, the fog march distance).
3. **Values scope.** A row's press is `transaction.begin {scope: "values", parameters: [path]}` (ADR-2409; `GestureTransaction`
   takes the paths), so the rollback point is that one base and the press costs microseconds instead of the whole-document
   snapshot (about 68 ms on Neon Dreams). A drag is still one undo entry; Esc sets the before value and commits nothing. Reset
   is the same, over `parameter.reset`. During a show the gate is the engine's live policy through the session's availability
   (ADR-2411): the inspector names no tier. The values transaction is not yet a Safe call during a show; moving it is the
   catalogue-derived tiers' business (ADR-2418), and the inspector follows with no change.
4. **The camera.** Rows are the camera group's parameters; `camera.get` supplies the read-only "looking from, toward" line.
   Rows the mode ignores (the orbit rows in free mode, the position in orbit mode, the field of view when the lens drives it)
   are marked, with the one-click fix (`parameterInertness`, the legacy panel's own table), which is one gesture. The writes are
   `parameter.set` through the row, which is what `camera.set` does underneath; there is **no "aim at selection"**: the journey
   camera looks where it travels (the owner's camera-direction rule), and the section says so.
5. **The environment.** The legacy Environment panel's rows, in its order and words, plus the rest of `environment.get`'s
   vocabulary (the sky colours, the sun, rotation, brightness). Which rows exist is what `parameter.get` answered
   (`RowReader::absent`); `environment.get` supplies the HDR environment's file and the exposure compensation as a read-only line.
6. **Lights: add, remove, rename, duplicate.** Each is one `document.patch` on `/lights` in its own document-scope transaction, so
   one undo entry named for it ("Add Spot Light", "Remove key", "Rename key", "Duplicate key"). A removal reads the scene document
   first (`document.get`) to find the light's index and guards the patch with a `test` on its name. A rename pins `id` to the
   old id so the parameters keep their path. All of it is the Never tier: refused during a show, with the engine's reason.
7. **Search and browsing (E-5's view).** The inspector's box is `parameter.search` over the whole project; a hit is a row, in
   place, with the owner one click away (Select, or Open for the camera and environment). With nothing selected the inspector
   lists the parameter groups (`parameter.list_groups`) and a group opens as rows: the legacy Parameters list, one group at a
   time, so a value that belongs to no node, light or camera (the music meter, post-processing) is still reachable. Values the
   engine marks internal (`exposed: false`, newly reported by `parameter.get`) are hidden, as the legacy list hid them.
8. **Engine, additive.** `lighting.list` lists an authored light's own controls (`lights/<id>/*`) and its `id`; until now only
   rig and glTF lights had any, so Inspect showed every authored light as derived and read-only and the Light section could
   never open. `parameter.get` reports `exposed: false` when the value is internal.
9. **Parity.** `docs/development/studio-parity-environment-lights-parameters.md` lists every control of the legacy Environment,
   Lights and Parameters panels, where it lives now and what is missing, for G-3.
10. **Checks.** The `gesture` ui-script arm now ends with Cmd+Z and fails the run unless one entry goes (WE1);
    `--capture-ui-open edit-select:<node|light|environment|camera>[:<name>]` puts a real selection in the inspector for the look
    capture.

## Not done here

The light's effect stack (E-14, needs the project patch's `effects` block), the wind body's creation (a `document.patch` of a node's
`wind` key), dynamic hints that read the scene (no terrain, a node-ridden light), the authoring-layer filter of the World window,
and the music meter's detect note: each is a line in the parity checklist.

## Engine-side changes this needed

- `lighting.list` now reports the controls of authored lights (`lights/<id>/*`), so Inspect no longer marks them derived and read-only.
- `EditCapture` measures authored lights, so a `document.patch` that adds or removes a light is one undoable history entry (a `LightChange`).
