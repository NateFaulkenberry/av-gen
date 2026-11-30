# ADR-2364: one scene selection, in the Studio store

- Status: Accepted
- Date: 2026-11-30
- Programme: Studio UI overhaul (114), Phase D1 (plan decision O6; A3 section 4.3)

## Context

Studio had three selection stores:

- the world editor's `Selection` (`WorldEditor::selection`: several node, light and camera refs, the last one
  primary), which the gizmo, the edit actions and undo act on;
- the legacy World panel's `WorldSelection` (`WorldPanel::selection`: one thing of ten kinds), which its Overview
  highlighted and its Inspector showed;
- `Application::viewportSelectedNode_`, written at every pick and read nowhere.

They were kept in step by hand: at each pick site in `serviceViewportPick`, and once a frame in
`ControlPanel::drawAdvanced`, which copied the editor's primary node into the World panel "on a change". Phase B put
the one `SceneSelection` and `InspectedSubject` in the shared store (`StudioStore::workspace.project`), unused. Inspect
needs every publisher (the viewport pick, the World panel, the outline, Go to, an asset's used-by rows, an undo) to
write one selection, read the same way by every reader.

## Decision

- **One object.** `StudioStore::workspace.project.selection` is THE selection. The world editor no longer owns one:
  `WorldEditor(Selection&)` binds to the store's, so the gizmo, the edit actions, the pick and an undo's
  `editSelectionRestored` all write it in place. `ControlPanel(StudioStore&)` builds its editor and World panel on the
  store. The store is made before the panel and destroyed after it.
- **The subject follows it.** `Selection::version()` moves on every call that can change it. `StudioStore::syncSelection`
  (top of every frame, and in every reader) derives the subject from the primary ref when the version moved, as
  `select` does. A publisher that writes the selection directly cannot leave the subject behind.
- **The World panel keeps no selection.** `WorldPanel::selection()` reads the store through `worldSelectionOf`
  (`src/ui/inspect/selection_logic.*`): the subject when it is an element of the flattened scene, else the selection's
  primary node. `WorldPanel::select()` writes through `selectWorld`: a node row selects the node; a procedural, field,
  spline, SDF, particle system, material, the environment or the film camera becomes the subject only, as a new
  `InspectedSubject::Kind::Element`, leaving the scene selection alone (as opening an asset does). The once-a-frame
  copy in `drawAdvanced` and the pick sites' copies are deleted.
- `viewportSelectedNode_` is deleted.
- **A project reset clears in place.** `resetProjectState` clears the selection rather than replacing the state, so the
  editor's reference stays valid; an emptied selection also clears an Element subject (a click on the sky cleared the
  World panel), and leaves an opened asset, stem or result.
- Inspect's outline writes through `selectFromOutline` (plain replaces, Shift adds, Cmd toggles).

## Consequences

- `tests/unit/test_inspect_selection.cpp`: a viewport pick, an outline pick, an undo and a redo each leave one
  selection, read the same by the world editor, the legacy World panel and Inspect; the World panel's node and element
  choices; a project reset.
- Behaviour change, deliberate: a light or camera rig as the primary reads as nothing in the World panel (it always
  read as an unknown node name there). The `select` ui-script arm now selects through the store, so a node it picks is
  the editor's selection too.
- The World panel's Overview and Inspector retire in Phase G with `WorldSelection` and the Element subject.
