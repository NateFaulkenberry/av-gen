# ADR-3276: Every edit of the scene reaches the save

Status: accepted. Extends ADR-2170.

## Context

A project names its scene file and records some of what the session changed in it: parameter values, nodes added and removed, lights, heroes,
effects, cameras, staging. ADR-2170 has a save write the scene file for the rest, when the editor of the rest says so
(`noteSceneDocumentEdited`). Only `document.patch` said so.

Eleven tools changed the scene and did not: the walls, portals, groups, members and schedule of a crowd, `field.create` and
`scene.set_parent`. Their work was there until the project was closed, and gone when it was opened. Autosave, a render's copy and the
unsaved-changes question lost it in the same way. By hand it was the same for grouping, a deformer stack, a group's wind body, a lock and a
generated world; and for an undo after a save, by either route.

Writing the scene file more often made a second fault permanent. A staging scenario, a timeline cue, a scene state and a portal's look write
parameter *bases* as the piece plays, the same values an author sets, so a save in the middle of a piece recorded what it had hidden or moved, and the clip a character was
playing in it.
ADR-264 had the project drop the visibility and transform of every body a scenario can move, which left a hand move of one unsaved.

## Decision

- **The edit is found by comparison, not declared.** `Engine::SceneEditScope` takes the scene before and compares it after. A difference the
  project cannot carry marks the scene as edited, and ADR-2170's rule does the rest: the save, autosave and the render's copy.
- **What the project carries is left out**, so an ordinary edit does not write a scene file: two projects may name one. A parameter lands in
  the document under many keys, so its old value is put in for the length of the second write; that is exact whatever the key.
- **The scope is at the shared points:** the session around every tool that is not instant, `SnapshotStore::applyDocument` (a rollback, a
  restore), `applyEdit` (undo, redo) and `installWorld`. A panel that changes the scene directly opens one itself, and says the project is
  unsaved.
- **A node that takes a removed node's name** is an edit. The project records removal by name, so the file's node came back in its place.
  Putting the same node back is not an edit. A delete records the node alone, not the whole scene: the eraser deletes many times a stroke.
- **A value set back to the one its document opened with is written** once a scene file has been written with another. A project records the
  values that differ from the opening ones (ADR-2132), and the new file no longer holds those.
- **A surface's navmesh settings** are written while the grid is in use, instead of being dropped until the navmesh is chosen.
- **What the piece wrote is not saved; what somebody set is.** Each such write keeps the value it wrote over and the value it left
  (`params::RunWrites`, `Staging`). A document is written with the first wherever a parameter still holds the second, component by component,
  and the picture gets the moment back. A value that is no longer what the piece left was set by somebody: it is saved, and a scenario that
  stops leaves it. A state somebody picks is theirs; one a trigger recalls, or the opening one, is the piece's.
- **The scene's own writer does this**, so the save, a render's copy, a patch and a snapshot all get it. It reads a light's settings and a
  node's glow, roughness, fade and morphs from their parameters; it used to write the copy the last frame had left.
- **The rule to hold: a save after playing writes what a save without playing writes.** Checked on the example projects and on every scene no
  project names, 20 s of each and past the last cue or portal where there is one: no difference in either file.
- **A project keeps the visibility and transform of a staged body** like any other node's, since they are now the author's.
- **What somebody set for a behaviour, a sense, a personality, a gait, a field or a scenario outlives the characters being set up again.**
  `Composition::installEntities` registers those parameters anew. A project load calls it after the project's values are in, because the project
  can move the nodes (ADR-264), so every such value was replaced by the scene's, and the next save wrote the scene's over it. `field.create` did the
  same to an open project. The values are now put back. Where the description itself has changed since, the description's new value counts. A
  property (`state/`) is left out: it is what the character is at this moment, and the entity keeps it.

## Consequences

- A rolled-back or undone edit still leaves the scene unmarked: the mark compares with the scene as it was.
- A structural tool call, a group and an undo of either cost about 45 to 110 ms more on a scene of 1,300 nodes and 75,000 parameters, and 3 to
  7 ms on one of 80 nodes, until the first edit the project cannot carry; after it, nothing until the scene is written. A slider, a drag and
  every instant tool are outside the scope and cost what they did. Deleting a node costs about 5 ms more on the larger scene.
- `tests/unit/test_scene_edits_saved.cpp` holds the list. It saves and reopens after every tool that edits the scene, and fails for a tool
  that edits the project and is not in its table.
- A save that must write the scene and finds another file at that path is refused, as it was for `document.patch`.

- A rollback point keeps which values were the piece's when it was taken. Without it, a rollback after some frames of a cue on its
  way in put a moment of the cue into the project.
- A value set by hand to exactly what the piece had left there cannot be told from the piece's own, and is not saved.
- A project that recorded such a value and was opened with the scene's plays with its own from now on, so its picture can change. Three shipped
  projects held 27 that differed from their scene's: `glowmere-valley-2` and `glowmere-valley-2-song` (`slopeAlign` of twelve animals) and
  `glowmere-valley-2-multicam` (three `interest` settings of Sage). They were copies of what the scene said when the project was saved. The scenes
  were tuned later on purpose: the animals lie along a slope and no longer walk into it, and Sage changes activity less often. The 27 are removed
  from the projects, which go on playing as they did. So are two of `glowmere-valley-3`, the `rate` of the scout's `hover` and `drift`: 0.071005
  and 0.040021 where its scene says 0.071 and 0.04. They came with the scene, and no reason for them is recorded.
- A project last saved before ADR-264 keeps a moment that was recorded in it then; the save no longer strips it.

## Rejected

- Each tool saying so: that is the rule that failed eleven times.
- Comparing with the scene as it was opened, at save: whatever moves on its own in a session would write a scene file.
- Writing the scene file on every save: a scene shared by projects would be copied by each of them.
